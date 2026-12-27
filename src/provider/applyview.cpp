/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "../calendareventplugin.h"
#include "../cachecommon.h"
#include "../calendarvisibility.h"
#include "../plasmalogging.h"
#include "eventconversion.h"

#include <QHash>
#include <QSet>
#include <QString>

#include <poll.h>

// Comparing a loaded view with what Plasma has been shown, and publishing the difference.

using namespace ThunderbirdCalendar::Provider;

void ThunderbirdCalendarEventsPlugin::applyLoadedView(const LoadedView &view)
{
    constexpr double NanosecondsPerMillisecond = 1000000.0;
    qCDebug(TBCalPlasma) << "Thunderbird Calendar [Plasma]: load finished for" << view.request.reason
            << "worker total ms" << (static_cast<double>(view.totalNs) / NanosecondsPerMillisecond)
            << "snapshot read ms" << (static_cast<double>(view.snapshotReadNs) / NanosecondsPerMillisecond)
            << "selection and revision setup ms" << (static_cast<double>(view.selectionNs) / NanosecondsPerMillisecond)
            << "event filtering and conversion ms" << (static_cast<double>(view.conversionNs) / NanosecondsPerMillisecond)
            << "published UID indexing ms" << (static_cast<double>(view.uidIndexNs) / NanosecondsPerMillisecond);

    if (view.request.startDate != m_startDate || view.request.endDate != m_endDate) {
        // Plasma asked for another range while this loaded; the publication
        // queued for that request follows, and the events of this one would
        // be for a range Plasma no longer shows.
        qCDebug(TBCalPlasma) << "Thunderbird Calendar [Plasma]: discarding a load for the range"
                << view.request.startDate << "through" << view.request.endDate
                << "because" << m_startDate << "through" << m_endDate << "was requested meanwhile";
        return;
    }

    if (m_pendingLoad.publish) {
        // Another date-range request arrived while this loaded. Plasma cleared
        // its model for it, and the publication queued for it reads the newest
        // state and delivers everything. Applying this result as well would
        // deliver the events twice (a publication) or compare with a view that
        // Plasma no longer holds (a reconciliation).
        qCDebug(TBCalPlasma) << "Thunderbird Calendar [Plasma]: discarding a load for" << view.request.reason
                << "because a date-range publication is queued behind it";
        return;
    }

    switch (view.request.kind) {
    case LoadKind::Publish:
        applyPublishedView(view);
        break;
    case LoadKind::Selection:
        applySelectionView(view);
        break;
    case LoadKind::Reconcile:
        applyReconciledView(view);
        break;
    }
}

void ThunderbirdCalendarEventsPlugin::applyPublishedView(const LoadedView &view)
{
    const QString &source = view.request.reason;

    if (!view.snapshotUsable) {
        qCWarning(TBCalPlasma) << "Thunderbird Calendar [Plasma]: date-range publication for" << source
                   << "cannot read the calendar snapshot:" << view.error;
        // Keep the previous fingerprint. onCachePoll() must retry this failed
        // read even when the files do not change again.
        m_cacheFingerprintTracker.markFailed(view.fingerprint, m_cacheRetryClock.elapsed());
        return;
    }

    m_selectedCalendarIds = view.selectedCalendarIds;
    m_hasExplicitSelection = view.hasExplicitSelection;
    m_staleCalendarIds = view.staleCalendarIds;
    m_showStaleEvents = view.showStaleEvents;
    m_multiDayEveryDay = view.multiDayEveryDay;
    m_selectionInitialized = true;
    m_loadedRevision = view.revision;
    m_publishedEventHashes = view.eventHashes;
    m_cacheFingerprintTracker.markReconciled(view.fingerprint);

    qCDebug(TBCalPlasma) << "Thunderbird Calendar [Plasma]: date-range publication preparation for" << source
            << "events" << view.eventHashes.size()
            << "revision" << m_loadedRevision;

    // Plasma asked for the events of this range, so all of them are published
    // and nothing is compared. Signals still waiting describe a view that this
    // publication replaces.
    clearEmissionQueue(QStringLiteral("a date-range publication"));
    const std::shared_ptr<EmissionBatch> batch = beginBatch(source);
    enqueueDataReady(batch, view.events);
    endBatch(batch);

    qCDebug(TBCalPlasma) << "Thunderbird Calendar [Plasma]: published date range for" << source
            << m_startDate << "through" << m_endDate
            << "calendars" << view.calendarCount << "stale calendars" << m_staleCalendarIds.size()
            << "show stale" << m_showStaleEvents << "events" << view.eventHashes.size()
            << "revision" << m_loadedRevision;
}

