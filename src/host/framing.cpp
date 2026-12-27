/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "framing.h"

#include "exportoptions.h"
#include "hosttimings.h"

#include <QByteArray>
#include <QElapsedTimer>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QString>
#include <QtEndian>
#include <QtGlobal>

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstring>
#include <poll.h>
#include <unistd.h>

namespace ThunderbirdCalendar::Host
{

QString formatMiB(quint32 bytes)
{
    return QStringLiteral("%1 MiB").arg(static_cast<double>(bytes) / (1024.0 * 1024.0), 0, 'f', 2);
}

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
