/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "../src/calendarvisibility.h"

#include <QJsonArray>
#include <QJsonObject>

#include <cstdlib>
#include <iostream>

namespace
{
void require(bool condition, const char *message)
{
    if (!condition) {
        std::cerr << "Calendar visibility test failed: " << message << '\n';
        std::exit(1);
    }
}
}

int main()
{
    const QJsonObject fresh{{QStringLiteral("id"), QStringLiteral("fresh")},
                            {QStringLiteral("status"), QStringLiteral("ok")}};
    const QJsonObject staleFlag{{QStringLiteral("id"), QStringLiteral("stale-flag")},
                                {QStringLiteral("stale"), true}};
    const QJsonObject staleStatus{{QStringLiteral("id"), QStringLiteral("stale-status")},
                                  {QStringLiteral("status"), QStringLiteral("stale")}};

    require(shouldShowCalendarEvents(fresh, false), "fresh calendar should always be shown");
    require(shouldShowCalendarEvents(staleFlag, true), "stale events should be shown when the option is enabled");
    require(shouldShowCalendarEvents(staleStatus, true), "status-only stale metadata should still be shown by default");
    require(!shouldShowCalendarEvents(staleFlag, false), "stale flag should hide a failed calendar when disabled");
    require(!shouldShowCalendarEvents(staleStatus, false), "stale status should hide a failed calendar when disabled");
    require(!isStaleCalendar(fresh), "fresh calendar must not be classified as stale");

    const QSet<QString> selected{QStringLiteral("one")};
    const QSet<QString> stale;
    require(!calendarViewConfigurationChanged(selected, true, stale, true,
                                               selected, true, stale, true),
            "identical view configuration should not force a redundant rebuild");
    require(calendarViewConfigurationChanged(selected, true, stale, true,
                                              QSet<QString>{QStringLiteral("two")}, true, stale, true),
            "calendar selection changes should rebuild even when snapshot content is unchanged");
    require(calendarViewConfigurationChanged(selected, true, stale, true,
                                              selected, true, QSet<QString>{QStringLiteral("one")}, true),
            "stale-state changes should rebuild the visible calendar view");
    require(calendarViewConfigurationChanged(selected, false, stale, true,
                                              selected, true, stale, true),
            "explicit calendar-selection mode changes should rebuild the visible calendar view");
    require(calendarViewConfigurationChanged(selected, true, stale, true,
                                              selected, true, stale, false),
            "stale-visibility toggle should rebuild the visible calendar view");

    // Stale calendar ids as carried by event-delta envelopes.
    const QJsonObject healthyZ{{QStringLiteral("id"), QStringLiteral("z-healthy")}, {QStringLiteral("status"), QStringLiteral("ok")}};
    const QJsonObject staleZ{{QStringLiteral("id"), QStringLiteral("z-stale")}, {QStringLiteral("stale"), true}};
    const QJsonObject staleA{{QStringLiteral("id"), QStringLiteral("a-stale")}, {QStringLiteral("status"), QStringLiteral("stale")}};
    const QJsonObject staleNoId{{QStringLiteral("stale"), true}};
    const QJsonObject staleEmptyId{{QStringLiteral("id"), QString()}, {QStringLiteral("stale"), true}};
    const QJsonArray calendars{healthyZ, staleZ, staleA, staleNoId, staleEmptyId, fresh};
    require(staleCalendarIds(calendars) == (QSet<QString>{QStringLiteral("z-stale"), QStringLiteral("a-stale")}),
            "both the stale flag and the stale status must be collected, and calendars without an id ignored");
    require(staleCalendarIds(QJsonArray{}).isEmpty(), "no calendars means no stale calendars");
    require(staleCalendarIds(QJsonArray{healthyZ, fresh}).isEmpty(), "healthy calendars are not collected");

    const QJsonArray sortedIds = staleCalendarIdArray(calendars);
    require(sortedIds.size() == 2 && sortedIds.at(0).toString() == QStringLiteral("a-stale")
                && sortedIds.at(1).toString() == QStringLiteral("z-stale"),
            "stale ids must be sorted so the envelope is deterministic");
    require(staleCalendarIdArray(QJsonArray{QJsonValue(healthyZ)}).isEmpty(), "a healthy snapshot sends an empty list");
    require(staleCalendarIdArray(QJsonArray{staleZ, staleA}) == staleCalendarIdArray(QJsonArray{staleA, staleZ}),
            "the list must not depend on calendar order");

    QSet<QString> parsed{QStringLiteral("previous")};
    const auto envelopeWith = [](const QJsonValue &value) {
        return QJsonObject{{QStringLiteral("staleCalendarIds"), value}};
    };
    require(staleCalendarIdsFromEnvelope(envelopeWith(sortedIds), &parsed)
                && parsed == (QSet<QString>{QStringLiteral("a-stale"), QStringLiteral("z-stale")}),
            "a valid list must round-trip");
    require(staleCalendarIdsFromEnvelope(envelopeWith(QJsonArray{}), &parsed) && parsed.isEmpty(),
            "an empty list is valid and means that no calendar is stale");
    require(staleCalendarIdsFromEnvelope(envelopeWith(QJsonArray{QStringLiteral("x"), QStringLiteral("x")}), &parsed)
                && parsed == QSet<QString>{QStringLiteral("x")},
            "duplicate ids collapse");

    parsed = QSet<QString>{QStringLiteral("untouched")};
    require(!staleCalendarIdsFromEnvelope(QJsonObject{}, &parsed), "a missing list must be rejected");
    require(!staleCalendarIdsFromEnvelope(envelopeWith(QStringLiteral("a-stale")), &parsed), "a string is not a list");
    require(!staleCalendarIdsFromEnvelope(envelopeWith(QJsonObject{}), &parsed), "an object is not a list");
    require(!staleCalendarIdsFromEnvelope(envelopeWith(QJsonArray{QStringLiteral("ok"), 7}), &parsed), "a non-string id must be rejected");
    require(!staleCalendarIdsFromEnvelope(envelopeWith(QJsonArray{QStringLiteral("ok"), QString()}), &parsed), "an empty id must be rejected");
    require(!staleCalendarIdsFromEnvelope(envelopeWith(QJsonValue::Null), &parsed), "null is not a list");
    require(parsed == QSet<QString>{QStringLiteral("untouched")}, "a rejected envelope must not modify the output");

    std::cout << "Calendar visibility tests passed: default visibility, filtering, config-only rebuilds and the stale-id list of event-delta envelopes.\n";
    return 0;
}
