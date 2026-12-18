/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include <QJsonArray>
#include <QJsonObject>
#include <QJsonValue>
#include <QSet>
#include <QString>
#include <QStringList>

#include <algorithm>
#include <utility>

inline bool isStaleCalendar(const QJsonObject &calendar)
{
    return calendar.value(QStringLiteral("stale")).toBool(false)
        || calendar.value(QStringLiteral("status")).toString() == QStringLiteral("stale");
}

inline bool shouldShowCalendarEvents(const QJsonObject &calendar, bool showStaleEvents)
{
    return showStaleEvents || !isStaleCalendar(calendar);
}

inline bool calendarViewConfigurationChanged(
    const QSet<QString> &oldSelected,
    bool oldHasExplicitSelection,
    const QSet<QString> &oldStaleIds,
    bool oldShowStaleEvents,
    const QSet<QString> &newSelected,
    bool newHasExplicitSelection,
    const QSet<QString> &newStaleIds,
    bool newShowStaleEvents)
{
    return oldSelected != newSelected
        || oldHasExplicitSelection != newHasExplicitSelection
        || oldStaleIds != newStaleIds
        || oldShowStaleEvents != newShowStaleEvents;
}

// Ids of the calendars in a snapshot's "calendars" array that are stale.
inline QSet<QString> staleCalendarIds(const QJsonArray &calendars)
{
    QSet<QString> result;
    for (const QJsonValue &value : calendars) {
        const QJsonObject calendar = value.toObject();
        const QString id = calendar.value(QStringLiteral("id")).toString();
        if (!id.isEmpty() && isStaleCalendar(calendar)) {
            result.insert(id);
        }
    }
    return result;
}

// The same ids, sorted, as carried by every revision announcement so that the
// plugin learns about stale-state changes even when no event changed.
inline QJsonArray staleCalendarIdArray(const QJsonArray &calendars)
{
    QStringList ids = staleCalendarIds(calendars).values();
    std::sort(ids.begin(), ids.end());
    QJsonArray result;
    for (const QString &id : std::as_const(ids)) {
        result.append(id);
    }
    return result;
}

// Reads the "staleCalendarIds" member of a revision announcement. Returns false
// if it is missing or malformed.
inline bool staleCalendarIdsFromEnvelope(const QJsonObject &envelope, QSet<QString> *ids)
{
    const QJsonValue value = envelope.value(QStringLiteral("staleCalendarIds"));
    if (!value.isArray()) {
        return false;
    }
    QSet<QString> result;
    const QJsonArray array = value.toArray();
    for (const QJsonValue &item : array) {
        if (!item.isString() || item.toString().isEmpty()) {
            return false;
        }
        result.insert(item.toString());
    }
    *ids = result;
    return true;
}
