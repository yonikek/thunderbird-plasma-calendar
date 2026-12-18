/* SPDX-License-Identifier: GPL-2.0-or-later */
// Tests the journal code that the native host and the Plasma provider share:
// applying deltas to a snapshot, and replaying a journal over its snapshot.

#include "../src/cachecommon.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QList>
#include <QString>
#include <QStringList>

#include <cstdlib>
#include <iostream>

using namespace ThunderbirdCalendar;

namespace
{
void require(bool condition, const QString &message)
{
    if (!condition) {
        std::cerr << "Journal replay test failed: " << message.toStdString() << '\n';
        std::exit(EXIT_FAILURE);
    }
}

QJsonObject event(const QString &uid, const QString &title)
{
    return {{QStringLiteral("uid"), uid}, {QStringLiteral("title"), title}};
}

QJsonObject snapshotWith(const QList<QJsonObject> &events)
{
    QJsonArray array;
    for (const QJsonObject &item : events) {
        array.append(item);
    }
    return {{QStringLiteral("calendars"),
             QJsonArray{QJsonObject{{QStringLiteral("id"), QStringLiteral("cal")}, {QStringLiteral("events"), array}}}}};
}

QJsonObject delta(const QString &operation, const QJsonObject &item, const QString &calendarId = QStringLiteral("cal"))
{
    return {{QStringLiteral("operation"), operation}, {QStringLiteral("calendarId"), calendarId}, {QStringLiteral("event"), item}};
}

QStringList titles(const QJsonObject &snapshot)
{
    QStringList result;
    for (const QJsonValue &value : snapshot.value(QStringLiteral("calendars")).toArray().at(0).toObject().value(QStringLiteral("events")).toArray()) {
        result << value.toObject().value(QStringLiteral("title")).toString();
    }
    return result;
}

QByteArray line(const QJsonObject &object)
{
    return QJsonDocument(object).toJson(QJsonDocument::Compact) + '\n';
}

QByteArray header(const QString &baseRevision)
{
    return line({{QStringLiteral("type"), QStringLiteral("header")}, {QStringLiteral("baseRevision"), baseRevision}});
}

// A well-formed record continuing previousRevision. Returns its revision too.
QByteArray record(const QString &previousRevision, const QJsonArray &deltas, QString *revision)
{
    *revision = nextDeltaRevision(previousRevision, deltas);
    QJsonObject object{{QStringLiteral("type"), QStringLiteral("delta")},
                       {QStringLiteral("previousRevision"), previousRevision},
                       {QStringLiteral("revision"), *revision},
                       {QStringLiteral("deltas"), deltas}};
    object.insert(QStringLiteral("checksum"), QString::fromLatin1(journalRecordChecksum(object)));
    return line(object);
}

const QString Base = QStringLiteral("base-revision");

bool applies(QJsonObject *snapshot, const QJsonArray &deltas)
{
    QString error;
    return applyJournalDeltas(snapshot, deltas, &error);
}

void testApplyDeltas()
{
    QJsonObject snapshot = snapshotWith({event(QStringLiteral("a"), QStringLiteral("A")), event(QStringLiteral("b"), QStringLiteral("B"))});
    require(applies(&snapshot, QJsonArray{delta(QStringLiteral("add"), event(QStringLiteral("c"), QStringLiteral("C")))}), QStringLiteral("add"));
    require(titles(snapshot) == QStringList({QStringLiteral("A"), QStringLiteral("B"), QStringLiteral("C")}), QStringLiteral("an addition goes last"));
    require(applies(&snapshot, QJsonArray{delta(QStringLiteral("modify"), event(QStringLiteral("a"), QStringLiteral("A2")))}), QStringLiteral("modify"));
    require(titles(snapshot) == QStringList({QStringLiteral("A2"), QStringLiteral("B"), QStringLiteral("C")}), QStringLiteral("a modification keeps its position"));
    require(applies(&snapshot, QJsonArray{delta(QStringLiteral("remove"), event(QStringLiteral("b"), QStringLiteral("B")))}), QStringLiteral("remove"));
    require(titles(snapshot) == QStringList({QStringLiteral("A2"), QStringLiteral("C")}), QStringLiteral("a removal drops the event"));

    // A modification may state what it expects to replace.
    QJsonObject expected = delta(QStringLiteral("modify"), event(QStringLiteral("a"), QStringLiteral("A3")));
    expected.insert(QStringLiteral("previous"), event(QStringLiteral("a"), QStringLiteral("A2")));
    require(applies(&snapshot, QJsonArray{expected}), QStringLiteral("a matching previous value is accepted"));
    QJsonObject wrong = delta(QStringLiteral("modify"), event(QStringLiteral("a"), QStringLiteral("A4")));
    wrong.insert(QStringLiteral("previous"), event(QStringLiteral("a"), QStringLiteral("not what it was")));
    require(!applies(&snapshot, QJsonArray{wrong}), QStringLiteral("a mismatching previous value must be refused"));

    const QJsonObject untouched = snapshotWith({event(QStringLiteral("a"), QStringLiteral("A"))});
    const auto refused = [&untouched](const QJsonArray &deltas, const QString &what) {
        QJsonObject copy = untouched;
        require(!applies(&copy, deltas), what);
    };
    refused({delta(QStringLiteral("add"), event(QStringLiteral("a"), QStringLiteral("dup")))}, QStringLiteral("adding an existing event"));
    refused({delta(QStringLiteral("modify"), event(QStringLiteral("zz"), QStringLiteral("x")))}, QStringLiteral("modifying a missing event"));
    refused({delta(QStringLiteral("remove"), event(QStringLiteral("zz"), QStringLiteral("x")))}, QStringLiteral("removing a missing event"));
    refused({delta(QStringLiteral("add"), event(QStringLiteral("n"), QStringLiteral("x")), QStringLiteral("other"))}, QStringLiteral("an unknown calendar"));
    refused({delta(QStringLiteral("rename"), event(QStringLiteral("a"), QStringLiteral("x")))}, QStringLiteral("an unknown operation"));
    refused({delta(QStringLiteral("add"), event(QString(), QStringLiteral("x")))}, QStringLiteral("an event without a uid"));
    refused({QJsonObject{{QStringLiteral("operation"), QStringLiteral("add")}, {QStringLiteral("calendarId"), QStringLiteral("cal")}}},
            QStringLiteral("a delta without an event"));
    refused({QJsonObject{{QStringLiteral("operation"), QStringLiteral("add")}, {QStringLiteral("calendarId"), QStringLiteral("cal")},
                         {QStringLiteral("event"), QStringLiteral("not an object")}}},
            QStringLiteral("a delta whose event is not an object"));
}

void testReplay()
{
    QString revision1;
    QString revision2;
    const QByteArray first = record(Base, QJsonArray{delta(QStringLiteral("add"), event(QStringLiteral("c"), QStringLiteral("C")))}, &revision1);
    const QByteArray second = record(revision1, QJsonArray{delta(QStringLiteral("modify"), event(QStringLiteral("a"), QStringLiteral("A2")))}, &revision2);
    const QJsonObject start = snapshotWith({event(QStringLiteral("a"), QStringLiteral("A")), event(QStringLiteral("b"), QStringLiteral("B"))});

    {   // Records are applied in order.
        QJsonObject snapshot = start;
        const QByteArray contents = header(Base) + first + second;
        const JournalReplay replay = replayJournalContents(contents, Base, &snapshot);
        require(replay.outcome == JournalReplay::Outcome::Replayed, QStringLiteral("a valid journal is replayed"));
        require(replay.recordsReplayed == 2 && replay.finalRevision == revision2, QStringLiteral("two records, final revision"));
        require(replay.validBytes == contents.size() && !replay.tornTail, QStringLiteral("nothing is torn"));
        require(titles(snapshot) == QStringList({QStringLiteral("A2"), QStringLiteral("B"), QStringLiteral("C")}), QStringLiteral("deltas applied"));
        require(snapshot.value(QStringLiteral("contentRevision")).toString() == revision2, QStringLiteral("the snapshot takes the final revision"));
    }
    {   // A header alone is a valid, empty journal.
        QJsonObject snapshot = start;
        const JournalReplay replay = replayJournalContents(header(Base), Base, &snapshot);
        require(replay.outcome == JournalReplay::Outcome::Replayed && replay.recordsReplayed == 0
                    && replay.finalRevision == Base && snapshot == start,
                QStringLiteral("an empty journal changes nothing"));
    }
    {   // An unfinished last line is a torn append: everything before it is kept.
        QJsonObject snapshot = start;
        const QByteArray complete = header(Base) + first;
        const QByteArray contents = complete + second.left(second.size() / 2);
        const JournalReplay replay = replayJournalContents(contents, Base, &snapshot);
        require(replay.outcome == JournalReplay::Outcome::Replayed && replay.tornTail, QStringLiteral("a torn tail is reported"));
        require(replay.validBytes == complete.size() && replay.recordsReplayed == 1 && replay.finalRevision == revision1,
                QStringLiteral("the records before the torn tail are kept"));
        require(titles(snapshot) == QStringList({QStringLiteral("A"), QStringLiteral("B"), QStringLiteral("C")}), QStringLiteral("only intact records applied"));
    }
    {   // A journal of an older snapshot is superseded and leaves the snapshot alone.
        QJsonObject snapshot = start;
        const JournalReplay replay = replayJournalContents(header(QStringLiteral("some-older-revision")) + first, Base, &snapshot);
        require(replay.outcome == JournalReplay::Outcome::Superseded && replay.recordsReplayed == 0 && snapshot == start,
                QStringLiteral("a journal of another snapshot is superseded"));
    }

    const auto invalid = [&start](const QByteArray &contents, const QString &what) {
        QJsonObject snapshot = start;
        const JournalReplay replay = replayJournalContents(contents, Base, &snapshot);
        require(replay.outcome == JournalReplay::Outcome::Invalid && !replay.error.isEmpty(), what);
    };
    invalid(QByteArray("no newline at all"), QStringLiteral("a header without a line end"));
    invalid(QByteArray("{not json}\n"), QStringLiteral("a header that is not JSON"));
    invalid(line({{QStringLiteral("type"), QStringLiteral("record")}, {QStringLiteral("baseRevision"), Base}}), QStringLiteral("a header of the wrong type"));
    invalid(line({{QStringLiteral("type"), QStringLiteral("header")}}), QStringLiteral("a header without a base revision"));
    invalid(line({{QStringLiteral("type"), QStringLiteral("header")}, {QStringLiteral("baseRevision"), 7}}), QStringLiteral("a base revision that is not a string"));
    invalid(header(Base) + QByteArray("{garbage}\n"), QStringLiteral("a complete line that is not JSON"));

    QByteArray tampered = first;
    tampered.replace("\"C\"", "\"X\"");
    invalid(header(Base) + tampered, QStringLiteral("a record changed after its checksum was written"));

    QString unrelated;
    invalid(header(Base) + record(QStringLiteral("not-the-current-revision"), QJsonArray{delta(QStringLiteral("add"), event(QStringLiteral("c"), QStringLiteral("C")))}, &unrelated),
            QStringLiteral("a record that does not continue the chain"));

    QJsonObject wrongRevision = QJsonDocument::fromJson(first).object();
    wrongRevision.insert(QStringLiteral("revision"), QStringLiteral("claimed-revision"));
    wrongRevision.insert(QStringLiteral("checksum"), QString::fromLatin1(journalRecordChecksum(wrongRevision)));
    invalid(header(Base) + line(wrongRevision), QStringLiteral("a record whose revision is not derived from its deltas"));

    QString impossible;
    invalid(header(Base) + record(Base, QJsonArray{delta(QStringLiteral("remove"), event(QStringLiteral("zz"), QStringLiteral("x")))}, &impossible),
            QStringLiteral("a record whose deltas do not fit the snapshot"));
}

void testTail()
{
    QString revision1;
    QString revision2;
    QString revision3;
    const QByteArray first = record(Base, QJsonArray{delta(QStringLiteral("add"), event(QStringLiteral("c"), QStringLiteral("C")))}, &revision1);
    const QByteArray second = record(revision1, QJsonArray{delta(QStringLiteral("add"), event(QStringLiteral("d"), QStringLiteral("D")))}, &revision2);
    const QByteArray third = record(revision2, QJsonArray{delta(QStringLiteral("add"), event(QStringLiteral("e"), QStringLiteral("E")))}, &revision3);
    const QByteArray contents = header(Base) + first + second + third;

    const auto tail = [](const QByteArray &journal, const QString &from, const QString &to, QList<QJsonArray> *sets) {
        QString error;
        const bool found = findJournalTail(journal, from, to, sets, &error);
        require(found == error.isEmpty(), QStringLiteral("an error is reported exactly when no tail is found"));
        return found;
    };
    QList<QJsonArray> sets;
    require(tail(contents, Base, revision2, &sets) && sets.size() == 2, QStringLiteral("two records from the base, ignoring the third"));
    require(sets.at(0).at(0).toObject().value(QStringLiteral("event")).toObject().value(QStringLiteral("title")).toString() == QStringLiteral("C")
                && sets.at(1).at(0).toObject().value(QStringLiteral("event")).toObject().value(QStringLiteral("title")).toString() == QStringLiteral("D"),
            QStringLiteral("records are returned in order"));
    require(tail(contents, revision1, revision3, &sets) && sets.size() == 2, QStringLiteral("two records from the middle"));
    require(tail(contents, revision2, revision3, &sets) && sets.size() == 1, QStringLiteral("the newest record alone"));
    require(tail(contents, Base, revision3, &sets) && sets.size() == 3, QStringLiteral("the whole chain"));

    require(!tail(contents, QStringLiteral("a-revision-never-reached"), revision3, &sets) && sets.isEmpty(), QStringLiteral("no record continues an unknown revision"));
    require(!tail(contents, Base, QStringLiteral("a-revision-never-written"), &sets), QStringLiteral("a revision beyond the journal is not found"));
    require(!tail(header(Base), Base, revision1, &sets), QStringLiteral("a journal without records has no tail"));
    require(!tail(QByteArray(), Base, revision1, &sets), QStringLiteral("an empty journal has no tail"));
    require(!tail(contents + QByteArray("{garbage}\n"), revision2, revision3, &sets), QStringLiteral("an unreadable line near the end is an error"));

    // An unfinished append is not part of any acknowledged revision.
    const QByteArray torn = header(Base) + first + second.left(second.size() / 2);
    require(tail(torn, Base, revision1, &sets) && sets.size() == 1, QStringLiteral("records before a torn tail can be read"));
    require(!tail(torn, Base, revision2, &sets), QStringLiteral("a torn record cannot be reached"));

    // Every record read is verified.
    QByteArray tampered = second;
    tampered.replace("\"D\"", "\"X\"");
    const QByteArray damaged = header(Base) + first + tampered + third;
    require(tail(damaged, Base, revision1, &sets) && sets.size() == 1, QStringLiteral("verification stops once the wanted revision is reached"));
    require(!tail(damaged, Base, revision2, &sets), QStringLiteral("a record that fails its checksum is refused"));
    require(!tail(damaged, revision1, revision3, &sets), QStringLiteral("so is a tail that passes through it"));

    // A reader that stops at the announced revision learns whether the journal
    // holds more: it has not caught up with the cache if it does.
    bool more = false;
    QString moreError;
    require(findJournalTail(contents, Base, revision2, &sets, &moreError, &more) && more,
            QStringLiteral("a record beyond the wanted revision is reported"));
    require(findJournalTail(contents, Base, revision1, &sets, &moreError, &more) && more,
            QStringLiteral("so are two records beyond it"));
    require(findJournalTail(contents, revision1, revision3, &sets, &moreError, &more) && !more,
            QStringLiteral("nothing is reported when the newest record is the wanted one"));
    require(findJournalTail(torn, Base, revision1, &sets, &moreError, &more) && !more,
            QStringLiteral("an unfinished append is not a further record"));
    require(!findJournalTail(contents, QStringLiteral("a-revision-never-reached"), revision3, &sets, &moreError, &more) && !more,
            QStringLiteral("nothing is reported when no tail is found"));
}

void testReplayIsTransactional()
{
    QString revision1;
    QString revision2;
    const QByteArray first = record(Base, QJsonArray{delta(QStringLiteral("add"), event(QStringLiteral("c"), QStringLiteral("C")))}, &revision1);
    const QByteArray impossible = record(revision1, QJsonArray{delta(QStringLiteral("remove"), event(QStringLiteral("zz"), QStringLiteral("x")))}, &revision2);
    const QJsonObject start = snapshotWith({event(QStringLiteral("a"), QStringLiteral("A")), event(QStringLiteral("b"), QStringLiteral("B"))});

    // The first record is valid and would apply; the second cannot. Nothing of
    // the journal may be left behind in the snapshot.
    QJsonObject snapshot = start;
    const JournalReplay failed = replayJournalContents(header(Base) + first + impossible, Base, &snapshot);
    require(failed.outcome == JournalReplay::Outcome::Invalid, QStringLiteral("the journal is invalid"));
    require(snapshot == start, QStringLiteral("a journal that fails part-way must leave the snapshot as it was"));

    // A journal that is valid up to a torn tail does commit what precedes it.
    QJsonObject committed = start;
    const JournalReplay replayed = replayJournalContents(header(Base) + first + impossible.left(impossible.size() / 2), Base, &committed);
    require(replayed.outcome == JournalReplay::Outcome::Replayed && replayed.tornTail, QStringLiteral("a torn tail is not a failure"));
    require(titles(committed) == QStringList({QStringLiteral("A"), QStringLiteral("B"), QStringLiteral("C")}), QStringLiteral("the records before it are committed"));
}

void testDigestIgnoresEventOrder()
{
    const QJsonObject one = snapshotWith({event(QStringLiteral("u1"), QStringLiteral("One")), event(QStringLiteral("u2"), QStringLiteral("Two"))});
    const QJsonObject reordered = snapshotWith({event(QStringLiteral("u2"), QStringLiteral("Two")), event(QStringLiteral("u1"), QStringLiteral("One"))});
    const QJsonObject changed = snapshotWith({event(QStringLiteral("u1"), QStringLiteral("One changed")), event(QStringLiteral("u2"), QStringLiteral("Two"))});
    require(snapshotContentDigest(one) == snapshotContentDigest(reordered),
            QStringLiteral("the order in which a snapshot lists events must not change its digest"));
    require(snapshotContentDigest(one) != snapshotContentDigest(changed), QStringLiteral("a changed event must change the digest"));
    require(snapshotContentDigest(one) != snapshotContentDigest(snapshotWith({event(QStringLiteral("u1"), QStringLiteral("One"))})),
            QStringLiteral("a missing event must change the digest"));
}
}

int main()
{
    testApplyDeltas();
    testReplay();
    testTail();
    testReplayIsTransactional();
    testDigestIgnoresEventOrder();
    std::cout << "Journal tests passed: applying deltas, ordered replay, torn tails, superseded and invalid journals, finding and verifying a journal tail, transactional replay, and an order-insensitive content digest.\n";
    return 0;
}
