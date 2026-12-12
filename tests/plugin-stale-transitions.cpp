/* SPDX-License-Identifier: GPL-2.0-or-later */
// Drives the real Plasma provider with event-delta envelopes and checks which
// events it adds and removes when a calendar becomes stale or healthy while
// "Show the last synchronised events" is disabled.
//
// A transition changes which events are visible without changing any event, and
// the native host reports it with an empty (or unrelated) delta batch. The
// provider must follow the staleCalendarIds list in the envelope. The test runs
// without a D-Bus session: envelopes are delivered by invoking the slot.

#include "../src/calendareventplugin.h"
#include "../src/revisionutils.h"

#include <KConfigGroup>
#include <KSharedConfig>

#include <QCoreApplication>
#include <QDate>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QList>
#include <QMap>
#include <QMetaObject>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>

#include <cstdlib>
#include <iostream>
#include <initializer_list>
#include <memory>
#include <optional>
#include <utility>

namespace
{
QString cacheDirectory;
int warningsAboutRecovery = 0;
int warningsAboutEnvelope = 0;
int warningsAboutInvalidSnapshot = 0;

void require(bool condition, const QString &message)
{
    if (!condition) {
        std::cerr << "Plugin stale-transition test failed: " << message.toStdString() << '\n';
        std::exit(EXIT_FAILURE);
    }
}

void countingMessageHandler(QtMsgType type, const QMessageLogContext &, const QString &message)
{
    if (type != QtWarningMsg) {
        return;
    }
    if (message.contains(QStringLiteral("could not recover"))) {
        ++warningsAboutRecovery;
    }
    if (message.contains(QStringLiteral("staleCalendarIds"))) {
        ++warningsAboutEnvelope;
    }
    if (message.contains(QStringLiteral("refusing to use an invalid snapshot"))) {
        ++warningsAboutInvalidSnapshot;
    }
}

QString joined(const QStringList &list)
{
    QStringList sorted = list;
    sorted.sort();
    return QStringLiteral("[") + sorted.join(QStringLiteral(", ")) + QStringLiteral("]");
}

// KDE builds disable implicit conversions from C string literals to QString, so
// the helpers take plain literals and convert them explicitly.
QStringList titles(std::initializer_list<const char *> list)
{
    QStringList result;
    for (const char *title : list) {
        result << QString::fromLatin1(title);
    }
    return result;
}

void requireTitles(const QStringList &actual, std::initializer_list<const char *> expected, const char *what)
{
    QStringList a = actual;
    QStringList e = titles(expected);
    a.sort();
    e.sort();
    require(a == e, QStringLiteral("%1: expected %2 but saw %3").arg(QString::fromLatin1(what), joined(e), joined(a)));
}

QJsonObject eventJson(const char *uid, const char *title)
{
    return {
        {QStringLiteral("uid"), QString::fromLatin1(uid)},
        {QStringLiteral("title"), QString::fromLatin1(title)},
        {QStringLiteral("description"), QString()},
        {QStringLiteral("location"), QString()},
        {QStringLiteral("start"), QStringLiteral("2026-11-20T12:00:00.000Z")},
        {QStringLiteral("end"), QStringLiteral("2026-11-20T13:00:00.000Z")},
        {QStringLiteral("allDay"), false},
        {QStringLiteral("kind"), QStringLiteral("event")},
        {QStringLiteral("color"), QStringLiteral("#336699")},
    };
}

struct Calendar {
    QString id;
    bool stale = false;
    QList<QJsonObject> events;
};

QJsonObject snapshotJson(const QList<Calendar> &calendars)
{
    QJsonArray array;
    for (const Calendar &calendar : calendars) {
        QJsonArray events;
        for (const QJsonObject &event : calendar.events) {
            events.append(event);
        }
        QJsonObject entry{
            {QStringLiteral("id"), calendar.id},
            {QStringLiteral("name"), calendar.id},
            {QStringLiteral("color"), QStringLiteral("#336699")},
            {QStringLiteral("type"), QStringLiteral("memory")},
            {QStringLiteral("status"), calendar.stale ? QStringLiteral("stale") : QStringLiteral("ok")},
            {QStringLiteral("events"), events},
        };
        if (calendar.stale) {
            entry.insert(QStringLiteral("stale"), true);
        }
        array.append(entry);
    }
    return {
        {QStringLiteral("generatedAt"), QStringLiteral("2026-11-20T05:00:00.000Z")},
        {QStringLiteral("rangeStart"), QStringLiteral("2026-05-01T00:00:00.000Z")},
        {QStringLiteral("rangeEnd"), QStringLiteral("2027-11-01T00:00:00.000Z")},
        {QStringLiteral("calendars"), array},
    };
}

// Writes the snapshot the provider reads, with the revision metadata that the
// native host writes, and returns its revision.
QString writeSnapshot(QJsonObject snapshot)
{
    const QString revision = ThunderbirdCalendar::snapshotContentRevision(snapshot);
    snapshot.insert(QStringLiteral("contentRevision"), revision);
    snapshot.insert(QStringLiteral("snapshotDigest"), revision);
    snapshot.insert(QStringLiteral("revisionCheckpoint"), ThunderbirdCalendar::snapshotRevisionCheckpoint(revision, revision));
    QDir().mkpath(cacheDirectory);
    QFile file(cacheDirectory + QStringLiteral("/events.json"));
    require(file.open(QIODevice::WriteOnly | QIODevice::Truncate), QStringLiteral("could not write the test snapshot"));
    file.write(QJsonDocument(snapshot).toJson(QJsonDocument::Compact));
    return revision;
}

QJsonObject addDelta(const QString &calendarId, const QJsonObject &event)
{
    return {{QStringLiteral("operation"), QStringLiteral("add")},
            {QStringLiteral("calendarId"), calendarId},
            {QStringLiteral("event"), event}};
}

QString envelope(const QString &previousRevision, const QString &revision, const QJsonArray &deltas,
                 const std::optional<QJsonValue> &staleIds, int batchIndex = 0, int batchCount = 1)
{
    QJsonObject object{
        {QStringLiteral("previousRevision"), previousRevision},
        {QStringLiteral("revision"), revision},
        {QStringLiteral("batchIndex"), batchIndex},
        {QStringLiteral("batchCount"), batchCount},
        {QStringLiteral("deltas"), deltas},
    };
    if (staleIds) {
        object.insert(QStringLiteral("staleCalendarIds"), *staleIds);
    }
    return QString::fromUtf8(QJsonDocument(object).toJson(QJsonDocument::Compact));
}

QJsonArray ids(std::initializer_list<const char *> list)
{
    QJsonArray array;
    for (const char *id : list) {
        array.append(QString::fromLatin1(id));
    }
    return array;
}

// Records what the provider tells Plasma, by event title.
struct Recorder {
    QMap<QString, QString> titleByUid;
    QStringList added;
    QStringList modified;
    QStringList removed;

