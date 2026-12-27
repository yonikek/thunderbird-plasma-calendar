/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "../calendareventplugin.h"
#include "../cachecommon.h"
#include "../plasmalogging.h"
#include "constants.h"

#include <QDate>
#include <QElapsedTimer>
#include <QList>
#include <QMultiHash>
#include <QSet>
#include <QString>
#include <QTimer>
#include <QtGlobal>

#include <algorithm>
#include <utility>

// The queue that delivers signals to Plasma in slices.

using namespace ThunderbirdCalendar::Provider;

void ThunderbirdCalendarEventsPlugin::emitEventRemoved(const QString &uid, const QString &source,
                                                        quint64 &operationCount,
                                                        SignalEmissionTimings &timings,
                                                        quint64 expectedCount)
{
    ++operationCount;

    // Log before emitting: the receiving Plasma slot may be the code that is
    // slow or stuck. Progress messages therefore remain useful even if a
    // large removal batch never reaches its completion summary.
    if (operationCount == 1 || operationCount % 50 == 0
        || (expectedCount > 0 && operationCount == expectedCount)) {
        if (expectedCount > 0) {
            qCDebug(TBCalPlasma) << "Thunderbird Calendar [Plasma]: emitting eventRemoved" << operationCount
                    << "of" << expectedCount << "from" << source;
        } else {
            qCDebug(TBCalPlasma) << "Thunderbird Calendar [Plasma]: emitted eventRemoved progress" << operationCount
                    << "from" << source;
        }
    }

    QElapsedTimer timer;
    timer.start();
    Q_EMIT eventRemoved(uid);
    const qint64 elapsedNs = timer.nsecsElapsed();

    // Emit one timing record per removal. Keep this after the emission so the
    // measured interval contains only synchronous signal delivery, not the
    // diagnostic logging itself. If a receiver never returns, the most recent
    // pre-emission progress message above remains available in the journal.
    const double elapsedMs = static_cast<double>(elapsedNs) / 1000000.0;
    if (expectedCount > 0) {
        qCDebug(TBCalPlasma) << "Thunderbird Calendar [Plasma]: eventRemoved individual delivery"
                << operationCount << "of" << expectedCount
                << "duration ms" << elapsedMs
                << "source" << source;
    } else {
        qCDebug(TBCalPlasma) << "Thunderbird Calendar [Plasma]: eventRemoved individual delivery"
                << operationCount
                << "duration ms" << elapsedMs
                << "source" << source;
    }

    ++timings.eventRemovedCount;
    timings.eventRemovedTotalNs += elapsedNs;
    if (elapsedNs > timings.eventRemovedMaxNs) {
        timings.eventRemovedMaxNs = elapsedNs;
        timings.eventRemovedMaxIndex = operationCount;
    }
}

void ThunderbirdCalendarEventsPlugin::emitEventModified(
    const CalendarEvents::EventData &event, SignalEmissionTimings &timings)
{
    ++timings.eventModifiedStartedCount;
    if (timings.eventModifiedStartedCount == 1 || timings.eventModifiedStartedCount % 50 == 0) {
        qCDebug(TBCalPlasma) << "Thunderbird Calendar [Plasma]: emitting eventModified"
                << timings.eventModifiedStartedCount;
    }
    QElapsedTimer timer;
    timer.start();
    Q_EMIT eventModified(event);
    const qint64 elapsedNs = timer.nsecsElapsed();
    ++timings.eventModifiedCount;
    timings.eventModifiedTotalNs += elapsedNs;
    if (elapsedNs > timings.eventModifiedMaxNs) {
        timings.eventModifiedMaxNs = elapsedNs;
        timings.eventModifiedMaxIndex = timings.eventModifiedCount;
    }
}

