/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include <CalendarEvents/CalendarEventsPlugin>
#include "cachefingerprinttracker.h"

#include <QDate>
#include <QElapsedTimer>
#include <QFileSystemWatcher>
#include <QMultiHash>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QThreadPool>
#include <QTimer>

#include <atomic>

class ThunderbirdCalendarEventsPlugin final : public CalendarEvents::CalendarEventsPlugin
{
    Q_OBJECT
    Q_INTERFACES(CalendarEvents::CalendarEventsPlugin)
    Q_PLUGIN_METADATA(IID "org.kde.CalendarEventsPlugin" FILE "thunderbirdcalendarplugin.json")

public:
    explicit ThunderbirdCalendarEventsPlugin(QObject *parent = nullptr);
    ~ThunderbirdCalendarEventsPlugin() override;
    void loadEventsForDateRange(const QDate &startDate, const QDate &endDate) override;

    // True while a snapshot load runs on the worker thread, or while work is
    // queued behind it (further loads, or revision announcements that arrived
    // meanwhile). Plasma needs no such query; the tests wait for it to clear.
    bool hasPendingWork() const;
    // Runs every load inline on the calling thread, so that a test can check
    // the outcome of a request right after making it. The provider loads on a
    // worker thread unless this is set.
    void setSynchronousLoading(bool synchronous);

private Q_SLOTS:
    void onEventsChanged();
    void onEventsRevision(const QString &json);
    void onConfigurationChanged();
    void onCachePoll();
    void onWatchedPathChanged();

private:
    // Measures time spent inside each synchronous Qt signal emission. This
    // includes work performed by direct-connected receivers (not work queued
    // for later delivery).
    struct SignalEmissionTimings
    {
        quint64 eventRemovedCount = 0;
        qint64 eventRemovedTotalNs = 0;
        qint64 eventRemovedMaxNs = 0;
        quint64 eventRemovedMaxIndex = 0;

        quint64 eventModifiedCount = 0;
        quint64 eventModifiedStartedCount = 0;
        qint64 eventModifiedTotalNs = 0;
        qint64 eventModifiedMaxNs = 0;
        quint64 eventModifiedMaxIndex = 0;

        quint64 dataReadyCalls = 0;
        quint64 dataReadyStartedCalls = 0;
        quint64 dataReadyEvents = 0;
        qint64 dataReadyTotalNs = 0;
        qint64 dataReadyMaxNs = 0;
        quint64 dataReadyMaxCallIndex = 0;
    };

    // The user-visible settings the view depends on. They are read on the main
    // thread, because KConfig is not meant for worker threads, and handed to
    // the load.
    struct ViewConfig
    {
        bool hasExplicitSelection = false;
        QSet<QString> configuredCalendars;
        bool showStaleEvents = true;
    };

    enum class LoadKind {
        Publish,   // answer a date-range request with every event of the range
        Selection, // the calendar settings changed
        Reconcile, // catch up with the cache after a missed or unfollowable revision
    };

    // Everything a load needs, captured on the main thread when it starts.
    struct LoadRequest
    {
        LoadKind kind = LoadKind::Reconcile;
        QString reason;
        bool republishUnchanged = true;
        QDate startDate;
        QDate endDate;
        ViewConfig config;
    };

    // What a load produced. The worker thread builds it; the main thread
    // compares it with what Plasma has been shown and emits the signals.
    struct LoadedView
    {
        LoadRequest request;
        QString fingerprint;           // statted before the read
        QString error;                 // why no snapshot could be used
        bool snapshotUsable = false;   // a snapshot was read and replayed
        bool hasCalendarsArray = false;
        QString revision;
        qsizetype calendarCount = 0;
        QSet<QString> selectedCalendarIds;
        bool hasExplicitSelection = false;
        QSet<QString> staleCalendarIds;
        bool showStaleEvents = true;
        QMultiHash<QDate, CalendarEvents::EventData> events;
        QSet<QString> eventUids;
        qint64 snapshotReadNs = 0;
        qint64 selectionNs = 0;
        qint64 conversionNs = 0;
        qint64 uidIndexNs = 0;
        qint64 totalNs = 0;
    };

