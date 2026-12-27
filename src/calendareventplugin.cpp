/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "calendareventplugin.h"
#include "cachecommon.h"
#include "plasmalogging.h"
#include "provider/cachereader.h"
#include "provider/constants.h"

#include <QDBusConnection>
#include <QDate>
#include <QFileInfo>
#include <QString>
#include <QThread>
#include <QTimer>
#include <QtGlobal>

// Debug and info output is disabled unless enabled through the logging rules.
Q_LOGGING_CATEGORY(TBCalPlasma, "org.kde.thunderbirdcalendar", QtWarningMsg)

using namespace ThunderbirdCalendar;
using namespace ThunderbirdCalendar::Provider;

ThunderbirdCalendarEventsPlugin::ThunderbirdCalendarEventsPlugin(QObject *parent)
    : CalendarEvents::CalendarEventsPlugin(parent)
{
    auto bus = QDBusConnection::sessionBus();
    bus.connect(QString(), QString::fromLatin1(BusPath), QString::fromLatin1(BusInterface),
                QStringLiteral("EventsChanged"), this, SLOT(onEventsChanged()));
    bus.connect(QString(), QString::fromLatin1(BusPath), QString::fromLatin1(BusInterface),
                QStringLiteral("EventsRevision"), this, SLOT(onEventsRevision(QString)));
    bus.connect(QString(), QString::fromLatin1(BusPath), QString::fromLatin1(BusInterface),
                QStringLiteral("ConfigurationChanged"), this, SLOT(onConfigurationChanged()));

    m_cacheRetryClock.start();
    m_dateRangeRequestClock.start();

    // Loads run on one background thread at low priority.
    m_loadPool.setMaxThreadCount(1);
    m_loadPool.setThreadPriority(QThread::LowPriority);

    // D-Bus signals are normally immediate, but a plugin can be starting,
    // reloading or briefly disconnected when a delta is emitted. File-system
    // notifications on the cache directory and the journal reveal such a miss
    // within about a second. A slow timer remains as the safety net for lost
    // notifications; it polls cheap file metadata, and the snapshot and
    // journal are read and reconciled only when their size or mtime changes.
    // Where watching is impossible (the cache directory does not exist yet,
    // or inotify is exhausted) the timer runs at the fast interval instead.
    m_watchDebounceTimer.setSingleShot(true);
    m_watchDebounceTimer.setInterval(WatchDebounceMs);
    connect(&m_watchDebounceTimer, &QTimer::timeout, this, &ThunderbirdCalendarEventsPlugin::onCachePoll);
    connect(&m_cacheWatcher, &QFileSystemWatcher::fileChanged, this, &ThunderbirdCalendarEventsPlugin::onWatchedPathChanged);
    connect(&m_cacheWatcher, &QFileSystemWatcher::directoryChanged, this, &ThunderbirdCalendarEventsPlugin::onWatchedPathChanged);
    ensureCacheWatches();
    m_cachePollTimer.setInterval(m_cacheWatched ? FallbackPollIntervalMs : FastPollIntervalMs);
    connect(&m_cachePollTimer, &QTimer::timeout, this, &ThunderbirdCalendarEventsPlugin::onCachePoll);
    m_cachePollTimer.start();
    qCDebug(TBCalPlasma) << "Thunderbird Calendar [Plasma]: provider initialised; cache watched" << m_cacheWatched
            << "safety-net polling interval" << m_cachePollTimer.interval() << "ms";
}

ThunderbirdCalendarEventsPlugin::~ThunderbirdCalendarEventsPlugin()
{
    // A running load reads only its own copies, but it posts its result to
    // this object. Wait for it, so that nothing posts to a destroyed object.
    m_stopping.store(true);
    m_loadPool.waitForDone();
}

bool ThunderbirdCalendarEventsPlugin::hasPendingWork() const
{
    return m_loadInFlight || m_pendingLoad.any() || !m_deferredAnnouncements.isEmpty()
        || !m_emissionQueue.empty();
}

void ThunderbirdCalendarEventsPlugin::setEmissionSlice(int budgetMs, int maxTasks)
{
    m_sliceBudgetMs = budgetMs;
    m_sliceMaxTasks = maxTasks;
    m_sliceLimited = true;
}

void ThunderbirdCalendarEventsPlugin::setSynchronousLoading(bool synchronous)
{
    m_synchronousLoading = synchronous;
}

bool ThunderbirdCalendarEventsPlugin::ensureCacheWatches()
{
    const QString directory = ThunderbirdCalendar::cacheDirectory();
    if (!m_cacheWatcher.directories().contains(directory) && QFileInfo(directory).isDir()) {
        m_cacheWatcher.addPath(directory);
    }
    // The host replaces events.json by a rename, which the directory watch
    // sees. The journal is appended to in place, which only a watch on the
    // file sees; watching events.json as well costs nothing and also covers an
    // in-place edit. A watch ends when its file is replaced or deleted, so add
    // the watches again whenever they are missing.
    for (const QString &path : {snapshotCachePath(), journalCachePath()}) {
        if (!m_cacheWatcher.files().contains(path) && QFileInfo::exists(path)) {
            m_cacheWatcher.addPath(path);
        }
    }
    m_cacheWatched = m_cacheWatcher.directories().contains(directory);
    return m_cacheWatched;
}

