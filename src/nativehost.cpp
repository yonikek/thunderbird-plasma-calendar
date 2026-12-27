/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Minimal Mozilla native-messaging host for the Thunderbird / Plasma bridge.
 * It accepts full snapshots and item-level calendar changes only; it cannot
 * execute commands or choose file paths. Direct event changes are appended to a
 * checksummed journal and fsync'd before D-Bus delivery. The complete recovery
 * snapshot is atomically compacted periodically, keeping routine updates small.
 */

#include "cachecommon.h"
#include "host/framing.h"
#include "host/hosttimings.h"
#include "host/requests.h"

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileDevice>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLockFile>
#include <QStringList>
#include <QStandardPaths>
#include <QtEndian>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <iostream>
#include <poll.h>

using namespace ThunderbirdCalendar;
using namespace ThunderbirdCalendar::Host;

namespace
{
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
