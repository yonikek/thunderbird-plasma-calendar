/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include <QCryptographicHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QList>
#include <QString>

#include <algorithm>
#include <utility>

namespace ThunderbirdCalendar
{
// Journal revisions are a hash chain. A full snapshot digest anchors
// the chain; each later revision hashes only the previous revision and the
// compact JSON delta array. The domain separator prevents this digest from
// being confused with a snapshot-content digest or journal-record checksum.

// The order of a calendar's events carries no meaning, and replaying a journal
// does not keep the order in which a snapshot happened to list them. The digest
// therefore sorts them, so equal content always has an equal digest.
inline QJsonArray eventsSortedByUid(const QJsonArray &events)
{
    QList<QJsonObject> items;
    items.reserve(events.size());
    for (const QJsonValue &value : events) {
        items.append(value.toObject());
    }
    std::sort(items.begin(), items.end(), [](const QJsonObject &a, const QJsonObject &b) {
        return a.value(QStringLiteral("uid")).toString() < b.value(QStringLiteral("uid")).toString();
    });
    QJsonArray sorted;
    for (const QJsonObject &item : std::as_const(items)) {
        sorted.append(item);
    }
    return sorted;
}

inline QByteArray snapshotContentDigest(QJsonObject snapshot)
{
    snapshot.remove(QStringLiteral("generatedAt"));
    snapshot.remove(QStringLiteral("rangeStart"));
    snapshot.remove(QStringLiteral("rangeEnd"));
    snapshot.remove(QStringLiteral("contentRevision"));
    snapshot.remove(QStringLiteral("snapshotDigest"));
    snapshot.remove(QStringLiteral("revisionCheckpoint"));
    if (snapshot.contains(QStringLiteral("calendars"))) {
        QJsonArray calendars = snapshot.value(QStringLiteral("calendars")).toArray();
        for (qsizetype index = 0; index < calendars.size(); ++index) {
            QJsonObject calendar = calendars.at(index).toObject();
            if (calendar.contains(QStringLiteral("events"))) {
                calendar.insert(QStringLiteral("events"), eventsSortedByUid(calendar.value(QStringLiteral("events")).toArray()));
                calendars.replace(index, calendar);
            }
        }
        snapshot.insert(QStringLiteral("calendars"), calendars);
    }
    return QCryptographicHash::hash(
        QJsonDocument(snapshot).toJson(QJsonDocument::Compact), QCryptographicHash::Sha256);
}

inline QString snapshotContentRevision(const QJsonObject &snapshot)
{
    return QString::fromLatin1(snapshotContentDigest(snapshot).toHex());
}

inline QString nextDeltaRevision(const QString &previousRevision, const QJsonArray &deltas)
{
    QByteArray input = QByteArrayLiteral("thunderbird-plasma-calendar:delta-chain\n");
    input += previousRevision.toLatin1();
    input += '\n';
    input += QJsonDocument(deltas).toJson(QJsonDocument::Compact);
    return QString::fromLatin1(QCryptographicHash::hash(input, QCryptographicHash::Sha256).toHex());
}

inline bool isSha256Hex(const QString &value)
{
    if (value.size() != 64) {
        return false;
    }
    for (const QChar character : value) {
        const ushort code = character.unicode();
        if (!((code >= '0' && code <= '9') || (code >= 'a' && code <= 'f'))) {
            return false;
        }
    }
    return true;
}

inline QString snapshotRevisionCheckpoint(const QString &snapshotDigest, const QString &revision)
{
    QByteArray input = QByteArrayLiteral("thunderbird-plasma-calendar:snapshot-checkpoint\n");
    input += snapshotDigest.toLatin1();
    input += '\n';
    input += revision.toLatin1();
    return QString::fromLatin1(QCryptographicHash::hash(input, QCryptographicHash::Sha256).toHex());
}

inline bool snapshotRevisionCheckpointMatches(const QJsonObject &snapshot, const QString &actualSnapshotDigest)
{
    const QString storedSnapshotDigest = snapshot.value(QStringLiteral("snapshotDigest")).toString();
    const QString revision = snapshot.value(QStringLiteral("contentRevision")).toString();
    return storedSnapshotDigest == actualSnapshotDigest
        && isSha256Hex(revision)
        && snapshot.value(QStringLiteral("revisionCheckpoint")).toString()
            == snapshotRevisionCheckpoint(storedSnapshotDigest, revision);
}

} // namespace ThunderbirdCalendar
