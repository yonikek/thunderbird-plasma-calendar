/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "cachestore.h"

#include "exportoptions.h"
#include "framing.h"
#include "hosttimings.h"
#include "requests.h"
#include "../cachecommon.h"
#include "../revisionutils.h"

#include <QByteArray>
#include <QElapsedTimer>
#include <QFile>
#include <QFileDevice>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QString>
#include <QtGlobal>

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace ThunderbirdCalendar::Host
{

qint64 snapshotLimit()
{
    static const qint64 limit = [] {
        bool ok = false;
        const qint64 requested = qEnvironmentVariable("THUNDERBIRD_CALENDAR_TEST_MAX_SNAPSHOT_BYTES").toLongLong(&ok);
        return ok && requested > 0 ? std::min(requested, MaxSnapshotBytes) : MaxSnapshotBytes;
    }();
    return limit;
}

QByteArray contentDigest(QJsonObject snapshot)
{
    return ThunderbirdCalendar::snapshotContentDigest(std::move(snapshot));
}

namespace
{
bool readSnapshotFile(const QString &path, QJsonObject *snapshot)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        return false;
    }
    // The same limit the Plasma provider applies: a larger file is not a
    // snapshot this project wrote, and is replaced by the next full snapshot.
    if (file.size() > snapshotLimit()) {
        return false;
    }
    QJsonParseError parseError{};
    const QJsonDocument document = QJsonDocument::fromJson(file.readAll(), &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
        return false;
    }
    *snapshot = document.object();
    return true;
}
}

QByteArray lastWrittenRevision;

QJsonObject cachedSnapshot;

bool hasCachedSnapshot = false;

qint64 journalRecordCount = 0;

qint64 journalBytes = 0;

bool journalReady = false;

namespace
{
bool syncFileDescriptor(int descriptor);

bool syncParentDirectory(const QString &filePath, QString *error);

bool writeAtomicFile(const QString &path, const QByteArray &data, QString *error)
{
    QSaveFile file(path);
    file.setDirectWriteFallback(false);
    if (!file.open(QIODevice::WriteOnly)) {
        *error = QStringLiteral("could not open '%1': %2").arg(path, file.errorString());
        return false;
    }
    const auto permissions = QFileDevice::ReadOwner | QFileDevice::WriteOwner;
    if (!file.setPermissions(permissions)) {
        *error = QStringLiteral("could not restrict permissions for '%1': %2").arg(path, file.errorString());
        file.cancelWriting();
        return false;
    }
    if (file.write(data) != data.size() || !file.flush()) {
        *error = QStringLiteral("could not write temporary file for '%1': %2").arg(path, file.errorString());
        file.cancelWriting();
        return false;
    }
    if (!syncFileDescriptor(file.handle())) {
        *error = QStringLiteral("could not fsync temporary file for '%1': %2")
            .arg(path, QString::fromLocal8Bit(std::strerror(errno)));
        file.cancelWriting();
        return false;
    }
    if (!file.commit()) {
        *error = QStringLiteral("could not atomically commit '%1': %2").arg(path, file.errorString());
        return false;
    }
    // Persist the rename itself, not only the file contents. This matters when
    // the journal is first created or atomically replaced during compaction.
    return syncParentDirectory(path, error);
}

QByteArray journalHeaderLine(const QString &baseRevision)
{
    const QJsonObject header{
        {QStringLiteral("type"), QStringLiteral("header")},
        {QStringLiteral("baseRevision"), baseRevision},
    };
    return QJsonDocument(header).toJson(QJsonDocument::Compact) + '\n';
}
}

bool resetJournal(const QString &path, const QString &baseRevision, QString *error)
{
    const QByteArray header = journalHeaderLine(baseRevision);
    if (!writeAtomicFile(path, header, error)) {
        journalReady = false;
        return false;
    }
    journalRecordCount = 0;
    journalBytes = header.size();
    journalReady = true;
    return true;
}

