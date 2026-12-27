/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include "hosttimings.h"

#include <QJsonObject>
#include <QString>

// Accepting snapshots and direct event changes into the cache.
namespace ThunderbirdCalendar::Host
{

bool validateSnapshot(const QJsonObject &snapshot, QString *why);

struct IndexedEvent {
    QString calendarId;
    QJsonObject event;
};

bool acceptSnapshot(const QJsonObject &message,
                    QString *error,
                    QString *errorCode,
                    HostTimings *timings);

bool acceptEventChanges(const QJsonObject &message,
                        QString *error,
                        QString *errorCode,
                        HostTimings *timings);

}
