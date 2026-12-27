/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include "hosttimings.h"

#include <QByteArray>
#include <QJsonObject>
#include <QString>
#include <QtGlobal>

// The cached state and the files that hold it: the snapshot and its journal.
namespace ThunderbirdCalendar::Host
{

// The limit the host applies to events.json. A test can lower it through the
// environment, to reach the refusal without building a 64 MiB snapshot; the
// variable can never raise the limit above the one shared with the provider.
qint64 snapshotLimit();

// Full digest of snapshot content, used to anchor a new revision chain and
// verify compacted snapshots. Volatile range/generation data and revision
// metadata are excluded by the shared helper; QJsonObject serialisation is deterministic.
QByteArray contentDigest(QJsonObject snapshot);

extern QByteArray lastWrittenRevision;

extern QJsonObject cachedSnapshot;

extern bool hasCachedSnapshot;

extern qint64 journalRecordCount;

extern qint64 journalBytes;

extern bool journalReady;

inline constexpr qint64 CompactJournalAfterRecords = 128;

inline constexpr qint64 CompactJournalAfterBytes = 1024 * 1024;

bool resetJournal(const QString &path, const QString &baseRevision, QString *error);

bool appendJournalRecord(const QString &path,
                         const QByteArray &line,
                         double *appendMs,
                         double *fsyncMs,
                         QString *error);

bool writeSnapshotAtomically(const QString &path,
                             const QJsonObject &snapshot,
                             double *serializationMs,
                             double *commitMs,
                             qint64 *bytesWritten,
                             QString *error);

bool loadRecoveryState(const QString &cachePath,
                       const QString &journalPath,
                       QJsonObject *snapshot,
                       QString *error,
                       HostTimings *timings);

bool compactJournal(const QString &cachePath,
                    const QString &journalPath,
                    const QJsonObject &snapshot,
                    const QString &revision,
                    HostTimings *timings,
                    QString *error);

bool ensureJournalReady(const QString &journalPath, const QString &currentRevision, QString *error);

// Whether the files that hold the cached state are still on disk. Something
// else (a user clearing ~/.cache, for instance) can delete them while the host
// runs, and a record appended to a journal whose snapshot is gone is lost.
bool cacheFilesIntact(const QString &cachePath, const QString &journalPath);

}
