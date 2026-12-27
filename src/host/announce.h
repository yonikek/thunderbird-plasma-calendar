/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include "../calendarvisibility.h"

#include <QJsonArray>
#include <QString>

// D-Bus announcements to the Plasma provider.
namespace ThunderbirdCalendar::Host
{

void notifyPlasma();

// Tells the Plasma provider that the cache moved from previousRevision to
// revision. No event content is sent: the provider reads what changed from the
// journal (or, after a snapshot rewrite, from the snapshot), so titles,
// descriptions and locations never cross the session bus. staleCalendarIds is
// the sorted list of stale calendars after this revision, because a calendar can
// become stale or healthy without any event changing.
void notifyRevision(const QString &previousRevision, const QString &revision, const QJsonArray &staleCalendarIds);

}