    void clear()
    {
        added.clear();
        modified.clear();
        removed.clear();
    }
    bool silent() const { return added.isEmpty() && modified.isEmpty() && removed.isEmpty(); }
};

struct Fixture {
    Recorder recorder;
    std::unique_ptr<ThunderbirdCalendarEventsPlugin> plugin;

    explicit Fixture(bool showStaleEvents)
    {
        QDir(cacheDirectory).removeRecursively();
        warningsAboutRecovery = 0;
        warningsAboutEnvelope = 0;
        warningsAboutInvalidSnapshot = 0;
        KConfigGroup group = KSharedConfig::openConfig()->group(QStringLiteral("ThunderbirdCalendarPlugin"));
        group.writeEntry(QStringLiteral("showStaleEvents"), showStaleEvents);
        group.sync();
        plugin = std::make_unique<ThunderbirdCalendarEventsPlugin>();
        Recorder *rec = &recorder;
        QObject::connect(plugin.get(), &CalendarEvents::CalendarEventsPlugin::dataReady, plugin.get(),
                         [rec](const QMultiHash<QDate, CalendarEvents::EventData> &data) {
                             for (const CalendarEvents::EventData &event : data) {
                                 rec->titleByUid.insert(event.uid(), event.title());
                                 rec->added << event.title();
                             }
                         });
        QObject::connect(plugin.get(), &CalendarEvents::CalendarEventsPlugin::eventModified, plugin.get(),
                         [rec](const CalendarEvents::EventData &event) {
                             rec->titleByUid.insert(event.uid(), event.title());
                             rec->modified << event.title();
                         });
        QObject::connect(plugin.get(), &CalendarEvents::CalendarEventsPlugin::eventRemoved, plugin.get(),
                         [rec](const QString &uid) {
                             rec->removed << rec->titleByUid.value(uid, QStringLiteral("<unknown uid %1>").arg(uid));
                         });
    }

