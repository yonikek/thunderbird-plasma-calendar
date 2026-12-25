/* SPDX-License-Identifier: GPL-2.0-or-later */
// Drives the real Plasma provider with revision announcements and checks which
// events it adds and removes.
//
// The host announces a revision over D-Bus without any event content. The
// provider reads what changed from the journal; when the host has rewritten the
// snapshot (a calendar changed, for example) the journal no longer holds the way
// forward and the provider rebuilds its view from the snapshot. The test runs
// without a D-Bus session: announcements are delivered by invoking the slot, and
// the journal and snapshot files are written the way the host writes them.

#include "../src/calendareventplugin.h"
#include "../src/cachecommon.h"

#include <KConfigGroup>
#include <KSharedConfig>

#include <QCoreApplication>
#include <QDate>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QList>
#include <QMap>
#include <QMultiMap>
#include <QMetaObject>
#include <QSaveFile>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>
#include <QThread>

#include <atomic>
#include <cstdlib>
#include <iostream>
#include <initializer_list>
#include <memory>
#include <optional>
#include <utility>

namespace
{
QString cacheDirectory;
// The message handler can be called from the provider's worker thread.
std::atomic<int> warningsAboutRecovery{0};
std::atomic<int> warningsAboutMalformedAnnouncement{0};
std::atomic<int> warningsAboutInvalidSnapshot{0};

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
    if (message.contains(QStringLiteral("ignoring a malformed revision announcement"))) {
        ++warningsAboutMalformedAnnouncement;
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
// The host creates the cache files by writing a temporary file and renaming it
// over the target, so that a reader sees the old file or the new one, never an
// empty or half-written one. The tests do the same, because the provider's
// worker thread reads these files at any moment: a test that creates them in
// place (open with truncation, then write) sometimes lets the worker see an
// empty journal, which is invalid, and then fails at random.
void writeFileAtomically(const QString &path, const QByteArray &contents)
{
    QSaveFile file(path);
    require(file.open(QIODevice::WriteOnly), QStringLiteral("could not write a test file"));
    file.write(contents);
    require(file.commit(), QStringLiteral("could not commit a test file"));
}

QString writeSnapshot(QJsonObject snapshot)
{
    const QString revision = ThunderbirdCalendar::snapshotContentRevision(snapshot);
    snapshot.insert(QStringLiteral("contentRevision"), revision);
    snapshot.insert(QStringLiteral("snapshotDigest"), revision);
    snapshot.insert(QStringLiteral("revisionCheckpoint"), ThunderbirdCalendar::snapshotRevisionCheckpoint(revision, revision));
    QDir().mkpath(cacheDirectory);
    writeFileAtomically(cacheDirectory + QStringLiteral("/events.json"), QJsonDocument(snapshot).toJson(QJsonDocument::Compact));
    return revision;
}

// Writes the form produced by compactJournal(): the effective state is anchored
// by its content digest, while contentRevision remains the last journal revision.
void writeCompactedSnapshot(QJsonObject snapshot, const QString &revision)
{
    const QString digest = ThunderbirdCalendar::snapshotContentRevision(snapshot);
    snapshot.insert(QStringLiteral("contentRevision"), revision);
    snapshot.insert(QStringLiteral("snapshotDigest"), digest);
    snapshot.insert(QStringLiteral("revisionCheckpoint"),
                    ThunderbirdCalendar::snapshotRevisionCheckpoint(digest, revision));
    QDir().mkpath(cacheDirectory);
    QFile file(cacheDirectory + QStringLiteral("/events.json"));
    require(file.open(QIODevice::WriteOnly | QIODevice::Truncate), QStringLiteral("could not write the compacted test snapshot"));
    file.write(QJsonDocument(snapshot).toJson(QJsonDocument::Compact));
}

QJsonObject addDelta(const QString &calendarId, const QJsonObject &event)
{
    return {{QStringLiteral("operation"), QStringLiteral("add")},
            {QStringLiteral("calendarId"), calendarId},
            {QStringLiteral("event"), event}};
}

QJsonObject removeDelta(const QString &calendarId, const QJsonObject &event)
{
    return {{QStringLiteral("operation"), QStringLiteral("remove")},
            {QStringLiteral("calendarId"), calendarId},
            {QStringLiteral("event"), event}};
}

QJsonObject modifyDelta(const QString &calendarId, const QJsonObject &previous, const QJsonObject &event)
{
    return {{QStringLiteral("operation"), QStringLiteral("modify")},
            {QStringLiteral("calendarId"), calendarId},
            {QStringLiteral("previous"), previous},
            {QStringLiteral("event"), event}};
}

QJsonArray ids(std::initializer_list<const char *> list)
{
    QJsonArray array;
    for (const char *id : list) {
        array.append(QString::fromLatin1(id));
    }
    return array;
}

QString announcement(const QString &previousRevision, const QString &revision, const std::optional<QJsonValue> &staleIds)
{
    QJsonObject object{
        {QStringLiteral("previousRevision"), previousRevision},
        {QStringLiteral("revision"), revision},
    };
    if (staleIds) {
        object.insert(QStringLiteral("staleCalendarIds"), *staleIds);
    }
    return QString::fromUtf8(QJsonDocument(object).toJson(QJsonDocument::Compact));
}

QString journalPath()
{
    return cacheDirectory + QStringLiteral("/events.journal");
}

void writeJournalHeader(const QString &baseRevision)
{
    QDir().mkpath(cacheDirectory);
    writeFileAtomically(journalPath(),
                        QJsonDocument(QJsonObject{{QStringLiteral("type"), QStringLiteral("header")},
                                                  {QStringLiteral("baseRevision"), baseRevision}})
                                .toJson(QJsonDocument::Compact)
                            + '\n');
}

// Appends a record that continues previousRevision; returns its revision.
QString appendJournalRecord(const QString &previousRevision, const QJsonArray &deltas)
{
    const QString revision = ThunderbirdCalendar::nextDeltaRevision(previousRevision, deltas);
    QJsonObject record{{QStringLiteral("type"), QStringLiteral("delta")},
                       {QStringLiteral("previousRevision"), previousRevision},
                       {QStringLiteral("revision"), revision},
                       {QStringLiteral("deltas"), deltas}};
    record.insert(QStringLiteral("checksum"), QString::fromLatin1(ThunderbirdCalendar::journalRecordChecksum(record)));
    QFile file(journalPath());
    require(file.open(QIODevice::WriteOnly | QIODevice::Append), QStringLiteral("could not append to the journal"));
    file.write(QJsonDocument(record).toJson(QJsonDocument::Compact) + '\n');
    return revision;
}

// Lets the event loop deliver what the worker thread produced, until the
// provider has no work left.
void waitUntilIdle(const ThunderbirdCalendarEventsPlugin &plugin)
{
    QElapsedTimer timer;
    timer.start();
    while (plugin.hasPendingWork()) {
        require(timer.elapsed() < 10000, QStringLiteral("the provider did not finish its work within 10 seconds"));
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        QThread::msleep(2);
    }
}

void processEventsFor(int milliseconds)
{
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < milliseconds) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        QThread::msleep(2);
    }
}

