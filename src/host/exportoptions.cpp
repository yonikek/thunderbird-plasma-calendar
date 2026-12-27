/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "exportoptions.h"

#include "requests.h"
#include "../calendarvisibility.h"

#include <QChar>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QJsonValue>
#include <QString>

namespace ThunderbirdCalendar::Host
{

bool isExcluded(const QJsonObject &event, const QJsonObject &exportOptions)
{
    if (event.value(QStringLiteral("kind")).toString() != QStringLiteral("todo")) {
        return false;
    }
    const auto exported = [&exportOptions](const char *key) {
        return exportOptions.value(QLatin1String(key)).toBool(true);
    };
    return !exported("tasks")
        || (!exported("undatedTasks") && event.value(QStringLiteral("undated")).toBool())
        || (!exported("completedTasks") && event.value(QStringLiteral("completed")).toBool());
}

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

namespace
{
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
}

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

}
