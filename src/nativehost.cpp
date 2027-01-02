/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Minimal Mozilla native-messaging host for the Thunderbird / Plasma bridge.
 * It accepts full snapshots and item-level calendar changes only; it cannot
 * execute commands or choose file paths. Direct event changes are appended to a
 * checksummed journal and fsync'd before D-Bus delivery. The complete recovery
 * snapshot is atomically compacted periodically, keeping routine updates small.
 */
#include "cachecommon.h"
#include "calendarvisibility.h"
#include "revisionutils.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileDevice>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLockFile>
#include <QSaveFile>
#include <QSet>
#include <QStringList>
#include <QStandardPaths>
#include <QtEndian>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstring>
#include <iostream>
#include <poll.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace
{
constexpr quint32 MaxMessageBytes = 32U * 1024U * 1024U;
// Shared with the Plasma provider; see cachecommon.h.
using ThunderbirdCalendar::BusInterface;
using ThunderbirdCalendar::BusPath;
using ThunderbirdCalendar::MaxCalendars;
using ThunderbirdCalendar::MaxEventsPerCalendar;
using ThunderbirdCalendar::MaxJournalBytes;
using ThunderbirdCalendar::MaxSnapshotBytes;

// The limit the host applies to events.json. A test can lower it through the
// environment, to reach the refusal without building a 64 MiB snapshot; the
// variable can never raise the limit above the one shared with the provider.
qint64 snapshotLimit()
{
    static const qint64 limit = [] {
        bool ok = false;
        const qint64 requested = qEnvironmentVariable("THUNDERBIRD_CALENDAR_TEST_MAX_SNAPSHOT_BYTES").toLongLong(&ok);
        return ok && requested > 0 ? std::min(requested, MaxSnapshotBytes) : MaxSnapshotBytes;
    }();
    return limit;
}
using ThunderbirdCalendar::applyJournalDeltas;
using ThunderbirdCalendar::cacheDirectory;
using ThunderbirdCalendar::journalCachePath;
using ThunderbirdCalendar::journalRecordChecksum;
using ThunderbirdCalendar::snapshotCachePath;

QStringList profileLockDirectoryCandidates()
{
    QStringList candidates;
    const QString runtimeDirectory = QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation);
    if (!runtimeDirectory.isEmpty()) {
        candidates.append(runtimeDirectory + QStringLiteral("/plasma-thunderbird-calendar"));
    }
    const QString configDirectory = QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation);
    if (!configDirectory.isEmpty()) {
        candidates.append(configDirectory + QStringLiteral("/plasma-thunderbird-calendar"));
    }
    // Last-resort fallback for unusual headless environments where neither a
    // runtime nor a config location is available.
    candidates.append(cacheDirectory());
    candidates.removeDuplicates();
    return candidates;
}

QString formatMiB(quint32 bytes)
{
    return QStringLiteral("%1 MiB").arg(static_cast<double>(bytes) / (1024.0 * 1024.0), 0, 'f', 2);
}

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

enum class ReadStatus { Complete, EndOfStream, Error };

// Use the file descriptor directly rather than std::cin. The latter may buffer
// bytes belonging to the next frame, which would make poll() on stdin miss data
// already held in the C++ stream buffer.
ReadStatus readExact(void *destination, std::size_t length)
{
    auto *bytes = static_cast<char *>(destination);
    std::size_t offset = 0;
    while (offset < length) {
        const ssize_t count = ::read(STDIN_FILENO, bytes + offset, length - offset);
        if (count > 0) {
            offset += static_cast<std::size_t>(count);
            continue;
        }
        if (count == 0) {
            return offset == 0 ? ReadStatus::EndOfStream : ReadStatus::Error;
        }
        if (errno == EINTR) {
            continue;
        }
        return ReadStatus::Error;
    }
    return ReadStatus::Complete;
}

