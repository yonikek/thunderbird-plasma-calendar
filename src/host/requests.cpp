/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "requests.h"

#include "announce.h"
#include "cachestore.h"
#include "exportoptions.h"
#include "hosttimings.h"
#include "../cachecommon.h"

#include <QByteArray>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileDevice>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QString>
#include <QStringList>
#include <QtGlobal>

#include <algorithm>
#include <iostream>
#include <unistd.h>
#include <utility>

namespace ThunderbirdCalendar::Host
{

bool validateSnapshot(const QJsonObject &snapshot, QString *why)
{
    const QJsonValue calendarsValue = snapshot.value(QStringLiteral("calendars"));
    if (!calendarsValue.isArray() || calendarsValue.toArray().size() > MaxCalendars) {
        *why = QStringLiteral("invalid calendars array: maximum is %1").arg(MaxCalendars);
        return false;
    }
    for (const QJsonValue &calendarValue : calendarsValue.toArray()) {
        if (!calendarValue.isObject()) {
            *why = QStringLiteral("calendar entry is not an object");
            return false;
        }
        const QJsonObject calendar = calendarValue.toObject();
        if (!calendar.value(QStringLiteral("id")).isString()
            || !calendar.value(QStringLiteral("events")).isArray()) {
            *why = QStringLiteral("invalid calendar entry: id must be a string and events must be an array");
            return false;
        }
        const QJsonArray events = calendar.value(QStringLiteral("events")).toArray();
        const int eventCount = events.size();
        if (eventCount > MaxEventsPerCalendar) {
            *why = QStringLiteral("calendar '%1' contains %2 events; host limit is %3 per calendar")
                .arg(calendar.value(QStringLiteral("name")).toString(calendar.value(QStringLiteral("id")).toString()))
                .arg(eventCount)
                .arg(MaxEventsPerCalendar);
            return false;
        }
        for (const QJsonValue &eventValue : events) {
            if (!eventValue.isObject()
                || !eventValue.toObject().value(QStringLiteral("uid")).isString()
                || eventValue.toObject().value(QStringLiteral("uid")).toString().isEmpty()) {
                *why = QStringLiteral("calendar '%1' contains an event without a stable UID")
                    .arg(calendar.value(QStringLiteral("id")).toString());
                return false;
            }
        }
    }
    return true;
}

namespace
{
QHash<QString, IndexedEvent> indexEvents(const QJsonObject &snapshot)
{
    QHash<QString, IndexedEvent> result;
    const QJsonArray calendars = snapshot.value(QStringLiteral("calendars")).toArray();
    for (const QJsonValue &calendarValue : calendars) {
        const QJsonObject calendar = calendarValue.toObject();
        const QString calendarId = calendar.value(QStringLiteral("id")).toString();
        for (const QJsonValue &eventValue : calendar.value(QStringLiteral("events")).toArray()) {
            const QJsonObject event = eventValue.toObject();
            const QString uid = event.value(QStringLiteral("uid")).toString();
            if (uid.isEmpty()) {
                continue;
            }
            // Include the calendar ID in the key even though the exporter also
            // namespaces UIDs, so malformed/migrated data cannot collide.
            const QString key = QString::number(calendarId.size()) + QLatin1Char(':')
                + calendarId + uid;
            result.insert(key, IndexedEvent{calendarId, event});
        }
    }
    return result;
}

QJsonArray eventDeltas(QHash<QString, IndexedEvent> &previous, const QJsonObject &nextSnapshot)
{
    // Keep only one UID index: consume old entries as their replacements are
    // encountered in the new snapshot. Leftovers are removals. This avoids
    // allocating a second full event index for the new snapshot.
    QJsonArray deltas;
    const QJsonArray calendars = nextSnapshot.value(QStringLiteral("calendars")).toArray();
    for (const QJsonValue &calendarValue : calendars) {
        const QJsonObject calendar = calendarValue.toObject();
        const QString calendarId = calendar.value(QStringLiteral("id")).toString();
        for (const QJsonValue &eventValue : calendar.value(QStringLiteral("events")).toArray()) {
            const QJsonObject event = eventValue.toObject();
            const QString uid = event.value(QStringLiteral("uid")).toString();
            if (uid.isEmpty()) {
                continue;
            }
            const QString key = QString::number(calendarId.size()) + QLatin1Char(':')
                + calendarId + uid;
            auto old = previous.find(key);
            if (old == previous.end()) {
                deltas.append(QJsonObject{
                    {QStringLiteral("operation"), QStringLiteral("add")},
                    {QStringLiteral("calendarId"), calendarId},
                    {QStringLiteral("event"), event},
                });
            } else {
                if (old->event != event) {
                    deltas.append(QJsonObject{
                        {QStringLiteral("operation"), QStringLiteral("modify")},
                        {QStringLiteral("calendarId"), calendarId},
                        {QStringLiteral("previous"), old->event},
                        {QStringLiteral("event"), event},
                    });
                }
                previous.erase(old);
            }
        }
    }

    for (auto it = previous.cbegin(); it != previous.cend(); ++it) {
        deltas.append(QJsonObject{
            {QStringLiteral("operation"), QStringLiteral("remove")},
            {QStringLiteral("calendarId"), it->calendarId},
            {QStringLiteral("event"), it->event},
        });
    }
    return deltas;
}

// Appends one journal record for deltas, makes updatedSnapshot (the state after
// them) the cached state, tells Plasma and compacts the journal when it has
// grown. This is the one way an incremental change reaches the cache, whether it
// came from a direct event change or from the difference between two snapshots.
// On failure nothing has changed in memory, except that an interrupted append
// forgets the cached state so that it is reloaded from disk.
bool commitDeltaRecord(const QString &cachePath,
                       const QString &journalPath,
                       const QString &currentRevision,
                       QJsonObject updatedSnapshot,
                       const QJsonArray &deltas,
                       HostTimings *timings,
                       QString *errorCode,
                       QString *error)
{
    QElapsedTimer phase;
    timings->eventDeltaCount = deltas.size();
    const QString generatedAt = QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs);
    updatedSnapshot.insert(QStringLiteral("generatedAt"), generatedAt);