namespace
{
bool syncFileDescriptor(int descriptor)
{
    while (::fsync(descriptor) != 0) {
        if (errno == EINTR) {
            continue;
        }
        return false;
    }
    return true;
}

bool syncParentDirectory(const QString &filePath, QString *error)
{
    const QByteArray encodedDirectory = QFile::encodeName(QFileInfo(filePath).absolutePath());
    const int descriptor = ::open(encodedDirectory.constData(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (descriptor < 0) {
        *error = QStringLiteral("could not open parent directory for '%1': %2")
            .arg(filePath, QString::fromLocal8Bit(std::strerror(errno)));
        return false;
    }
    const bool synced = syncFileDescriptor(descriptor);
    const int savedErrno = errno;
    ::close(descriptor);
    if (!synced) {
        *error = QStringLiteral("could not sync parent directory for '%1': %2")
            .arg(filePath, QString::fromLocal8Bit(std::strerror(savedErrno)));
        return false;
    }
    return true;
}
}

bool appendJournalRecord(const QString &path,
                         const QByteArray &line,
                         double *appendMs,
                         double *fsyncMs,
                         QString *error)
{
    QElapsedTimer appendTimer;
    appendTimer.start();
    const QByteArray encodedPath = QFile::encodeName(path);
    const int descriptor = ::open(encodedPath.constData(), O_WRONLY | O_APPEND | O_CLOEXEC);
    if (descriptor < 0) {
        *appendMs = appendTimer.nsecsElapsed() / 1000000.0;
        *error = QStringLiteral("could not open event journal '%1': %2")
            .arg(path, QString::fromLocal8Bit(std::strerror(errno)));
        return false;
    }

    struct stat status{};
    if (::fstat(descriptor, &status) != 0) {
        const int savedErrno = errno;
        ::close(descriptor);
        *appendMs = appendTimer.nsecsElapsed() / 1000000.0;
        *error = QStringLiteral("could not inspect event journal '%1' before append: %2")
            .arg(path, QString::fromLocal8Bit(std::strerror(savedErrno)));
        return false;
    }
    const off_t originalSize = status.st_size;
    bool writeSucceeded = (::fchmod(descriptor, S_IRUSR | S_IWUSR) == 0)
        && writeAll(descriptor, line.constData(), static_cast<std::size_t>(line.size()));
    *appendMs = appendTimer.nsecsElapsed() / 1000000.0;

    QElapsedTimer syncTimer;
    syncTimer.start();
    const bool syncSucceeded = writeSucceeded && syncFileDescriptor(descriptor);
    *fsyncMs = syncTimer.nsecsElapsed() / 1000000.0;

    if (!writeSucceeded || !syncSucceeded) {
        const int savedErrno = errno;
        // Do not leave a partial JSONL record that a later append could turn
        // into an apparently complete but invalid record. A failed rollback
        // is recovered by re-reading the journal and dropping only its torn tail.
        ::ftruncate(descriptor, originalSize);
        syncFileDescriptor(descriptor);
        ::close(descriptor);
        *error = QStringLiteral("could not durably append event journal '%1': %2")
            .arg(path, QString::fromLocal8Bit(std::strerror(savedErrno)));
        return false;
    }

    if (::close(descriptor) != 0) {
        // The preceding fsync succeeded, so the record is already durable.
        // A close error must not turn a committed append into an apparent
        // failure: the caller would retry an operation whose journal entry is
        // already present, potentially suppressing its D-Bus update.
        std::cerr << "Thunderbird Plasma Calendar: close reported an error after a successful journal fsync: "
                  << std::strerror(errno) << "\n";
    }
    return true;
}

namespace
{
bool truncateJournal(const QString &path, qint64 size, QString *error)
{
    const QByteArray encodedPath = QFile::encodeName(path);
    const int descriptor = ::open(encodedPath.constData(), O_WRONLY | O_CLOEXEC);
    if (descriptor < 0) {
        *error = QStringLiteral("could not open event journal for tail recovery: %1")
            .arg(QString::fromLocal8Bit(std::strerror(errno)));
        return false;
    }
    const bool truncated = (::ftruncate(descriptor, static_cast<off_t>(size)) == 0)
        && syncFileDescriptor(descriptor);
    const int savedErrno = errno;
    ::close(descriptor);
    if (!truncated) {
        *error = QStringLiteral("could not truncate incomplete event-journal tail: %1")
            .arg(QString::fromLocal8Bit(std::strerror(savedErrno)));
        return false;
    }
    return true;
}
}

bool writeSnapshotAtomically(const QString &path,
                             const QJsonObject &snapshot,
                             double *serializationMs,
                             double *commitMs,
                             qint64 *bytesWritten,
                             QString *error)
{
    QElapsedTimer phase;
    phase.start();
    const QByteArray data = QJsonDocument(snapshot).toJson(QJsonDocument::Compact);
    *serializationMs = phase.nsecsElapsed() / 1000000.0;
    *bytesWritten = data.size();
    if (data.size() > snapshotLimit()) {
        // Never persist what the Plasma provider would refuse to read.
        *commitMs = 0.0;
        *error = QStringLiteral("the snapshot is %1 bytes, above the cache limit of %2 bytes; "
                                "reduce the export window, turn off description or location export, "
                                "or enable text truncation")
                     .arg(data.size())
                     .arg(snapshotLimit());
        return false;
    }

    phase.restart();
    if (!writeAtomicFile(path, data, error)) {
        *commitMs = phase.nsecsElapsed() / 1000000.0;
        return false;
    }
    *commitMs = phase.nsecsElapsed() / 1000000.0;
    return true;
}

bool loadRecoveryState(const QString &cachePath,
                       const QString &journalPath,
                       QJsonObject *snapshot,
                       QString *error,
                       HostTimings *timings)
{
    QElapsedTimer phase;
    phase.start();
    if (!readSnapshotFile(cachePath, snapshot)) {
        timings->existingCacheReadMs += phase.nsecsElapsed() / 1000000.0;
        *error = QStringLiteral("recovery snapshot is missing or unreadable");
        return false;
    }
    timings->existingCacheReadMs += phase.nsecsElapsed() / 1000000.0;

    phase.restart();
    if (!validateSnapshot(*snapshot, error)) {
        timings->cacheValidationMs += phase.nsecsElapsed() / 1000000.0;
        return false;
    }
    timings->cacheValidationMs += phase.nsecsElapsed() / 1000000.0;

    phase.restart();
    const QString baseRevision = snapshot->value(QStringLiteral("contentRevision")).toString();
    const QString baseContentDigest = QString::fromLatin1(contentDigest(*snapshot).toHex());
    timings->contentHashMs += phase.nsecsElapsed() / 1000000.0;
    if (baseRevision.isEmpty()
        || !ThunderbirdCalendar::snapshotRevisionCheckpointMatches(*snapshot, baseContentDigest)) {
        *error = QStringLiteral("recovery snapshot content or revision checkpoint is invalid");
        return false;
    }
    QElapsedTimer journalTimer;
    journalTimer.start();

    if (!QFile::exists(journalPath)) {
        QString journalError;
        if (!resetJournal(journalPath, baseRevision, &journalError)) {
            timings->journalReplayMs += journalTimer.nsecsElapsed() / 1000000.0;
            *error = journalError;
            return false;
        }
        snapshot->insert(QStringLiteral("contentRevision"), baseRevision);
        lastWrittenRevision = QByteArray::fromHex(baseRevision.toLatin1());
        timings->journalFileBytes = journalBytes;
        timings->journalReplayMs += journalTimer.nsecsElapsed() / 1000000.0;
        return true;
    }

    QFile journal(journalPath);
    if (!journal.open(QIODevice::ReadOnly)) {
        timings->journalReplayMs += journalTimer.nsecsElapsed() / 1000000.0;
        *error = QStringLiteral("could not read recovery journal: %1").arg(journal.errorString());
        return false;
    }
    if (journal.size() > MaxJournalBytes) {
        timings->journalReplayMs += journalTimer.nsecsElapsed() / 1000000.0;
        *error = QStringLiteral("recovery journal exceeds the %1 MiB safety limit; a full snapshot is required")
            .arg(MaxJournalBytes / (1024 * 1024));
        return false;
    }
    const QByteArray contents = journal.readAll();
    journal.close();
    timings->journalFileBytes = contents.size();

    const ThunderbirdCalendar::JournalReplay replay =
        ThunderbirdCalendar::replayJournalContents(contents, baseRevision, snapshot);
    if (replay.outcome == ThunderbirdCalendar::JournalReplay::Outcome::Invalid) {
        timings->journalReplayMs += journalTimer.nsecsElapsed() / 1000000.0;
        *error = QStringLiteral("recovery %1").arg(replay.error);
        return false;
    }
    if (replay.outcome == ThunderbirdCalendar::JournalReplay::Outcome::Superseded) {
        // The snapshot supersedes the entire old journal: start a new one.
        QString journalError;
        if (!resetJournal(journalPath, baseRevision, &journalError)) {
            timings->journalReplayMs += journalTimer.nsecsElapsed() / 1000000.0;
            *error = journalError;
            return false;
        }
        snapshot->insert(QStringLiteral("contentRevision"), baseRevision);
        lastWrittenRevision = QByteArray::fromHex(baseRevision.toLatin1());
        timings->journalFileBytes = journalBytes;
        timings->journalReplayMs += journalTimer.nsecsElapsed() / 1000000.0;
        return true;
    }
    if (replay.tornTail) {
        // An append interrupted by a process crash is unacknowledged. All
        // complete preceding records were kept; discard only the torn tail.
        QString truncateError;
        if (!truncateJournal(journalPath, replay.validBytes, &truncateError)) {
            timings->journalReplayMs += journalTimer.nsecsElapsed() / 1000000.0;
            *error = truncateError;
            return false;
        }
    }
    const QString currentRevision = replay.finalRevision;
    const qsizetype validBytes = replay.validBytes;
    const qint64 recordsReplayed = replay.recordsReplayed;

    journalRecordCount = recordsReplayed;
    journalBytes = validBytes;
    journalReady = true;
    timings->journalRecordsReplayed = recordsReplayed;
    timings->journalFileBytes = validBytes;
    timings->journalReplayMs += journalTimer.nsecsElapsed() / 1000000.0;
    lastWrittenRevision = QByteArray::fromHex(currentRevision.toLatin1());
    return true;
}

bool compactJournal(const QString &cachePath,
                    const QString &journalPath,
                    const QJsonObject &snapshot,
                    const QString &revision,
                    HostTimings *timings,
                    QString *error)
{
    QElapsedTimer phase;
    phase.start();
    qint64 bytesWritten = 0;
    double serializationMs = 0.0;
    double commitMs = 0.0;
    QJsonObject compactedSnapshot = snapshot;
    compactedSnapshot.insert(QStringLiteral("contentRevision"), revision);
    const QString snapshotDigest = QString::fromLatin1(contentDigest(compactedSnapshot).toHex());
    compactedSnapshot.insert(QStringLiteral("snapshotDigest"), snapshotDigest);
    compactedSnapshot.insert(QStringLiteral("revisionCheckpoint"),
                             ThunderbirdCalendar::snapshotRevisionCheckpoint(snapshotDigest, revision));
    if (!writeSnapshotAtomically(cachePath, compactedSnapshot, &serializationMs, &commitMs, &bytesWritten, error)) {
        timings->snapshotSerializationMs += serializationMs;
        timings->diskCommitMs += commitMs;
        timings->journalCompactionMs += phase.nsecsElapsed() / 1000000.0;
        return false;
    }
    timings->snapshotSerializationMs += serializationMs;
    timings->diskCommitMs += commitMs;
    timings->cacheWriteBytes += bytesWritten;

    // Commit the new base snapshot first. If this header replacement fails,
    // the old journal remains intact but has a different base revision; the
    // next request will safely reset it before appending another record.
    QString journalError;
    if (!resetJournal(journalPath, revision, &journalError)) {
        journalReady = false;
        *error = journalError;
        timings->journalCompactionMs += phase.nsecsElapsed() / 1000000.0;
        return false;
    }
    timings->journalCompactionMs += phase.nsecsElapsed() / 1000000.0;
    timings->journalRecordCount = 0;
    timings->journalFileBytes = journalBytes;
    return true;
}

bool ensureJournalReady(const QString &journalPath, const QString &currentRevision, QString *error)
{
    if (journalReady) {
        return true;
    }
    return resetJournal(journalPath, currentRevision, error);
}

bool cacheFilesIntact(const QString &cachePath, const QString &journalPath)
{
    return QFile::exists(cachePath) && (!journalReady || QFile::exists(journalPath));
}

}