bool writeAll(int descriptor, const char *data, std::size_t length)
{
    std::size_t offset = 0;
    while (offset < length) {
        const ssize_t count = ::write(descriptor, data + offset, length - offset);
        if (count > 0) {
            offset += static_cast<std::size_t>(count);
            continue;
        }
        if (count < 0 && errno == EINTR) {
            continue;
        }
        return false;
    }
    return true;
}

bool waitForInput(double *waitMs)
{
    QElapsedTimer waitTimer;
    waitTimer.start();
    pollfd input{};
    input.fd = STDIN_FILENO;
    input.events = POLLIN;

    int result = 0;
    do {
        result = ::poll(&input, 1, -1);
    } while (result < 0 && errno == EINTR);

    *waitMs = waitTimer.nsecsElapsed() / 1000000.0;
    if (result < 0 || (input.revents & POLLNVAL) != 0) {
        return false;
    }
    // POLLHUP may accompany the final readable bytes. Let readExact() decide
    // whether this is a clean EOF or a truncated frame.
    return result > 0 && (input.revents & (POLLIN | POLLHUP | POLLERR)) != 0;
}

bool writeFrame(const QJsonObject &object)
{
    const QByteArray payload = QJsonDocument(object).toJson(QJsonDocument::Compact);
    if (static_cast<quint64>(payload.size()) > MaxMessageBytes) {
        return false;
    }
    const quint32 length = qToLittleEndian(static_cast<quint32>(payload.size()));
    std::array<char, sizeof(length)> header{};
    std::memcpy(header.data(), &length, sizeof(length));
    return writeAll(STDOUT_FILENO, header.data(), header.size())
        && writeAll(STDOUT_FILENO, payload.constData(), static_cast<std::size_t>(payload.size()));
}

void notifyPlasma()
{
    QDBusMessage signal = QDBusMessage::createSignal(
        QString::fromLatin1(BusPath), QString::fromLatin1(BusInterface), QStringLiteral("EventsChanged"));
    if (!QDBusConnection::sessionBus().send(signal)) {
        std::cerr << "Thunderbird Plasma Calendar: could not send initial EventsChanged signal\n";
    }
    QCoreApplication::processEvents();
}

// Tells the Plasma provider that the cache moved from previousRevision to
// revision. No event content is sent: the provider reads what changed from the
// journal (or, after a snapshot rewrite, from the snapshot), so titles,
// descriptions and locations never cross the session bus. staleCalendarIds is
// the sorted list of stale calendars after this revision, because a calendar can
// become stale or healthy without any event changing.
void notifyRevision(const QString &previousRevision, const QString &revision, const QJsonArray &staleCalendarIds)
{
    const QJsonObject envelope{
        {QStringLiteral("previousRevision"), previousRevision},
        {QStringLiteral("revision"), revision},
        {QStringLiteral("staleCalendarIds"), staleCalendarIds},
    };
    QDBusMessage signal = QDBusMessage::createSignal(
        QString::fromLatin1(BusPath), QString::fromLatin1(BusInterface), QStringLiteral("EventsRevision"));
    signal << QString::fromUtf8(QJsonDocument(envelope).toJson(QJsonDocument::Compact));
    if (!QDBusConnection::sessionBus().send(signal)) {
        std::cerr << "Thunderbird Plasma Calendar: could not send EventsRevision D-Bus signal\n";
    }
    QCoreApplication::processEvents();
}

// Full digest of snapshot content, used to anchor a new revision chain and
// verify compacted snapshots. Volatile range/generation data and revision
// metadata are excluded by the shared helper; QJsonObject serialisation is deterministic.
QByteArray contentDigest(QJsonObject snapshot)
{
    return ThunderbirdCalendar::snapshotContentDigest(std::move(snapshot));
}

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

struct IndexedEvent {
    QString calendarId;
    QJsonObject event;
};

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

QByteArray lastWrittenRevision;
QJsonObject cachedSnapshot;
bool hasCachedSnapshot = false;

qint64 journalRecordCount = 0;
qint64 journalBytes = 0;
bool journalReady = false;

