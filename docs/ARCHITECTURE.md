# Architecture

This document explains how the three components fit together and how the cache stays consistent. For installation and everyday use see the [README](../README.md); for tests and releases see [DEVELOPMENT.md](DEVELOPMENT.md).

## Overview

```text
Thunderbird MailExtension
  ├─ Experiment API reads calendars and event data
  ├─ Calendar observers report add / modify / delete changes
  └─ Native messaging sends length-prefixed JSON
           │
           ▼
Native messaging host (C++ / Qt)
  ├─ validates and persists snapshots and event changes
  ├─ maintains the snapshot and append-only journal
  └─ announces each revision (no event content) over session D-Bus
           │
           ▼
Plasma CalendarEvents plugin (C++ / Qt)
  ├─ loads and reconciles the persistent cache
  └─ publishes event additions, modifications and removals
           │
           ▼
Plasma Digital Clock agenda
```

## Components

| Path | Role |
| --- | --- |
| `extension/background.js` | MailExtension background script: schedules full snapshots and refreshes, queues and coalesces observer changes, sends native messages and tracks their acknowledgements, reconnects and retries with bounded backoff. |
| `extension/experiments/implementation.js` | Experiment API: reads calendars and events through Thunderbird's calendar interfaces, registers calendar observers, keeps the per-calendar cache and guards reads against races with provider batches. |
| `extension/experiments/*.js` | Loaded by `implementation.js`: `calendarstate` (cache versions and open provider batches), `serialization` (items to exported objects), `observers` (calendar observers and direct changes) and `reading` (sliced snapshot reads). |
| `extension/settings.js`, `extension/options/` | Setting defaults and validation, and the options page. |
| `src/nativehost.cpp` | Native-messaging host: the per-user lock and the message loop. |
| `src/host/` | The rest of the host: `framing` (native-messaging frames and responses), `requests` (validating and accepting snapshots and direct changes), `cachestore` (snapshot and journal persistence), `exportoptions` (applying export settings to events already held), `announce` (D-Bus revision announcements) and `hosttimings`. |
| `src/cachecommon.h`, `src/revisionutils.h` | Cache paths, journal format and replay, and the revision chain, shared by the host and the plugin. |
| `src/calendareventplugin.*` | Plasma `CalendarEvents` plugin: loads the cache on a worker thread, reconciles it with what Plasma shows, watches the cache and publishes events to the Digital Clock. |
| `src/provider/` | The rest of the plugin: `loading` (reading a view on the worker thread), `applyview` (comparing it with what Plasma shows), `revisions` (following journalled changes), `emission` (delivering signals in slices), `eventconversion`, `cachereader` and `constants`. |
| `src/cachefingerprinttracker.h` | Retry and backoff bookkeeping for cache reads that failed. |
| `src/calendarvisibility.h` | Rules for showing or hiding events of stale calendars. |
| `src/calendartimeutils.h` | Floating-time conversion helpers. |
| `src/calendarconfigmodel.*`, `src/ThunderbirdCalendarConfig.qml` | The calendar selection and stale-event settings page in Plasma. |

## Synchronisation and recovery

### Snapshots, staleness and announcements

The extension performs a full snapshot when it starts, when recovery is needed, after relevant settings or calendar metadata changes, and during a periodic safety refresh. The default export window covers **90 days in the past** and **360 days in the future**. Calendars are queried in 30-day chunks, with up to three calendars queried concurrently. A query timeout or provider error is isolated to that calendar; its last successful events are retained and marked stale instead of being replaced with an empty list. If the extension has nothing cached for such a calendar (for example right after Thunderbird starts), the native host keeps the events it already holds for it, still marked stale, rather than treating the empty list as a deletion. Each snapshot says whether descriptions, locations, tasks, undated tasks and completed tasks are exported, and how long descriptions and locations may be: the host applies this to the events it keeps and to direct changes (which may have been queued before a setting changed), and rewrites the cache instead of journalling when that setting changes, so that no earlier journal record still holds it. A calendar that changes while it is being read exports what was read as ordinary data, without caching it, and is read again by the refresh that the change requests; only a read that overlaps a provider batch is marked stale, even if the batch started and ended entirely during the read (each calendar keeps a count of the batches it has started), because what was read may mix the states before and after the sync. If the native host stops acknowledging messages, the extension closes that connection and reconnects automatically. Late messages from a connection that was already abandoned are ignored. The native host announces each new revision to Plasma over D-Bus without any event content (previous revision, new revision and the list of stale calendars), so titles, descriptions and locations never cross the session bus. Plasma reads what changed from the journal, which it verifies record by record; it only treats the cache as reconciled once it has caught up with the journal's newest record, so a lost announcement is recovered by the cache monitoring described below; if the journal no longer holds the way from the revision it has shown to the new one, it rebuilds its view from the snapshot. When a revision completes with a different stale list and stale events are hidden, Plasma rebuilds from the snapshot so that the calendar's events disappear or reappear, without re-publishing events that stay visible.

### Incremental changes and the journal

For ordinary changes, Thunderbird's `onAddItem`, `onModifyItem` and `onDeleteItem` observer callbacks send incremental updates. The extension coalesces changes by calendar ID and event UID. The native host appends a checksummed journal record and synchronises it to disk before acknowledging the update or notifying Plasma. A full snapshot whose calendars are unchanged and whose events differ is handled the same way: the host journals the difference as one record instead of rewriting the whole snapshot, which keeps both disk writes and Plasma's work proportional to what changed. Only a change to the calendars themselves (their number, names, colours or status), or a difference too large for one journal record, rewrites the snapshot and resets the journal. Events are compared and digested independently of the order in which a snapshot lists them.

### Revision chain and compaction

