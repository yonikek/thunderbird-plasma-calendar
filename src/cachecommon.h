/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

// Everything the native host and the Plasma provider must agree on about the
// cache: where it lives, its limits, how journal records are checksummed and
// applied, and how a journal is replayed over its snapshot. Both programs use
// this one implementation.

#include "revisionutils.h"

#include <QByteArray>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QJsonValue>
#include <QList>
#include <QStandardPaths>
#include <QString>
#include <QStringList>

#include <algorithm>
#include <utility>

namespace ThunderbirdCalendar
{
inline constexpr auto BusPath = "/org/kde/ThunderbirdCalendar";
inline constexpr auto BusInterface = "org.kde.ThunderbirdCalendar";

inline constexpr int MaxCalendars = 512;
inline constexpr int MaxEventsPerCalendar = 100000;
inline constexpr qint64 MaxJournalBytes = 16 * 1024 * 1024;
// Upper bound for events.json. The host accepts messages of up to 32 MiB, so a
// snapshot written from one message stays far below this; the margin leaves
// room for the metadata the host adds and for events that journal compaction
// folds in between full snapshots. Neither program reads or writes a larger
// file, which keeps a corrupt or hostile cache from exhausting memory.
inline constexpr qint64 MaxSnapshotBytes = 64 * 1024 * 1024;

inline QString cacheDirectory()
{
    return QStandardPaths::writableLocation(QStandardPaths::GenericCacheLocation)
        + QStringLiteral("/plasma-thunderbird-calendar");
}

inline QString snapshotCachePath()
{
    return cacheDirectory() + QStringLiteral("/events.json");
}

inline QString journalCachePath()
{
    return cacheDirectory() + QStringLiteral("/events.journal");
}

inline QByteArray journalRecordChecksum(QJsonObject record)
{
    record.remove(QStringLiteral("checksum"));
    return QCryptographicHash::hash(
        QJsonDocument(record).toJson(QJsonDocument::Compact), QCryptographicHash::Sha256).toHex();
}

// Applies one revision's deltas to a snapshot. Each delta names an operation
// (add, modify or remove), a calendar and an event; it fails if the snapshot
// does not look as the deltas expect.
inline bool applyJournalDeltas(QJsonObject *snapshot, const QJsonArray &deltas, QString *error)
{
    QJsonArray calendars = snapshot->value(QStringLiteral("calendars")).toArray();
    QHash<QString, int> calendarIndexes;
    for (qsizetype index = 0; index < calendars.size(); ++index) {
        const QString id = calendars.at(index).toObject().value(QStringLiteral("id")).toString();
        if (!id.isEmpty()) {
            calendarIndexes.insert(id, static_cast<int>(index));
        }
    }

    QHash<QString, QHash<QString, QJsonObject>> grouped;
    for (const QJsonValue &value : deltas) {
        if (!value.isObject()) {
            *error = QStringLiteral("journal delta is not an object");
            return false;
        }
        const QJsonObject delta = value.toObject();
        const QJsonValue eventValue = delta.value(QStringLiteral("event"));
        if (!eventValue.isObject()) {
            *error = QStringLiteral("journal delta has no event object");
            return false;
        }
        const QString operation = delta.value(QStringLiteral("operation")).toString();
        const QString calendarId = delta.value(QStringLiteral("calendarId")).toString();
        const QString uid = eventValue.toObject().value(QStringLiteral("uid")).toString();
        if ((operation != QStringLiteral("add") && operation != QStringLiteral("modify")
             && operation != QStringLiteral("remove"))
            || calendarId.isEmpty() || uid.isEmpty() || !calendarIndexes.contains(calendarId)) {
            *error = QStringLiteral("journal delta has an invalid operation, UID or unknown calendar");
            return false;
        }
        grouped[calendarId].insert(uid, delta);
    }

    for (auto group = grouped.cbegin(); group != grouped.cend(); ++group) {
        const QString calendarId = group.key();
        const int calendarIndex = calendarIndexes.value(calendarId);
        QJsonObject calendar = calendars.at(calendarIndex).toObject();
        const QJsonArray oldEvents = calendar.value(QStringLiteral("events")).toArray();
        QHash<QString, QJsonObject> eventMap;
        QStringList order;
        eventMap.reserve(oldEvents.size() + group.value().size());
        order.reserve(oldEvents.size() + group.value().size());
        for (const QJsonValue &eventValue : oldEvents) {
            const QJsonObject event = eventValue.toObject();
            const QString uid = event.value(QStringLiteral("uid")).toString();
            if (!uid.isEmpty() && !eventMap.contains(uid)) {
                eventMap.insert(uid, event);
                order.append(uid);
            }
        }

        QStringList orderedUids = group.value().keys();
        std::sort(orderedUids.begin(), orderedUids.end());
        for (const QString &uid : std::as_const(orderedUids)) {
            const QJsonObject delta = group.value().value(uid);
            const QString operation = delta.value(QStringLiteral("operation")).toString();
            const QJsonObject event = delta.value(QStringLiteral("event")).toObject();
            const auto existing = eventMap.constFind(uid);

            if (operation == QStringLiteral("remove")) {
                if (existing == eventMap.cend()) {
                    *error = QStringLiteral("journal removal references missing event '%1' in calendar '%2'")
                        .arg(uid, calendarId);
                    return false;
                }
                eventMap.remove(uid);
            } else if (operation == QStringLiteral("add")) {
                if (existing != eventMap.cend()) {
                    *error = QStringLiteral("journal addition duplicates event '%1' in calendar '%2'")
                        .arg(uid, calendarId);
                    return false;
                }
                eventMap.insert(uid, event);
                order.append(uid);
            } else {
                if (existing == eventMap.cend()) {
                    *error = QStringLiteral("journal modification references missing event '%1' in calendar '%2'")
                        .arg(uid, calendarId);
                    return false;
                }
                const QJsonValue previousValue = delta.value(QStringLiteral("previous"));
                if (previousValue.isObject() && existing.value() != previousValue.toObject()) {
                    *error = QStringLiteral("journal modification has an unexpected previous value for event '%1'")
                        .arg(uid);
                    return false;
                }
                eventMap.insert(uid, event);
            }
        }

        QJsonArray updatedEvents;
        for (const QString &uid : std::as_const(order)) {
            const auto event = eventMap.constFind(uid);
            if (event != eventMap.cend()) {
                updatedEvents.append(event.value());
            }
        }
        if (updatedEvents.size() > MaxEventsPerCalendar) {
            *error = QStringLiteral("journal would exceed the event limit for calendar '%1'").arg(calendarId);
            return false;
        }
        calendar.insert(QStringLiteral("events"), updatedEvents);
        calendars.replace(calendarIndex, calendar);
    }

    snapshot->insert(QStringLiteral("calendars"), calendars);
    return true;
}

struct JournalReplay {
    enum class Outcome {
        Replayed, // the journal continues the snapshot and its records were applied
        Superseded, // the journal belongs to an older snapshot and must be ignored
        Invalid, // the journal cannot be trusted; see error
    };
    Outcome outcome = Outcome::Invalid;
    QString error;
    QString finalRevision; // the revision after the last record applied
    qsizetype validBytes = 0; // length of the header and all complete, valid records
    qint64 recordsReplayed = 0;
    bool tornTail = false; // an unfinished last line: an append that was interrupted
};

// Replays a journal's contents over the snapshot it continues. This only reads
// and validates; what to do about a superseded journal or a torn tail (reset or
// truncate the file, or just ignore it) is up to the caller.
inline JournalReplay replayJournalContents(const QByteArray &contents, const QString &baseRevision, QJsonObject *snapshot)
{
    JournalReplay result;
    const auto fail = [&result](const QString &message) {
        result.outcome = JournalReplay::Outcome::Invalid;
        result.error = message;
        return result;
    };
    // Records are replayed into a copy and committed only if the whole journal
    // is valid, so a failure leaves the caller's snapshot as it was.
    QJsonObject working = *snapshot;

    const qsizetype headerEnd = contents.indexOf('\n');
    if (headerEnd < 0) {
        return fail(QStringLiteral("journal has no complete header"));
    }
    QJsonParseError parseError{};
    const QJsonDocument headerDocument = QJsonDocument::fromJson(contents.left(headerEnd), &parseError);
    if (parseError.error != QJsonParseError::NoError || !headerDocument.isObject()) {
        return fail(QStringLiteral("journal header is invalid"));
    }
    const QJsonObject header = headerDocument.object();
    if (header.value(QStringLiteral("type")).toString() != QStringLiteral("header")
        || !header.value(QStringLiteral("baseRevision")).isString()) {
        return fail(QStringLiteral("journal header is invalid"));
    }

    // A snapshot is atomically committed before a journal is reset. If a crash
    // occurs between those operations, the snapshot's revision no longer
    // matches the old journal header, and the snapshot supersedes that entire
    // journal.
    if (header.value(QStringLiteral("baseRevision")).toString() != baseRevision) {
        result.outcome = JournalReplay::Outcome::Superseded;
        return result;
    }

    QString currentRevision = baseRevision;
    qsizetype validBytes = headerEnd + 1;
    qsizetype offset = validBytes;
    while (offset < contents.size()) {
        const qsizetype lineEnd = contents.indexOf('\n', offset);
        if (lineEnd < 0) {
            // An append interrupted by a crash was never acknowledged. Every
            // complete record before it is kept.
            result.tornTail = true;
            break;
        }
        const QJsonDocument recordDocument = QJsonDocument::fromJson(contents.mid(offset, lineEnd - offset), &parseError);
        if (parseError.error != QJsonParseError::NoError || !recordDocument.isObject()) {
            return fail(QStringLiteral("journal contains an invalid complete record at byte %1").arg(offset));
        }
        const QJsonObject record = recordDocument.object();
        const QString previousRevision = record.value(QStringLiteral("previousRevision")).toString();
        const QString recordRevision = record.value(QStringLiteral("revision")).toString();
        const QJsonValue deltas = record.value(QStringLiteral("deltas"));
        if (record.value(QStringLiteral("type")).toString() != QStringLiteral("delta")
            || previousRevision != currentRevision || recordRevision.isEmpty() || !deltas.isArray()
            || record.value(QStringLiteral("checksum")).toString().toLatin1() != journalRecordChecksum(record)) {
            return fail(QStringLiteral("journal chain or checksum is invalid at byte %1").arg(offset));
        }
        if (recordRevision != nextDeltaRevision(currentRevision, deltas.toArray())) {
            return fail(QStringLiteral("journal delta revision is invalid at byte %1").arg(offset));
        }
        QString applyError;
        if (!applyJournalDeltas(&working, deltas.toArray(), &applyError)) {
            return fail(QStringLiteral("could not replay journal record: %1").arg(applyError));
        }
        const QString generatedAt = record.value(QStringLiteral("generatedAt")).toString();
        if (!generatedAt.isEmpty()) {
            working.insert(QStringLiteral("generatedAt"), generatedAt);
        }
        working.insert(QStringLiteral("contentRevision"), recordRevision);
        currentRevision = recordRevision;
        ++result.recordsReplayed;
        validBytes = lineEnd + 1;
        offset = validBytes;
    }

    *snapshot = working;
    result.outcome = JournalReplay::Outcome::Replayed;
    result.finalRevision = currentRevision;
    result.validBytes = validBytes;
    return result;
}
inline constexpr int MaxTailScanRecords = 4096;

// Finds the journal records that take a state at fromRevision to toRevision, for
// a reader that has already applied everything up to fromRevision and has been
// told about toRevision. The newest records are the ones wanted, so the journal
// is scanned from its end; each record found is verified (chain, derived
// revision and checksum) before its deltas are returned in order. Records after
// toRevision are ignored, but moreRecords (if given) reports whether there are
// any, so that a reader that stops at toRevision knows it has not caught up with
// the journal.
inline bool findJournalTail(const QByteArray &contents, const QString &fromRevision, const QString &toRevision,
                            QList<QJsonArray> *deltaSets, QString *error, bool *moreRecords = nullptr)
{
    deltaSets->clear();
    if (moreRecords) {
        *moreRecords = false;
    }
    qsizetype start = -1;
    qsizetype end = contents.size();
    if (end > 0 && contents.at(end - 1) == '\n') {
        // A complete final line ends in a newline; scan the preceding bytes.
        --end;
    } else {
        // A final line without a newline is an interrupted append. It is not
        // an acknowledged record, so skip it and scan backward from the last
        // complete line instead of trying to parse the partial JSON.
        end = contents.lastIndexOf('\n');
    }
    for (int scanned = 0; end > 0 && scanned < MaxTailScanRecords; ++scanned) {
        const qsizetype lineStart = contents.lastIndexOf('\n', end - 1) + 1;
        QJsonParseError parseError{};
        const QJsonDocument document = QJsonDocument::fromJson(contents.mid(lineStart, end - lineStart), &parseError);
        if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
            *error = QStringLiteral("journal contains an unreadable line near its end");
            return false;
        }
        const QJsonObject object = document.object();
        if (object.value(QStringLiteral("type")).toString() != QStringLiteral("delta")) {
            break; // the header: no record continues fromRevision
        }
        if (object.value(QStringLiteral("previousRevision")).toString() == fromRevision) {
            start = lineStart;
            break;
        }
        if (lineStart == 0) {
            break;
        }
        end = lineStart - 1;
    }
    if (start < 0) {
        *error = QStringLiteral("no journal record continues revision %1").arg(fromRevision);
        return false;
    }