constexpr qint64 CompactJournalAfterRecords = 128;
constexpr qint64 CompactJournalAfterBytes = 1024 * 1024;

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

// Whether the files that hold the cached state are still on disk. Something
// else (a user clearing ~/.cache, for instance) can delete them while the host
// runs, and a record appended to a journal whose snapshot is gone is lost.
bool cacheFilesIntact(const QString &cachePath, const QString &journalPath)
{
    return QFile::exists(cachePath) && (!journalReady || QFile::exists(journalPath));
}

// Whether the extension says that it no longer exports this event at all:
// cancelled or declined ones are hidden, or tasks, or tasks of one sort, have
// been switched off.
bool isExcluded(const QJsonObject &event, const QJsonObject &exportOptions)
{
    const auto exported = [&exportOptions](const char *key) {
        return exportOptions.value(QLatin1String(key)).toBool(true);
    };
    if ((!exported("cancelled") && event.value(QStringLiteral("cancelled")).toBool())
        || (!exported("declined") && event.value(QStringLiteral("declined")).toBool())) {
        return true;
    }
    if (event.value(QStringLiteral("kind")).toString() != QStringLiteral("todo")) {
        return false;
    }
    return !exported("tasks")
        || (!exported("undatedTasks") && event.value(QStringLiteral("undated")).toBool())
        || (!exported("completedTasks") && event.value(QStringLiteral("completed")).toBool());
}

// Shortens text to a limit, the way truncate() in the extension does. Zero
// means no limit.
QString truncated(const QString &text, int maxChars)
{
    if (maxChars <= 0 || text.size() <= maxChars) {
        return text;
    }
    QString cut = text.left(maxChars - 1);
    if (!cut.isEmpty() && cut.back().isHighSurrogate()) {
        cut.chop(1);
    }
    while (!cut.isEmpty() && cut.back().isSpace()) {
        cut.chop(1);
    }
    return cut + QChar(0x2026);
}

// Removes the fields that the extension says it no longer exports, and applies
// its length limits to the others.
QJsonObject withFieldOptions(QJsonObject event, const QJsonObject &exportOptions)
{
    const auto apply = [&](const char *option, const char *limit, const QString &field) {
        if (!event.contains(field)) {
            return;
        }
        if (!exportOptions.value(QLatin1String(option)).toBool(true)) {
            event.insert(field, QString());
        } else {
            event.insert(field, truncated(event.value(field).toString(), exportOptions.value(QLatin1String(limit)).toInt()));
        }
    };
    apply("descriptions", "maxDescriptionChars", QStringLiteral("description"));
    apply("locations", "maxLocationChars", QStringLiteral("location"));
    return event;
}

// Applies the current export options to events that may predate them: ones the
// host already knows. Direct changes prepared before a setting was switched off
// are treated the same way in acceptEventChanges().
QJsonArray withExportOptions(const QJsonArray &events, const QJsonObject &exportOptions)
{
    QJsonArray result;
    for (const QJsonValue &value : events) {
        const QJsonObject event = value.toObject();
        if (!isExcluded(event, exportOptions)) {
            result.append(withFieldOptions(event, exportOptions));
        }
    }
    return result;
}

