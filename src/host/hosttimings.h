/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include <QElapsedTimer>
#include <QJsonObject>
#include <QString>
#include <QtGlobal>

// Phase timings of one request.
namespace ThunderbirdCalendar::Host
{

// Phase timings are returned only when the extension's debug setting is on.
// Use QElapsedTimer so measurements are monotonic and unaffected by clock changes.
struct HostTimings {
    QString messageType;
    double messageWaitMs = 0.0;
    double frameReadMs = 0.0;
    double jsonParseMs = 0.0;
    double validationMs = 0.0;
    double cacheValidationMs = 0.0;
    double contentHashMs = 0.0;
    double cacheDirectoryMs = 0.0;
    double existingCacheReadMs = 0.0;
    double cachePreparationMs = 0.0;
    double calendarIndexMs = 0.0;
    double changeValidationMs = 0.0;
    double eventIndexMs = 0.0;
    double eventApplyMs = 0.0;
    double eventArrayRebuildMs = 0.0;
    double snapshotSerializationMs = 0.0;
    double diskCommitMs = 0.0;
    double dbusNotifyMs = 0.0;
    double hostProcessingMs = 0.0;
    double eventDiffMs = 0.0;
    double journalReplayMs = 0.0;
    double journalSerializationMs = 0.0;
    double journalAppendMs = 0.0;
    double journalFsyncMs = 0.0;
    double journalCompactionMs = 0.0;
    qint64 journalRecordsReplayed = 0;
    qint64 journalRecordCount = 0;
    qint64 journalFileBytes = 0;
    qint64 journalWriteBytes = 0;
    bool journalCompacted = false;
    qint64 directChangeCount = 0;
    qint64 affectedCalendarCount = 0;
    qint64 eventDeltaCount = 0;
    qint64 cacheWriteBytes = 0;
    QString revision;
    bool unchanged = false;

    QJsonObject toJson() const
    {
        return {
            {QStringLiteral("messageType"), messageType},
            {QStringLiteral("messageWaitMs"), messageWaitMs},
            {QStringLiteral("frameReadMs"), frameReadMs},
            {QStringLiteral("jsonParseMs"), jsonParseMs},
            {QStringLiteral("validationMs"), validationMs},
            {QStringLiteral("cacheValidationMs"), cacheValidationMs},
            {QStringLiteral("contentHashMs"), contentHashMs},
            {QStringLiteral("cacheDirectoryMs"), cacheDirectoryMs},
            {QStringLiteral("existingCacheReadMs"), existingCacheReadMs},
            {QStringLiteral("cachePreparationMs"), cachePreparationMs},
            {QStringLiteral("calendarIndexMs"), calendarIndexMs},
            {QStringLiteral("changeValidationMs"), changeValidationMs},
            {QStringLiteral("eventIndexMs"), eventIndexMs},
            {QStringLiteral("eventApplyMs"), eventApplyMs},
            {QStringLiteral("eventArrayRebuildMs"), eventArrayRebuildMs},
            {QStringLiteral("snapshotSerializationMs"), snapshotSerializationMs},
            {QStringLiteral("diskCommitMs"), diskCommitMs},
            {QStringLiteral("dbusNotifyMs"), dbusNotifyMs},
            {QStringLiteral("hostProcessingMs"), hostProcessingMs},
            {QStringLiteral("eventDiffMs"), eventDiffMs},
            {QStringLiteral("journalReplayMs"), journalReplayMs},
            {QStringLiteral("journalSerializationMs"), journalSerializationMs},
            {QStringLiteral("journalAppendMs"), journalAppendMs},
            {QStringLiteral("journalFsyncMs"), journalFsyncMs},
            {QStringLiteral("journalCompactionMs"), journalCompactionMs},
            {QStringLiteral("journalRecordsReplayed"), static_cast<double>(journalRecordsReplayed)},
            {QStringLiteral("journalRecordCount"), static_cast<double>(journalRecordCount)},
            {QStringLiteral("journalFileBytes"), static_cast<double>(journalFileBytes)},
            {QStringLiteral("journalWriteBytes"), static_cast<double>(journalWriteBytes)},
            {QStringLiteral("journalCompacted"), journalCompacted},
            {QStringLiteral("directChangeCount"), static_cast<double>(directChangeCount)},
            {QStringLiteral("affectedCalendarCount"), static_cast<double>(affectedCalendarCount)},
            {QStringLiteral("eventDeltaCount"), static_cast<double>(eventDeltaCount)},
            {QStringLiteral("cacheWriteBytes"), static_cast<double>(cacheWriteBytes)},
            {QStringLiteral("revision"), revision},
            {QStringLiteral("unchanged"), unchanged},
        };
    }
};

}
