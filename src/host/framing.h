/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include "hosttimings.h"

#include <QJsonObject>
#include <QJsonValue>
#include <QString>
#include <QtGlobal>

#include <cstddef>
#include <poll.h>

// Native-messaging frames on standard input and output, and the response to a request.
namespace ThunderbirdCalendar::Host
{

inline constexpr quint32 MaxMessageBytes = 32U * 1024U * 1024U;

QString formatMiB(quint32 bytes);

enum class ReadStatus { Complete, EndOfStream, Error };

// Use the file descriptor directly rather than std::cin. The latter may buffer
// bytes belonging to the next frame, which would make poll() on stdin miss data
// already held in the C++ stream buffer.
ReadStatus readExact(void *destination, std::size_t length);

bool writeAll(int descriptor, const char *data, std::size_t length);

bool waitForInput(double *waitMs);

bool writeFrame(const QJsonObject &object);

QJsonObject makeResponse(bool ok,
                         const QString &error,
                         const QString &errorCode,
                         const QJsonValue &requestId,
                         const HostTimings *timings,
                         bool includeTimings);

}