The journal uses a domain-separated SHA-256 revision chain, so an individual update does not require the entire calendar snapshot to be serialised and hashed. The host and Plasma plugin independently verify journal records during recovery. The journal is compacted into the snapshot after 128 records or 1 MiB. The project is pre-release and makes no effort to stay compatible between versions: build and install the extension, native host and plugin together. If the cache ever looks wrong after an update, delete `~/.cache/plasma-thunderbird-calendar`; it is rebuilt from Thunderbird. Every request to the native host needs a non-empty string `requestId`.

### Process model and locking

The native host is started by Thunderbird through native messaging; it is not a background daemon. Plasma can reconstruct the latest event state from the snapshot and journal while Thunderbird is closed. A per-user lock permits only one active Thunderbird profile to use the integration at a time.

## The Plasma provider

### Loading off the UI thread

Reading the snapshot, replaying the journal over it, verifying its digest and converting its events are the expensive steps, and the provider runs in Plasma Shell's main thread. They therefore run on a single low-priority worker thread, in a load that depends only on the cache files and on a request captured on the main thread (the date range and the calendar settings, which KConfig only allows on the main thread). Everything that touches what Plasma has been shown stays on the main thread: when a load finishes, the provider compares its result with the set of published event UIDs and emits `dataReady()`, `eventModified()` and `eventRemoved()` as before.

At most one load runs at a time:

- A request that arrives meanwhile is remembered. One pending load of each kind (range publication, selection change, reconciliation) is enough, because it reads the newest cache state when it starts. A range publication goes first, and a reconciliation also covers a selection change.
- A revision announcement describes a change to the view that the running load is about to replace, so it waits. Once the load has been applied, waiting announcements are replayed in order: one the load already covered ends at the revision check, one that follows is applied from the journal, and any other reconciles from the cache. More than 64 waiting announcements are replaced by one reconciliation.
- A result for a date range that Plasma has since replaced is discarded; the publication queued for the new range follows.

The provider waits for a running load when it is destroyed, so the worker never posts to a destroyed object.

### Telling Plasma what changed

The provider keeps one fingerprint for every event it has published, a 64-bit hash of the fields Plasma shows (UID, title, description, start, end, all-day flag and colour). The worker computes the same fingerprints for the view it loads, so the main thread finds what differs with a lookup per event: events that are new, events whose fingerprint differs, and events that are gone. Only those produce signals. A snapshot that the host rewrote with a few changes among thousands of events therefore costs a few signals. Earlier versions re-sent every event after such a rewrite, which kept the shell busy for tens of seconds with a large calendar.

All signals go through one ordered queue and are delivered in slices of about 12 ms, between which the event loop can paint and handle input. The queue is first-in first-out, so Plasma sees the same signals in the same order as with immediate delivery, and an update that fits into one slice is delivered before the call that made it returns. Other details:

- `dataReady()` delivers at most 100 events per call. Plasma's model adds what it is given to what it holds, so the number of calls does not matter.
- New events need an `eventModified()` after `dataReady()` so that Plasma refreshes the agenda of their dates. A notification reaches every date the event is entered under. For up to 200 new events each is notified once. For more, one notification per date not yet covered does the same, because Plasma's model searches all its events for the UID on every notification.
- A request for a date range drops the signals still waiting: Plasma has cleared its model, and the old events delivered after the clear would be added twice by the publication that follows. The same request also makes the provider forget what it had published, because Plasma holds nothing until the publication arrives. If that publication fails, the retry therefore sends everything again, and does not compare with a view that Plasma no longer has. For the same reason a load whose result is overtaken by a queued publication is discarded, so that two requests in quick succession deliver the events once.
- The published view that later changes are compared with is the one Plasma will have once the queue has been delivered, so a change that arrives while signals are waiting is queued behind them.

### Multi-day events

The documentation of `CalendarEventsPlugin::dataReady()` asks for a multi-day event to be inserted once, under its start date. Plasma's `DaysModel` does not act on that: it stores an event only under the date it is keyed by, and only when that date is visible, and the agenda reads just the entries of the selected date. Plasma's holiday provider and KDE PIM's event provider insert such events under every date, so this provider does too by default, limited to the requested range; all-day events are then flagged all day, so that the agenda shows no times for them. The setting **Show on every day of the event** switches back to the documented form, which would be the right one if Plasma began spanning events itself.

`eventModified()` and `eventRemoved()` act on every entry of a UID but cannot add dates to it. The published UID therefore names the dates: a move, a change of length or a change of the setting removes the event and adds it again.

### Cache monitoring

D-Bus announcements are the fast path, but they can be lost, for example while the provider starts or reloads. The provider notices unannounced changes through file-system notifications on the cache directory (which sees `events.json` being replaced by a rename) and on `events.json` and the journal themselves (which are appended to or edited in place). A notification starts one check a second later, so a burst of journal writes costs one check and the announcement that normally follows a write has time to arrive. The check compares file sizes and modification times with the last reconciled state and reads the cache only if they differ.

A timer remains as the safety net for lost notifications. It runs every 30 seconds while the directory is watched, and every 2 seconds where watching is impossible (the cache directory does not exist yet, or no inotify watches are available) and while a failed cache read waits for its retry.

### Cache size limits

Neither the host nor the provider reads or writes a cache file above its limit. The journal is limited to 16 MiB. `events.json` is limited to 64 MiB: native messages carry at most 32 MiB, so a snapshot written from one message stays far below the limit, which leaves room for metadata and for the events that journal compaction folds in between full snapshots. The provider refuses an oversized snapshot from its size alone, before reading it. The host refuses to write one and answers `SNAPSHOT_TOO_LARGE`, which the extension treats as permanent: retrying would produce the same snapshot, so reduce the export window, turn off description or location export, or enable text truncation.