// Records what the provider tells Plasma, by event title.
struct Recorder {
    QMap<QString, QString> titleByUid;
    QStringList added;
    QStringList modified;
    QStringList removed;
    // What Plasma's DaysModel would hold: every entry under its date. It adds
    // entries on dataReady(), and changes or drops all entries of a UID on
    // eventModified() and eventRemoved(); it never adds a date to a UID.
    QMultiMap<QDate, CalendarEvents::EventData> shown;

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
    QString base;     // the snapshot's revision, which the journal continues
    QString chain;    // the revision the provider has been told about last

    // Most tests run the provider's loads inline, so that a request has its
    // effect when it returns. The tests of the background path pass false.
    // cacheDirectoryExists creates the cache directory before the provider
    // starts, which is when it sets up its file watches.
    explicit Fixture(bool showStaleEvents, bool synchronous = true, bool cacheDirectoryExists = false)
    {
        QDir(cacheDirectory).removeRecursively();
        if (cacheDirectoryExists) {
            QDir().mkpath(cacheDirectory);
        }
        warningsAboutRecovery = 0;
        warningsAboutMalformedAnnouncement = 0;
        warningsAboutInvalidSnapshot = 0;
        KConfigGroup group = KSharedConfig::openConfig()->group(QStringLiteral("ThunderbirdCalendarPlugin"));
        group.writeEntry(QStringLiteral("showStaleEvents"), showStaleEvents);
        group.deleteEntry(QStringLiteral("showMultiDayEventsOnEveryDay"));
        group.sync();
        plugin = std::make_unique<ThunderbirdCalendarEventsPlugin>();
        plugin->setSynchronousLoading(synchronous);
        Recorder *rec = &recorder;
        QObject::connect(plugin.get(), &CalendarEvents::CalendarEventsPlugin::dataReady, plugin.get(),
                         [rec](const QMultiHash<QDate, CalendarEvents::EventData> &data) {
                             for (auto it = data.cbegin(); it != data.cend(); ++it) {
                                 const CalendarEvents::EventData &event = it.value();
                                 rec->titleByUid.insert(event.uid(), event.title());
                                 rec->added << event.title();
                                 rec->shown.insert(it.key(), event);
                             }
                         });
        QObject::connect(plugin.get(), &CalendarEvents::CalendarEventsPlugin::eventModified, plugin.get(),
                         [rec](const CalendarEvents::EventData &event) {
                             rec->titleByUid.insert(event.uid(), event.title());
                             rec->modified << event.title();
                             for (auto it = rec->shown.begin(); it != rec->shown.end(); ++it) {
                                 if (it->uid() == event.uid()) {
                                     *it = event;
                                 }
                             }
                         });
        QObject::connect(plugin.get(), &CalendarEvents::CalendarEventsPlugin::eventRemoved, plugin.get(),
                         [rec](const QString &uid) {
                             rec->removed << rec->titleByUid.value(uid, QStringLiteral("<unknown uid %1>").arg(uid));
                             for (auto it = rec->shown.begin(); it != rec->shown.end();) {
                                 it = it->uid() == uid ? rec->shown.erase(it) : std::next(it);
                             }
                         });
    }

    // Loads the visible range from the snapshot on disk.
    void load(const QJsonObject &snapshot)
    {
        base = writeSnapshot(snapshot);
        chain = base;
        plugin->loadEventsForDateRange(QDate(2026, 11, 1), QDate(2026, 12, 31));
    }

    void announce(const QString &previousRevision, const QString &revision, const std::optional<QJsonValue> &staleIds)
    {
        require(QMetaObject::invokeMethod(plugin.get(), "onEventsRevision", Qt::DirectConnection,
                                          Q_ARG(QString, announcement(previousRevision, revision, staleIds))),
                QStringLiteral("could not invoke onEventsRevision"));
    }

    // The host journalled a change: append a record, then announce it.
    QString change(const QJsonArray &deltas, const QJsonArray &staleIds)
    {
        if (!QFile::exists(journalPath())) {
            writeJournalHeader(base);
        }
        const QString revision = appendJournalRecord(chain, deltas);
        announce(chain, revision, staleIds);
        chain = revision;
        return revision;
    }

    // The host rewrote the snapshot: a new base, a fresh journal, an announcement.
    QString rewrite(const QJsonObject &snapshot, const std::optional<QJsonValue> &staleIds)
    {
        const QString revision = writeSnapshot(snapshot);
        writeJournalHeader(revision);
        announce(chain, revision, staleIds);
        base = revision;
        chain = revision;
        return revision;
    }
};

// 1. Healthy -> stale with stale events hidden: the calendar's events disappear.
//    A change to a calendar's state is a snapshot rewrite on the host.
void healthyToStaleHidesEvents()
{
    Fixture f(false);
    f.load(snapshotJson({{QStringLiteral("a"), false, {eventJson("a:1:", "A1"), eventJson("a:2:", "A2")}},
                         {QStringLiteral("b"), false, {eventJson("b:1:", "B1")}}}));
    requireTitles(f.recorder.added, {"A1", "A2", "B1"}, "initial load");
    f.recorder.clear();

    f.rewrite(snapshotJson({{QStringLiteral("a"), true, {eventJson("a:1:", "A1"), eventJson("a:2:", "A2")}},
                            {QStringLiteral("b"), false, {eventJson("b:1:", "B1")}}}),
              ids({"a"}));

    requireTitles(f.recorder.removed, {"A1", "A2"}, "events of the calendar that became stale");
    require(f.recorder.added.isEmpty(), QStringLiteral("nothing should be added when a calendar becomes stale"));

    // The journal continues from the rebuilt state without a recovery.
    f.recorder.clear();
    f.change({addDelta(QStringLiteral("b"), eventJson("b:2:", "B2"))}, ids({"a"}));
    requireTitles(f.recorder.added, {"B2"}, "a journalled change after the rebuild");
    require(warningsAboutRecovery == 0, QStringLiteral("the rebuild must not need a recovery"));
}

// 2. Stale -> healthy with stale events hidden: the events come back.
void staleToHealthyShowsEvents()
{
    Fixture f(false);
    f.load(snapshotJson({{QStringLiteral("a"), true, {eventJson("a:1:", "A1"), eventJson("a:2:", "A2")}},
                         {QStringLiteral("b"), false, {eventJson("b:1:", "B1")}}}));
    requireTitles(f.recorder.added, {"B1"}, "a stale calendar's events are hidden at load");
    f.recorder.clear();

    f.rewrite(snapshotJson({{QStringLiteral("a"), false, {eventJson("a:1:", "A1"), eventJson("a:2:", "A2")}},
                            {QStringLiteral("b"), false, {eventJson("b:1:", "B1")}}}),
              ids({}));

    requireTitles(f.recorder.added, {"A1", "A2"}, "events of the calendar that became healthy");
    require(f.recorder.removed.isEmpty(), QStringLiteral("nothing should be removed when a calendar recovers"));

    f.recorder.clear();
    f.change({addDelta(QStringLiteral("a"), eventJson("a:3:", "A3"))}, ids({}));
    requireTitles(f.recorder.added, {"A3"}, "a journalled change for the recovered calendar is applied");
}

