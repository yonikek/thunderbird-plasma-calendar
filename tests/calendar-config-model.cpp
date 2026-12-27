/* SPDX-License-Identifier: GPL-2.0-or-later */
// Tests the model behind the calendar selection page of the Plasma settings:
// which calendars it lists, which are checked, and what it saves. The QML page
// is a thin view of this model; tests/qml-contract.py checks that the two agree.
// The test runs without a D-Bus session: saving still tries to announce the
// change on the bus, which is then simply not delivered.

#include "../src/cachecommon.h"
#include "../src/calendarconfigmodel.h"

#include <KConfigGroup>
#include <KSharedConfig>

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QModelIndex>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>

#include <cstdlib>
#include <iostream>

namespace
{
QString cacheDirectory;

void require(bool condition, const QString &message)
{
    if (!condition) {
        std::cerr << "Calendar config model test failed: " << message.toStdString() << '\n';
        std::exit(EXIT_FAILURE);
    }
}

QString snapshotPath()
{
    return cacheDirectory + QStringLiteral("/events.json");
}

QJsonObject calendarJson(const QString &id, const QString &name)
{
    QJsonObject calendar{{QStringLiteral("id"), id}, {QStringLiteral("events"), QJsonArray()}};
    if (!name.isNull()) {
        calendar.insert(QStringLiteral("name"), name);
    }
    return calendar;
}

void writeSnapshot(const QJsonArray &calendars)
{
    QDir().mkpath(cacheDirectory);
    QFile file(snapshotPath());
    require(file.open(QIODevice::WriteOnly | QIODevice::Truncate), QStringLiteral("could not write the test snapshot"));
    file.write(QJsonDocument(QJsonObject{{QStringLiteral("calendars"), calendars}}).toJson(QJsonDocument::Compact));
}

KConfigGroup configGroup()
{
    return KSharedConfig::openConfig()->group(QStringLiteral("ThunderbirdCalendarPlugin"));
}

// Every test starts without a cache and without saved settings.
void reset()
{
    QDir(cacheDirectory).removeRecursively();
    KSharedConfig::openConfig()->deleteGroup(QStringLiteral("ThunderbirdCalendarPlugin"));
    KSharedConfig::openConfig()->sync();
}

QString idAt(const CalendarConfigModel &model, int row)
{
    return model.data(model.index(row), CalendarConfigModel::CalendarIdRole).toString();
}

bool enabledAt(const CalendarConfigModel &model, int row)
{
    return model.data(model.index(row), CalendarConfigModel::CheckedRole).toBool();
}

void noCacheMeansAnEmptyModel()
{
    reset();
    CalendarConfigModel model;
    require(model.count() == 0 && model.rowCount() == 0, QStringLiteral("no cache, no calendars"));
    require(model.showStaleEvents(), QStringLiteral("stale events are shown by default"));
}

void listsTheCalendarsOfTheSnapshot()
{
    reset();
    writeSnapshot({calendarJson(QStringLiteral("a"), QStringLiteral("Work")),
                   calendarJson(QStringLiteral("b"), QString()),           // no name: shown by its id
                   calendarJson(QString(), QStringLiteral("No identifier")), // no id: cannot be selected
                   calendarJson(QStringLiteral("c"), QStringLiteral("Home"))});
    CalendarConfigModel model;
    require(model.count() == 3, QStringLiteral("a calendar without an id is not listed, saw %1").arg(model.count()));
    require(idAt(model, 0) == QStringLiteral("a") && idAt(model, 1) == QStringLiteral("b") && idAt(model, 2) == QStringLiteral("c"),
            QStringLiteral("the calendars keep the snapshot's order"));
    require(model.data(model.index(0), CalendarConfigModel::NameRole).toString() == QStringLiteral("Work"), QStringLiteral("name role"));
    require(model.data(model.index(0), Qt::DisplayRole).toString() == QStringLiteral("Work"), QStringLiteral("display role"));
    require(model.data(model.index(1), CalendarConfigModel::NameRole).toString() == QStringLiteral("b"),
            QStringLiteral("a calendar without a name is shown by its id"));
    require(enabledAt(model, 0) && enabledAt(model, 1) && enabledAt(model, 2),
            QStringLiteral("without a saved selection every calendar is checked"));
}

void aSavedSelectionAppliesAsSaved()
{
    reset();
    writeSnapshot({calendarJson(QStringLiteral("a"), QStringLiteral("Work")),
                   calendarJson(QStringLiteral("b"), QStringLiteral("Home")),
                   calendarJson(QStringLiteral("c"), QStringLiteral("New"))});
    KConfigGroup group = configGroup();
    group.writeEntry(QStringLiteral("calendars"), QStringList{QStringLiteral("b")});
    group.sync();
    CalendarConfigModel model;
    require(!enabledAt(model, 0) && enabledAt(model, 1) && !enabledAt(model, 2),
            QStringLiteral("only the saved calendar is checked; a calendar that is new is not"));

    // An explicitly empty selection is a selection: nothing is checked.
    group.writeEntry(QStringLiteral("calendars"), QStringList());
    group.sync();
    model.reload();
    require(!enabledAt(model, 0) && !enabledAt(model, 1) && !enabledAt(model, 2),
            QStringLiteral("an empty saved selection checks nothing"));
}

void setEnabledChangesOneCalendarAndNotifies()
{
    reset();
    writeSnapshot({calendarJson(QStringLiteral("a"), QStringLiteral("Work")),
                   calendarJson(QStringLiteral("b"), QStringLiteral("Home"))});
    CalendarConfigModel model;
    int changes = 0;
    int row = -1;
    QList<int> roles;
    QObject::connect(&model, &QAbstractItemModel::dataChanged, &model,
                     [&](const QModelIndex &first, const QModelIndex &last, const QList<int> &changedRoles) {
                         ++changes;
                         row = first.row();
                         roles = changedRoles;
                         require(first == last, QStringLiteral("one row changes at a time"));
                     });
    model.setEnabled(QStringLiteral("b"), false);
    require(changes == 1 && row == 1 && roles == QList<int>{CalendarConfigModel::CheckedRole},
            QStringLiteral("unchecking a calendar notifies once, for its checked role"));
    require(enabledAt(model, 0) && !enabledAt(model, 1), QStringLiteral("only the chosen calendar changes"));
    model.setEnabled(QStringLiteral("b"), false);
    model.setEnabled(QStringLiteral("unknown"), false);
    require(changes == 1, QStringLiteral("a repeated or unknown change notifies nothing"));
}

void showStaleEventsNotifiesOnlyOnChange()
{
    reset();
    CalendarConfigModel model;
    int changes = 0;
    QObject::connect(&model, &CalendarConfigModel::showStaleEventsChanged, &model, [&] { ++changes; });
    model.setShowStaleEvents(true);
    require(changes == 0, QStringLiteral("setting the current value notifies nothing"));
    model.setShowStaleEvents(false);
    model.setShowStaleEvents(false);
    require(changes == 1 && !model.showStaleEvents(), QStringLiteral("a change notifies once"));
}

void multiDaySettingIsSavedAndReloaded()
{
    reset();
    CalendarConfigModel model;
    require(model.showMultiDayEventsOnEveryDay(), QStringLiteral("multi-day events are on every day by default"));
    int changes = 0;
    QObject::connect(&model, &CalendarConfigModel::showMultiDayEventsOnEveryDayChanged, &model, [&] { ++changes; });
    model.setShowMultiDayEventsOnEveryDay(true);
    model.setShowMultiDayEventsOnEveryDay(false);
    require(changes == 1, QStringLiteral("only a change notifies"));
    model.saveConfig();
    require(!configGroup().readEntry(QStringLiteral("showMultiDayEventsOnEveryDay"), true),
            QStringLiteral("the multi-day setting is saved"));
    require(!CalendarConfigModel().showMultiDayEventsOnEveryDay(), QStringLiteral("a new model reads it back"));

    KConfigGroup group = configGroup();
    group.writeEntry(QStringLiteral("showMultiDayEventsOnEveryDay"), true);
    group.sync();
    model.reload();
    require(model.showMultiDayEventsOnEveryDay() && changes == 2, QStringLiteral("reload reports a changed setting"));
}

void saveConfigWritesTheSelectionAndRoundTrips()
{
    reset();
    writeSnapshot({calendarJson(QStringLiteral("a"), QStringLiteral("Work")),
                   calendarJson(QStringLiteral("b"), QStringLiteral("Home")),
                   calendarJson(QStringLiteral("c"), QStringLiteral("Other"))});
    {
        CalendarConfigModel model;
        model.setEnabled(QStringLiteral("b"), false);
        model.setShowStaleEvents(false);
        require(!configGroup().hasKey(QStringLiteral("calendars")), QStringLiteral("nothing is saved before saveConfig()"));
        model.saveConfig();
    }
    const KConfigGroup group = configGroup();
    require(group.readEntry(QStringLiteral("calendars"), QStringList()) == QStringList({QStringLiteral("a"), QStringLiteral("c")}),
            QStringLiteral("the checked calendars are saved"));
    require(!group.readEntry(QStringLiteral("showStaleEvents"), true), QStringLiteral("the stale-event setting is saved"));

    CalendarConfigModel reopened;
    require(enabledAt(reopened, 0) && !enabledAt(reopened, 1) && enabledAt(reopened, 2) && !reopened.showStaleEvents(),
            QStringLiteral("a new model shows what was saved"));
}

void savingWithoutACalendarChangeKeepsTheSelectionAsItIs()
{
    const QString key = QStringLiteral("calendars");
    // Before any calendar is known.
    reset();
    {
        CalendarConfigModel model;
        model.setShowStaleEvents(false);
        model.saveConfig();
        require(!configGroup().hasKey(key), QStringLiteral("an empty list must not be saved as a selection"));
        require(!configGroup().readEntry(QStringLiteral("showStaleEvents"), true),
                QStringLiteral("the other setting is still saved"));
    }

    // With calendars listed, but none of them touched: new ones must keep appearing.
    reset();
    writeSnapshot({calendarJson(QStringLiteral("a"), QStringLiteral("Work"))});
    {
        CalendarConfigModel model;
        model.setShowStaleEvents(false);
        model.setEnabled(QStringLiteral("a"), false);
        model.setEnabled(QStringLiteral("a"), true); // and back again
        model.saveConfig();
        require(!configGroup().hasKey(key), QStringLiteral("an unchanged selection is not written"));
    }

    // A saved selection survives the cache being absent.
    KConfigGroup group = configGroup();
    group.writeEntry(key, QStringList{QStringLiteral("a")});
    group.sync();
    QFile::remove(snapshotPath());
    {
        CalendarConfigModel model;
        model.setShowStaleEvents(true);
        model.saveConfig();
        require(configGroup().readEntry(key, QStringList()) == QStringList{QStringLiteral("a")},
                QStringLiteral("a saved selection must not be overwritten by an empty list"));
    }

    // Unchecking the last calendar is still a selection.
    writeSnapshot({calendarJson(QStringLiteral("a"), QStringLiteral("Work"))});
    CalendarConfigModel model;
    model.setEnabled(QStringLiteral("a"), false);
    model.saveConfig();
    require(configGroup().hasKey(key) && configGroup().readEntry(key, QStringList()).isEmpty(),
            QStringLiteral("an empty selection that the user made is saved"));
    // Changing it back and saving again writes it again.
    model.setEnabled(QStringLiteral("a"), true);
    model.saveConfig();
    require(configGroup().readEntry(key, QStringList()) == QStringList{QStringLiteral("a")},
            QStringLiteral("a second change is saved too"));
}

void refreshingKeepsUnsavedChanges()
{
    reset();
    const QJsonObject work = calendarJson(QStringLiteral("a"), QStringLiteral("Work"));
    const QJsonObject home = calendarJson(QStringLiteral("b"), QStringLiteral("Home"));
    writeSnapshot({work, home});
    CalendarConfigModel model;
    model.setEnabled(QStringLiteral("b"), false);
    model.setShowStaleEvents(false);
    model.setShowMultiDayEventsOnEveryDay(false);
    model.reload();
    require(enabledAt(model, 0) && !enabledAt(model, 1), QStringLiteral("a refresh keeps the calendar choices"));
    require(!model.showStaleEvents() && !model.showMultiDayEventsOnEveryDay(),
            QStringLiteral("a refresh keeps the option choices"));

    // Even while the calendar is missing from the list.
    writeSnapshot({work});
    model.reload();
    writeSnapshot({work, home});
    model.reload();
    require(!enabledAt(model, 1), QStringLiteral("a choice outlasts its calendar being missing"));
    require(!configGroup().hasKey(QStringLiteral("calendars")), QStringLiteral("refreshing saves nothing"));
    model.saveConfig();
    require(configGroup().readEntry(QStringLiteral("calendars"), QStringList()) == QStringList{QStringLiteral("a")},
            QStringLiteral("the kept choices are saved"));

    // Once saved, the options follow the settings again.
    KConfigGroup group = configGroup();
    group.writeEntry(QStringLiteral("showStaleEvents"), true);
    group.sync();
    model.reload();
    require(model.showStaleEvents(), QStringLiteral("an applied option follows the settings"));
}

void missingCalendarsStaySelected()
{
    const QString key = QStringLiteral("calendars");
    reset();
    KConfigGroup group = configGroup();
    group.writeEntry(key, QStringList{QStringLiteral("a"), QStringLiteral("away")});
    group.sync();
    writeSnapshot({calendarJson(QStringLiteral("a"), QStringLiteral("Work")),
                   calendarJson(QStringLiteral("b"), QStringLiteral("Home"))});
    CalendarConfigModel model;
    model.setEnabled(QStringLiteral("b"), true);
    model.saveConfig();
    require(configGroup().readEntry(key, QStringList())
                == QStringList({QStringLiteral("a"), QStringLiteral("b"), QStringLiteral("away")}),
            QStringLiteral("a selected calendar that is not listed stays selected"));

    // Without a saved selection, and with nothing listed, there is nothing to write.
    reset();
    writeSnapshot({calendarJson(QStringLiteral("a"), QStringLiteral("Work"))});
    CalendarConfigModel emptied;
    emptied.setEnabled(QStringLiteral("a"), false);
    QFile::remove(snapshotPath());
    emptied.reload();
    emptied.saveConfig();
    require(!configGroup().hasKey(key), QStringLiteral("no empty selection for calendars that disappeared"));
}

void reloadFollowsTheCacheAndTheSettings()
{
    reset();
    writeSnapshot({calendarJson(QStringLiteral("a"), QStringLiteral("Work")),
                   calendarJson(QStringLiteral("b"), QStringLiteral("Home"))});
    CalendarConfigModel model;
    int resets = 0;
    int countChanges = 0;
    int staleChanges = 0;
    QObject::connect(&model, &QAbstractItemModel::modelReset, &model, [&] { ++resets; });
    QObject::connect(&model, &CalendarConfigModel::countChanged, &model, [&] { ++countChanges; });
    QObject::connect(&model, &CalendarConfigModel::showStaleEventsChanged, &model, [&] { ++staleChanges; });

    writeSnapshot({calendarJson(QStringLiteral("z"), QStringLiteral("Only"))});
    KConfigGroup group = configGroup();
    group.writeEntry(QStringLiteral("showStaleEvents"), false);
    group.sync();
    model.reload();
    require(model.count() == 1 && idAt(model, 0) == QStringLiteral("z"), QStringLiteral("reload lists the new calendars"));
    require(resets == 1 && countChanges == 1, QStringLiteral("reload resets the model and reports the count"));
    require(staleChanges == 1 && !model.showStaleEvents(), QStringLiteral("reload reports a changed stale-event setting"));

    model.reload();
    require(staleChanges == 1, QStringLiteral("an unchanged stale-event setting is not reported again"));
}

void invalidIndexesAndRoleNames()
{
    reset();
    writeSnapshot({calendarJson(QStringLiteral("a"), QStringLiteral("Work"))});
    CalendarConfigModel model;
    require(!model.data(QModelIndex(), CalendarConfigModel::NameRole).isValid(), QStringLiteral("no data for an invalid index"));
    require(!model.data(model.index(5), CalendarConfigModel::NameRole).isValid(), QStringLiteral("no data beyond the last row"));
    require(!model.data(model.index(0), Qt::UserRole + 99).isValid(), QStringLiteral("no data for an unknown role"));
    require(model.rowCount(model.index(0)) == 0, QStringLiteral("a list has no child rows"));
    const QHash<int, QByteArray> names = model.roleNames();
    require(names.value(CalendarConfigModel::CalendarIdRole) == "calendarId"
                && names.value(CalendarConfigModel::NameRole) == "calendarName"
                && names.value(CalendarConfigModel::CheckedRole) == "calendarEnabled",
            QStringLiteral("the role names are what the QML page requires"));
}

void unusableSnapshotsAreIgnored()
{
    {   // Not JSON.
        reset();
        QDir().mkpath(cacheDirectory);
        QFile file(snapshotPath());
        require(file.open(QIODevice::WriteOnly), QStringLiteral("could not write the test snapshot"));
        file.write("this is not json");
        file.close();
        CalendarConfigModel model;
        require(model.count() == 0, QStringLiteral("a snapshot that is not JSON lists nothing"));
    }
    {   // Above the size limit: not read at all.
        reset();
        QDir().mkpath(cacheDirectory);
        QFile file(snapshotPath());
        require(file.open(QIODevice::WriteOnly), QStringLiteral("could not write the oversized snapshot"));
        file.write("{\"calendars\":[{\"id\":\"a\",\"name\":\"Work\"}],\"padding\":\"");
        const QByteArray chunk(1024 * 1024, 'x');
        for (qint64 written = 0; written <= ThunderbirdCalendar::MaxSnapshotBytes; written += chunk.size()) {
            file.write(chunk);
        }
        file.write("\"}");
        file.close();
        CalendarConfigModel model;
        require(model.count() == 0, QStringLiteral("a snapshot above the size limit is not read"));
        QFile::remove(snapshotPath());
    }
}
}

