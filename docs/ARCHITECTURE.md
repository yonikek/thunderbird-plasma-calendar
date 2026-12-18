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
| `extension/settings.js`, `extension/options/` | Setting defaults and validation, and the options page. |
| `src/nativehost.cpp` | Native-messaging host: frame handling, validation, snapshot and journal persistence, revision announcements and the per-user lock. |
| `src/cachecommon.h`, `src/revisionutils.h` | Cache paths, journal format and replay, and the revision chain, shared by the host and the plugin. |
| `src/calendareventplugin.*` | Plasma `CalendarEvents` plugin: loads and reconciles the cache and publishes events to the Digital Clock. |
| `src/cachefingerprinttracker.h` | Retry and backoff bookkeeping for cache reads that failed. |
| `src/calendarvisibility.h` | Rules for showing or hiding events of stale calendars. |
| `src/calendartimeutils.h` | Floating-time conversion helpers. |
| `src/calendarconfigmodel.*`, `src/ThunderbirdCalendarConfig.qml` | The calendar selection and stale-event settings page in Plasma. |

## Synchronisation and recovery

### Snapshots, staleness and announcements

The extension performs a full snapshot when it starts, when recovery is needed, after relevant settings or calendar metadata changes, and during a periodic safety refresh. The default export window covers **90 days in the past** and **360 days in the future**. Calendars are queried in 30-day chunks, with up to three calendars queried concurrently. A query timeout or provider error is isolated to that calendar; its last successful events are retained and marked stale instead of being replaced with an empty list. If the extension has nothing cached for such a calendar (for example right after Thunderbird starts), the native host keeps the events it already holds for it, still marked stale, rather than treating the empty list as a deletion. A calendar that changes while it is being read exports what was read as ordinary data, without caching it, and is read again by the refresh that the change requests; only a read that overlaps a provider batch is marked stale, even if the batch started and ended entirely during the read (each calendar keeps a count of the batches it has started), because what was read may mix the states before and after the sync. If the native host stops acknowledging messages, the extension closes that connection and reconnects automatically. Late messages from a connection that was already abandoned are ignored. The native host announces each new revision to Plasma over D-Bus without any event content (previous revision, new revision and the list of stale calendars), so titles, descriptions and locations never cross the session bus. Plasma reads what changed from the journal, which it verifies record by record; it only treats the cache as reconciled once it has caught up with the journal's newest record, so a lost announcement is recovered by the periodic cache check; if the journal no longer holds the way from the revision it has shown to the new one, it rebuilds its view from the snapshot. When a revision completes with a different stale list and stale events are hidden, Plasma rebuilds from the snapshot so that the calendar's events disappear or reappear, without re-publishing events that stay visible.

### Incremental changes and the journal

For ordinary changes, Thunderbird's `onAddItem`, `onModifyItem` and `onDeleteItem` observer callbacks send incremental updates. The extension coalesces changes by calendar ID and event UID. The native host appends a checksummed journal record and synchronises it to disk before acknowledging the update or notifying Plasma. A full snapshot whose calendars are unchanged and whose events differ is handled the same way: the host journals the difference as one record instead of rewriting the whole snapshot, which keeps both disk writes and Plasma's work proportional to what changed. Only a change to the calendars themselves (their number, names, colours or status), or a difference too large for one journal record, rewrites the snapshot and resets the journal. Events are compared and digested independently of the order in which a snapshot lists them.

### Revision chain and compaction

The journal uses a domain-separated SHA-256 revision chain, so an individual update does not require the entire calendar snapshot to be serialised and hashed. The host and Plasma plugin independently verify journal records during recovery. The journal is compacted into the snapshot after 128 records or 1 MiB. The project is pre-release and makes no effort to stay compatible between versions: build and install the extension, native host and plugin together. If the cache ever looks wrong after an update, delete `~/.cache/plasma-thunderbird-calendar`; it is rebuilt from Thunderbird. Every request to the native host needs a non-empty string `requestId`.

### Process model and locking

The native host is started by Thunderbird through native messaging; it is not a background daemon. Plasma can reconstruct the latest event state from the snapshot and journal while Thunderbird is closed. A per-user lock permits only one active Thunderbird profile to use the integration at a time.
