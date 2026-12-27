/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include <CalendarEvents/CalendarEventsPlugin>

#include <QDate>
#include <QDateTime>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QMultiHash>
#include <QSet>
#include <QString>

// Turning the cached JSON events into Plasma's EventData.
namespace ThunderbirdCalendar::Provider
{

// A fingerprint of everything about an event that Plasma shows. It only has to
// tell, within one process, whether the event Plasma holds differs from the
// one in the cache, so a 64-bit hash of the fields suffices: two different
// events of one calendar view colliding is as unlikely as 1 in 10^11. The kind
// of item (event or task) is not part of it: it cannot change under a UID.
quint64 eventFingerprint(const CalendarEvents::EventData &event);

// The UID and fingerprint of every event of a view. A multi-day event can be in
// the view under several dates, with the same UID and content under each.
QHash<QString, quint64> eventHashes(const QMultiHash<QDate, CalendarEvents::EventData> &events);

bool eventOverlapsRange(const QDateTime &start, const QDateTime &end, bool allDay,
                        const QDate &rangeStart, const QDate &rangeEnd);

// The first and last calendar day an event occupies.
struct EventDays {
    QDate first;
    QDate last;
};

bool toEventData(const QJsonObject &source, const QString &calendarColor, bool multiDayEveryDay,
                 CalendarEvents::EventData *event, EventDays *days);

// Enters an event under its dates. The documentation of
// CalendarEventsPlugin::dataReady() asks for a multi-day event to be inserted
// once, under its start date, but Plasma's DaysModel does not carry it over to
// the following days: it stores an event only under the date it is keyed by,
// and only if that date is visible. Plasma's holiday provider and KDE PIM's
// therefore insert it under every date, which is the default here too.
void insertUnderDays(QMultiHash<QDate, CalendarEvents::EventData> *events,
                     const CalendarEvents::EventData &event, const EventDays &days,
                     const QDate &rangeStart, const QDate &rangeEnd, bool multiDayEveryDay);

QMultiHash<QDate, CalendarEvents::EventData> eventsForCalendars(
    const QJsonArray &calendars,
    const QSet<QString> &selected,
    const QDate &rangeStart,
    const QDate &rangeEnd,
    bool multiDayEveryDay,
    const QSet<QString> *onlyCalendarIds = nullptr,
    bool showStale = true);

}
