/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "../calendareventplugin.h"
#include "../calendarvisibility.h"
#include "../plasmalogging.h"
#include "cachereader.h"
#include "constants.h"
#include "eventconversion.h"

#include <QElapsedTimer>
#include <QJsonArray>
#include <QJsonObject>
#include <QJsonValue>
#include <QMetaObject>
#include <QString>
#include <QStringList>

#include <KConfigGroup>
#include <KSharedConfig>
#include <poll.h>

// Loading a view of the cache, on a worker thread.

using namespace ThunderbirdCalendar::Provider;

// ---------------------------------------------------------------------------
// Loading the cache
//
// Reading and replaying the snapshot (including verifying its digest) and
// converting its events are the expensive steps. They depend only on the files
// and on the request, so a worker thread performs them. Everything that touches
// what Plasma has been shown (the published-UID index, the signals) stays on
// the main thread, in the apply* functions, which compare the loaded view with
// the published one at the moment the result arrives.
//
// At most one load runs. A request that arrives meanwhile is remembered and
// runs afterwards; it reads the newest cache state when it starts, so one
// pending load of each kind is enough. A revision announcement that arrives
// meanwhile is deferred until the load has been applied, because it describes
// a change to the very view the load is about to replace.
// ---------------------------------------------------------------------------

ThunderbirdCalendarEventsPlugin::ViewConfig ThunderbirdCalendarEventsPlugin::readViewConfig()
{
    const KConfigGroup group = KSharedConfig::openConfig()->group(QString::fromLatin1(ConfigGroupName));
    ViewConfig config;
    config.hasExplicitSelection = group.hasKey(QStringLiteral("calendars"));
    if (config.hasExplicitSelection) {
        const QStringList configured = group.readEntry(QStringLiteral("calendars"), QStringList());
        for (const QString &id : configured) {
            config.configuredCalendars.insert(id);
        }
    }
    config.showStaleEvents = group.readEntry(QStringLiteral("showStaleEvents"), true);
    config.multiDayEveryDay = group.readEntry(QStringLiteral("showMultiDayEventsOnEveryDay"), true);
    return config;
}

// Runs on the worker thread (or inline in synchronous mode). It must not touch
// the plugin's state, KConfig or anything else bound to the main thread.
ThunderbirdCalendarEventsPlugin::LoadedView ThunderbirdCalendarEventsPlugin::loadView(
    const LoadRequest &request, const std::atomic_bool &stopping)
{
    QElapsedTimer total;
    total.start();
    QElapsedTimer stage;
    stage.start();

    LoadedView view;
    view.request = request;
    // Stat the cache before reading it: anything written while it is being
    // read then leaves a different fingerprint behind for the poll to find.
    view.fingerprint = cacheFingerprint();
    if (stopping.load()) {
        view.error = QStringLiteral("the provider is shutting down");
        return view;
    }

    QString error;
    const QJsonObject snapshot = readSnapshot(&error);
    view.snapshotReadNs = stage.nsecsElapsed();
    if (snapshot.isEmpty()) {
        view.error = error.isEmpty() ? QStringLiteral("the snapshot is empty") : error;
        view.totalNs = total.nsecsElapsed();
        return view;
    }
    view.snapshotUsable = true;

    stage.start();
    const QJsonValue calendarsValue = snapshot.value(QStringLiteral("calendars"));
    view.hasCalendarsArray = calendarsValue.isArray();
    const QJsonArray calendars = calendarsValue.toArray();
    view.calendarCount = calendars.size();
    view.revision = revisionForSnapshot(snapshot);
    view.hasExplicitSelection = request.config.hasExplicitSelection;
    view.selectedCalendarIds = selectionFor(request.config.hasExplicitSelection,
                                            request.config.configuredCalendars, calendars);
    view.staleCalendarIds = staleCalendarIds(calendars);
    view.showStaleEvents = request.config.showStaleEvents;
    view.multiDayEveryDay = request.config.multiDayEveryDay;
    view.selectionNs = stage.nsecsElapsed();

    stage.start();
    view.events = eventsForCalendars(calendars, view.selectedCalendarIds, request.startDate, request.endDate,
                                     view.multiDayEveryDay, nullptr, view.showStaleEvents);
    view.conversionNs = stage.nsecsElapsed();

    stage.start();
    view.eventHashes = eventHashes(view.events);
    view.uidIndexNs = stage.nsecsElapsed();
    view.totalNs = total.nsecsElapsed();
    return view;
}