    // Loads the visible range from the snapshot on disk; returns its revision.
    QString load(const QJsonObject &snapshot)
    {
        const QString revision = writeSnapshot(snapshot);
        plugin->loadEventsForDateRange(QDate(2026, 11, 1), QDate(2026, 12, 31));
        return revision;
    }

    void deliver(const QString &json)
    {
        require(QMetaObject::invokeMethod(plugin.get(), "onEventsDelta", Qt::DirectConnection, Q_ARG(QString, json)),
                QStringLiteral("could not invoke onEventsDelta"));
    }
};

// 1. Healthy -> stale with stale events hidden: the calendar's events disappear.
void healthyToStaleHidesEvents()
{
    Fixture f(false);
    const QString before = f.load(snapshotJson({{QStringLiteral("a"), false, {eventJson("a:1:", "A1"), eventJson("a:2:", "A2")}},
                                                {QStringLiteral("b"), false, {eventJson("b:1:", "B1")}}}));
    requireTitles(f.recorder.added, {"A1", "A2", "B1"}, "initial load");
    f.recorder.clear();

    const QString after = writeSnapshot(snapshotJson({{QStringLiteral("a"), true, {eventJson("a:1:", "A1"), eventJson("a:2:", "A2")}},
                                                      {QStringLiteral("b"), false, {eventJson("b:1:", "B1")}}}));
    f.deliver(envelope(before, after, {}, ids({"a"})));  // an empty batch: no event changed

    requireTitles(f.recorder.removed, {"A1", "A2"}, "events of the calendar that became stale");
    require(f.recorder.added.isEmpty(), QStringLiteral("nothing should be added when a calendar becomes stale"));
    require(f.recorder.modified.isEmpty(),
            QStringLiteral("events that stay visible must not be re-published; saw %1").arg(joined(f.recorder.modified)));

    // The revision chain continues from the rebuilt state without a recovery.
    f.recorder.clear();
    f.deliver(envelope(after, QStringLiteral("next-revision"), {addDelta(QStringLiteral("b"), eventJson("b:2:", "B2"))}, ids({"a"})));
    requireTitles(f.recorder.added, {"B2"}, "a delta after the rebuild");
    require(warningsAboutRecovery == 0, QStringLiteral("the rebuild must not need a recovery"));
}

// 2. Stale -> healthy with stale events hidden: the events come back.
void staleToHealthyShowsEvents()
{
    Fixture f(false);
    const QString before = f.load(snapshotJson({{QStringLiteral("a"), true, {eventJson("a:1:", "A1"), eventJson("a:2:", "A2")}},
                                                {QStringLiteral("b"), false, {eventJson("b:1:", "B1")}}}));
    requireTitles(f.recorder.added, {"B1"}, "a stale calendar's events are hidden at load");
    f.recorder.clear();

    const QString after = writeSnapshot(snapshotJson({{QStringLiteral("a"), false, {eventJson("a:1:", "A1"), eventJson("a:2:", "A2")}},
                                                      {QStringLiteral("b"), false, {eventJson("b:1:", "B1")}}}));
    f.deliver(envelope(before, after, {}, ids({})));

    requireTitles(f.recorder.added, {"A1", "A2"}, "events of the calendar that became healthy");
    require(f.recorder.removed.isEmpty(), QStringLiteral("nothing should be removed when a calendar recovers"));
    require(!f.recorder.modified.contains(QStringLiteral("B1")),
            QStringLiteral("events that were already visible must not be re-published"));

    f.recorder.clear();
    f.deliver(envelope(after, QStringLiteral("next-revision"), {addDelta(QStringLiteral("a"), eventJson("a:3:", "A3"))}, ids({})));
    requireTitles(f.recorder.added, {"A3"}, "a delta for the recovered calendar is now applied");
}

// 3. With stale events shown, a transition changes nothing visible.
void transitionsWithStaleEventsShownChangeNothing()
{
    Fixture f(true);
    const QString before = f.load(snapshotJson({{QStringLiteral("a"), false, {eventJson("a:1:", "A1")}}}));
    f.recorder.clear();

    const QString stale = writeSnapshot(snapshotJson({{QStringLiteral("a"), true, {eventJson("a:1:", "A1")}}}));
    f.deliver(envelope(before, stale, {}, ids({"a"})));
    require(f.recorder.silent(), QStringLiteral("a stale transition must not emit signals while stale events are shown"));

    const QString healthy = writeSnapshot(snapshotJson({{QStringLiteral("a"), false, {eventJson("a:1:", "A1")}}}));
    f.deliver(envelope(stale, healthy, {}, ids({})));
    require(f.recorder.silent(), QStringLiteral("a recovery must not emit signals while stale events are shown"));
    require(warningsAboutRecovery == 0, QStringLiteral("no recovery expected"));

    // Switching the option off afterwards hides the (healthy) calendar's events
    // only if it is stale; here it is healthy, so nothing is hidden.
    KConfigGroup group = KSharedConfig::openConfig()->group(QStringLiteral("ThunderbirdCalendarPlugin"));
    group.writeEntry(QStringLiteral("showStaleEvents"), false);
    group.sync();
    QMetaObject::invokeMethod(f.plugin.get(), "onConfigurationChanged", Qt::DirectConnection);
    require(f.recorder.removed.isEmpty(), QStringLiteral("a healthy calendar stays visible when the option is turned off"));
}

// 4. An unchanged stale list must not cost a snapshot read, and the revision advances.
void unchangedStaleStateDoesNotReconcile()
{
    Fixture f(false);
    const QString before = f.load(snapshotJson({{QStringLiteral("a"), true, {eventJson("a:1:", "A1")}},
                                                {QStringLiteral("b"), false, {eventJson("b:1:", "B1")}}}));
    f.recorder.clear();
    // If the provider read the snapshot it would fail and warn, since it is gone.
    QFile::remove(cacheDirectory + QStringLiteral("/events.json"));
    f.deliver(envelope(before, QStringLiteral("metadata-only"), {}, ids({"a"})));
    require(f.recorder.silent(), QStringLiteral("a metadata-only revision with the same stale calendars changes nothing"));
    require(warningsAboutRecovery == 0, QStringLiteral("the unchanged stale list must not trigger a snapshot read"));

    f.deliver(envelope(QStringLiteral("metadata-only"), QStringLiteral("after"), {addDelta(QStringLiteral("b"), eventJson("b:2:", "B2"))}, ids({"a"})));
    requireTitles(f.recorder.added, {"B2"}, "the revision advanced, so the next delta applies without a gap");
    require(warningsAboutRecovery == 0, QStringLiteral("no revision gap expected"));
}

// 5. A transition in the same revision as event changes: the deltas are judged
//    by the state the revision establishes, so a calendar that is becoming stale
//    never has new events published only to have them removed again.
void healthyToStaleTogetherWithEventChanges()
{
    Fixture f(false);
    const QString before = f.load(snapshotJson({{QStringLiteral("a"), false, {eventJson("a:1:", "A1")}},
                                                {QStringLiteral("b"), false, {eventJson("b:1:", "B1")}}}));
    f.recorder.clear();
    const QString after = writeSnapshot(snapshotJson({{QStringLiteral("a"), true, {eventJson("a:1:", "A1"), eventJson("a:2:", "A2")}},
                                                      {QStringLiteral("b"), false, {eventJson("b:1:", "B1")}}}));
    f.deliver(envelope(before, after, {addDelta(QStringLiteral("a"), eventJson("a:2:", "A2"))}, ids({"a"})));
    require(!f.recorder.added.contains(QStringLiteral("A2")) && !f.recorder.modified.contains(QStringLiteral("A2")),
            QStringLiteral("the new event of a calendar that is becoming stale must never be published"));
    requireTitles(f.recorder.removed, {"A1"}, "only the event that was already visible is removed");
    require(f.recorder.added.isEmpty(), QStringLiteral("nothing should be published for a calendar that is becoming stale"));
    require(!f.recorder.removed.contains(QStringLiteral("B1")), QStringLiteral("other calendars are untouched"));
}

// 5b. The same for a calendar that becomes healthy: its new event is published by
//     the delta, the events that were hidden are added by the rebuild, and
//     nothing is published twice.
void staleToHealthyTogetherWithEventChanges()
{
    Fixture f(false);
    const QString before = f.load(snapshotJson({{QStringLiteral("a"), true, {eventJson("a:1:", "A1")}},
                                                {QStringLiteral("b"), false, {eventJson("b:1:", "B1")}}}));
    requireTitles(f.recorder.added, {"B1"}, "the stale calendar is hidden at load");
    f.recorder.clear();
    const QString after = writeSnapshot(snapshotJson({{QStringLiteral("a"), false, {eventJson("a:1:", "A1"), eventJson("a:2:", "A2")}},
                                                      {QStringLiteral("b"), false, {eventJson("b:1:", "B1")}}}));
    f.deliver(envelope(before, after, {addDelta(QStringLiteral("a"), eventJson("a:2:", "A2"))}, ids({})));
    requireTitles(f.recorder.added, {"A1", "A2"}, "each event of the recovered calendar is published exactly once");
    require(f.recorder.removed.isEmpty(), QStringLiteral("nothing is removed when a calendar recovers"));
}

// 6. Only the completed revision decides: nothing is rebuilt after batch 1 of 2.
void multiBatchRevisionRebuildsOnCompletion()
{
    Fixture f(false);
    const QString before = f.load(snapshotJson({{QStringLiteral("a"), false, {eventJson("a:1:", "A1")}},
                                                {QStringLiteral("b"), false, {eventJson("b:1:", "B1")}}}));
    f.recorder.clear();
    const QString after = writeSnapshot(snapshotJson({{QStringLiteral("a"), true, {eventJson("a:1:", "A1")}},
                                                      {QStringLiteral("b"), false, {eventJson("b:1:", "B1"), eventJson("b:2:", "B2"), eventJson("b:3:", "B3")}}}));
    f.deliver(envelope(before, after, {addDelta(QStringLiteral("b"), eventJson("b:2:", "B2"))}, ids({"a"}), 0, 2));
    require(f.recorder.removed.isEmpty(), QStringLiteral("the view must not be rebuilt before the last batch arrives"));
    f.deliver(envelope(before, after, {addDelta(QStringLiteral("b"), eventJson("b:3:", "B3"))}, ids({"a"}), 1, 2));
    requireTitles(f.recorder.removed, {"A1"}, "the stale calendar is hidden once the revision is complete");
    require(f.recorder.added.contains(QStringLiteral("B2")) && f.recorder.added.contains(QStringLiteral("B3")),
            QStringLiteral("the event changes of both batches are applied"));
}

// 7. Batches of one revision that disagree about the stale calendars recover from disk.
void inconsistentStaleListsAcrossBatchesRecover()
{
    Fixture f(false);
    const QString before = f.load(snapshotJson({{QStringLiteral("a"), false, {eventJson("a:1:", "A1")}}}));
    f.recorder.clear();
    const QString after = writeSnapshot(snapshotJson({{QStringLiteral("a"), true, {eventJson("a:1:", "A1")}}}));
    f.deliver(envelope(before, after, {}, ids({"a"}), 0, 2));
    f.deliver(envelope(before, after, {}, ids({}), 1, 2));
    requireTitles(f.recorder.removed, {"A1"}, "recovery from the snapshot hides the stale calendar");
}

// 8. A batch without a valid stale list is ignored and does not advance the revision.
void invalidStaleListIsIgnored()
{
    const std::optional<QJsonValue> invalidLists[] = {
        std::nullopt,
        QJsonValue(QStringLiteral("a")),
        QJsonValue(QJsonObject{}),
        QJsonValue(QJsonArray{QStringLiteral("a"), 5}),
        QJsonValue(QJsonArray{QString()}),
        QJsonValue(QJsonValue::Null),
    };
    for (const std::optional<QJsonValue> &invalid : invalidLists) {
        Fixture f(false);
        const QString before = f.load(snapshotJson({{QStringLiteral("a"), false, {eventJson("a:1:", "A1")}}}));
        f.recorder.clear();
        f.deliver(envelope(before, QStringLiteral("rejected"), {addDelta(QStringLiteral("a"), eventJson("a:2:", "A2"))}, invalid));
        require(f.recorder.silent(), QStringLiteral("a batch without a valid staleCalendarIds list must not be applied"));
        require(warningsAboutEnvelope == 1, QStringLiteral("the rejected batch must be logged"));

        // The revision did not advance, so the same base is still accepted.
        f.deliver(envelope(before, QStringLiteral("accepted"), {addDelta(QStringLiteral("a"), eventJson("a:2:", "A2"))}, ids({})));
        requireTitles(f.recorder.added, {"A2"}, "a valid batch on the unchanged base is applied");
    }
}

// 9. A batch without a valid stale list is not applied, but the provider must not
//    stay out of step: the next cache poll sees that the cache changed without
//    a matching delta and recovers the correct visibility from the snapshot.
void missingStaleListRecoversThroughCachePoll()
{
    Fixture f(false);
    const QString before = f.load(snapshotJson({{QStringLiteral("a"), false, {eventJson("a:1:", "A1")}},
                                                {QStringLiteral("b"), false, {eventJson("b:1:", "B1")}}}));
    f.recorder.clear();
    const QString after = writeSnapshot(snapshotJson({{QStringLiteral("a"), true, {eventJson("a:1:", "A1")}},
                                                      {QStringLiteral("b"), false, {eventJson("b:1:", "B1")}}}));
    f.deliver(envelope(before, after, {}, std::nullopt));
    require(f.recorder.silent(), QStringLiteral("the invalid batch must not be applied"));
    require(warningsAboutEnvelope == 1, QStringLiteral("the invalid batch must be logged"));

    require(QMetaObject::invokeMethod(f.plugin.get(), "onCachePoll", Qt::DirectConnection),
            QStringLiteral("could not invoke onCachePoll"));
    requireTitles(f.recorder.removed, {"A1"}, "the poll recovers the stale calendar's visibility from the snapshot");
    require(f.recorder.added.isEmpty(), QStringLiteral("recovery must not add anything here"));

    // Once recovered, the cache is reconciled and a further poll does nothing.
    f.recorder.clear();
    QMetaObject::invokeMethod(f.plugin.get(), "onCachePoll", Qt::DirectConnection);
    require(f.recorder.silent(), QStringLiteral("a second poll finds nothing to do"));
}

// 10. Cache files that cannot be trusted are not used: a snapshot whose content no
//     longer matches its revision checkpoint, and a journal without a valid
//     header. A journal that belongs to an older snapshot is simply superseded:
//     a crash after a snapshot is committed but before its journal is reset
//     leaves such a journal behind, and the snapshot must still be used.
void untrustworthyAndSupersededCacheFiles()
{
    const QList<Calendar> calendars{{QStringLiteral("a"), false, {eventJson("a:1:", "A1")}}};
    const auto writeFile = [](const QString &name, const QByteArray &contents) {
        QDir().mkpath(cacheDirectory);
        QFile file(cacheDirectory + QLatin1Char('/') + name);
        require(file.open(QIODevice::WriteOnly | QIODevice::Truncate), QStringLiteral("could not write a test file"));
        file.write(contents);
    };
    const auto header = [](const QString &baseRevision) {
        return QJsonDocument(QJsonObject{{QStringLiteral("type"), QStringLiteral("header")},
                                         {QStringLiteral("baseRevision"), baseRevision}})
                   .toJson(QJsonDocument::Compact)
            + '\n';
    };
    const QString unrelatedRevision(64, QLatin1Char('0'));

    {   // A snapshot edited after its checkpoint was written.
        Fixture f(false);
        writeSnapshot(snapshotJson(calendars));
        QFile file(cacheDirectory + QStringLiteral("/events.json"));
        require(file.open(QIODevice::ReadOnly), QStringLiteral("could not read the test snapshot"));
        QJsonObject snapshot = QJsonDocument::fromJson(file.readAll()).object();
        file.close();
        QJsonArray array = snapshot.value(QStringLiteral("calendars")).toArray();
        QJsonObject calendar = array.at(0).toObject();
        calendar.insert(QStringLiteral("name"), QStringLiteral("Edited behind the checkpoint's back"));
        array.replace(0, calendar);
        snapshot.insert(QStringLiteral("calendars"), array);
        writeFile(QStringLiteral("events.json"), QJsonDocument(snapshot).toJson(QJsonDocument::Compact));
        f.plugin->loadEventsForDateRange(QDate(2026, 11, 1), QDate(2026, 12, 31));
        require(f.recorder.silent(), QStringLiteral("a snapshot that does not match its checkpoint must not be used"));
        require(warningsAboutInvalidSnapshot >= 1, QStringLiteral("the refused snapshot must be logged"));
    }
    {   // A journal of an older snapshot is superseded by the current snapshot.
        Fixture f(false);
        writeSnapshot(snapshotJson(calendars));
        writeFile(QStringLiteral("events.journal"), header(unrelatedRevision));
        f.plugin->loadEventsForDateRange(QDate(2026, 11, 1), QDate(2026, 12, 31));
        requireTitles(f.recorder.added, {"A1"}, "the snapshot is used although a journal of an older snapshot follows it");
        require(warningsAboutInvalidSnapshot == 0, QStringLiteral("a superseded journal must not be reported as invalid"));
    }
    {   // A first line that is not a journal header makes the journal unusable.
        Fixture f(false);
        writeSnapshot(snapshotJson(calendars));
        writeFile(QStringLiteral("events.journal"),
                  QJsonDocument(QJsonObject{{QStringLiteral("type"), QStringLiteral("record")},
                                            {QStringLiteral("baseRevision"), QStringLiteral("x")}})
                          .toJson(QJsonDocument::Compact) + '\n');
        f.plugin->loadEventsForDateRange(QDate(2026, 11, 1), QDate(2026, 12, 31));
        require(f.recorder.silent(), QStringLiteral("a malformed journal header must not be used"));
        require(warningsAboutInvalidSnapshot >= 1, QStringLiteral("the malformed header must be logged"));
    }
    {   // Control: a snapshot with the header of its own journal is used.
        Fixture f(false);
        const QString revision = writeSnapshot(snapshotJson(calendars));
        writeFile(QStringLiteral("events.journal"), header(revision));
        f.plugin->loadEventsForDateRange(QDate(2026, 11, 1), QDate(2026, 12, 31));
        requireTitles(f.recorder.added, {"A1"}, "a snapshot and the header of its own journal are accepted");
        require(warningsAboutInvalidSnapshot == 0, QStringLiteral("no warning expected for a valid cache"));
    }
}
}

