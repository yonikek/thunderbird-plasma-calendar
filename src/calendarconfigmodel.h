/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include <QAbstractListModel>
#include <QVector>
#include <QtQml/qqmlregistration.h>

class CalendarConfigModel : public QAbstractListModel
{
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(int count READ count NOTIFY countChanged)
    Q_PROPERTY(bool showStaleEvents READ showStaleEvents WRITE setShowStaleEvents NOTIFY showStaleEventsChanged)
    Q_PROPERTY(bool showMultiDayEventsOnEveryDay READ showMultiDayEventsOnEveryDay
                   WRITE setShowMultiDayEventsOnEveryDay NOTIFY showMultiDayEventsOnEveryDayChanged)

public:
    enum Roles {
        CalendarIdRole = Qt::UserRole + 1,
        NameRole,
        CheckedRole,
    };

    explicit CalendarConfigModel(QObject *parent = nullptr);
    int rowCount(const QModelIndex &parent = {}) const override;
    int count() const;
    QVariant data(const QModelIndex &index, int role = Qt::DisplayRole) const override;
    QHash<int, QByteArray> roleNames() const override;
    bool showStaleEvents() const;
    void setShowStaleEvents(bool show);
    bool showMultiDayEventsOnEveryDay() const;
    void setShowMultiDayEventsOnEveryDay(bool show);
    Q_INVOKABLE void setEnabled(const QString &calendarId, bool enabled);
    Q_INVOKABLE void saveConfig();
    Q_INVOKABLE void reload();

Q_SIGNALS:
    void countChanged();
    void showStaleEventsChanged();
    void showMultiDayEventsOnEveryDayChanged();

private:
    struct Calendar {
        QString id;
        QString name;
        bool checked = true;
        bool savedChecked = true;
    };
    QVector<Calendar> m_calendars;
    // Calendar choices that differ from the saved ones, by ID. They survive
    // reload(), including while their calendar is not listed.
    QHash<QString, bool> m_unsaved;
    bool m_showStaleEvents = true;
    bool m_savedShowStaleEvents = true;
    bool m_showMultiDayEventsOnEveryDay = true;
    bool m_savedShowMultiDayEventsOnEveryDay = true;
};
