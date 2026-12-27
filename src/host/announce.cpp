/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "announce.h"

#include "../cachecommon.h"
#include "../calendarvisibility.h"

#include <QCoreApplication>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QString>

#include <iostream>

namespace ThunderbirdCalendar::Host
{

void notifyPlasma()
{
    QDBusMessage signal = QDBusMessage::createSignal(
        QString::fromLatin1(BusPath), QString::fromLatin1(BusInterface), QStringLiteral("EventsChanged"));
    if (!QDBusConnection::sessionBus().send(signal)) {
        std::cerr << "Thunderbird Plasma Calendar: could not send initial EventsChanged signal\n";
    }
    QCoreApplication::processEvents();
}

void notifyRevision(const QString &previousRevision, const QString &revision, const QJsonArray &staleCalendarIds)
{
    const QJsonObject envelope{
        {QStringLiteral("previousRevision"), previousRevision},
        {QStringLiteral("revision"), revision},
        {QStringLiteral("staleCalendarIds"), staleCalendarIds},
    };
    QDBusMessage signal = QDBusMessage::createSignal(
        QString::fromLatin1(BusPath), QString::fromLatin1(BusInterface), QStringLiteral("EventsRevision"));
    signal << QString::fromUtf8(QJsonDocument(envelope).toJson(QJsonDocument::Compact));
    if (!QDBusConnection::sessionBus().send(signal)) {
        std::cerr << "Thunderbird Plasma Calendar: could not send EventsRevision D-Bus signal\n";
    }
    QCoreApplication::processEvents();
}

}