    QString current = fromRevision;
    qsizetype offset = start;
    while (offset < contents.size()) {
        const qsizetype lineEnd = contents.indexOf('\n', offset);
        if (lineEnd < 0) {
            break; // an unfinished append is not part of any acknowledged revision
        }
        QJsonParseError parseError{};
        const QJsonDocument document = QJsonDocument::fromJson(contents.mid(offset, lineEnd - offset), &parseError);
        if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
            *error = QStringLiteral("journal contains an invalid record at byte %1").arg(offset);
            return false;
        }
        const QJsonObject record = document.object();
        const QString recordRevision = record.value(QStringLiteral("revision")).toString();
        const QJsonValue deltas = record.value(QStringLiteral("deltas"));
        if (record.value(QStringLiteral("type")).toString() != QStringLiteral("delta")
            || record.value(QStringLiteral("previousRevision")).toString() != current
            || recordRevision.isEmpty() || !deltas.isArray()
            || record.value(QStringLiteral("checksum")).toString().toLatin1() != journalRecordChecksum(record)
            || recordRevision != nextDeltaRevision(current, deltas.toArray())) {
            *error = QStringLiteral("journal record at byte %1 does not continue the revision chain").arg(offset);
            return false;
        }
        deltaSets->append(deltas.toArray());
        current = recordRevision;
        offset = lineEnd + 1;
        if (current == toRevision) {
            if (moreRecords) {
                *moreRecords = contents.indexOf('\n', offset) >= 0;
            }
            return true;
        }
    }
    *error = QStringLiteral("the journal does not reach revision %1").arg(toRevision);
    return false;
}
} // namespace ThunderbirdCalendar