void ThunderbirdCalendarEventsPlugin::emitDataReady(
    const QMultiHash<QDate, CalendarEvents::EventData> &events,
    SignalEmissionTimings &timings)
{
    ++timings.dataReadyStartedCalls;
    qCDebug(TBCalPlasma) << "Thunderbird Calendar [Plasma]: emitting dataReady call"
            << timings.dataReadyStartedCalls << "with" << events.size() << "events";
    QElapsedTimer timer;
    timer.start();
    Q_EMIT dataReady(events);
    const qint64 elapsedNs = timer.nsecsElapsed();
    ++timings.dataReadyCalls;
    timings.dataReadyEvents += static_cast<quint64>(events.size());
    timings.dataReadyTotalNs += elapsedNs;
    if (elapsedNs > timings.dataReadyMaxNs) {
        timings.dataReadyMaxNs = elapsedNs;
        timings.dataReadyMaxCallIndex = timings.dataReadyCalls;
    }
}

void ThunderbirdCalendarEventsPlugin::logSignalEmissionTimings(
    const QString &source, const SignalEmissionTimings &timings) const
{
    constexpr double NanosecondsPerMillisecond = 1000000.0;
    qCDebug(TBCalPlasma) << "Thunderbird Calendar [Plasma]: signal delivery timings for" << source
            << "eventRemoved count" << timings.eventRemovedCount
            << "total ms" << (static_cast<double>(timings.eventRemovedTotalNs) / NanosecondsPerMillisecond)
            << "average ms" << (timings.eventRemovedCount
                                    ? static_cast<double>(timings.eventRemovedTotalNs)
                                        / NanosecondsPerMillisecond / timings.eventRemovedCount
                                    : 0.0)
            << "max ms" << (static_cast<double>(timings.eventRemovedMaxNs) / NanosecondsPerMillisecond)
            << "max at removal" << timings.eventRemovedMaxIndex
            << "eventModified count" << timings.eventModifiedCount
            << "total ms" << (static_cast<double>(timings.eventModifiedTotalNs) / NanosecondsPerMillisecond)
            << "average ms" << (timings.eventModifiedCount
                                    ? static_cast<double>(timings.eventModifiedTotalNs)
                                        / NanosecondsPerMillisecond / timings.eventModifiedCount
                                    : 0.0)
            << "max ms" << (static_cast<double>(timings.eventModifiedMaxNs) / NanosecondsPerMillisecond)
            << "max at modification" << timings.eventModifiedMaxIndex
            << "dataReady calls" << timings.dataReadyCalls
            << "events" << timings.dataReadyEvents
            << "total ms" << (static_cast<double>(timings.dataReadyTotalNs) / NanosecondsPerMillisecond)
            << "average ms" << (timings.dataReadyCalls
                                    ? static_cast<double>(timings.dataReadyTotalNs)
                                        / NanosecondsPerMillisecond / timings.dataReadyCalls
                                    : 0.0)
            << "max ms" << (static_cast<double>(timings.dataReadyMaxNs) / NanosecondsPerMillisecond)
            << "max at dataReady call" << timings.dataReadyMaxCallIndex;
}

// ---------------------------------------------------------------------------
// Delivering signals to Plasma
//
// Every signal goes through one first-in first-out queue (see EmissionBatch in
// the header). A slice delivers signals until its time budget is used up; the
// rest follows from the event loop, so the shell keeps painting and handling
// input while a large update is delivered. An update that fits into one slice
// is delivered before the call that made it returns, as it always was.
// ---------------------------------------------------------------------------

std::shared_ptr<ThunderbirdCalendarEventsPlugin::EmissionBatch> ThunderbirdCalendarEventsPlugin::beginBatch(const QString &source)
{
    auto batch = std::make_shared<EmissionBatch>();
    batch->source = source;
    batch->wall.start();
    return batch;
}

void ThunderbirdCalendarEventsPlugin::enqueueRemoved(const std::shared_ptr<EmissionBatch> &batch, const QString &uid)
{
    EmissionTask task;
    task.kind = EmissionTask::Kind::Removed;
    task.batch = batch;
    task.uid = uid;
    ++batch->tasks;
    m_emissionQueue.push_back(std::move(task));
}