int main(int argc, char **argv)
{
    // The provider locates its cache and configuration through the XDG
    // directories; point them at a private location before anything reads them.
    QTemporaryDir root;
    require(root.isValid(), QStringLiteral("could not create a temporary directory"));
    qputenv("XDG_CACHE_HOME", (root.path() + QStringLiteral("/cache")).toLocal8Bit());
    qputenv("XDG_CONFIG_HOME", (root.path() + QStringLiteral("/config")).toLocal8Bit());
    qputenv("XDG_RUNTIME_DIR", root.path().toLocal8Bit());
    qputenv("DBUS_SESSION_BUS_ADDRESS", "unix:path=/nonexistent/tb-calendar-test-bus");
    cacheDirectory = root.path() + QStringLiteral("/cache/plasma-thunderbird-calendar");

    QCoreApplication app(argc, argv);
    QCoreApplication::setApplicationName(QStringLiteral("thunderbird-calendar-plugin-test"));
    qInstallMessageHandler(countingMessageHandler);

    healthyToStaleHidesEvents();
    staleToHealthyShowsEvents();
    transitionsWithStaleEventsShownChangeNothing();
    unchangedStaleStateDoesNotReconcile();
    healthyToStaleTogetherWithEventChanges();
    staleToHealthyTogetherWithEventChanges();
    multiBatchRevisionRebuildsOnCompletion();
    inconsistentStaleListsAcrossBatchesRecover();
    invalidStaleListIsIgnored();
    missingStaleListRecoversThroughCachePoll();
    untrustworthyAndSupersededCacheFiles();

    std::cout << "Plugin stale-transition tests passed: healthy to stale and stale to healthy with stale events hidden, "
                 "shown-stale no-ops, unchanged lists, combined event changes in both directions, multi-batch revisions, invalid envelopes "
                 "recovery through the cache poll, untrustworthy cache files and superseded journals.\n";
    return 0;
}
