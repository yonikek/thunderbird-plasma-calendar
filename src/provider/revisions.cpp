/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "../calendareventplugin.h"
#include "../cachecommon.h"
#include "../calendarvisibility.h"
#include "../plasmalogging.h"
#include "cachereader.h"
#include "constants.h"
#include "eventconversion.h"

#include <QDate>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QList>
#include <QMultiHash>
#include <QSet>
#include <QString>
#include <QStringList>

#include <poll.h>
#include <utility>

// Following revision announcements: applying journalled changes to the published view.

using namespace ThunderbirdCalendar;
using namespace ThunderbirdCalendar::Provider;

bool ThunderbirdCalendarEventsPlugin::isCalendarSelected(const QString &calendarId) const
{
    return isCalendarSelected(calendarId, m_staleCalendarIds);
}

bool ThunderbirdCalendarEventsPlugin::isCalendarSelected(const QString &calendarId, const QSet<QString> &staleIds) const
{
    const bool selected = !m_hasExplicitSelection || m_selectedCalendarIds.contains(calendarId);
    return selected && (m_showStaleEvents || !staleIds.contains(calendarId));
}

void ThunderbirdCalendarEventsPlugin::deferAnnouncement(const QString &json)
{
    if (m_deferredAnnouncements.size() >= MaxDeferredAnnouncements) {
        // Not worth replaying one by one: catch up from the cache instead.
        m_deferredAnnouncements.clear();
        requestLoad(LoadKind::Reconcile, QStringLiteral("many revisions announced during a load"));
        return;
    }
    qCDebug(TBCalPlasma) << "Thunderbird Calendar [Plasma]: deferring a revision announcement until the running load is applied";
    m_deferredAnnouncements.append(json);
}

void ThunderbirdCalendarEventsPlugin::drainDeferredAnnouncements()
{
    if (m_deferredAnnouncements.isEmpty()) {
        return;
    }
    // Replay in arrival order. An announcement the load already covered ends
    // at the revision check; one that no longer follows reconciles. If one of
    // them starts a load, the rest defer again, keeping their order.
    const QStringList announcements = std::exchange(m_deferredAnnouncements, QStringList());
    for (const QString &json : announcements) {
        onEventsRevision(json);
    }
}

// Applies one record's deltas to what Plasma has been shown. staleIds is the set
// of stale calendars after the revision the record belongs to: the deltas are
// judged by the state the revision establishes, so a calendar that is becoming
// stale is never given new events that the rebuild would remove again.
void ThunderbirdCalendarEventsPlugin::applyDeltasToView(const QJsonArray &deltas, const QSet<QString> &staleIds,
                                                        const QString &origin)
{
    QMultiHash<QDate, CalendarEvents::EventData> additions;
    const std::shared_ptr<EmissionBatch> batch = beginBatch(origin);

    // The deltas are applied to the view as it was published, so with its
    // multi-day setting.
    auto makeVisibleEvent = [this](const QJsonObject &source, CalendarEvents::EventData *event,
                                   EventDays *days) {
        const QString calendarColor = source.value(QStringLiteral("color")).toString();
        if (!toEventData(source, calendarColor, m_multiDayEveryDay, event, days)) {
            return false;
        }
        return eventOverlapsRange(event->startDateTime(), event->endDateTime(),
                                  source.value(QStringLiteral("allDay")).toBool(false),
                                  m_startDate, m_endDate);
    };

    for (const QJsonValue &deltaValue : deltas) {
        const QJsonObject delta = deltaValue.toObject();
        const QString operation = delta.value(QStringLiteral("operation")).toString();
        const QString calendarId = delta.value(QStringLiteral("calendarId")).toString();
        // Judge the deltas by the state this revision establishes. A calendar
        // that is becoming stale must not have new events published only for the
        // rebuild at the end of the revision to remove them again.
        const bool selected = isCalendarSelected(calendarId, staleIds);

        const QJsonObject source = delta.value(QStringLiteral("event")).toObject();
        CalendarEvents::EventData event;
        EventDays days;
        const bool newVisible = selected && makeVisibleEvent(source, &event, &days);
        const auto addEvent = [&] {
            insertUnderDays(&additions, event, days, m_startDate, m_endDate, m_multiDayEveryDay);
        };

        if (operation == QStringLiteral("add")) {
            if (newVisible) {
                const quint64 fingerprint = eventFingerprint(event);
                if (m_publishedEventHashes.contains(event.uid())) {
                    // Treat a repeated add as an upsert. This makes a replayed
                    // or duplicated D-Bus batch idempotent in Plasma's model.
                    m_publishedEventHashes.insert(event.uid(), fingerprint);
                    enqueueModified(batch, event);
                } else {
                    m_publishedEventHashes.insert(event.uid(), fingerprint);
                    addEvent();
                }
            }
            continue;
        }

        if (operation == QStringLiteral("remove")) {
            if (selected && newVisible && m_publishedEventHashes.remove(event.uid())) {
                enqueueRemoved(batch, event.uid());
            }
            continue;
        }

        if (operation != QStringLiteral("modify")) {
            continue;
        }

        const QJsonObject previousSource = delta.value(QStringLiteral("previous")).toObject();
        CalendarEvents::EventData previousEvent;
        EventDays previousDays;
        const bool previousVisible = selected
            && makeVisibleEvent(previousSource, &previousEvent, &previousDays);
        const bool previousWasPublished = previousVisible
            && m_publishedEventHashes.contains(previousEvent.uid());
        const quint64 fingerprint = newVisible ? eventFingerprint(event) : 0;

        if (previousVisible && newVisible) {
            if (previousEvent.uid() != event.uid()) {
                // A move, or a change of length, changes the date-scoped Plasma
                // UID. Remove the old incarnation, then add the new one.
                if (previousWasPublished) {
                    m_publishedEventHashes.remove(previousEvent.uid());
                    enqueueRemoved(batch, previousEvent.uid());
                }
                if (m_publishedEventHashes.contains(event.uid())) {
                    m_publishedEventHashes.insert(event.uid(), fingerprint);
                    enqueueModified(batch, event);
                } else {
                    m_publishedEventHashes.insert(event.uid(), fingerprint);
                    addEvent();
                }
            } else if (previousWasPublished) {
                m_publishedEventHashes.insert(event.uid(), fingerprint);
                enqueueModified(batch, event);
            } else {
                m_publishedEventHashes.insert(event.uid(), fingerprint);
                addEvent();
            }
        } else if (previousVisible) {
            if (previousWasPublished) {
                m_publishedEventHashes.remove(previousEvent.uid());
                enqueueRemoved(batch, previousEvent.uid());
            }
        } else if (newVisible) {
            if (m_publishedEventHashes.contains(event.uid())) {
                m_publishedEventHashes.insert(event.uid(), fingerprint);
                enqueueModified(batch, event);
            } else {
                m_publishedEventHashes.insert(event.uid(), fingerprint);
                addEvent();
            }
        }
    }

    enqueueAdditions(batch, additions);
    endBatch(batch);
}

