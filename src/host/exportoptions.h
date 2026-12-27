/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include <QJsonObject>
#include <QString>

// Applying the extension's export options to events the host already has.
namespace ThunderbirdCalendar::Host
{

// Whether the extension says that it no longer exports this event at all: tasks,
// or tasks of one sort, have been switched off.
bool isExcluded(const QJsonObject &event, const QJsonObject &exportOptions);

// Shortens text to a limit, the way truncate() in the extension does. Zero
// means no limit.
QString truncated(const QString &text, int maxChars);

// Removes the fields that the extension says it no longer exports, and applies
// its length limits to the others.
QJsonObject withFieldOptions(QJsonObject event, const QJsonObject &exportOptions);

// A calendar reported as stale with no events (for example a provider that was
// still loading, or failed before anything could be read) must not erase events
// that are already known. Keep the cached events for such a calendar; it stays
// marked stale. A calendar that is missing from the snapshot altogether has
// been removed and is not preserved.
QJsonObject preserveStaleCalendarEvents(const QJsonObject &incoming, const QJsonObject *cached);

}