// 3. With stale events shown, a transition hides nothing and shows nothing new.
void transitionsWithStaleEventsShownChangeNothingVisible()
{
    Fixture f(true);
    f.load(snapshotJson({{QStringLiteral("a"), false, {eventJson("a:1:", "A1")}}}));
    f.recorder.clear();

    f.rewrite(snapshotJson({{QStringLiteral("a"), true, {eventJson("a:1:", "A1")}}}), ids({"a"}));
    require(f.recorder.added.isEmpty() && f.recorder.removed.isEmpty(),
            QStringLiteral("a stale transition must not add or remove events while stale events are shown"));
    f.rewrite(snapshotJson({{QStringLiteral("a"), false, {eventJson("a:1:", "A1")}}}), ids({}));
    require(f.recorder.added.isEmpty() && f.recorder.removed.isEmpty(),
            QStringLiteral("a recovery must not add or remove events while stale events are shown"));
    require(warningsAboutRecovery == 0, QStringLiteral("no recovery expected"));

    // Turning the option off afterwards hides nothing: the calendar is healthy.
    KConfigGroup group = KSharedConfig::openConfig()->group(QStringLiteral("ThunderbirdCalendarPlugin"));
    group.writeEntry(QStringLiteral("showStaleEvents"), false);
    group.sync();
    QMetaObject::invokeMethod(f.plugin.get(), "onConfigurationChanged", Qt::DirectConnection);
    require(f.recorder.removed.isEmpty(), QStringLiteral("a healthy calendar stays visible when the option is turned off"));
}

// 4. A journalled change never reads the snapshot, and the revision advances.
void journalledChangeDoesNotReadTheSnapshot()
{
    Fixture f(false);
    f.load(snapshotJson({{QStringLiteral("a"), true, {eventJson("a:1:", "A1")}},
                         {QStringLiteral("b"), false, {eventJson("b:1:", "B1")}}}));
    f.recorder.clear();
    // If the provider read the snapshot it would fail and warn, since it is gone.
    QFile::remove(cacheDirectory + QStringLiteral("/events.json"));
    f.change({addDelta(QStringLiteral("b"), eventJson("b:2:", "B2"))}, ids({"a"}));
    requireTitles(f.recorder.added, {"B2"}, "the change is read from the journal");
    // New events are inserted through dataReady, then receive one
    // eventModified follow-up so Plasma invalidates the cached agenda for the
    // event's actual date. No pre-existing event is modified or removed.
    requireTitles(f.recorder.modified, {"B2"}, "the new event receives its agenda-invalidation notification");
    require(f.recorder.removed.isEmpty(), QStringLiteral("adding an event removes nothing"));
    f.change({removeDelta(QStringLiteral("b"), eventJson("b:2:", "B2"))}, ids({"a"}));
    requireTitles(f.recorder.removed, {"B2"}, "the next change continues the chain");
    require(warningsAboutRecovery == 0 && warningsAboutInvalidSnapshot == 0, QStringLiteral("no snapshot read, no recovery"));
}

// 5. A calendar that becomes stale together with new events is rebuilt from the
//    snapshot: its events, old and new, are never shown.
void healthyToStaleTogetherWithNewEvents()
{
    Fixture f(false);
    f.load(snapshotJson({{QStringLiteral("a"), false, {eventJson("a:1:", "A1")}},
                         {QStringLiteral("b"), false, {eventJson("b:1:", "B1")}}}));
    f.recorder.clear();
    f.rewrite(snapshotJson({{QStringLiteral("a"), true, {eventJson("a:1:", "A1"), eventJson("a:2:", "A2")}},
                            {QStringLiteral("b"), false, {eventJson("b:1:", "B1")}}}),
              ids({"a"}));
    requireTitles(f.recorder.removed, {"A1"}, "only the event that was already visible is removed");
    require(!f.recorder.added.contains(QStringLiteral("A2")) && !f.recorder.modified.contains(QStringLiteral("A2")),
            QStringLiteral("the new event of a calendar that is becoming stale must never be published"));
}

// 5b. The same for a calendar that becomes healthy: each event is published once.
void staleToHealthyTogetherWithNewEvents()
{
    Fixture f(false);
    f.load(snapshotJson({{QStringLiteral("a"), true, {eventJson("a:1:", "A1")}},
                         {QStringLiteral("b"), false, {eventJson("b:1:", "B1")}}}));
    f.recorder.clear();
    f.rewrite(snapshotJson({{QStringLiteral("a"), false, {eventJson("a:1:", "A1"), eventJson("a:2:", "A2")}},
                            {QStringLiteral("b"), false, {eventJson("b:1:", "B1")}}}),
              ids({}));
    requireTitles(f.recorder.added, {"A1", "A2"}, "each event of the recovered calendar is published exactly once");
    require(f.recorder.removed.isEmpty(), QStringLiteral("nothing is removed when a calendar recovers"));
}

// 6. One announcement may cover several records; later records are not applied early.
void announcementCoversExactlyItsRecords()
{
    Fixture f(false);
    f.load(snapshotJson({{QStringLiteral("a"), false, {eventJson("a:1:", "A1")}}}));
    f.recorder.clear();
    writeJournalHeader(f.base);
    const QString first = appendJournalRecord(f.chain, {addDelta(QStringLiteral("a"), eventJson("a:2:", "A2"))});
    const QString second = appendJournalRecord(first, {addDelta(QStringLiteral("a"), eventJson("a:3:", "A3"))});
    const QString third = appendJournalRecord(second, {addDelta(QStringLiteral("a"), eventJson("a:4:", "A4"))});

    f.announce(f.chain, second, ids({}));   // covers two records and stops before the third
    requireTitles(f.recorder.added, {"A2", "A3"}, "an announcement applies the records up to its revision");
    f.recorder.clear();
    f.announce(second, third, ids({}));
    requireTitles(f.recorder.added, {"A4"}, "the remaining record is applied by the next announcement");
    require(warningsAboutRecovery == 0, QStringLiteral("no recovery expected"));
}

// 6b. The provider may only call the cache reconciled when it has caught up with
//     the journal. If the journal already holds a record whose announcement is
//     lost, the next poll must recover it.
void lostAnnouncementIsRecoveredByThePoll()
{
    {   // The announcement of the second record is lost.
        Fixture f(false);
        f.load(snapshotJson({{QStringLiteral("a"), false, {eventJson("a:1:", "A1")}}}));
        f.recorder.clear();
        writeJournalHeader(f.base);
        const QString first = appendJournalRecord(f.chain, {addDelta(QStringLiteral("a"), eventJson("a:2:", "A2"))});
        appendJournalRecord(first, {addDelta(QStringLiteral("a"), eventJson("a:3:", "A3"))});   // announcement lost

        f.announce(f.chain, first, ids({}));
        requireTitles(f.recorder.added, {"A2"}, "only the announced record is applied");
        f.recorder.clear();

        require(QMetaObject::invokeMethod(f.plugin.get(), "onCachePoll", Qt::DirectConnection),
                QStringLiteral("could not invoke onCachePoll"));
        requireTitles(f.recorder.added, {"A3"}, "the poll recovers the record whose announcement was lost");
        require(f.recorder.removed.isEmpty(), QStringLiteral("nothing is removed by the recovery"));

        f.recorder.clear();
        QMetaObject::invokeMethod(f.plugin.get(), "onCachePoll", Qt::DirectConnection);
        require(f.recorder.silent(), QStringLiteral("once recovered, a further poll finds nothing to do"));
    }
    {   // Control: when every announcement arrives, the poll has nothing to recover.
        Fixture f(false);
        f.load(snapshotJson({{QStringLiteral("a"), false, {eventJson("a:1:", "A1")}}}));
        f.recorder.clear();
        writeJournalHeader(f.base);
        const QString first = appendJournalRecord(f.chain, {addDelta(QStringLiteral("a"), eventJson("a:2:", "A2"))});
        const QString second = appendJournalRecord(first, {addDelta(QStringLiteral("a"), eventJson("a:3:", "A3"))});
        f.announce(f.chain, first, ids({}));
        f.announce(first, second, ids({}));
        requireTitles(f.recorder.added, {"A2", "A3"}, "both announced records are applied");
        f.recorder.clear();
        QMetaObject::invokeMethod(f.plugin.get(), "onCachePoll", Qt::DirectConnection);
        require(f.recorder.silent(), QStringLiteral("a provider that has caught up needs no recovery"));
    }
}