    // Requests that arrived while a load was running. One load of each kind is
    // enough: it reads the newest cache state whenever it starts.
    struct PendingLoad
    {
        bool publish = false;
        bool selection = false;
        bool reconcile = false;
        bool republishUnchanged = false;
        QString publishReason;
        QString reconcileReason;
        bool any() const { return publish || selection || reconcile; }
    };

    // These three request a load. Reading and replaying the snapshot and
    // converting its events run on a worker thread, so a large calendar does
    // not stall the shell; the result is applied by the apply* functions below.
    void publishCurrentRange(const QString &source);
    void applyCalendarSelectionChanges();
    // republishUnchanged re-emits eventModified for every event that stays visible.
    // Recovery needs that, because it cannot know what changed; a calendar-state
    // change only adds or removes events and does not.
    void reconcileFromSnapshot(const QString &reason, bool republishUnchanged = true);

    static ViewConfig readViewConfig();
    static LoadedView loadView(const LoadRequest &request, const std::atomic_bool &stopping);
    void requestLoad(LoadKind kind, const QString &reason, bool republishUnchanged);
    bool startPendingLoad();
    void startLoad(const LoadRequest &request);
    void onLoadFinished(const LoadedView &view);
    void applyLoadedView(const LoadedView &view);
    void applyPublishedView(const LoadedView &view);
    void applySelectionView(const LoadedView &view);
    void applyReconciledView(const LoadedView &view);
    // A revision announcement describes a change relative to the view Plasma
    // has been shown. While a load is running that view is about to change, so
    // announcements wait and are processed in order once the load is applied.
    void deferAnnouncement(const QString &json);
    void drainDeferredAnnouncements();
    // Watches the cache directory and the journal. Returns whether the
    // directory is watched; if not, the provider polls at the fast interval.
    bool ensureCacheWatches();
    void updatePollInterval();
    void applyDeltasToView(const QJsonArray &deltas, const QSet<QString> &staleIds, const QString &origin);
    bool isCalendarSelected(const QString &calendarId) const;
    // The same decision against an explicit set of stale calendars, so that the
    // deltas of a revision can be judged by the state the revision establishes.
    bool isCalendarSelected(const QString &calendarId, const QSet<QString> &staleIds) const;
    void emitEventRemoved(const QString &uid, const QString &source,
                          quint64 &operationCount, SignalEmissionTimings &timings,
                          quint64 expectedCount = 0);
    void emitEventModified(const CalendarEvents::EventData &event,
                           SignalEmissionTimings &timings);
    void emitDataReady(const QMultiHash<QDate, CalendarEvents::EventData> &events,
                       SignalEmissionTimings &timings);
    void logSignalEmissionTimings(const QString &source,
                                  const SignalEmissionTimings &timings) const;

    QDate m_startDate;
    QDate m_endDate;
    QElapsedTimer m_dateRangeRequestClock;
    QDate m_lastRequestedStartDate;
    QDate m_lastRequestedEndDate;
    qint64 m_lastDateRangeRequestElapsedMs = -1;
    quint64 m_dateRangeRequestCount = 0;
    quint64 m_consecutiveRepeatedDateRangeRequests = 0;
    bool m_hasPreviousDateRangeRequest = false;
    QSet<QString> m_selectedCalendarIds;
    QSet<QString> m_staleCalendarIds;
    // Keep only the UIDs currently published to Plasma, not a second copy of
    // EventData. This small index allows an authoritative snapshot/journal
    // reconciliation after a missed D-Bus revision without duplicating events.
    QSet<QString> m_publishedEventUids;
    CacheFingerprintTracker m_cacheFingerprintTracker;
    QElapsedTimer m_cacheRetryClock;
    // Cache monitoring: file-system notifications make a missed announcement
    // visible within about a second; the timer below is the safety net for
    // lost notifications, and the only mechanism when watching is impossible.
    QFileSystemWatcher m_cacheWatcher;
    QTimer m_watchDebounceTimer;
    QTimer m_cachePollTimer;
    bool m_cacheWatched = false;

    // At most one load runs at a time, on the pool's single worker thread.
    QThreadPool m_loadPool;
    std::atomic_bool m_stopping{false};
    bool m_synchronousLoading = false;
    bool m_loadInFlight = false;
    PendingLoad m_pendingLoad;
    QStringList m_deferredAnnouncements;
    bool m_hasExplicitSelection = false;
    bool m_selectionInitialized = false;
    bool m_showStaleEvents = true;
    QString m_loadedRevision;
};
