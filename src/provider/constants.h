/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include "../cachecommon.h"

// Settings group, timings and limits of the provider.
namespace ThunderbirdCalendar::Provider
{

inline constexpr auto ConfigGroupName = "ThunderbirdCalendarPlugin";

// Cache monitoring. With working file-system notifications the timer is only a
// safety net; it runs at the fast interval while notifications are unavailable
// or a failed read waits for its retry.
inline constexpr int FastPollIntervalMs = 2000;

inline constexpr int FallbackPollIntervalMs = 30000;

// A notification starts one check this long afterwards, so a burst of journal
// writes costs one check, and the D-Bus announcement that normally follows the
// write has time to arrive first.
inline constexpr int WatchDebounceMs = 1000;

// Announcements that arrive while a load runs are kept for the moment it ends.
inline constexpr qsizetype MaxDeferredAnnouncements = 64;

// dataReady() is delivered in chunks of this many date entries, so that no single
// delivery keeps the shell's main thread for long.
inline constexpr int DataReadyChunkEvents = 100;

// Above this many new events, notifying one event per date that is not yet
// covered refreshes Plasma's agenda as well as notifying every event, at a
// fraction of the cost.
inline constexpr qsizetype BulkAdditionThreshold = 200;

}
