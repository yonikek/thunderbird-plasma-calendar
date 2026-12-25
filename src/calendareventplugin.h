/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include <CalendarEvents/CalendarEventsPlugin>
#include "cachefingerprinttracker.h"

#include <QDate>
#include <QElapsedTimer>
#include <QFileSystemWatcher>
#include <QHash>
#include <QMultiHash>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QThreadPool>
#include <QTimer>

#include <atomic>
#include <deque>
#include <memory>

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
    // Limits one slice of signal delivery (see the emission queue below): it
    // ends after budgetMs milliseconds or maxTasks signals, whichever comes
    // first. Tests lower the limits to make a small update take several slices;
    // setting limits also turns slicing on in synchronous mode, where signals
    // are otherwise delivered in full before a request returns.
    void setEmissionSlice(int budgetMs, int maxTasks);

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

    // Everything Plasma is told reaches it through an ordered queue, drained in
    // slices. Delivering a signal costs the shell's main thread anything from
    // fractions of a millisecond to several milliseconds (its calendar model
    // searches its events for every signal), so delivering ten thousand of
    // them at once freezes the shell for many seconds. A slice ends after a time
    // budget and the rest follows from the event loop, which can paint and
    // handle input in between. The queue is first-in first-out, so Plasma sees
    // the same signals in the same order as with immediate delivery.
    struct EmissionBatch
    {
        QString source;
        SignalEmissionTimings timings;
        quint64 removalCount = 0;
        quint64 expectedRemovals = 0;
        quint64 tasks = 0;  // signals queued, not counting the closing summary
        quint64 slices = 0; // slices in which the batch had a signal delivered
        qint64 maxSliceNs = 0;
        QElapsedTimer wall; // from the creation of the batch to its last signal
    };

    struct EmissionTask
    {
        enum class Kind { Removed, Modified, DataReady, Summary };
        Kind kind = Kind::Summary;
        std::shared_ptr<EmissionBatch> batch;
        QString uid;                                         // Removed
        CalendarEvents::EventData event;                     // Modified
        QMultiHash<QDate, CalendarEvents::EventData> events; // DataReady
    };

    // What a loaded view changes compared with what Plasma has been shown.
    struct ViewDiff
    {
        QStringList removed;
        QMultiHash<QDate, CalendarEvents::EventData> additions;
        QList<CalendarEvents::EventData> changed;
        qsizetype unchanged = 0;
    };

    // The user-visible settings the view depends on. They are read on the main
    // thread, because KConfig is not meant for worker threads, and handed to
    // the load.
    struct ViewConfig
    {
        bool hasExplicitSelection = false;
        QSet<QString> configuredCalendars;
        bool showStaleEvents = true;
        bool multiDayEveryDay = true;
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
        bool multiDayEveryDay = true;
        QMultiHash<QDate, CalendarEvents::EventData> events;
        // The UID and a fingerprint of the content of every visible event. The
        // worker computes it, so that the main thread can tell which events
        // changed with a lookup per event instead of a comparison of content.
        QHash<QString, quint64> eventHashes;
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
        QString publishReason;
        QString reconcileReason;
        bool any() const { return publish || selection || reconcile; }
    };

    // These three request a load. Reading and replaying the snapshot and
    // converting its events run on a worker thread, so a large calendar does
    // not stall the shell; the result is applied by the apply* functions below.
    void publishCurrentRange(const QString &source);
    void applyCalendarSelectionChanges();
    // Catches up with the cache. Only what differs from what Plasma has been
    // shown is emitted: events that were added, removed or changed.
    void reconcileFromSnapshot(const QString &reason);

    static ViewConfig readViewConfig();
    static LoadedView loadView(const LoadRequest &request, const std::atomic_bool &stopping);
    void requestLoad(LoadKind kind, const QString &reason);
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

    static ViewDiff diffAgainst(const QHash<QString, quint64> &published, const LoadedView &view);
    // Queueing and delivering signals. A batch groups the signals of one
    // update for the statistics logged when its last signal has been delivered.
    std::shared_ptr<EmissionBatch> beginBatch(const QString &source);
    void enqueueRemoved(const std::shared_ptr<EmissionBatch> &batch, const QString &uid);
    void enqueueModified(const std::shared_ptr<EmissionBatch> &batch, const CalendarEvents::EventData &event);
    void enqueueDataReady(const std::shared_ptr<EmissionBatch> &batch,
                          const QMultiHash<QDate, CalendarEvents::EventData> &events);
    // New events: dataReady() inserts them in chunks, then eventModified()
    // makes Plasma refresh the agenda of their dates. For many events one
    // notification per date does that as well as one per event.
    void enqueueAdditions(const std::shared_ptr<EmissionBatch> &batch,
                          const QMultiHash<QDate, CalendarEvents::EventData> &additions);
    void enqueueDiff(const std::shared_ptr<EmissionBatch> &batch, const ViewDiff &diff);
    void endBatch(const std::shared_ptr<EmissionBatch> &batch);
    void drainEmissions();
    void scheduleEmissionSlice();
    void runEmissionTask(const EmissionTask &task);
    void finishBatch(const std::shared_ptr<EmissionBatch> &batch);
    // Drops the signals still waiting, because what they describe is being replaced.
    void clearEmissionQueue(const QString &reason);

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
    // Keep only a fingerprint of each event currently published to Plasma, not
    // a second copy of EventData. This small index allows an authoritative
    // snapshot/journal reconciliation after a missed D-Bus revision to tell
    // which events were added, removed or changed, without duplicating events.
    // It describes the view as it will be once the queued signals are delivered.
    QHash<QString, quint64> m_publishedEventHashes;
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

    std::deque<EmissionTask> m_emissionQueue;
    bool m_emissionScheduled = false;
    bool m_draining = false;
    int m_sliceBudgetMs = 12;
    int m_sliceMaxTasks = 1 << 30;
    bool m_sliceLimited = false;
    bool m_hasExplicitSelection = false;
    bool m_selectionInitialized = false;
    bool m_showStaleEvents = true;
    bool m_multiDayEveryDay = true;
    QString m_loadedRevision;
};
