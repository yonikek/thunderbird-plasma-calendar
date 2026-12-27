/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "eventconversion.h"

#include "../cachecommon.h"
#include "../calendarvisibility.h"
#include "../calendartimeutils.h"

#include <QDate>
#include <QDateTime>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QJsonValue>
#include <QMultiHash>
#include <QSet>
#include <QString>
#include <QTime>

#include <algorithm>

namespace ThunderbirdCalendar::Provider
{

quint64 eventFingerprint(const CalendarEvents::EventData &event)
{
    return static_cast<quint64>(qHashMulti(
        size_t{0x9e3779b9},
        event.uid(),
        event.title(),
        event.description(),
        event.startDateTime().toMSecsSinceEpoch(),
        event.endDateTime().toMSecsSinceEpoch(),
        static_cast<int>(event.isAllDay()),
        event.eventColor()));
}

QHash<QString, quint64> eventHashes(const QMultiHash<QDate, CalendarEvents::EventData> &events)
{
    QHash<QString, quint64> result;
    result.reserve(events.size());
    for (auto it = events.cbegin(); it != events.cend(); ++it) {
        result.insert(it.value().uid(), eventFingerprint(it.value()));
    }
    return result;
}

namespace
{
// iCalendar DTEND is exclusive for DATE values. A timed event ending exactly
// at midnight likewise does not occupy the following calendar day.
QDate lastDayOf(const QDateTime &start, const QDateTime &end, bool allDay)
{
    QDate last = end.date();
    if (end > start && (allDay || end.time() == QTime(0, 0))) {
        last = last.addDays(-1);
    }
    return last < start.date() ? start.date() : last;
}
}

bool eventOverlapsRange(const QDateTime &start, const QDateTime &end, bool allDay,
                        const QDate &rangeStart, const QDate &rangeEnd)
{
    if (!start.isValid() || !end.isValid() || !rangeStart.isValid() || !rangeEnd.isValid()) {
        return false;
    }
    const QDate first = start.date();
    const QDate last = lastDayOf(start, end, allDay);
    return last >= rangeStart && first <= rangeEnd;
}

namespace
{
// The UID names the dates the event is published under. Plasma's model can
// update or remove the entries of a UID but cannot add dates to it, so an event
// whose dates change must get a new UID: it is then removed and added again.
// This also means a queued removal of the old dates can never remove the newly
// inserted event.
QString plasmaEventUid(const QString &sourceUid, const EventDays &days, bool multiDayEveryDay)
{
    QString uid = QStringLiteral("thunderbird-calendar:")
        + QString::number(sourceUid.size())
        + QLatin1Char(':') + sourceUid
        + QLatin1Char(':') + days.first.toString(Qt::ISODate);
    if (multiDayEveryDay && days.last != days.first) {
        uid += QLatin1Char(':') + days.last.toString(Qt::ISODate);
    }
    return uid;
}
}

bool toEventData(const QJsonObject &source, const QString &calendarColor, bool multiDayEveryDay,
                 CalendarEvents::EventData *event, EventDays *days)
{
    const bool allDay = source.value(QStringLiteral("allDay")).toBool(false);
    const QDateTime start = ThunderbirdCalendar::parseDateTime(
        source.value(QStringLiteral("start")).toString(), allDay,
        source.value(QStringLiteral("startFloating")).toBool(false));
    const QDateTime end = ThunderbirdCalendar::parseDateTime(
        source.value(QStringLiteral("end")).toString(), allDay,
        source.value(QStringLiteral("endFloating")).toBool(false));
    if (!start.isValid() || !end.isValid()) {
        return false;
    }

    *days = {start.date(), lastDayOf(start, end, allDay)};

    const QString sourceUid = source.value(QStringLiteral("uid")).toString();
    if (sourceUid.isEmpty()) {
        return false;
    }
    event->setUid(plasmaEventUid(sourceUid, *days, multiDayEveryDay));
    event->setTitle(source.value(QStringLiteral("title")).toString());
    event->setDescription(source.value(QStringLiteral("description")).toString());
    event->setStartDateTime(start);
    event->setEndDateTime(end);
    // Plasma's EventData documentation says isAllDay is for single-day events,
    // which is kept to when a multi-day event is entered once. Entered under
    // every date, it is all day on each of them; without the flag the agenda
    // would show midnight as its time on the first and last day.
    event->setIsAllDay(allDay && (multiDayEveryDay || days->first == days->last));
    event->setEventColor(source.value(QStringLiteral("color")).toString(calendarColor));
    const QString type = source.value(QStringLiteral("kind")).toString();
    event->setEventType(type == QStringLiteral("todo")
                            ? CalendarEvents::EventData::Todo
                            : CalendarEvents::EventData::Event);
    return true;
}

void insertUnderDays(QMultiHash<QDate, CalendarEvents::EventData> *events,
                     const CalendarEvents::EventData &event, const EventDays &days,
                     const QDate &rangeStart, const QDate &rangeEnd, bool multiDayEveryDay)
{
    if (!multiDayEveryDay) {
        events->insert(days.first, event);
        return;
    }
    const QDate last = std::min(days.last, rangeEnd);
    for (QDate day = std::max(days.first, rangeStart); day <= last; day = day.addDays(1)) {
        events->insert(day, event);
    }
}

QMultiHash<QDate, CalendarEvents::EventData> eventsForCalendars(
    const QJsonArray &calendars,
    const QSet<QString> &selected,
    const QDate &rangeStart,
    const QDate &rangeEnd,
    bool multiDayEveryDay,
    const QSet<QString> *onlyCalendarIds,
    bool showStale)
{
    QMultiHash<QDate, CalendarEvents::EventData> result;
    for (const QJsonValue &calendarValue : calendars) {
        const QJsonObject calendar = calendarValue.toObject();
        const QString calendarId = calendar.value(QStringLiteral("id")).toString();
        if (!selected.contains(calendarId)
            || (onlyCalendarIds && !onlyCalendarIds->contains(calendarId))
            || !shouldShowCalendarEvents(calendar, showStale)) {
            continue;
        }
        const QString calendarColor = calendar.value(QStringLiteral("color")).toString();
        const QJsonArray events = calendar.value(QStringLiteral("events")).toArray();
        for (const QJsonValue &eventValue : events) {
            CalendarEvents::EventData event;
            EventDays days;
            const QJsonObject source = eventValue.toObject();
            if (!toEventData(source, calendarColor, multiDayEveryDay, &event, &days)
                || !eventOverlapsRange(event.startDateTime(), event.endDateTime(),
                                       source.value(QStringLiteral("allDay")).toBool(false),
                                       rangeStart, rangeEnd)) {
                continue;
            }
            insertUnderDays(&result, event, days, rangeStart, rangeEnd, multiDayEveryDay);
        }
    }
    return result;
}

}