void ThunderbirdCalendarEventsPlugin::enqueueModified(const std::shared_ptr<EmissionBatch> &batch,
                                                      const CalendarEvents::EventData &event)
{
    EmissionTask task;
    task.kind = EmissionTask::Kind::Modified;
    task.batch = batch;
    task.event = event;
    ++batch->tasks;
    m_emissionQueue.push_back(std::move(task));
}

void ThunderbirdCalendarEventsPlugin::enqueueDataReady(const std::shared_ptr<EmissionBatch> &batch,
                                                       const QMultiHash<QDate, CalendarEvents::EventData> &events)
{
    // Plasma's model adds what dataReady() delivers to what it holds, so the
    // events can be delivered in any number of calls. An empty publication is
    // still one call: a date-range request is answered with dataReady() even
    // when there is nothing in the range.
    if (events.isEmpty()) {
        EmissionTask task;
        task.kind = EmissionTask::Kind::DataReady;
        task.batch = batch;
        ++batch->tasks;
        m_emissionQueue.push_back(std::move(task));
        return;
    }
    QMultiHash<QDate, CalendarEvents::EventData> chunk;
    for (auto it = events.cbegin(); it != events.cend(); ++it) {
        chunk.insert(it.key(), it.value());
        if (chunk.size() >= DataReadyChunkEvents) {
            EmissionTask task;
            task.kind = EmissionTask::Kind::DataReady;
            task.batch = batch;
            task.events = std::move(chunk);
            ++batch->tasks;
            m_emissionQueue.push_back(std::move(task));
            chunk = QMultiHash<QDate, CalendarEvents::EventData>();
        }
    }
    if (!chunk.isEmpty()) {
        EmissionTask task;
        task.kind = EmissionTask::Kind::DataReady;
        task.batch = batch;
        task.events = std::move(chunk);
        ++batch->tasks;
        m_emissionQueue.push_back(std::move(task));
    }
}

void ThunderbirdCalendarEventsPlugin::enqueueAdditions(const std::shared_ptr<EmissionBatch> &batch,
                                                       const QMultiHash<QDate, CalendarEvents::EventData> &additions)
{
    if (additions.isEmpty()) {
        return;
    }
    enqueueDataReady(batch, additions);

    // DaysModel::onDataReady() inserts the events, but only marks its cached
    // agenda data dirty when the additions include today's date. The agenda can
    // currently be showing another date (for example, the destination of a
    // moved event), in which case its cached list would otherwise remain stale
    // until the month is changed. Once dataReady() has synchronously inserted
    // each event, eventModified() is a valid follow-up notification: DaysModel
    // finds the just-inserted UID, invalidates the agenda cache, and emits
    // agendaUpdated() for the event's actual date. Our date-scoped UIDs also
    // keep this safe when a previous-date removal is queued by a newer Plasma
    // implementation.
    //
    // What invalidates the agenda is the date, not the event, and the model
    // searches all its events for the UID on every notification, then
    // announces every date it found it under. One notification per event is
    // therefore enough, and for many additions one per date not yet covered.
    QMultiHash<QString, QDate> dates;
    for (auto it = additions.cbegin(); it != additions.cend(); ++it) {
        dates.insert(it.value().uid(), it.key());
    }
    const bool fewEvents = dates.uniqueKeys().size() <= BulkAdditionThreshold;
    QSet<QString> notifiedUids;
    QSet<QDate> coveredDates;
    for (auto it = additions.cbegin(); it != additions.cend(); ++it) {
        const QString uid = it.value().uid();
        if (notifiedUids.contains(uid) || (!fewEvents && coveredDates.contains(it.key()))) {
            continue;
        }
        notifiedUids.insert(uid);
        const QList<QDate> announced = dates.values(uid);
        coveredDates.unite(QSet<QDate>(announced.cbegin(), announced.cend()));
        enqueueModified(batch, it.value());
    }
}

void ThunderbirdCalendarEventsPlugin::enqueueDiff(const std::shared_ptr<EmissionBatch> &batch, const ViewDiff &diff)
{
    for (const QString &uid : diff.removed) {
        enqueueRemoved(batch, uid);
    }
    enqueueAdditions(batch, diff.additions);
    for (const CalendarEvents::EventData &event : diff.changed) {
        enqueueModified(batch, event);
    }
}