    phase.start();
    const QString previousRevision = currentRevision;
    const QString revision = ThunderbirdCalendar::nextDeltaRevision(previousRevision, deltas);
    timings->contentHashMs += phase.nsecsElapsed() / 1000000.0;
    timings->revision = revision;
    updatedSnapshot.insert(QStringLiteral("contentRevision"), revision);

    QJsonObject record{
        {QStringLiteral("type"), QStringLiteral("delta")},
        {QStringLiteral("previousRevision"), previousRevision},
        {QStringLiteral("revision"), revision},
        {QStringLiteral("generatedAt"), generatedAt},
        {QStringLiteral("deltas"), deltas},
    };
    record.insert(QStringLiteral("checksum"), QString::fromLatin1(journalRecordChecksum(record)));

    phase.restart();
    const QByteArray recordLine = QJsonDocument(record).toJson(QJsonDocument::Compact) + '\n';
    timings->journalSerializationMs = phase.nsecsElapsed() / 1000000.0;
    timings->journalWriteBytes = recordLine.size();

    if (recordLine.size() > MaxJournalBytes) {
        *errorCode = QStringLiteral("JOURNAL_RECORD_TOO_LARGE");
        *error = QStringLiteral("event-change journal record exceeds the %1 MiB safety limit")
            .arg(MaxJournalBytes / (1024 * 1024));
        return false;
    }

    if (journalBytes + recordLine.size() > MaxJournalBytes) {
        if (journalRecordCount > 0) {
            QString compactError;
            if (!compactJournal(cachePath, journalPath, cachedSnapshot, currentRevision, timings, &compactError)) {
                *errorCode = QStringLiteral("JOURNAL_COMPACTION_FAILED");
                *error = QStringLiteral("event journal reached its safety limit and could not be compacted: %1")
                    .arg(compactError);
                return false;
            }
        }
        if (journalBytes + recordLine.size() > MaxJournalBytes) {
            *errorCode = QStringLiteral("JOURNAL_RECORD_TOO_LARGE");
            *error = QStringLiteral("event-change record plus journal header exceeds the %1 MiB recovery limit")
                .arg(MaxJournalBytes / (1024 * 1024));
            return false;
        }
    }