int main(int argc, char **argv)
{
    QTemporaryDir root;
    require(root.isValid(), QStringLiteral("could not create a temporary directory"));
    qputenv("XDG_CACHE_HOME", (root.path() + QStringLiteral("/cache")).toLocal8Bit());
    qputenv("XDG_CONFIG_HOME", (root.path() + QStringLiteral("/config")).toLocal8Bit());
    qputenv("XDG_RUNTIME_DIR", root.path().toLocal8Bit());
    qputenv("DBUS_SESSION_BUS_ADDRESS", "unix:path=/nonexistent/tb-calendar-test-bus");
    cacheDirectory = root.path() + QStringLiteral("/cache/plasma-thunderbird-calendar");

    QCoreApplication app(argc, argv);
    QCoreApplication::setApplicationName(QStringLiteral("thunderbird-calendar-config-model-test"));

    noCacheMeansAnEmptyModel();
    listsTheCalendarsOfTheSnapshot();
    aSavedSelectionAppliesAsSaved();
    setEnabledChangesOneCalendarAndNotifies();
    showStaleEventsNotifiesOnlyOnChange();
    multiDaySettingIsSavedAndReloaded();
    saveConfigWritesTheSelectionAndRoundTrips();
    savingWithoutACalendarChangeKeepsTheSelectionAsItIs();
    refreshingKeepsUnsavedChanges();
    missingCalendarsStaySelected();
    reloadFollowsTheCacheAndTheSettings();
    invalidIndexesAndRoleNames();
    unusableSnapshotsAreIgnored();

    std::cout << "Calendar config model test passed: calendars of the snapshot, saved selections, single-row change "
                 "notifications, saving and reloading, invalid indexes and unusable or oversized snapshots.\n";
    return 0;
}