void ThunderbirdCalendarEventsPlugin::publishCurrentRange(const QString &source)
{
    requestLoad(LoadKind::Publish, source);
}

void ThunderbirdCalendarEventsPlugin::applyCalendarSelectionChanges()
{
    requestLoad(LoadKind::Selection, QStringLiteral("calendar configuration change"));
}

void ThunderbirdCalendarEventsPlugin::reconcileFromSnapshot(const QString &reason)
{
    requestLoad(LoadKind::Reconcile, reason);
}

void ThunderbirdCalendarEventsPlugin::requestLoad(LoadKind kind, const QString &reason)
{
    if (m_loadInFlight) {
        switch (kind) {
        case LoadKind::Publish:
            m_pendingLoad.publish = true;
            m_pendingLoad.publishReason = reason;
            break;
        case LoadKind::Selection:
            m_pendingLoad.selection = true;
            break;
        case LoadKind::Reconcile:
            m_pendingLoad.reconcile = true;
            m_pendingLoad.reconcileReason = reason;
            break;
        }
        qCDebug(TBCalPlasma) << "Thunderbird Calendar [Plasma]: queued a load behind the running one:" << reason;
        return;
    }

    LoadRequest request;
    request.kind = kind;
    request.reason = reason;
    request.startDate = m_startDate;
    request.endDate = m_endDate;
    request.config = readViewConfig();
    startLoad(request);
}

// Starts the next queued load, if any. Returns true when a load is running
// afterwards, or ran to completion inline.
bool ThunderbirdCalendarEventsPlugin::startPendingLoad()
{
    if (m_loadInFlight) {
        return true;
    }
    if (!m_pendingLoad.any()) {
        return false;
    }

    LoadRequest request;
    request.startDate = m_startDate;
    request.endDate = m_endDate;
    request.config = readViewConfig();
    // A range request goes first: Plasma is waiting for its events. Reconciling
    // covers a selection change as well. Whatever stays queued runs afterwards
    // and finds nothing to do if the earlier load already caught up.
    if (m_pendingLoad.publish) {
        request.kind = LoadKind::Publish;
        request.reason = m_pendingLoad.publishReason;
        m_pendingLoad.publish = false;
    } else if (m_pendingLoad.reconcile) {
        request.kind = LoadKind::Reconcile;
        request.reason = m_pendingLoad.reconcileReason;
        m_pendingLoad.reconcile = false;
        m_pendingLoad.selection = false;
    } else {
        request.kind = LoadKind::Selection;
        request.reason = QStringLiteral("calendar configuration change");
        m_pendingLoad.selection = false;
    }
    startLoad(request);
    return true;
}

void ThunderbirdCalendarEventsPlugin::startLoad(const LoadRequest &request)
{
    if (m_synchronousLoading) {
        onLoadFinished(loadView(request, m_stopping));
        return;
    }
    m_loadInFlight = true;
    m_loadPool.start([this, request]() {
        const LoadedView view = loadView(request, m_stopping);
        if (m_stopping.load()) {
            return;
        }
        QMetaObject::invokeMethod(this, [this, view]() { onLoadFinished(view); }, Qt::QueuedConnection);
    });
}

void ThunderbirdCalendarEventsPlugin::onLoadFinished(const LoadedView &view)
{
    // Clear the flag first: a receiver of the signals emitted below may make a
    // request of its own, which must then start rather than queue.
    m_loadInFlight = false;
    applyLoadedView(view);
    updatePollInterval();
    if (!startPendingLoad()) {
        drainDeferredAnnouncements();
    }
}