void ThunderbirdCalendarEventsPlugin::updatePollInterval()
{
    const int interval = (m_cacheWatched && !m_cacheFingerprintTracker.hasFailure())
        ? FallbackPollIntervalMs
        : FastPollIntervalMs;
    if (m_cachePollTimer.interval() != interval) {
        m_cachePollTimer.setInterval(interval);
    }
}

void ThunderbirdCalendarEventsPlugin::onWatchedPathChanged()
{
    ensureCacheWatches();
    if (!m_watchDebounceTimer.isActive()) {
        m_watchDebounceTimer.start();
    }
}

void ThunderbirdCalendarEventsPlugin::loadEventsForDateRange(const QDate &startDate, const QDate &endDate)
{
    const quint64 requestNumber = ++m_dateRangeRequestCount;
    const qint64 nowElapsedMs = m_dateRangeRequestClock.elapsed();
    const qint64 msSincePreviousRequest = m_hasPreviousDateRangeRequest
        ? nowElapsedMs - m_lastDateRangeRequestElapsedMs
        : -1;
    const bool sameRangeAsPrevious = m_hasPreviousDateRangeRequest
        && startDate == m_lastRequestedStartDate
        && endDate == m_lastRequestedEndDate;

    if (sameRangeAsPrevious) {
        ++m_consecutiveRepeatedDateRangeRequests;
    } else {
        m_consecutiveRepeatedDateRangeRequests = 0;
    }

    qCDebug(TBCalPlasma) << "Thunderbird Calendar [Plasma]: date-range request"
            << requestNumber
            << "start" << startDate
            << "end" << endDate
            << "has previous request" << m_hasPreviousDateRangeRequest
            << "previous start" << m_lastRequestedStartDate
            << "previous end" << m_lastRequestedEndDate
            << "same range as previous" << sameRangeAsPrevious
            << "consecutive repeated-range requests" << m_consecutiveRepeatedDateRangeRequests
            << "ms since previous request" << msSincePreviousRequest
            << "previous loaded revision" << m_loadedRevision
            << "previous published events" << m_publishedEventHashes.size();

    m_lastRequestedStartDate = startDate;
    m_lastRequestedEndDate = endDate;
    m_lastDateRangeRequestElapsedMs = nowElapsedMs;
    m_hasPreviousDateRangeRequest = true;
    m_startDate = startDate;
    m_endDate = endDate;
    // Plasma clears its model when it asks for another range. Signals that are
    // still waiting describe events of the old range; delivered after the
    // clear they would put those events back, and the publication below would
    // then add them a second time.
    clearEmissionQueue(QStringLiteral("a new date-range request"));
    // Plasma holds nothing now, whatever was published before. Forget it until
    // the publication below arrives. Should that fail (the cache cannot be read
    // just then), the retry then sends everything again; compared with a view
    // that Plasma no longer holds, it would find nothing to send and leave the
    // calendar empty.
    m_publishedEventHashes.clear();
    m_loadedRevision.clear();
    publishCurrentRange(QStringLiteral("date-range request #%1").arg(requestNumber));
}

void ThunderbirdCalendarEventsPlugin::onEventsChanged()
{
    if (!m_startDate.isValid() || !m_endDate.isValid()) {
        return;
    }
    if (m_selectionInitialized && !m_loadedRevision.isEmpty()) {
        qCDebug(TBCalPlasma) << "Thunderbird Calendar [Plasma]: received full-snapshot notification; loaded revision"
                << m_loadedRevision;
        reconcileFromSnapshot(QStringLiteral("full-snapshot notification"));
    } else {
        publishCurrentRange(QStringLiteral("initial publication after full-snapshot notification"));
    }
}

void ThunderbirdCalendarEventsPlugin::onCachePoll()
{
    ensureCacheWatches();
    updatePollInterval();
    if (!m_startDate.isValid() || !m_endDate.isValid()) {
        return;
    }
    if (m_loadInFlight) {
        // The running load settles the fingerprint, as success or failure. A
        // file may still change while it reads, so look again a moment later
        // rather than leaving that to the slow timer.
        if (!m_watchDebounceTimer.isActive()) {
            m_watchDebounceTimer.start();
        }
        return;
    }
    const QString fingerprint = cacheFingerprint();
    if (!m_cacheFingerprintTracker.needsReconciliation(fingerprint, m_cacheRetryClock.elapsed())) {
        return;
    }
    reconcileFromSnapshot(QStringLiteral("cache changed without a matching D-Bus delta"));
}

void ThunderbirdCalendarEventsPlugin::onConfigurationChanged()
{
    if (m_startDate.isValid() && m_endDate.isValid()) {
        applyCalendarSelectionChanges();
    }
}