    phase.restart();
    double appendMs = 0.0;
    double fsyncMs = 0.0;
    QString appendError;
    const bool appended = appendJournalRecord(journalPath, recordLine, &appendMs, &fsyncMs, &appendError);
    timings->journalAppendMs = appendMs;
    timings->journalFsyncMs = fsyncMs;
    if (!appended) {
        // A failed append may leave an incomplete tail. Reloading from disk on
        // the next request will replay complete records and truncate only that
        // unacknowledged tail before accepting another change.
        hasCachedSnapshot = false;
        cachedSnapshot = {};
        lastWrittenRevision.clear();
        journalReady = false;
        *errorCode = QStringLiteral("JOURNAL_APPEND_FAILED");
        *error = appendError;
        return false;
    }

    ++journalRecordCount;
    journalBytes += recordLine.size();
    timings->journalRecordCount = journalRecordCount;
    timings->journalFileBytes = journalBytes;
    timings->cacheWriteBytes = recordLine.size();

    // The journal record has been fsync'd, so it is durable before D-Bus
    // delivery and before the native-messaging acknowledgement is returned.
    lastWrittenRevision = QByteArray::fromHex(revision.toLatin1());
    cachedSnapshot = updatedSnapshot;
    hasCachedSnapshot = true;

    phase.restart();
    notifyRevision(previousRevision, revision,
                   staleCalendarIdArray(cachedSnapshot.value(QStringLiteral("calendars")).toArray()));
    timings->dbusNotifyMs = phase.nsecsElapsed() / 1000000.0;

    if (journalRecordCount >= CompactJournalAfterRecords || journalBytes >= CompactJournalAfterBytes) {
        QString compactError;
        if (!compactJournal(cachePath, journalPath, cachedSnapshot, revision, timings, &compactError)) {
            // The record is already durable in the journal and has been announced.
            // Keep it as the recovery source and retry compaction later.
            std::cerr << "Thunderbird Plasma Calendar: journal compaction deferred: "
                      << compactError.toStdString() << "\n";
        }
    }
    timings->journalRecordCount = journalRecordCount;
    timings->journalFileBytes = journalBytes;
    timings->journalCompacted = (journalRecordCount == 0);
    return true;
}

// What a snapshot says about its calendars apart from their events: the set and
// order of calendars and each one's name, colour, status and so on. A change here
// is not an event delta and needs the snapshot to be rewritten.
QJsonArray calendarMetadata(const QJsonObject &snapshot)
{
    QJsonArray result;
    const QJsonArray calendars = snapshot.value(QStringLiteral("calendars")).toArray();
    for (const QJsonValue &value : calendars) {
        QJsonObject calendar = value.toObject();
        calendar.remove(QStringLiteral("events"));
        result.append(calendar);
    }
    return result;
}
}