// 6c. A host may compact after emitting EventsRevision but before Plasma handles
//     the queued signal. The old journal tail is then gone, so the provider must
//     recover the compacted snapshot rather than silently losing the change.
void compactionBeforeAnnouncementIsProcessedReconciles()
{
    Fixture f(false);
    f.load(snapshotJson({{QStringLiteral("a"), false, {eventJson("a:1:", "A1")}}}));
    f.recorder.clear();

    writeJournalHeader(f.base);
    const QString compactedRevision = appendJournalRecord(
        f.chain, {addDelta(QStringLiteral("a"), eventJson("a:2:", "A2"))});

    // Model the host's atomic compaction before the queued D-Bus notification is
    // dispatched: events.json now contains the effective state and the journal
    // has been reset to a header based on that state.
    writeCompactedSnapshot(
        snapshotJson({{QStringLiteral("a"), false, {eventJson("a:1:", "A1"), eventJson("a:2:", "A2")}}}),
        compactedRevision);
    writeJournalHeader(compactedRevision);

    f.announce(f.chain, compactedRevision, ids({}));
    requireTitles(f.recorder.added, {"A2"},
                  "the compacted snapshot recovers the event whose journal record was removed before delivery");
    requireTitles(f.recorder.modified, {"A2"},
                  "snapshot recovery refreshes only what changed: the newly discovered event, not the unchanged A1");
    require(f.recorder.removed.isEmpty(), QStringLiteral("compaction recovery removes no events"));
    require(warningsAboutInvalidSnapshot == 0,
            QStringLiteral("a valid compacted snapshot is not reported as invalid"));

    f.recorder.clear();
    require(QMetaObject::invokeMethod(f.plugin.get(), "onCachePoll", Qt::DirectConnection),
            QStringLiteral("could not invoke onCachePoll after compaction recovery"));
    require(f.recorder.silent(), QStringLiteral("a completed compaction recovery is not repeated by the next poll"));
}

// 6d. A journalled modification among many unchanged events emits exactly one
//     eventModified notification and no add/remove notifications.
void oneJournalledModificationEmitsOneNotification()
{
    QList<QJsonObject> initialEvents;
    initialEvents.reserve(32);
    for (int index = 0; index < 32; ++index) {
        const QByteArray uid = QStringLiteral("a:%1:").arg(index).toLatin1();
        const QByteArray title = QStringLiteral("Event %1").arg(index).toLatin1();
        initialEvents.append(eventJson(uid.constData(), title.constData()));
    }

    Fixture f(false);
    f.load(snapshotJson({{QStringLiteral("a"), false, initialEvents}}));
    f.recorder.clear();

    const QJsonObject previous = initialEvents.at(17);
    QJsonObject changed = previous;
    changed.insert(QStringLiteral("title"), QStringLiteral("Changed event 17"));
    f.change({modifyDelta(QStringLiteral("a"), previous, changed)}, ids({}));

    requireTitles(f.recorder.modified, {"Changed event 17"},
                  "the changed event is the only eventModified notification");
    require(f.recorder.added.isEmpty(), QStringLiteral("a modification must not publish dataReady additions"));
    require(f.recorder.removed.isEmpty(), QStringLiteral("a modification must not remove events"));
}

// 7. Announcements that cannot be followed rebuild the view from the snapshot.
void unfollowableAnnouncementsReconcile()
{
    {   // The journal holds no record for the announced revision.
        Fixture f(false);
        f.load(snapshotJson({{QStringLiteral("a"), false, {eventJson("a:1:", "A1")}}}));
        f.recorder.clear();
        const QString revision = writeSnapshot(snapshotJson({{QStringLiteral("a"), true, {eventJson("a:1:", "A1")}}}));
        f.announce(f.chain, revision, ids({"a"}));
        requireTitles(f.recorder.removed, {"A1"}, "the view is rebuilt from the snapshot when no journal record exists");
    }
    {   // The announcement does not continue the revision the provider has shown.
        Fixture f(false);
        f.load(snapshotJson({{QStringLiteral("a"), false, {eventJson("a:1:", "A1")}}}));
        f.recorder.clear();
        const QString revision = writeSnapshot(snapshotJson({{QStringLiteral("a"), true, {eventJson("a:1:", "A1")}}}));
        f.announce(QStringLiteral("a-revision-the-provider-never-saw"), revision, ids({"a"}));
        requireTitles(f.recorder.removed, {"A1"}, "an out-of-sequence announcement is repaired from the snapshot");
    }
    {   // A damaged journal record is not applied.
        Fixture f(false);
        f.load(snapshotJson({{QStringLiteral("a"), false, {eventJson("a:1:", "A1")}}}));
        f.recorder.clear();
        writeJournalHeader(f.base);
        const QString revision = appendJournalRecord(f.chain, {addDelta(QStringLiteral("a"), eventJson("a:2:", "A2"))});
        QFile journal(journalPath());
        require(journal.open(QIODevice::ReadWrite), QStringLiteral("could not reopen the journal"));
        QByteArray contents = journal.readAll();
        contents.replace("A2", "XX");   // changes the record after its checksum was written
        journal.resize(0);
        journal.write(contents);
        journal.close();
        f.announce(f.chain, revision, ids({}));
        require(!f.recorder.added.contains(QStringLiteral("XX")) && !f.recorder.added.contains(QStringLiteral("A2")),
                QStringLiteral("a record that fails its checksum must not be applied"));
    }
}

// 8. An announcement without a valid stale list is not applied and does not advance
//    the revision.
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
        f.load(snapshotJson({{QStringLiteral("a"), false, {eventJson("a:1:", "A1")}}}));
        f.recorder.clear();
        writeJournalHeader(f.base);
        const QString revision = appendJournalRecord(f.chain, {addDelta(QStringLiteral("a"), eventJson("a:2:", "A2"))});
        f.announce(f.chain, revision, invalid);
        require(f.recorder.silent(), QStringLiteral("an announcement without a valid staleCalendarIds list must not be applied"));
        require(warningsAboutMalformedAnnouncement == 1, QStringLiteral("the malformed revision announcement must be logged"));

        // The revision did not advance, so the same record is still applied.
        f.announce(f.chain, revision, ids({}));
        requireTitles(f.recorder.added, {"A2"}, "a valid announcement of the same record is applied");
    }
}