void ThunderbirdCalendarEventsPlugin::endBatch(const std::shared_ptr<EmissionBatch> &batch)
{
    EmissionTask task;
    task.kind = EmissionTask::Kind::Summary;
    task.batch = batch;
    m_emissionQueue.push_back(std::move(task));
    drainEmissions();
}

void ThunderbirdCalendarEventsPlugin::scheduleEmissionSlice()
{
    if (m_emissionScheduled) {
        return;
    }
    m_emissionScheduled = true;
    QTimer::singleShot(0, this, [this]() {
        m_emissionScheduled = false;
        drainEmissions();
    });
}

void ThunderbirdCalendarEventsPlugin::drainEmissions()
{
    if (m_draining) {
        // A receiver of a signal called back into the provider. The loop below
        // delivers whatever that queued, in order.
        return;
    }
    m_draining = true;
    QElapsedTimer slice;
    slice.start();
    int delivered = 0;
    std::shared_ptr<EmissionBatch> lastBatch;
    while (!m_emissionQueue.empty()) {
        EmissionTask task = std::move(m_emissionQueue.front());
        m_emissionQueue.pop_front();
        if (task.batch && task.batch != lastBatch) {
            // Count each slice once for every batch that has a signal in it.
            ++task.batch->slices;
            lastBatch = task.batch;
        }
        if (task.batch) {
            task.batch->maxSliceNs = std::max(task.batch->maxSliceNs, slice.nsecsElapsed());
        }
        runEmissionTask(task);
        if (task.batch) {
            task.batch->maxSliceNs = std::max(task.batch->maxSliceNs, slice.nsecsElapsed());
        }
        ++delivered;
        if ((m_sliceLimited || !m_synchronousLoading) && !m_emissionQueue.empty()
            && (slice.elapsed() >= m_sliceBudgetMs || delivered >= m_sliceMaxTasks)) {
            break;
        }
    }
    m_draining = false;
    if (!m_emissionQueue.empty()) {
        scheduleEmissionSlice();
    }
}

void ThunderbirdCalendarEventsPlugin::runEmissionTask(const EmissionTask &task)
{
    EmissionBatch &batch = *task.batch;
    switch (task.kind) {
    case EmissionTask::Kind::Removed:
        emitEventRemoved(task.uid, batch.source, batch.removalCount, batch.timings, batch.expectedRemovals);
        break;
    case EmissionTask::Kind::Modified:
        emitEventModified(task.event, batch.timings);
        break;
    case EmissionTask::Kind::DataReady:
        emitDataReady(task.events, batch.timings);
        break;
    case EmissionTask::Kind::Summary:
        finishBatch(task.batch);
        break;
    }
}

void ThunderbirdCalendarEventsPlugin::finishBatch(const std::shared_ptr<EmissionBatch> &batch)
{
    constexpr double NanosecondsPerMillisecond = 1000000.0;
    logSignalEmissionTimings(batch->source, batch->timings);
    qCDebug(TBCalPlasma) << "Thunderbird Calendar [Plasma]: emission finished for" << batch->source
            << "signals" << batch->tasks
            << "slices" << batch->slices
            << "longest slice ms" << (static_cast<double>(batch->maxSliceNs) / NanosecondsPerMillisecond)
            << "signal delivery ms"
            << (static_cast<double>(batch->timings.eventRemovedTotalNs + batch->timings.eventModifiedTotalNs
                                    + batch->timings.dataReadyTotalNs) / NanosecondsPerMillisecond)
            << "wall ms" << batch->wall.elapsed();
}

void ThunderbirdCalendarEventsPlugin::clearEmissionQueue(const QString &reason)
{
    if (m_emissionQueue.empty()) {
        return;
    }
    qCDebug(TBCalPlasma) << "Thunderbird Calendar [Plasma]: dropping" << m_emissionQueue.size()
            << "signals that were waiting for delivery, replaced by" << reason;
    m_emissionQueue.clear();
}