bool acceptSnapshot(const QJsonObject &message,
                    QString *error,
                    QString *errorCode,
                    HostTimings *timings)
{
    if (message.value(QStringLiteral("type")).toString() != QStringLiteral("snapshot")) {
        *errorCode = QStringLiteral("INVALID_MESSAGE_TYPE");
        *error = QStringLiteral("only snapshot messages are supported");
        return false;
    }
    const QJsonValue snapshotValue = message.value(QStringLiteral("snapshot"));
    if (!snapshotValue.isObject()) {
        *errorCode = QStringLiteral("INVALID_SNAPSHOT");
        *error = QStringLiteral("snapshot must be an object");
        return false;
    }
    const QJsonObject incomingSnapshot = snapshotValue.toObject();

    QElapsedTimer phase;
    phase.start();
    if (!validateSnapshot(incomingSnapshot, error)) {
        timings->validationMs = phase.nsecsElapsed() / 1000000.0;
        *errorCode = QStringLiteral("INVALID_SNAPSHOT");
        return false;
    }
    timings->validationMs = phase.nsecsElapsed() / 1000000.0;

    phase.restart();
    const QString directory = cacheDirectory();
    if (!QDir().mkpath(directory)) {
        *errorCode = QStringLiteral("CACHE_DIRECTORY_ERROR");
        *error = QStringLiteral("could not create cache directory: %1").arg(directory);
        timings->cacheDirectoryMs = phase.nsecsElapsed() / 1000000.0;
        timings->cachePreparationMs = timings->cacheDirectoryMs;
        return false;
    }
    const auto privateDirectory = QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner;
    if (!QFile::setPermissions(directory, privateDirectory)) {
        *errorCode = QStringLiteral("CACHE_PERMISSION_ERROR");
        *error = QStringLiteral("could not restrict cache directory permissions: %1").arg(directory);
        timings->cacheDirectoryMs = phase.nsecsElapsed() / 1000000.0;
        timings->cachePreparationMs = timings->cacheDirectoryMs;
        return false;
    }
    timings->cacheDirectoryMs = phase.nsecsElapsed() / 1000000.0;

    const QString cachePath = snapshotCachePath();
    const QString journalPath = journalCachePath();
    if (!hasCachedSnapshot && QFile::exists(cachePath)) {
        QString recoveryError;
        if (loadRecoveryState(cachePath, journalPath, &cachedSnapshot, &recoveryError, timings)) {
            hasCachedSnapshot = true;
        } else {
            std::cerr << "Thunderbird Plasma Calendar: existing recovery cache could not be loaded; replacing it with the incoming full snapshot: "
                      << recoveryError.toStdString() << "\n";
            cachedSnapshot = {};
            hasCachedSnapshot = false;
            lastWrittenRevision.clear();
            journalReady = false;
        }
    }
    timings->cachePreparationMs = timings->cacheDirectoryMs + timings->existingCacheReadMs
        + timings->cacheValidationMs + timings->journalReplayMs;

    // Merge before hashing, so the revision describes what is actually stored.
    const QJsonObject snapshot = preserveStaleCalendarEvents(incomingSnapshot, hasCachedSnapshot ? &cachedSnapshot : nullptr);

    phase.restart();
    const QByteArray digest = contentDigest(snapshot);
    timings->contentHashMs = phase.nsecsElapsed() / 1000000.0;
    const QString revision = QString::fromLatin1(digest.toHex());
    timings->revision = revision;

    // Include both sides of the full-snapshot equality check in the hash
    // measurement. The incoming and cached snapshots are each normalised and
    // hashed; omitting the cached side understated the cost of this path.
    const bool cacheIntact = cacheFilesIntact(cachePath, journalPath);
    QByteArray cachedDigest;
    if (hasCachedSnapshot && cacheIntact) {
        phase.restart();
        cachedDigest = contentDigest(cachedSnapshot);
        timings->contentHashMs += phase.nsecsElapsed() / 1000000.0;
    }

    if (hasCachedSnapshot && digest == cachedDigest && cacheIntact) {
        timings->unchanged = true;
        timings->revision = cachedSnapshot.value(QStringLiteral("contentRevision")).toString();
        if (timings->revision.isEmpty()) {
            timings->revision = QString::fromLatin1(digest.toHex());
        }
        if (journalRecordCount >= CompactJournalAfterRecords || journalBytes >= CompactJournalAfterBytes) {
            QString compactError;
            if (!compactJournal(cachePath, journalPath, cachedSnapshot, timings->revision, timings, &compactError)) {
                std::cerr << "Thunderbird Plasma Calendar: could not compact event journal: "
                          << compactError.toStdString() << "\n";
            }
        }
        return true;
    }

    QJsonArray deltas;
    QString previousRevision;
    const bool incrementalUpdate = hasCachedSnapshot;
    if (incrementalUpdate) {
        previousRevision = cachedSnapshot.value(QStringLiteral("contentRevision")).toString();
        if (previousRevision.isEmpty()) {
            previousRevision = QString::fromLatin1(lastWrittenRevision.toHex());
        }
        QHash<QString, IndexedEvent> previousEvents;
        phase.restart();
        previousEvents = indexEvents(cachedSnapshot);
        timings->eventIndexMs = phase.nsecsElapsed() / 1000000.0;

        phase.restart();
        deltas = eventDeltas(previousEvents, snapshot);
        timings->eventDiffMs = phase.nsecsElapsed() / 1000000.0;
        timings->eventDeltaCount = deltas.size();
    }

    // When only events differ from the cached state, the difference is journalled
    // like a direct change instead of rewriting the whole snapshot. This is far
    // cheaper than serialising and committing every event again, and the Plasma
    // provider reads the same journal record. A change to the calendars
    // themselves (their number, names, colours, status) cannot be expressed as
    // event deltas and falls through to a full rewrite, as does a record that
    // cannot be journalled.
    // A change of export options is a rewrite too: journal records hold the
    // previous form of each event, including fields that are now switched off.
    if (incrementalUpdate && cacheIntact && !deltas.isEmpty()
        && cachedSnapshot.value(QStringLiteral("exportOptions")) == snapshot.value(QStringLiteral("exportOptions"))
        && calendarMetadata(cachedSnapshot) == calendarMetadata(snapshot)) {
        const QString journalRevision = cachedSnapshot.value(QStringLiteral("contentRevision")).toString();
        QString journalError;
        if (!journalRevision.isEmpty() && ensureJournalReady(journalPath, journalRevision, &journalError)) {
            QJsonObject updatedSnapshot = cachedSnapshot;
            updatedSnapshot.insert(QStringLiteral("calendars"), snapshot.value(QStringLiteral("calendars")));
            QString commitCode;
            QString commitError;
            if (commitDeltaRecord(cachePath, journalPath, journalRevision, updatedSnapshot, deltas, timings,
                                  &commitCode, &commitError)) {
                return true;
            }
            std::cerr << "Thunderbird Plasma Calendar: could not journal the snapshot's event changes ("
                      << commitCode.toStdString() << ": " << commitError.toStdString()
                      << "); rewriting the snapshot instead\n";
        }
    }

    QJsonObject persistedSnapshot = snapshot;
    persistedSnapshot.insert(QStringLiteral("contentRevision"), revision);
    persistedSnapshot.insert(QStringLiteral("snapshotDigest"), revision);
    persistedSnapshot.insert(QStringLiteral("revisionCheckpoint"),
                             ThunderbirdCalendar::snapshotRevisionCheckpoint(revision, revision));
    phase.restart();
    qint64 bytesWritten = 0;
    double serializationMs = 0.0;
    double commitMs = 0.0;
    if (!writeSnapshotAtomically(cachePath, persistedSnapshot, &serializationMs, &commitMs,
                                 &bytesWritten, error)) {
        *errorCode = bytesWritten > snapshotLimit() ? QStringLiteral("SNAPSHOT_TOO_LARGE")
                                                     : QStringLiteral("CACHE_WRITE_ERROR");
        timings->snapshotSerializationMs += serializationMs;
        timings->diskCommitMs += commitMs;
        return false;
    }
    timings->snapshotSerializationMs += serializationMs;
    timings->diskCommitMs += commitMs;
    timings->cacheWriteBytes = bytesWritten;

    lastWrittenRevision = QByteArray::fromHex(revision.toLatin1());
    cachedSnapshot = persistedSnapshot;
    hasCachedSnapshot = true;

    QString journalError;
    if (!resetJournal(journalPath, revision, &journalError)) {
        // The snapshot itself is safely committed. The old journal is ignored
        // on the next load because its header base revision will not match.
        journalReady = false;
        std::cerr << "Thunderbird Plasma Calendar: snapshot committed but journal reset failed: "
                  << journalError.toStdString() << "\n";
    }
    timings->journalRecordCount = journalRecordCount;
    timings->journalFileBytes = journalBytes;

    phase.restart();
    if (incrementalUpdate) {
        // The journal was reset with the new snapshot as its base, so the
        // provider reloads from the snapshot instead of reading journal records.
        notifyRevision(previousRevision, revision,
                       staleCalendarIdArray(cachedSnapshot.value(QStringLiteral("calendars")).toArray()));
    } else {
        notifyPlasma();
    }
    timings->dbusNotifyMs = phase.nsecsElapsed() / 1000000.0;
    return true;
}