// 9. A malformed announcement is not applied, but the provider must not stay out of
//    step: the next cache poll sees that the cache changed and recovers the correct
//    visibility from the snapshot.
void missingStaleListRecoversThroughCachePoll()
{
    Fixture f(false);
    f.load(snapshotJson({{QStringLiteral("a"), false, {eventJson("a:1:", "A1")}},
                         {QStringLiteral("b"), false, {eventJson("b:1:", "B1")}}}));
    f.recorder.clear();
    const QString after = writeSnapshot(snapshotJson({{QStringLiteral("a"), true, {eventJson("a:1:", "A1")}},
                                                      {QStringLiteral("b"), false, {eventJson("b:1:", "B1")}}}));
    f.announce(f.chain, after, std::nullopt);
    require(f.recorder.silent(), QStringLiteral("the invalid announcement must not be applied"));
    require(warningsAboutMalformedAnnouncement == 1, QStringLiteral("the malformed revision announcement must be logged"));

    require(QMetaObject::invokeMethod(f.plugin.get(), "onCachePoll", Qt::DirectConnection),
            QStringLiteral("could not invoke onCachePoll"));
    requireTitles(f.recorder.removed, {"A1"}, "the poll recovers the stale calendar's visibility from the snapshot");
    require(f.recorder.added.isEmpty(), QStringLiteral("recovery must not add anything here"));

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

// 15. Loads run on a worker thread: a request publishes nothing by itself, and
//     the event loop delivers the result.
void loadingRunsInTheBackground()
{
    Fixture f(false, false);
    f.load(snapshotJson({{QStringLiteral("a"), false, {eventJson("a:1:", "A1")}}}));
    require(f.recorder.silent(), QStringLiteral("a load must not publish before the event loop delivers its result"));
    require(f.plugin->hasPendingWork(), QStringLiteral("the load must be pending"));
    waitUntilIdle(*f.plugin);
    requireTitles(f.recorder.added, {"A1"}, "the result of a background load");
    require(f.recorder.removed.isEmpty(), QStringLiteral("a first load removes nothing"));
}

// 16. A revision announcement that arrives during a load describes a change to
//     the view the load is about to replace. It waits, and is then processed
//     against the loaded view: whether the load read the journal record or not,
//     every event ends up published once.
void announcementDuringLoadWaits()
{
    Fixture f(false, false);
    f.load(snapshotJson({{QStringLiteral("a"), false, {eventJson("a:1:", "A1")}}}));
    waitUntilIdle(*f.plugin);
    requireTitles(f.recorder.added, {"A1"}, "initial load");
    f.recorder.clear();

    // Plasma asks again for the same range, which starts a load that the event
    // loop has not delivered yet; then the host journals a change.
    f.plugin->loadEventsForDateRange(QDate(2026, 11, 1), QDate(2026, 12, 31));
    require(f.plugin->hasPendingWork(), QStringLiteral("the second request must start a load"));
    f.change({addDelta(QStringLiteral("a"), eventJson("a:2:", "A2"))}, QJsonArray());
    require(f.recorder.silent(), QStringLiteral("the announcement must wait for the running load"));

    waitUntilIdle(*f.plugin);
    requireTitles(f.recorder.added, {"A1", "A2"}, "the range is republished and the journalled event arrives once");
    require(f.recorder.removed.isEmpty(), QStringLiteral("nothing may be removed"));
    require(warningsAboutRecovery == 0, QStringLiteral("no recovery expected"));
}

// 17. The result of a load for a range that Plasma has since replaced is dropped.
void rangeChangeDuringLoadDropsTheStaleResult()
{
    Fixture f(false, false);
    f.load(snapshotJson({{QStringLiteral("a"), false, {eventJson("a:1:", "A1")}}}));
    f.plugin->loadEventsForDateRange(QDate(2027, 1, 1), QDate(2027, 1, 31));
    waitUntilIdle(*f.plugin);
    require(f.recorder.added.isEmpty(),
            QStringLiteral("events of the replaced range must not be published, saw %1").arg(joined(f.recorder.added)));
}

// 18. A change that nobody announced is found by the file watches. The cache
//     directory exists when the provider starts, so it is watched from the
//     beginning; the safety-net timer only runs every 30 seconds then, so the
//     change is found by the watch or not within the time allowed.
void unannouncedChangeIsFoundByTheFileWatch()
{
    Fixture f(false, false, true);
    f.load(snapshotJson({{QStringLiteral("a"), false, {eventJson("a:1:", "A1")}}}));
    waitUntilIdle(*f.plugin);
    requireTitles(f.recorder.added, {"A1"}, "initial load");
    processEventsFor(200); // let the watches for the new files be set up
    f.recorder.clear();

    writeSnapshot(snapshotJson({{QStringLiteral("a"), false, {eventJson("a:1:", "A1"), eventJson("a:2:", "B1")}}}));
    QElapsedTimer timer;
    timer.start();
    while (!f.recorder.added.contains(QStringLiteral("B1"))) {
        require(timer.elapsed() < 15000,
                QStringLiteral("a change to the cache was not noticed by the file watch within 15 seconds"));
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        QThread::msleep(5);
    }
    waitUntilIdle(*f.plugin);
    requireTitles(f.recorder.added, {"B1"}, "only the new event is added");
    require(f.recorder.removed.isEmpty(), QStringLiteral("nothing may be removed"));
}

// 19. Where the cache directory does not exist yet it cannot be watched, and
//     the timer polls at the fast interval until it does.
void unannouncedChangeIsFoundByThePollTimer()
{
    Fixture f(false, false);
    f.load(snapshotJson({{QStringLiteral("a"), false, {eventJson("a:1:", "A1")}}}));
    waitUntilIdle(*f.plugin);
    requireTitles(f.recorder.added, {"A1"}, "initial load");
    f.recorder.clear();

    writeSnapshot(snapshotJson({{QStringLiteral("a"), false, {eventJson("a:1:", "A1"), eventJson("a:2:", "B1")}}}));
    QElapsedTimer timer;
    timer.start();
    while (!f.recorder.added.contains(QStringLiteral("B1"))) {
        require(timer.elapsed() < 15000,
                QStringLiteral("a change to the cache was not noticed within 15 seconds"));
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        QThread::msleep(5);
    }
    waitUntilIdle(*f.plugin);
    requireTitles(f.recorder.added, {"B1"}, "only the new event is added");
}

// 20. A snapshot above the size limit is refused before it is read.
void oversizedSnapshotIsRefused()
{
    Fixture f(false);
    QDir().mkpath(cacheDirectory);
    const QString path = cacheDirectory + QStringLiteral("/events.json");
    {
        QFile file(path);
        require(file.open(QIODevice::WriteOnly | QIODevice::Truncate), QStringLiteral("could not write the oversized snapshot"));
        file.write("{\"padding\":\"");
        const QByteArray chunk(1024 * 1024, 'x');
        for (qint64 written = 0; written <= ThunderbirdCalendar::MaxSnapshotBytes; written += chunk.size()) {
            file.write(chunk);
        }
        file.write("\"}");
    }
    f.plugin->loadEventsForDateRange(QDate(2026, 11, 1), QDate(2026, 12, 31));
    require(f.recorder.silent(), QStringLiteral("an oversized snapshot must not be used"));
    require(warningsAboutInvalidSnapshot >= 1, QStringLiteral("the refused snapshot must be logged"));
    QFile::remove(path);
}

// Helpers for the tests below: events on different days, and many events.
QJsonObject onDay(QJsonObject event, int day)
{
    const QString d = QStringLiteral("%1").arg(day, 2, 10, QLatin1Char('0'));
    event.insert(QStringLiteral("start"), QStringLiteral("2026-11-%1T12:00:00.000Z").arg(d));
    event.insert(QStringLiteral("end"), QStringLiteral("2026-11-%1T13:00:00.000Z").arg(d));
    return event;
}

QList<QJsonObject> manyEvents(const QString &prefix, int count, int firstDay = 20, int days = 1)
{
    QList<QJsonObject> events;
    events.reserve(count);
    for (int index = 0; index < count; ++index) {
        const QByteArray uid = QStringLiteral("%1:%2:").arg(prefix).arg(index).toLatin1();
        const QByteArray title = QStringLiteral("%1 %2").arg(prefix).arg(index).toLatin1();
        events.append(onDay(eventJson(uid.constData(), title.constData()), firstDay + index % days));
    }
    return events;
}

void rewriteAndPoll(Fixture &f, const QJsonObject &snapshot)
{
    writeSnapshot(snapshot);
    require(QMetaObject::invokeMethod(f.plugin.get(), "onCachePoll", Qt::DirectConnection),
            QStringLiteral("could not invoke onCachePoll"));
}

// 21. A snapshot that the host rewrote is compared with what Plasma has been
//     shown, event by event. Only events that were added, removed or changed
//     are sent; the others are not republished.
void reconcileEmitsOnlyWhatChanged()
{
    QList<QJsonObject> events = manyEvents(QStringLiteral("e"), 32);
    Fixture f(false);
    f.load(snapshotJson({{QStringLiteral("a"), false, events}}));
    f.recorder.clear();

    QList<QJsonObject> rewritten = events;
    QJsonObject changed = rewritten.at(5);
    changed.insert(QStringLiteral("title"), QStringLiteral("Changed event 5"));
    rewritten[5] = changed;
    rewritten.removeAt(9);
    rewritten.append(eventJson("e:100:", "New event"));
    rewriteAndPoll(f, snapshotJson({{QStringLiteral("a"), false, rewritten}}));

    requireTitles(f.recorder.added, {"New event"}, "the new event is delivered by dataReady");
    requireTitles(f.recorder.removed, {"e 9"}, "the removed event is removed");
    requireTitles(f.recorder.modified, {"Changed event 5", "New event"},
                  "the changed event, and the agenda refresh for the new one: none of the 30 unchanged events");
    require(warningsAboutRecovery == 0, QStringLiteral("no recovery expected"));
}

// 22. A rewrite that changes no event sends nothing, however many events there are.
void aRewriteThatChangesNoEventIsSilent()
{
    const QList<QJsonObject> events = manyEvents(QStringLiteral("e"), 50);
    Fixture f(false);
    f.load(snapshotJson({{QStringLiteral("a"), false, events}}));
    f.recorder.clear();

    // A new calendar without events gives the snapshot a new revision.
    rewriteAndPoll(f, snapshotJson({{QStringLiteral("a"), false, events}, {QStringLiteral("b"), false, {}}}));
    require(f.recorder.silent(),
            QStringLiteral("a rewrite that changes no event must not republish them, saw %1 added, %2 modified, %3 removed")
                .arg(f.recorder.added.size()).arg(f.recorder.modified.size()).arg(f.recorder.removed.size()));

    // The rewrite is remembered: the next poll finds nothing to do.
    QMetaObject::invokeMethod(f.plugin.get(), "onCachePoll", Qt::DirectConnection);
    require(f.recorder.silent(), QStringLiteral("a reconciled cache is not reconciled again"));
}

// 23. Many new events: dataReady() inserts them all, and one eventModified() per
//     start date refreshes the agenda. A few new events are notified one by one.
void bulkAdditionsAreNotifiedOncePerDate()
{
    {
        Fixture f(false);
        f.load(snapshotJson({{QStringLiteral("a"), false, {eventJson("a:1:", "A1")}}}));
        f.recorder.clear();
        QList<QJsonObject> events = manyEvents(QStringLiteral("n"), 300, 21, 3);
        events.prepend(eventJson("a:1:", "A1"));
        rewriteAndPoll(f, snapshotJson({{QStringLiteral("a"), false, events}}));
        require(f.recorder.added.size() == 300,
                QStringLiteral("all 300 new events are delivered, saw %1").arg(f.recorder.added.size()));
        require(f.recorder.modified.size() == 3,
                QStringLiteral("one notification for each of the 3 start dates, saw %1").arg(f.recorder.modified.size()));
        require(f.recorder.removed.isEmpty(), QStringLiteral("nothing is removed"));
    }
    {
        Fixture f(false);
        f.load(snapshotJson({{QStringLiteral("a"), false, {eventJson("a:1:", "A1")}}}));
        f.recorder.clear();
        QList<QJsonObject> events = manyEvents(QStringLiteral("n"), 150, 21, 3);
        events.prepend(eventJson("a:1:", "A1"));
        rewriteAndPoll(f, snapshotJson({{QStringLiteral("a"), false, events}}));
        require(f.recorder.added.size() == 150 && f.recorder.modified.size() == 150,
                QStringLiteral("a few new events are notified one by one, saw %1 added and %2 modified")
                    .arg(f.recorder.added.size()).arg(f.recorder.modified.size()));
    }
}

// 24. A large update is delivered in slices, in order, with the event loop in
//     between. The limit is two signals per slice, so the 1,000 events (ten
//     dataReady chunks) need five slices.
void largeUpdateIsDeliveredInSlices()
{
    Fixture f(false);
    f.plugin->setEmissionSlice(1000, 2);
    f.load(snapshotJson({{QStringLiteral("a"), false, manyEvents(QStringLiteral("big"), 1000)}}));
    require(f.recorder.added.size() == 200,
            QStringLiteral("the first slice delivers two chunks of 100 events, saw %1").arg(f.recorder.added.size()));
    require(f.plugin->hasPendingWork(), QStringLiteral("the rest of the update must be waiting"));

    waitUntilIdle(*f.plugin);
    require(f.recorder.added.size() == 1000,
            QStringLiteral("all events arrive, saw %1").arg(f.recorder.added.size()));
    QStringList unique = f.recorder.added;
    unique.removeDuplicates();
    require(unique.size() == 1000, QStringLiteral("no event is delivered twice"));
    require(f.recorder.removed.isEmpty() && f.recorder.modified.isEmpty(), QStringLiteral("a publication only delivers events"));
}

// 25. Plasma clears its model when it asks for another range. Signals that were
//     still waiting belong to the old range and are dropped.
void aNewRangeRequestDropsTheWaitingSignals()
{
    Fixture f(false);
    f.plugin->setEmissionSlice(1000, 2);
    f.load(snapshotJson({{QStringLiteral("a"), false, manyEvents(QStringLiteral("big"), 1000)}}));
    require(f.recorder.added.size() == 200, QStringLiteral("the first slice is delivered"));

    f.plugin->loadEventsForDateRange(QDate(2027, 1, 1), QDate(2027, 1, 31));
    waitUntilIdle(*f.plugin);
    require(f.recorder.added.size() == 200,
            QStringLiteral("the chunks of the old range must not arrive after the request, saw %1").arg(f.recorder.added.size()));
}

// 26. Signals are delivered in the order in which they were produced, even
//     when the update takes several slices: removals, then additions, then changes.
void slicedDeliveryKeepsTheOrder()
{
    QList<QJsonObject> events = manyEvents(QStringLiteral("e"), 40);
    Fixture f(false);
    f.load(snapshotJson({{QStringLiteral("a"), false, events}}));
    f.recorder.clear();

    QStringList order;
    QObject::connect(f.plugin.get(), &CalendarEvents::CalendarEventsPlugin::eventRemoved, f.plugin.get(),
                     [&order](const QString &) { order << QStringLiteral("removed"); });
    QObject::connect(f.plugin.get(), &CalendarEvents::CalendarEventsPlugin::dataReady, f.plugin.get(),
                     [&order](const QMultiHash<QDate, CalendarEvents::EventData> &) { order << QStringLiteral("dataReady"); });
    QObject::connect(f.plugin.get(), &CalendarEvents::CalendarEventsPlugin::eventModified, f.plugin.get(),
                     [&order](const CalendarEvents::EventData &) { order << QStringLiteral("modified"); });

    f.plugin->setEmissionSlice(1000, 1);
    QList<QJsonObject> rewritten = events;
    QJsonObject changed = rewritten.at(3);
    changed.insert(QStringLiteral("title"), QStringLiteral("Changed"));
    rewritten[3] = changed;
    rewritten.removeAt(7);
    rewritten.append(eventJson("e:100:", "New event"));
    rewriteAndPoll(f, snapshotJson({{QStringLiteral("a"), false, rewritten}}));
    waitUntilIdle(*f.plugin);

    const QStringList expected{QStringLiteral("removed"), QStringLiteral("dataReady"), QStringLiteral("modified"),
                               QStringLiteral("modified")};
    require(order == expected,
            QStringLiteral("expected %1 but saw %2").arg(expected.join(QLatin1Char(',')), order.join(QLatin1Char(','))));
}

// 27. Plasma clears its model when it asks for a range again. If the
//     publication that answers fails (the cache cannot be read just then), the
//     retry must send everything again; compared with the view that Plasma held
//     before it cleared its model, it would find nothing to send.
void aFailedPublicationIsRetriedInFull()
{
    Fixture f(false);
    f.load(snapshotJson({{QStringLiteral("a"), false, {eventJson("a:1:", "A1")}}}));
    requireTitles(f.recorder.added, {"A1"}, "initial publication");
    f.recorder.clear();

    writeFileAtomically(cacheDirectory + QStringLiteral("/events.json"), "this is not json");
    f.plugin->loadEventsForDateRange(QDate(2026, 11, 1), QDate(2026, 12, 31));
    require(f.recorder.silent(), QStringLiteral("an unreadable cache publishes nothing"));

    // The cache fingerprint is the size and the modification time in
    // milliseconds, so the repaired snapshot must differ in size from the one
    // that was reconciled before, or a very fast test could not tell them apart.
    rewriteAndPoll(f, snapshotJson({{QStringLiteral("a"), false, {eventJson("a:1:", "A1")}},
                                    {QStringLiteral("b"), false, {}}}));
    requireTitles(f.recorder.added, {"A1"},
                  "the retry delivers the event again, because Plasma cleared its model when it asked");
    require(f.recorder.removed.isEmpty(), QStringLiteral("nothing is removed"));
}

// 28. Two requests for the same range while the first load runs: Plasma cleared
//     its model for the second, so only the publication of the second may
//     arrive. Delivering both would put every event into the model twice.
void aRepeatedRequestDuringALoadDeliversOnce()
{
    Fixture f(false, false);
    f.load(snapshotJson({{QStringLiteral("a"), false, {eventJson("a:1:", "A1"), eventJson("a:2:", "A2")}}}));
    f.plugin->loadEventsForDateRange(QDate(2026, 11, 1), QDate(2026, 12, 31));
    waitUntilIdle(*f.plugin);
    requireTitles(f.recorder.added, {"A1", "A2"}, "each event is delivered once, by the last publication");
}

// --- Multi-day events ----------------------------------------------------

QJsonObject spanJson(const char *uid, const char *title, const char *start, const char *end, bool allDay)
{
    QJsonObject event = eventJson(uid, title);
    event.insert(QStringLiteral("start"), QString::fromLatin1(start));
    event.insert(QStringLiteral("end"), QString::fromLatin1(end));
    event.insert(QStringLiteral("allDay"), allDay);
    return event;
}

// Three days (DTEND is exclusive), two days across midnight, and one day.
QJsonObject holiday(const char *end = "2026-11-13") { return spanJson("a:h:", "Holiday", "2026-11-10", end, true); }
QJsonObject nightShift() { return spanJson("a:n:", "Night", "2026-11-18T22:00:00.000Z", "2026-11-19T02:00:00.000Z", false); }
QJsonObject meeting() { return eventJson("a:m:", "Meeting"); } // 20 November

QJsonObject oneCalendar(const QList<QJsonObject> &events)
{
    return snapshotJson({{QStringLiteral("a"), false, events}});
}

// "title@MM-dd" for every entry on screen.
void requireShown(const Fixture &f, std::initializer_list<const char *> expected, const char *what)
{
    QStringList actual;
    for (auto it = f.recorder.shown.cbegin(); it != f.recorder.shown.cend(); ++it) {
        actual << it->title() + QLatin1Char('@') + it.key().toString(QStringLiteral("MM-dd"));
    }
    requireTitles(actual, expected, what);
}

void setEveryDay(bool everyDay)
{
    KConfigGroup group = KSharedConfig::openConfig()->group(QStringLiteral("ThunderbirdCalendarPlugin"));
    group.writeEntry(QStringLiteral("showMultiDayEventsOnEveryDay"), everyDay);
    group.sync();
}

void configurationChanged(Fixture &f)
{
    require(QMetaObject::invokeMethod(f.plugin.get(), "onConfigurationChanged", Qt::DirectConnection),
            QStringLiteral("could not invoke onConfigurationChanged"));
}

void multiDayEventsAreShownOnEveryDay()
{
    Fixture f(true);
    f.load(oneCalendar({holiday(), nightShift(), meeting()}));
    requireShown(f, {"Holiday@11-10", "Holiday@11-11", "Holiday@11-12", "Night@11-18", "Night@11-19", "Meeting@11-20"},
                 "every day of each event");
    for (const CalendarEvents::EventData &event : std::as_const(f.recorder.shown)) {
        require(event.isAllDay() == (event.title() == QStringLiteral("Holiday")),
                QStringLiteral("only the all-day event is all day, on each of its days"));
    }
}

void multiDayEventsCanBeShownOnTheFirstDayOnly()
{
    Fixture f(true);
    setEveryDay(false);
    f.load(oneCalendar({holiday(), nightShift(), meeting()}));
    requireShown(f, {"Holiday@11-10", "Night@11-18", "Meeting@11-20"}, "first days only");
    for (const CalendarEvents::EventData &event : std::as_const(f.recorder.shown)) {
        require(!event.isAllDay(), QStringLiteral("a multi-day event entered once is not flagged all day"));
    }
}

void multiDayEventsAreClippedToTheRequestedDates()
{
    // The fixture requests 1 November to 31 December.
    const QJsonObject before = spanJson("a:b:", "Before", "2026-10-29", "2026-11-03", true);
    const QJsonObject after = spanJson("a:z:", "After", "2026-12-30", "2027-01-05", true);
    Fixture f(true);
    f.load(oneCalendar({before, after}));
    requireShown(f, {"Before@11-01", "Before@11-02", "After@12-30", "After@12-31"}, "clipped to the range");

    // Entered once, an event that began earlier stays under its first day,
    // which Plasma does not show.
    Fixture once(true);
    setEveryDay(false);
    once.load(oneCalendar({before}));
    requireShown(once, {"Before@10-29"}, "keyed by the first day");
}

void changingTheMultiDaySettingUpdatesTheView()
{
    Fixture f(true);
    f.load(oneCalendar({holiday(), meeting()}));
    f.recorder.clear();

    setEveryDay(false);
    configurationChanged(f);
    requireShown(f, {"Holiday@11-10", "Meeting@11-20"}, "after switching the setting off");
    requireTitles(f.recorder.removed, {"Holiday"}, "only the multi-day event is replaced");
    require(!f.recorder.added.contains(QStringLiteral("Meeting")), QStringLiteral("a single-day event is left alone"));

    f.recorder.clear();
    setEveryDay(true);
    configurationChanged(f);
    requireShown(f, {"Holiday@11-10", "Holiday@11-11", "Holiday@11-12", "Meeting@11-20"}, "after switching it on again");

    f.recorder.clear();
    configurationChanged(f);
    require(f.recorder.silent(), QStringLiteral("an unchanged setting sends nothing"));
}

void journalledChangesToMultiDayEvents()
{
    Fixture f(true);
    f.load(oneCalendar({holiday(), meeting()}));
    f.recorder.clear();
    const QString a = QStringLiteral("a");

    f.change({modifyDelta(a, holiday(), holiday("2026-11-15"))}, ids({}));
    requireShown(f, {"Holiday@11-10", "Holiday@11-11", "Holiday@11-12", "Holiday@11-13", "Holiday@11-14", "Meeting@11-20"},
                 "a longer event");

    f.change({modifyDelta(a, holiday("2026-11-15"), holiday("2026-11-12"))}, ids({}));
    requireShown(f, {"Holiday@11-10", "Holiday@11-11", "Meeting@11-20"}, "a shorter event");

    f.recorder.clear();
    QJsonObject renamed = holiday("2026-11-12");
    renamed.insert(QStringLiteral("title"), QStringLiteral("Leave"));
    f.change({modifyDelta(a, holiday("2026-11-12"), renamed)}, ids({}));
    requireShown(f, {"Leave@11-10", "Leave@11-11", "Meeting@11-20"}, "a renamed event");
    requireTitles(f.recorder.modified, {"Leave"}, "one notification changes every date");
    require(f.recorder.added.isEmpty() && f.recorder.removed.isEmpty(), QStringLiteral("a rename is not a move"));

    f.change({removeDelta(a, renamed)}, ids({}));
    requireShown(f, {"Meeting@11-20"}, "a removed event");

    f.recorder.clear();
    f.change({addDelta(a, holiday())}, ids({}));
    requireTitles(f.recorder.modified, {"Holiday"}, "one notification for an event added on three dates");
    requireShown(f, {"Holiday@11-10", "Holiday@11-11", "Holiday@11-12", "Meeting@11-20"}, "an added event");
    require(warningsAboutRecovery == 0, QStringLiteral("no recovery should be needed"));
}

void rewrittenSnapshotsUpdateMultiDayEvents()
{
    Fixture f(true);
    f.load(oneCalendar({holiday(), meeting()}));
    f.recorder.clear();

    f.rewrite(oneCalendar({holiday("2026-11-14"), meeting()}), ids({}));
    requireShown(f, {"Holiday@11-10", "Holiday@11-11", "Holiday@11-12", "Holiday@11-13", "Meeting@11-20"},
                 "a longer event after a rewrite");

    f.recorder.clear();
    QJsonObject renamed = holiday("2026-11-14");
    renamed.insert(QStringLiteral("title"), QStringLiteral("Leave"));
    f.rewrite(oneCalendar({renamed, meeting()}), ids({}));
    requireShown(f, {"Leave@11-10", "Leave@11-11", "Leave@11-12", "Leave@11-13", "Meeting@11-20"}, "a renamed event");
    requireTitles(f.recorder.modified, {"Leave"}, "one notification for a change seen on four dates");
}

void bulkMultiDayAdditionsCoverEveryDate()
{
    // More events than the per-event limit, all on the same ten days.
    QList<QJsonObject> events;
    for (int i = 0; i < 250; ++i) {
        events << spanJson(QByteArray("a:" + QByteArray::number(i) + ':').constData(), "Span",
                           "2026-11-10", "2026-11-20", true);
    }
    Fixture f(true);
    f.load(oneCalendar({}));
    f.rewrite(oneCalendar(events), ids({}));
    require(f.recorder.shown.size() == 2500, QStringLiteral("expected 2500 entries, saw %1").arg(f.recorder.shown.size()));
    require(f.recorder.modified.size() == 1,
            QStringLiteral("one notification covers all ten dates, saw %1").arg(f.recorder.modified.size()));
}

int main(int argc, char **argv)
{
    // The provider locates its cache and configuration through the XDG
    // directories; point them at a private location before anything reads them.
    QTemporaryDir root;
    require(root.isValid(), QStringLiteral("could not create a temporary directory"));
    // The multi-day tests compare dates of timed events.
    qputenv("TZ", "UTC");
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
    transitionsWithStaleEventsShownChangeNothingVisible();
    journalledChangeDoesNotReadTheSnapshot();
    healthyToStaleTogetherWithNewEvents();
    staleToHealthyTogetherWithNewEvents();
    announcementCoversExactlyItsRecords();
    lostAnnouncementIsRecoveredByThePoll();
    compactionBeforeAnnouncementIsProcessedReconciles();
    oneJournalledModificationEmitsOneNotification();
    unfollowableAnnouncementsReconcile();
    invalidStaleListIsIgnored();
    missingStaleListRecoversThroughCachePoll();
    untrustworthyAndSupersededCacheFiles();
    loadingRunsInTheBackground();
    announcementDuringLoadWaits();
    rangeChangeDuringLoadDropsTheStaleResult();
    unannouncedChangeIsFoundByTheFileWatch();
    unannouncedChangeIsFoundByThePollTimer();
    oversizedSnapshotIsRefused();
    reconcileEmitsOnlyWhatChanged();
    aRewriteThatChangesNoEventIsSilent();
    bulkAdditionsAreNotifiedOncePerDate();
    largeUpdateIsDeliveredInSlices();
    aNewRangeRequestDropsTheWaitingSignals();
    slicedDeliveryKeepsTheOrder();
    aFailedPublicationIsRetriedInFull();
    aRepeatedRequestDuringALoadDeliversOnce();
    multiDayEventsAreShownOnEveryDay();
    multiDayEventsCanBeShownOnTheFirstDayOnly();
    multiDayEventsAreClippedToTheRequestedDates();
    changingTheMultiDaySettingUpdatesTheView();
    journalledChangesToMultiDayEvents();
    rewrittenSnapshotsUpdateMultiDayEvents();
    bulkMultiDayAdditionsCoverEveryDate();

    std::cout << "Plugin tests passed: multi-day events, stale and healthy transitions, journalled changes read without the snapshot, "
                 "announcements covering several records, lost announcements recovered by the poll, compaction before "
                 "notification processing, exact single-event modification notifications, unfollowable announcements, "
                 "invalid stale lists, recovery through the cache poll, untrustworthy or superseded cache files, loading "
                 "on a worker thread, announcements and range changes during a load, detection of unannounced changes by "
                 "file watches and by the poll timer, the snapshot size limit, reconciliation that sends only what "
                 "changed, notification once per date for bulk additions, delivery in ordered slices, and the recovery of a failed or repeated publication.\n";
    return 0;
}