void ThunderbirdCalendarEventsPlugin::applySelectionView(const LoadedView &view)
{
    if (!view.snapshotUsable || !view.hasCalendarsArray) {
        // Do not discard the current selection/revision or cache fingerprint
        // when the cache is temporarily unavailable. The unchanged fingerprint
        // must be retried by the next poll rather than suppressing recovery.
        qCWarning(TBCalPlasma) << "Thunderbird Calendar [Plasma]: cannot reconcile calendar selection; snapshot is unavailable:" << view.error;
        m_cacheFingerprintTracker.markFailed(view.fingerprint, m_cacheRetryClock.elapsed());
        return;
    }

    const ViewDiff diff = diffAgainst(m_publishedEventHashes, view);

    m_selectedCalendarIds = view.selectedCalendarIds;
    m_staleCalendarIds = view.staleCalendarIds;
    m_showStaleEvents = view.showStaleEvents;
    m_multiDayEveryDay = view.multiDayEveryDay;
    m_hasExplicitSelection = view.hasExplicitSelection;
    m_selectionInitialized = true;
    m_loadedRevision = view.revision;
    m_publishedEventHashes = view.eventHashes;
    m_cacheFingerprintTracker.markReconciled(view.fingerprint);

    qCDebug(TBCalPlasma) << "Thunderbird Calendar [Plasma]: applied calendar configuration; selected calendars"
            << m_selectedCalendarIds.size() << "stale calendars" << m_staleCalendarIds.size()
            << "show stale" << m_showStaleEvents << "visible events" << view.eventHashes.size()
            << "removed" << diff.removed.size() << "added date entries" << diff.additions.size()
            << "changed" << diff.changed.size() << "unchanged" << diff.unchanged;

    const std::shared_ptr<EmissionBatch> batch = beginBatch(QStringLiteral("calendar configuration change"));
    batch->expectedRemovals = static_cast<quint64>(diff.removed.size());
    enqueueDiff(batch, diff);
    endBatch(batch);
}

void ThunderbirdCalendarEventsPlugin::applyReconciledView(const LoadedView &view)
{
    const QString &reason = view.request.reason;

    if (!view.snapshotUsable || !view.hasCalendarsArray) {
        qCWarning(TBCalPlasma) << "Thunderbird Calendar [Plasma]: could not recover a missed event revision (" << reason << "): " << view.error;
        m_cacheFingerprintTracker.markFailed(view.fingerprint, m_cacheRetryClock.elapsed());
        return;
    }

    const QString &newRevision = view.revision;
    if (newRevision.isEmpty()) {
        qCWarning(TBCalPlasma) << "Thunderbird Calendar [Plasma]: recovered snapshot has no content revision";
        m_cacheFingerprintTracker.markFailed(view.fingerprint, m_cacheRetryClock.elapsed());
        return;
    }

    const bool viewConfigurationChanged = !m_selectionInitialized
        || view.multiDayEveryDay != m_multiDayEveryDay
        || calendarViewConfigurationChanged(
            m_selectedCalendarIds, m_hasExplicitSelection, m_staleCalendarIds, m_showStaleEvents,
            view.selectedCalendarIds, view.hasExplicitSelection, view.staleCalendarIds, view.showStaleEvents);
    if (newRevision == m_loadedRevision && !viewConfigurationChanged) {
        m_cacheFingerprintTracker.markReconciled(view.fingerprint);
        return;
    }

    // A cache read may have failed while applying a calendar-selection or
    // stale-visibility change. The next polling retry can see the same content
    // revision, but must still rebuild the view when configuration differs.
    //
    // Only what differs from what Plasma has been shown is emitted. The view is
    // compared event by event through the fingerprints, so a snapshot that the
    // host rewrote with a few changes among thousands of events costs a few
    // signals, not thousands.
    const ViewDiff diff = diffAgainst(m_publishedEventHashes, view);
    const qsizetype previousPublishedEventCount = m_publishedEventHashes.size();

    m_selectedCalendarIds = view.selectedCalendarIds;
    m_staleCalendarIds = view.staleCalendarIds;
    m_showStaleEvents = view.showStaleEvents;
    m_multiDayEveryDay = view.multiDayEveryDay;
    m_hasExplicitSelection = view.hasExplicitSelection;
    m_selectionInitialized = true;
    m_publishedEventHashes = view.eventHashes;
    m_loadedRevision = newRevision;
    m_cacheFingerprintTracker.markReconciled(view.fingerprint);

    const std::shared_ptr<EmissionBatch> batch = beginBatch(QStringLiteral("snapshot reconciliation: ") + reason);
    batch->expectedRemovals = static_cast<quint64>(diff.removed.size());
    enqueueDiff(batch, diff);
    endBatch(batch);

    qCDebug(TBCalPlasma) << "Thunderbird Calendar [Plasma]: reconciled missed updates from the recovery snapshot; reason"
            << reason << "revision" << newRevision << "calendars" << view.calendarCount
            << "stale calendars" << m_staleCalendarIds.size() << "show stale" << m_showStaleEvents
            << "previous visible events" << previousPublishedEventCount
            << "visible events" << view.eventHashes.size()
            << "removed" << diff.removed.size()
            << "added date entries" << diff.additions.size()
            << "changed" << diff.changed.size()
            << "unchanged, not re-sent" << diff.unchanged;
}

ThunderbirdCalendarEventsPlugin::ViewDiff ThunderbirdCalendarEventsPlugin::diffAgainst(
    const QHash<QString, quint64> &published, const LoadedView &view)
{
    ViewDiff diff;
    for (auto it = published.cbegin(); it != published.cend(); ++it) {
        if (!view.eventHashes.contains(it.key())) {
            diff.removed.append(it.key());
        }
    }
    // An event can be in the view under several dates. All of them are needed
    // to add it, but one notification changes every entry of a UID.
    QSet<QString> compared;
    for (auto it = view.events.cbegin(); it != view.events.cend(); ++it) {
        const QString uid = it.value().uid();
        const auto old = published.constFind(uid);
        if (old == published.cend()) {
            diff.additions.insert(it.key(), it.value());
            continue;
        }
        if (compared.contains(uid)) {
            continue;
        }
        compared.insert(uid);
        if (old.value() != view.eventHashes.value(uid)) {
            diff.changed.append(it.value());
        } else {
            ++diff.unchanged;
        }
    }
    return diff;
}
