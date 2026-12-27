/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "cachereader.h"

#include "../cachecommon.h"
#include "../revisionutils.h"
#include "../plasmalogging.h"

#include <QByteArray>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QSet>
#include <QString>

#include <utility>

namespace ThunderbirdCalendar::Provider
{

namespace
{
QString fileFingerprint(const QString &path)
{
    QFileInfo info(path);
    info.refresh();
    if (!info.exists()) {
        return QStringLiteral("missing");
    }
    return QStringLiteral("%1:%2")
        .arg(info.size())
        .arg(info.lastModified().toMSecsSinceEpoch());
}
}

QString cacheFingerprint()
{
    return fileFingerprint(snapshotCachePath()) + QLatin1Char('|') + fileFingerprint(journalCachePath());
}

namespace
{
QByteArray contentDigest(QJsonObject snapshot)
{
    return ThunderbirdCalendar::snapshotContentDigest(std::move(snapshot)).toHex();
}

bool replayJournal(QJsonObject *snapshot, QString *error)
{
    const QString baseRevision = snapshot->value(QStringLiteral("contentRevision")).toString();
    const QString baseContentDigest = QString::fromLatin1(contentDigest(*snapshot));
    if (baseRevision.isEmpty()
        || !ThunderbirdCalendar::snapshotRevisionCheckpointMatches(*snapshot, baseContentDigest)) {
        *error = QStringLiteral("base snapshot content or revision checkpoint is invalid");
        return false;
    }

    const QString path = journalCachePath();
    if (!QFile::exists(path)) {
        return true;
    }
    QFile journal(path);
    if (!journal.open(QIODevice::ReadOnly)) {
        *error = QStringLiteral("could not open event journal: %1").arg(journal.errorString());
        return false;
    }
    if (journal.size() > MaxJournalBytes) {
        *error = QStringLiteral("event journal exceeds the %1 MiB safety limit")
            .arg(MaxJournalBytes / (1024 * 1024));
        return false;
    }
    const QByteArray contents = journal.readAll();

    const ThunderbirdCalendar::JournalReplay replay =
        ThunderbirdCalendar::replayJournalContents(contents, baseRevision, snapshot);
    if (replay.outcome == ThunderbirdCalendar::JournalReplay::Outcome::Invalid) {
        *error = QStringLiteral("event %1").arg(replay.error);
        return false;
    }
    // A superseded journal belongs to an older snapshot and is ignored, and the
    // records before a torn tail are used; the native host repairs the file.
    return true;
}
}

QSet<QString> selectionFor(bool hasExplicitSelection, const QSet<QString> &configured,
                           const QJsonArray &calendars)
{
    if (hasExplicitSelection) {
        return configured;
    }
    QSet<QString> selected;
    for (const QJsonValue &value : calendars) {
        const QString id = value.toObject().value(QStringLiteral("id")).toString();
        if (!id.isEmpty()) {
            selected.insert(id);
        }
    }
    return selected;
}

QJsonObject readSnapshot(QString *error)
{
    QFile file(snapshotCachePath());
    if (!file.open(QIODevice::ReadOnly)) {
        if (error) {
            *error = file.errorString();
        }
        return {};
    }
    // Decide from the size alone, before reading anything: a file this large
    // is not a snapshot the host wrote.
    if (file.size() > MaxSnapshotBytes) {
        const QString message = QStringLiteral("the snapshot is %1 bytes, above the limit of %2 bytes")
                                    .arg(file.size())
                                    .arg(MaxSnapshotBytes);
        if (error) {
            *error = message;
        }
        qCWarning(TBCalPlasma) << "Thunderbird Calendar [Plasma]: refusing to use an invalid snapshot or event journal:" << message;
        return {};
    }
    QJsonParseError parseError{};
    const QJsonDocument document = QJsonDocument::fromJson(file.readAll(), &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
        if (error) {
            *error = parseError.errorString();
        }
        return {};
    }
    QJsonObject snapshot = document.object();
    QJsonObject replayedSnapshot = snapshot;
    QString journalError;
    if (replayJournal(&replayedSnapshot, &journalError)) {
        snapshot = replayedSnapshot;
    } else {
        if (error) {
            *error = journalError;
        }
        qCWarning(TBCalPlasma) << "Thunderbird Calendar [Plasma]: refusing to use an invalid snapshot or event journal:" << journalError;
        return {};
    }
    return snapshot;
}

QString revisionForSnapshot(const QJsonObject &snapshot)
{
    return snapshot.value(QStringLiteral("contentRevision")).toString();
}

}
