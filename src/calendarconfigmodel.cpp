/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "calendarconfigmodel.h"

#include "cachecommon.h"

#include <KConfigGroup>
#include <KSharedConfig>

#include <QDBusConnection>
#include <QDBusMessage>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QStandardPaths>

#include <utility>

namespace
{
void notifyConfigurationChanged()
{
    QDBusConnection::sessionBus().send(QDBusMessage::createSignal(
        QString::fromLatin1(ThunderbirdCalendar::BusPath), QString::fromLatin1(ThunderbirdCalendar::BusInterface),
        QStringLiteral("ConfigurationChanged")));
}
}

CalendarConfigModel::CalendarConfigModel(QObject *parent)
    : QAbstractListModel(parent)
{
    reload();
}

int CalendarConfigModel::rowCount(const QModelIndex &parent) const
{
    return parent.isValid() ? 0 : m_calendars.size();
}

int CalendarConfigModel::count() const
{
    return m_calendars.size();
}

bool CalendarConfigModel::showStaleEvents() const
{
    return m_showStaleEvents;
}

void CalendarConfigModel::setShowStaleEvents(bool show)
{
    if (m_showStaleEvents == show) {
        return;
    }
    m_showStaleEvents = show;
    Q_EMIT showStaleEventsChanged();
}

bool CalendarConfigModel::showMultiDayEventsOnEveryDay() const
{
    return m_showMultiDayEventsOnEveryDay;
}

void CalendarConfigModel::setShowMultiDayEventsOnEveryDay(bool show)
{
    if (m_showMultiDayEventsOnEveryDay == show) {
        return;
    }
    m_showMultiDayEventsOnEveryDay = show;
    Q_EMIT showMultiDayEventsOnEveryDayChanged();
}

QVariant CalendarConfigModel::data(const QModelIndex &index, int role) const
{
    if (!index.isValid() || index.row() < 0 || index.row() >= m_calendars.size()) {
        return {};
    }
    const Calendar &calendar = m_calendars.at(index.row());
    switch (role) {
    case Qt::DisplayRole:
    case NameRole:
        return calendar.name;
    case CalendarIdRole:
        return calendar.id;
    case CheckedRole:
        return calendar.checked;
    default:
        return {};
    }
}

QHash<int, QByteArray> CalendarConfigModel::roleNames() const
{
    return {
        {CalendarIdRole, "calendarId"},
        {NameRole, "calendarName"},
        {CheckedRole, "calendarEnabled"},
    };
}

void CalendarConfigModel::setEnabled(const QString &calendarId, bool enabled)
{
    for (int i = 0; i < m_calendars.size(); ++i) {
        if (m_calendars[i].id == calendarId && m_calendars[i].checked != enabled) {
            m_calendars[i].checked = enabled;
            Q_EMIT dataChanged(index(i), index(i), {CheckedRole});
            return;
        }
    }
}

void CalendarConfigModel::saveConfig()
{
    KConfigGroup group = KSharedConfig::openConfig()->group(QStringLiteral("ThunderbirdCalendarPlugin"));
    // A saved selection is exhaustive: calendars that are not in it stay hidden.
    // Write one only when the user has changed a calendar, so that saving another
    // setting neither freezes the list nor, before any calendar is known, saves
    // an empty selection.
    QStringList selected;
    bool selectionChanged = false;
    for (Calendar &calendar : m_calendars) {
        if (calendar.checked) {
            selected.push_back(calendar.id);
        }
        selectionChanged = selectionChanged || calendar.checked != calendar.savedChecked;
        calendar.savedChecked = calendar.checked;
    }
    if (selectionChanged) {
        group.writeEntry(QStringLiteral("calendars"), selected);
    }
    group.writeEntry(QStringLiteral("showStaleEvents"), m_showStaleEvents);
    group.writeEntry(QStringLiteral("showMultiDayEventsOnEveryDay"), m_showMultiDayEventsOnEveryDay);
    group.sync();
    notifyConfigurationChanged();
}

void CalendarConfigModel::reload()
{
    beginResetModel();
    m_calendars.clear();

    const KConfigGroup group = KSharedConfig::openConfig()->group(QStringLiteral("ThunderbirdCalendarPlugin"));
    const bool showStaleEvents = group.readEntry(QStringLiteral("showStaleEvents"), true);
    const bool staleSettingChanged = m_showStaleEvents != showStaleEvents;
    m_showStaleEvents = showStaleEvents;
    const bool everyDay = group.readEntry(QStringLiteral("showMultiDayEventsOnEveryDay"), true);
    const bool multiDaySettingChanged = m_showMultiDayEventsOnEveryDay != everyDay;
    m_showMultiDayEventsOnEveryDay = everyDay;
    const bool explicitSelection = group.hasKey(QStringLiteral("calendars"));
    const QStringList selected = group.readEntry(QStringLiteral("calendars"), QStringList());

    QFile file(ThunderbirdCalendar::snapshotCachePath());
    // The settings page runs in the shell's UI thread: apply the same size
    // limit as the provider and the host, instead of reading whatever is there.
    if (file.open(QIODevice::ReadOnly) && file.size() <= ThunderbirdCalendar::MaxSnapshotBytes) {
        const QJsonDocument document = QJsonDocument::fromJson(file.readAll());
        if (document.isObject()) {
            const QJsonArray calendars = document.object().value(QStringLiteral("calendars")).toArray();
            for (const QJsonValue &value : calendars) {
                const QJsonObject object = value.toObject();
                Calendar calendar;
                calendar.id = object.value(QStringLiteral("id")).toString();
                calendar.name = object.value(QStringLiteral("name")).toString(calendar.id);
                calendar.checked = !explicitSelection || selected.contains(calendar.id);
                calendar.savedChecked = calendar.checked;
                if (!calendar.id.isEmpty()) {
                    m_calendars.push_back(calendar);
                }
            }
        }
    }
    endResetModel();
    Q_EMIT countChanged();
    if (staleSettingChanged) {
        Q_EMIT showStaleEventsChanged();
    }
    if (multiDaySettingChanged) {
        Q_EMIT showMultiDayEventsOnEveryDayChanged();
    }
}