// A calendar reported as stale with no events (for example a provider that was
// still loading, or failed before anything could be read) must not erase events
// that are already known. Keep the cached events for such a calendar; it stays
// marked stale. A calendar that is missing from the snapshot altogether has
// been removed and is not preserved.
QJsonObject preserveStaleCalendarEvents(const QJsonObject &incoming, const QJsonObject *cached)
{
    if (!cached) {
        return incoming;
    }
    QHash<QString, QJsonArray> cachedEvents;
    const QJsonArray cachedCalendars = cached->value(QStringLiteral("calendars")).toArray();
    for (const QJsonValue &value : cachedCalendars) {
        const QJsonObject calendar = value.toObject();
        const QJsonArray events = calendar.value(QStringLiteral("events")).toArray();
        if (!events.isEmpty()) {
            cachedEvents.insert(calendar.value(QStringLiteral("id")).toString(), events);
        }
    }
    if (cachedEvents.isEmpty()) {
        return incoming;
    }

    QJsonArray calendars = incoming.value(QStringLiteral("calendars")).toArray();
    bool preserved = false;
    for (qsizetype index = 0; index < calendars.size(); ++index) {
        QJsonObject calendar = calendars.at(index).toObject();
        if (!isStaleCalendar(calendar) || !calendar.value(QStringLiteral("events")).toArray().isEmpty()) {
            continue;
        }
        const auto known = cachedEvents.constFind(calendar.value(QStringLiteral("id")).toString());
        if (known == cachedEvents.constEnd()) {
            continue;
        }
        calendar.insert(QStringLiteral("events"),
                        withExportOptions(known.value(), incoming.value(QStringLiteral("exportOptions")).toObject()));
        calendars.replace(index, calendar);
        preserved = true;
    }
    if (!preserved) {
        return incoming;
    }
    QJsonObject merged = incoming;
    merged.insert(QStringLiteral("calendars"), calendars);
    return merged;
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

QJsonObject makeResponse(bool ok,
                         const QString &error,
                         const QString &errorCode,
                         const QJsonValue &requestId,
                         const HostTimings *timings,
                         bool includeTimings)
{
    QJsonObject response{
        {QStringLiteral("ok"), ok},
        {QStringLiteral("error"), error},
    };
    if (!errorCode.isEmpty()) {
        response.insert(QStringLiteral("code"), errorCode);
    }
    if (!requestId.isUndefined() && !requestId.isNull()) {
        response.insert(QStringLiteral("requestId"), requestId);
    }
    if (ok && timings && timings->eventDeltaCount > 0) {
        response.insert(QStringLiteral("appliedChanges"), static_cast<double>(timings->eventDeltaCount));
    }
    if (ok && timings && !timings->revision.isEmpty()) {
        response.insert(QStringLiteral("revision"), timings->revision);
    }
    if (includeTimings && timings) {
        response.insert(QStringLiteral("hostTimingsMs"), timings->toJson());
    }
    return response;
}
}

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    QCoreApplication::setApplicationName(QStringLiteral("thunderbird-calendar-native-host"));

    // Enforce one active Thunderbird integration per Unix user, even when
    // different profiles or native/Flatpak builds use different cache roots.
    // XDG_RUNTIME_DIR is per-user and normally shared by every desktop app.
    QString lockDirectory;
    QString profileLockSetupError;
    const auto lockDirectoryPermissions = QFileDevice::ReadOwner
        | QFileDevice::WriteOwner | QFileDevice::ExeOwner;
    QString lastLockDirectoryError;
    for (const QString &candidate : profileLockDirectoryCandidates()) {
        if (!QDir().mkpath(candidate)) {
            lastLockDirectoryError = QStringLiteral("could not create '%1'").arg(candidate);
            continue;
        }
        if (!QFile::setPermissions(candidate, lockDirectoryPermissions)) {
            lastLockDirectoryError = QStringLiteral("could not restrict permissions on '%1'").arg(candidate);
            continue;
        }
        lockDirectory = candidate;
        break;
    }
    if (lockDirectory.isEmpty()) {
        profileLockSetupError = QStringLiteral("could not create a private per-user native-host lock directory: %1")
            .arg(lastLockDirectoryError);
        // Keep the lock path non-empty; all requests will receive the explicit
        // PROFILE_LOCK_ERROR above without attempting to use this fallback.
        lockDirectory = cacheDirectory();
    }
    QLockFile profileLock(lockDirectory + QStringLiteral("/native-host.lock"));
    profileLock.setStaleLockTime(0); // rely on the owning PID, not an age heuristic
    if (profileLockSetupError.isEmpty()) {
        profileLock.tryLock(0);
    }

    while (true) {
        // Time waiting for Thunderbird separately. This interval is idle time
        // between requests, not part of the current request's processing time.
        double messageWaitMs = 0.0;
        if (!waitForInput(&messageWaitMs)) {
            std::cerr << "Thunderbird Plasma Calendar: error waiting for native-messaging input\n";
            return 2;
        }

        // Start the per-message timer only after poll() reports readable input.
        // It includes reading the frame header and complete payload, unlike the
        // old timer which also included arbitrary idle time between messages.
        QElapsedTimer messageTimer;
        messageTimer.start();
        QElapsedTimer frameTimer;
        frameTimer.start();

        std::array<unsigned char, sizeof(quint32)> header{};
        const ReadStatus headerStatus = readExact(header.data(), header.size());
        if (headerStatus == ReadStatus::EndOfStream) {
            return 0;
        }
        if (headerStatus != ReadStatus::Complete) {
            std::cerr << "Thunderbird Plasma Calendar: incomplete native-messaging frame header\n";
            return 2;
        }

        quint32 length = 0;
        std::memcpy(&length, header.data(), sizeof(length));
        length = qFromLittleEndian(length);
        if (length == 0) {
            std::cerr << "Thunderbird Plasma Calendar: invalid native-messaging frame size (zero bytes)\n";
            return 2;
        }
        if (length > MaxMessageBytes) {
            // Drain the frame so that the protocol remains synchronised, then return
            // a structured error. The extension normally catches this before send.
            std::array<char, 64 * 1024> scratch{};
            quint32 remaining = length;
            while (remaining > 0) {
                const auto chunk = static_cast<std::size_t>(std::min(remaining, static_cast<quint32>(scratch.size())));
                if (readExact(scratch.data(), chunk) != ReadStatus::Complete) {
                    std::cerr << "Thunderbird Plasma Calendar: incomplete oversized native-messaging frame payload\n";
                    return 2;
                }
                remaining -= static_cast<quint32>(chunk);
            }

            const QString error = QStringLiteral(
                "Native messaging payload is too large: received %1 (%2 bytes); the host limit is %3 (%4 bytes). "
                "Reduce the look-back/look-ahead range, disable description/location export, or enable text truncation.")
                .arg(formatMiB(length))
                .arg(length)
                .arg(formatMiB(MaxMessageBytes))
                .arg(MaxMessageBytes);
            QJsonObject response{
                {QStringLiteral("ok"), false},
                {QStringLiteral("code"), QStringLiteral("NATIVE_MESSAGE_TOO_LARGE")},
                {QStringLiteral("error"), error},
                {QStringLiteral("payloadBytes"), static_cast<double>(length)},
                {QStringLiteral("maxBytes"), static_cast<double>(MaxMessageBytes)},
            };
            if (!writeFrame(response)) {
                std::cerr << "Thunderbird Plasma Calendar: could not return oversized-message error to extension\n";
                return 3;
            }
            // The extension reports this actionable size error even when debug
            // logging is disabled, so do not emit optional phase timings here.
            continue;
        }

        QByteArray payload(static_cast<qsizetype>(length), Qt::Uninitialized);
        if (readExact(payload.data(), static_cast<std::size_t>(length)) != ReadStatus::Complete) {
            std::cerr << "Thunderbird Plasma Calendar: incomplete native-messaging frame payload\n";
            return 2;
        }
        const double frameReadMs = frameTimer.nsecsElapsed() / 1000000.0;

        QElapsedTimer processingTimer;
        processingTimer.start();
        HostTimings timings;
        timings.messageWaitMs = messageWaitMs;
        timings.frameReadMs = frameReadMs;

        QElapsedTimer parseTimer;
        parseTimer.start();
        QJsonParseError parseError{};
        const QJsonDocument document = QJsonDocument::fromJson(payload, &parseError);
        timings.jsonParseMs = parseTimer.nsecsElapsed() / 1000000.0;
        if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
            QJsonObject response = makeResponse(
                false, QStringLiteral("invalid JSON object: %1").arg(parseError.errorString()),
                QStringLiteral("INVALID_JSON"), QJsonValue(), &timings, false);
            QElapsedTimer responseWriteTimer;
            responseWriteTimer.start();
            if (!writeFrame(response)) {
                return 3;
            }
            continue;
        }

        const QJsonObject request = document.object();
        const bool includeTimings = request.value(QStringLiteral("debugLogs")).toBool(false);
        const QJsonValue requestId = request.value(QStringLiteral("requestId"));
        const bool hasRequestId = requestId.isString() && !requestId.toString().isEmpty();
        QString error;
        QString errorCode;
        const QString messageType = request.value(QStringLiteral("type")).toString();
        timings.messageType = messageType;

        bool ok = false;
        if (!hasRequestId) {
            // The extension matches every response to its request by this ID.
            errorCode = QStringLiteral("INVALID_REQUEST");
            error = QStringLiteral("every request needs a non-empty string requestId");
        } else if (!profileLockSetupError.isEmpty()) {
            errorCode = QStringLiteral("PROFILE_LOCK_ERROR");
            error = profileLockSetupError;
        } else if (!profileLock.isLocked() && !profileLock.tryLock(0)) {
            if (profileLock.error() == QLockFile::LockFailedError) {
                qint64 ownerPid = 0;
                QString ownerHost;
                QString ownerApp;
                profileLock.getLockInfo(&ownerPid, &ownerHost, &ownerApp);
                errorCode = QStringLiteral("ACTIVE_PROFILE_LOCKED");
                error = QStringLiteral("another Thunderbird profile is already using the shared calendar cache");
                if (ownerPid > 0) {
                    error += QStringLiteral(" (lock owner PID %1").arg(ownerPid);
                    if (!ownerApp.isEmpty()) {
                        error += QStringLiteral(", %1").arg(ownerApp);
                    }
                    if (!ownerHost.isEmpty()) {
                        error += QStringLiteral(", host %1").arg(ownerHost);
                    }
                    error += QLatin1Char(')');
                }
            } else {
                errorCode = QStringLiteral("PROFILE_LOCK_ERROR");
                error = QStringLiteral("could not acquire the single-profile lock: %1")
                    .arg(static_cast<int>(profileLock.error()));
            }
        } else if (messageType == QStringLiteral("snapshot")) {
            ok = acceptSnapshot(request, &error, &errorCode, &timings);
        } else if (messageType == QStringLiteral("eventChanges")) {
            ok = acceptEventChanges(request, &error, &errorCode, &timings);
        } else {
            errorCode = QStringLiteral("INVALID_MESSAGE_TYPE");
            error = QStringLiteral("supported message types are snapshot and eventChanges");
        }
        timings.hostProcessingMs = processingTimer.nsecsElapsed() / 1000000.0;
        QJsonObject response = makeResponse(ok, error, errorCode, requestId, &timings, includeTimings);

        QElapsedTimer responseWriteTimer;
        responseWriteTimer.start();
        const bool responseWritten = writeFrame(response);
        const double responseWriteMs = responseWriteTimer.nsecsElapsed() / 1000000.0;
        const double totalMessageMs = messageTimer.nsecsElapsed() / 1000000.0;
        if (includeTimings) {
            // The total is emitted on stderr because it includes writing the
            // response; that duration cannot be embedded in the response itself.
            std::cerr << "Thunderbird Plasma Calendar: native-host message timing (ms): "
                      << "wait before message " << messageWaitMs
                      << ", frame read " << frameReadMs
                      << ", host processing " << timings.hostProcessingMs
                      << ", response frame write " << responseWriteMs
                      << ", total message handling " << totalMessageMs << "\n";
        }
        if (!responseWritten) {
            std::cerr << "Thunderbird Plasma Calendar: could not write native-host response\n";
            return 3;
        }
    }
}
