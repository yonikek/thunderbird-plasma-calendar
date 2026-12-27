/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include <QJsonArray>
#include <QJsonObject>
#include <QSet>
#include <QString>

// Reading the snapshot and journal that the native host writes.
namespace ThunderbirdCalendar::Provider
{

QString cacheFingerprint();

// A selection saved in the settings applies as saved. Without one, every
// calendar of the snapshot is selected. Pure, so a worker thread can run it.
QSet<QString> selectionFor(bool hasExplicitSelection, const QSet<QString> &configured,
                           const QJsonArray &calendars);

QJsonObject readSnapshot(QString *error = nullptr);

// readSnapshot() only returns snapshots that carry their revision.
QString revisionForSnapshot(const QJsonObject &snapshot);

}