bool acceptEventChanges(const QJsonObject &message,
                        QString *error,
                        QString *errorCode,
                        HostTimings *timings)
{
    if (message.value(QStringLiteral("type")).toString() != QStringLiteral("eventChanges")) {
        *errorCode = QStringLiteral("INVALID_MESSAGE_TYPE");
        *error = QStringLiteral("unsupported native-host message type");
        return false;
    }

    const QJsonValue changesValue = message.value(QStringLiteral("changes"));
    if (!changesValue.isArray() || changesValue.toArray().isEmpty()
        || changesValue.toArray().size() > 5000) {
        *errorCode = QStringLiteral("INVALID_EVENT_CHANGES");
        *error = QStringLiteral("changes must be a non-empty array containing at most 5000 entries");
        return false;
    }
    const QJsonArray changes = changesValue.toArray();
    timings->directChangeCount = changes.size();

    QElapsedTimer phase;
    phase.start();
    const QString directory = cacheDirectory();
    if (!QDir().mkpath(directory)) {
        *errorCode = QStringLiteral("CACHE_DIRECTORY_ERROR");
        *error = QStringLiteral("could not create cache directory: %1").arg(directory);
        timings->cacheDirectoryMs = phase.nsecsElapsed() / 1000000.0;
        return false;
    }
    const auto privateDirectory = QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner;
    if (!QFile::setPermissions(directory, privateDirectory)) {
        *errorCode = QStringLiteral("CACHE_PERMISSION_ERROR");
        *error = QStringLiteral("could not restrict cache directory permissions: %1").arg(directory);
        timings->cacheDirectoryMs = phase.nsecsElapsed() / 1000000.0;
        return false;
    }
    timings->cacheDirectoryMs = phase.nsecsElapsed() / 1000000.0;

    const QString cachePath = snapshotCachePath();
    const QString journalPath = journalCachePath();
    if (!hasCachedSnapshot) {
        QString recoveryError;
        if (!loadRecoveryState(cachePath, journalPath, &cachedSnapshot, &recoveryError, timings)) {
            *errorCode = QStringLiteral("FULL_SNAPSHOT_REQUIRED");
            *error = QStringLiteral("the native host could not restore its recovery snapshot (%1); send a full snapshot before event updates")
                .arg(recoveryError);
            cachedSnapshot = {};
            journalReady = false;
            timings->cachePreparationMs = timings->cacheDirectoryMs + timings->existingCacheReadMs
                + timings->cacheValidationMs + timings->journalReplayMs;
            return false;
        }
        hasCachedSnapshot = true;
    }
    timings->cachePreparationMs = timings->cacheDirectoryMs + timings->existingCacheReadMs
        + timings->cacheValidationMs + timings->journalReplayMs;

    const QString currentRevision = cachedSnapshot.value(QStringLiteral("contentRevision")).toString();
    if (currentRevision.isEmpty()) {
        *errorCode = QStringLiteral("FULL_SNAPSHOT_REQUIRED");
        *error = QStringLiteral("the cached snapshot has no content revision; send a full calendar snapshot first");
        return false;
    }
    if (!cacheFilesIntact(cachePath, journalPath)) {
        // Memory still holds everything that was acknowledged: write it back
        // before journalling on top of it.
        if (!compactJournal(cachePath, journalPath, cachedSnapshot, currentRevision, timings, error)) {
            *errorCode = QStringLiteral("JOURNAL_WRITE_ERROR");
            return false;
        }
    }
    if (!ensureJournalReady(journalPath, currentRevision, error)) {
        *errorCode = QStringLiteral("JOURNAL_WRITE_ERROR");
        return false;
    }

    timings->revision = currentRevision;

    QJsonArray calendars = cachedSnapshot.value(QStringLiteral("calendars")).toArray();
    if (calendars.isEmpty()) {
        *errorCode = QStringLiteral("FULL_SNAPSHOT_REQUIRED");
        *error = QStringLiteral("the recovery snapshot contains no calendars; send a full calendar snapshot first");
        return false;
    }

    QHash<QString, int> calendarIndex;
    phase.restart();
    for (qsizetype index = 0; index < calendars.size(); ++index) {
        const QString id = calendars.at(index).toObject().value(QStringLiteral("id")).toString();
        if (!id.isEmpty()) {
            calendarIndex.insert(id, static_cast<int>(index));
        }
    }
    timings->calendarIndexMs = phase.nsecsElapsed() / 1000000.0;

    // The options of the last full snapshot, which is newer than any change
    // that was waiting while they changed.
    const QJsonObject exportOptions = cachedSnapshot.value(QStringLiteral("exportOptions")).toObject();

    QHash<QString, QHash<QString, QJsonObject>> changesByCalendar;
    QElapsedTimer validationTimer;
    validationTimer.start();
    for (const QJsonValue &changeValue : changes) {
        if (!changeValue.isObject()) {
            *errorCode = QStringLiteral("INVALID_EVENT_CHANGES");
            *error = QStringLiteral("each event change must be an object");
            timings->changeValidationMs = validationTimer.nsecsElapsed() / 1000000.0;
            return false;
        }
        const QJsonObject change = changeValue.toObject();
        const QString operation = change.value(QStringLiteral("operation")).toString();
        const QString calendarId = change.value(QStringLiteral("calendarId")).toString();
        const QJsonValue eventValue = change.value(QStringLiteral("event"));
        if ((operation != QStringLiteral("add") && operation != QStringLiteral("modify")
             && operation != QStringLiteral("remove"))
            || calendarId.isEmpty() || !eventValue.isObject()) {
            *errorCode = QStringLiteral("INVALID_EVENT_CHANGES");
            *error = QStringLiteral("each change requires operation add/modify/remove, a calendarId and an event object");
            timings->changeValidationMs = validationTimer.nsecsElapsed() / 1000000.0;
            return false;
        }
        const QJsonObject event = eventValue.toObject();
        const QString uid = event.value(QStringLiteral("uid")).toString();
        if (uid.isEmpty()
            || !event.value(QStringLiteral("start")).isString()
            || !event.value(QStringLiteral("end")).isString()) {
            *errorCode = QStringLiteral("INVALID_EVENT_CHANGES");
            *error = QStringLiteral("event change requires a stable UID and string start/end values");
            timings->changeValidationMs = validationTimer.nsecsElapsed() / 1000000.0;
            return false;
        }
        if (!calendarIndex.contains(calendarId)) {
            *errorCode = QStringLiteral("FULL_SNAPSHOT_REQUIRED");
            *error = QStringLiteral("calendar '%1' is not present in the cached snapshot; send a full snapshot to synchronise calendar metadata")
                .arg(calendarId);
            timings->changeValidationMs = validationTimer.nsecsElapsed() / 1000000.0;
            return false;
        }
        changesByCalendar[calendarId].insert(uid, change);
    }
    timings->changeValidationMs = validationTimer.nsecsElapsed() / 1000000.0;
    timings->affectedCalendarCount = changesByCalendar.size();

    QJsonArray deltas;
    for (auto calendarIt = changesByCalendar.cbegin(); calendarIt != changesByCalendar.cend(); ++calendarIt) {
        const QString calendarId = calendarIt.key();
        const int index = calendarIndex.value(calendarId);
        QJsonObject calendar = calendars.at(index).toObject();
        const QJsonArray oldEvents = calendar.value(QStringLiteral("events")).toArray();
        QHash<QString, QJsonObject> eventMap;
        QStringList eventOrder;
        eventMap.reserve(oldEvents.size() + calendarIt.value().size());
        eventOrder.reserve(oldEvents.size() + calendarIt.value().size());

        phase.restart();
        for (const QJsonValue &eventValue : oldEvents) {
            const QJsonObject event = eventValue.toObject();
            const QString uid = event.value(QStringLiteral("uid")).toString();
            if (uid.isEmpty()) {
                continue;
            }
            if (!eventMap.contains(uid)) {
                eventOrder.append(uid);
            }
            eventMap.insert(uid, event);
        }
        timings->eventIndexMs += phase.nsecsElapsed() / 1000000.0;

        phase.restart();
        QStringList orderedUids = calendarIt.value().keys();
        std::sort(orderedUids.begin(), orderedUids.end());
        for (const QString &uid : std::as_const(orderedUids)) {
            const QJsonObject change = calendarIt.value().value(uid);
            const QString operation = change.value(QStringLiteral("operation")).toString();
            const QJsonObject event =
                withFieldOptions(change.value(QStringLiteral("event")).toObject(), exportOptions);
            const auto oldIt = eventMap.constFind(uid);
            const bool exists = oldIt != eventMap.cend();

            // A queued change can bring a task that is no longer exported.
            if (operation == QStringLiteral("remove") || isExcluded(event, exportOptions)) {
                if (exists) {
                    deltas.append(QJsonObject{
                        {QStringLiteral("operation"), QStringLiteral("remove")},
                        {QStringLiteral("calendarId"), calendarId},
                        {QStringLiteral("event"), oldIt.value()},
                    });
                    eventMap.remove(uid);
                }
                continue;
            }

            if (!exists) {
                eventMap.insert(uid, event);
                eventOrder.append(uid);
                deltas.append(QJsonObject{
                    {QStringLiteral("operation"), QStringLiteral("add")},
                    {QStringLiteral("calendarId"), calendarId},
                    {QStringLiteral("event"), event},
                });
            } else if (oldIt.value() != event) {
                deltas.append(QJsonObject{
                    {QStringLiteral("operation"), QStringLiteral("modify")},
                    {QStringLiteral("calendarId"), calendarId},
                    {QStringLiteral("previous"), oldIt.value()},
                    {QStringLiteral("event"), event},
                });
                eventMap.insert(uid, event);
            }
        }
        timings->eventApplyMs += phase.nsecsElapsed() / 1000000.0;

        phase.restart();
        QJsonArray updatedEvents;
        for (const QString &uid : std::as_const(eventOrder)) {
            const auto it = eventMap.constFind(uid);
            if (it != eventMap.cend()) {
                updatedEvents.append(it.value());
            }
        }
        timings->eventArrayRebuildMs += phase.nsecsElapsed() / 1000000.0;

        if (updatedEvents.size() > MaxEventsPerCalendar) {
            *errorCode = QStringLiteral("EVENT_LIMIT_EXCEEDED");
            *error = QStringLiteral("calendar '%1' would contain %2 events; host limit is %3 per calendar")
                .arg(calendarId).arg(updatedEvents.size()).arg(MaxEventsPerCalendar);
            return false;
        }
        calendar.insert(QStringLiteral("events"), updatedEvents);
        calendars.replace(index, calendar);
    }
    timings->eventDiffMs = timings->eventIndexMs + timings->eventApplyMs + timings->eventArrayRebuildMs;

    if (deltas.isEmpty()) {
        timings->unchanged = true;
        timings->eventDeltaCount = 0;
        timings->journalRecordCount = journalRecordCount;
        timings->journalFileBytes = journalBytes;
        return true;
    }

    QJsonObject updatedSnapshot = cachedSnapshot;
    updatedSnapshot.insert(QStringLiteral("calendars"), calendars);
    return commitDeltaRecord(cachePath, journalPath, currentRevision, updatedSnapshot, deltas, timings, errorCode, error);
}

}