// The host announces each new revision; no event content travels over D-Bus.
// What changed is read from the journal, whose records are checksummed and
// chained. If the journal no longer holds the way from the revision shown to the
// new one (the host rewrote the snapshot, for example after a calendar changed),
// the view is rebuilt from the snapshot.
void ThunderbirdCalendarEventsPlugin::onEventsRevision(const QString &json)
{
    if (!m_startDate.isValid() || !m_endDate.isValid()) {
        return;
    }
    if (m_loadInFlight) {
        deferAnnouncement(json);
        return;
    }

    QJsonParseError parseError{};
    const QJsonDocument document = QJsonDocument::fromJson(json.toUtf8(), &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
        return;
    }
    const QJsonObject envelope = document.object();
    const QString previousRevision = envelope.value(QStringLiteral("previousRevision")).toString();
    const QString revision = envelope.value(QStringLiteral("revision")).toString();
    QSet<QString> staleIds;
    if (revision.isEmpty() || previousRevision.isEmpty() || !staleCalendarIdsFromEnvelope(envelope, &staleIds)) {
        // The cache fingerprint stays unreconciled, so the next poll recovers
        // from the durable snapshot and journal.
        qCWarning(TBCalPlasma) << "Thunderbird Calendar [Plasma]: ignoring a malformed revision announcement";
        return;
    }
    qCDebug(TBCalPlasma) << "Thunderbird Calendar [Plasma]: revision announced from" << previousRevision << "to" << revision;

    // A range load can race with the announcement: if it read the already
    // updated cache, its revision matches and there is nothing to do.
    if (revision == m_loadedRevision) {
        return;
    }
    if (previousRevision != m_loadedRevision) {
        qCWarning(TBCalPlasma) << "Thunderbird Calendar [Plasma]: received an out-of-sequence revision; reconciling from the durable cache. Expected"
                   << m_loadedRevision << "received" << previousRevision;
        reconcileFromSnapshot(QStringLiteral("out-of-sequence revision"));
        return;
    }

    QList<QJsonArray> deltaSets;
    QString tailError;
    bool moreRecords = false;
    // Stat before reading: a record appended while the journal is being read
    // leaves a different fingerprint behind for the poll to find.
    const QString fingerprint = cacheFingerprint();
    QFile journal(journalCachePath());
    bool haveTail = false;
    if (!journal.open(QIODevice::ReadOnly)) {
        tailError = QStringLiteral("the journal cannot be opened");
    } else if (journal.size() > MaxJournalBytes) {
        tailError = QStringLiteral("the journal is too large");
    } else {
        haveTail = ThunderbirdCalendar::findJournalTail(journal.readAll(), previousRevision, revision, &deltaSets,
                                                        &tailError, &moreRecords);
    }
    if (!haveTail) {
        qCDebug(TBCalPlasma) << "Thunderbird Calendar [Plasma]: rebuilding the view from the snapshot:" << tailError;
        reconcileFromSnapshot(QStringLiteral("snapshot rewritten"));
        return;
    }

    for (const QJsonArray &deltas : std::as_const(deltaSets)) {
        applyDeltasToView(deltas, staleIds, QStringLiteral("journal revision"));
    }
    m_loadedRevision = revision;

    // The deltas only describe events. A calendar becoming stale or healthy
    // changes which events are visible without changing any event.
    const bool staleStateChanged = staleIds != m_staleCalendarIds;
    const bool rebuildView = staleStateChanged && !m_showStaleEvents;
    if (staleStateChanged && m_showStaleEvents) {
        // Stale events are shown anyway, so nothing becomes visible or hidden.
        // Keep the baseline current for the next revision.
        m_staleCalendarIds = staleIds;
    }
    // The journal may already hold records beyond this revision, whose
    // announcements are still to come or were lost. Only a provider that has
    // caught up with the journal may call the cache reconciled; otherwise the
    // next poll recovers what is missing.
    if (!rebuildView && !moreRecords) {
        m_cacheFingerprintTracker.markReconciled(fingerprint);
    }
    qCDebug(TBCalPlasma) << "Thunderbird Calendar [Plasma]: completed revision" << m_loadedRevision
            << "records" << deltaSets.size();
    if (rebuildView) {
        // Add or remove the events of the calendars whose state changed. Events
        // that stay visible were already updated by the deltas.
        reconcileFromSnapshot(QStringLiteral("calendar state change"));
    }
}
