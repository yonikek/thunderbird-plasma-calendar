/* SPDX-License-Identifier: GPL-2.0-or-later */
"use strict";

// Calendar observers, and the direct changes they produce.
// Loaded by implementation.js, which passes in what comes from elsewhere.
this.createObserverSupport = ({
  beginTrackedBatch, calendarColour, calendarIdOf, debugError, debugInfo, endTrackedBatch,
  itemDateTimes, recurrenceString, serializeItem, setTimeout, state
}) => {
  // Direct observer messages are deliberately much smaller than the native
  // messaging frame limit. Larger recurrence edits must use a full snapshot.
  const MAX_DIRECT_OBSERVER_CHANGES = 5000;

  const RECENT_ITEM_LOAD_SUPPRESSION_MS = 5000;

  const WATCHED_PROPERTIES = new Set(["name", "color", "disabled"]);

  function itemCalendar(item) {
    try {
      return item ? item.calendar : null;
    } catch (error) {
      return null;
    }
  }

  function cloneDateTime(value) {
    return value && typeof value.clone === "function" ? value.clone() : value;
  }

  function itemOverlapsLiveRange(item) {
    if (!item || !state.liveObserverConfig) {
      return false;
    }
    const isTodo = typeof item.isTodo === "function" ? item.isTodo() : Boolean(item.isTodo);
    const { start, end } = itemDateTimes(item, isTodo);
    // Match getItems() range semantics: include an event if it overlaps the
    // requested interval, even when a multi-day event began before rangeStart.
    return Boolean(start && end
      && start.compare(state.liveObserverConfig.rangeEnd) < 0
      && end.compare(state.liveObserverConfig.rangeStart) > 0);
  }

  // Observer notifications carry the changed item, unlike onChanged which
  // merely invalidates a calendar cache. Recurring masters must be expanded
  // into the same occurrence objects getItems(ITEM_FILTER_CLASS_OCCURRENCES)
  // returns for the currently exported range.
  function observerOccurrences(item) {
    if (!item || !state.liveObserverConfig) {
      return null;
    }
    // A recurrence occurrence/exception already identifies one instance by
    // recurrenceId (and points back to its master through parentItem). Expanding
    // its parent's recurrenceInfo would turn one edited occurrence into changes
    // for the entire series.
    if (item.recurrenceId || (item.parentItem && item.parentItem !== item)) {
      return itemOverlapsLiveRange(item) ? [item] : [];
    }
    const recurrenceInfo = item.recurrenceInfo;
    if (recurrenceInfo) {
      // Ask Thunderbird for only one more than the direct-message budget. The
      // extra occurrence is a sentinel: seeing it proves that the complete
      // series cannot be delivered incrementally. This bounds expansion and
      // serialisation work instead of materialising up to 100,000 occurrences
      // only to reject the resulting message later.
      const occurrenceLimit = MAX_DIRECT_OBSERVER_CHANGES + 1;
      const occurrences = recurrenceInfo.getOccurrences(
        cloneDateTime(state.liveObserverConfig.rangeStart),
        cloneDateTime(state.liveObserverConfig.rangeEnd),
        occurrenceLimit
      );
      // Reaching the sentinel may mean additional occurrences were truncated;
      // use the authoritative full-snapshot path rather than silently omitting
      // any part of the recurring series.
      if (occurrences.length >= occurrenceLimit) {
        return null;
      }
      return occurrences.filter(itemOverlapsLiveRange);
    }
    return itemOverlapsLiveRange(item) ? [item] : [];
  }

  function serializeObservedItems(item) {
    if (!item || !state.liveObserverConfig) {
      return null;
    }
    const calendar = itemCalendar(item);
    const calendarId = calendarIdOf(calendar);
    if (calendarId === null) {
      return null;
    }
    try {
      if (calendar.getProperty("disabled") === true) {
        return [];
      }
    } catch (error) {
      // A provider may not expose the disabled property; treat it as enabled.
    }

    const occurrences = observerOccurrences(item);
    if (!Array.isArray(occurrences)) {
      return null;
    }
    const color = calendarColour(calendar);
    const result = [];
    for (const occurrence of occurrences) {
      const recurrence = recurrenceString(occurrence);
      const serialized = serializeItem(
        occurrence, calendarId, color, state.liveObserverConfig.options, recurrence
      );
      if (serialized) {
        result.push({ calendarId, event: serialized });
      }
    }
    return result;
  }

  function observerChangeList(operation, newItem, oldItem) {
    if (!state.liveObserverConfig) {
      return null;
    }
    if (operation === "add") {
      const current = serializeObservedItems(newItem);
      return current === null ? null : current.map(value => ({ operation: "add", ...value }));
    }
    if (operation === "remove") {
      const previous = serializeObservedItems(oldItem);
      return previous === null ? null : previous.map(value => ({ operation: "remove", ...value }));
    }

    const previous = serializeObservedItems(oldItem);
    const current = serializeObservedItems(newItem);
    if (previous === null || current === null) {
      return null;
    }
    // A modification may require serialising both the old and new recurrence
    // sets. Bound their combined size before building maps or a diff array; a
    // pair of individually acceptable series can still exceed the protocol
    // budget when considered together.
    if (previous.length + current.length > MAX_DIRECT_OBSERVER_CHANGES) {
      return null;
    }
    const previousByKey = new Map(previous.map(value => [`${value.calendarId}\u0000${value.event.uid}`, value]));
    const currentByKey = new Map(current.map(value => [`${value.calendarId}\u0000${value.event.uid}`, value]));
    const changes = [];
    for (const [key, oldValue] of previousByKey) {
      const newValue = currentByKey.get(key);
      if (!newValue) {
        changes.push({ operation: "remove", ...oldValue });
      } else {
        currentByKey.delete(key);
        if (JSON.stringify(oldValue.event) !== JSON.stringify(newValue.event)) {
          changes.push({ operation: "modify", ...newValue });
        }
      }
    }
    for (const value of currentByKey.values()) {
      changes.push({ operation: "add", ...value });
    }
    return changes;
  }

  function createObservers(notify, invalidateCalendar, notifyItemChanges) {
    const watched = name => WATCHED_PROPERTIES.has(String(name).toLowerCase());
    // Provider batches that are open, by calendar ID. Each holds back only its
    // own calendar's changes, so a slow or stuck one delays no other calendar.
    const batches = new Map();
    const recentItemLoads = new Map();

    const markRecentItemChange = calendar => {
      const id = calendarIdOf(calendar);
      if (id === null) {
        return;
      }
      const expiry = Date.now() + RECENT_ITEM_LOAD_SUPPRESSION_MS;
      recentItemLoads.set(id, expiry);
      setTimeout(() => {
        if (recentItemLoads.get(id) === expiry) {
          recentItemLoads.delete(id);
        }
      }, RECENT_ITEM_LOAD_SUPPRESSION_MS);
    };

    const overflow = batch => {
      batch.changes.length = 0;
      batch.overflow = true;
    };

    const changed = calendar => {
      invalidateCalendar(calendar);
      const batch = batches.get(calendarIdOf(calendar));
      if (batch) {
        batch.needsRefresh = true;
        return;
      }
      notify();
    };

    const itemChanged = (operation, newItem, oldItem) => {
      // Thunderbird can report a move between calendars through one
      // onModifyItem(newItem, oldItem) callback. Invalidate both sides: the old
      // calendar's cached copy must not be reused by the next full snapshot.
      const affectedCalendars = [];
      const seenCalendarIds = new Set();
      for (const item of [oldItem, newItem]) {
        if (!item) {
          continue;
        }
        const calendar = itemCalendar(item);
        const id = calendarIdOf(calendar);
        if (id === null) {
          if (calendar === null && !seenCalendarIds.has("<unknown>")) {
            seenCalendarIds.add("<unknown>");
            affectedCalendars.push({ calendar: null, id: null });
          }
          continue;
        }
        if (!seenCalendarIds.has(id)) {
          seenCalendarIds.add(id);
          affectedCalendars.push({ calendar, id });
        }
      }

      if (affectedCalendars.length === 0) {
        affectedCalendars.push({ calendar: null, id: null });
      }
      // A calendar in a batch was invalidated when the batch started, and is
      // not read into the cache while it lasts.
      const openBatches = [];
      let outsideBatch = false;
      for (const affected of affectedCalendars) {
        const batch = batches.get(affected.id);
        if (batch) {
          openBatches.push(batch);
        } else {
          invalidateCalendar(affected.calendar);
          outsideBatch = true;
        }
      }

      // Once a provider batch has overflowed, the full snapshot is the only
      // authoritative result: do not expand or serialise more recurrence
      // instances for it.
      if (!outsideBatch && openBatches.every(batch => batch.overflow)) {
        return;
      }

      let changes;
      try {
        changes = observerChangeList(operation, newItem, oldItem);
      } catch (error) {
        debugError("could not serialise observed calendar change; scheduling a snapshot refresh:", error);
        changes = null;
      }
      // A batch that cannot be applied as deltas, whether partly serialisable
      // or too large, discards what it queued and ends with a full snapshot.
      // Outside a batch that snapshot is requested at once. The size of one
      // callback is checked before its occurrence list is kept or forwarded: a
      // large recurring master can expand to thousands of concrete changes.
      if (changes === null || changes.length > MAX_DIRECT_OBSERVER_CHANGES) {
        if (changes !== null) {
          debugInfo("calendar observer change exceeded the direct-update limit; falling back to a snapshot refresh",
            changes.length);
        }
        openBatches.forEach(overflow);
        if (outsideBatch) {
          notify();
        }
        return;
      }
      if (changes.length === 0) {
        return;
      }

      for (const affected of affectedCalendars) {
        if (affected.id !== null) {
          markRecentItemChange({ id: affected.id });
        }
      }
      // A move between calendars can have one side in a batch and one not.
      const direct = [];
      for (const change of changes) {
        const batch = batches.get(change.calendarId);
        if (!batch) {
          direct.push(change);
        } else if (!batch.overflow) {
          if (batch.changes.length >= MAX_DIRECT_OBSERVER_CHANGES) {
            overflow(batch);
            debugInfo("calendar batch exceeded the direct-update limit; falling back to a snapshot refresh",
              change.calendarId);
          } else {
            batch.changes.push(change);
          }
        }
      }
      if (direct.length > 0) {
        notifyItemChanges(direct);
      }
    };

    const calendarObserver = {
      QueryInterface: ChromeUtils.generateQI(["calIObserver"]),
      onStartBatch(calendar) {
        beginTrackedBatch(calendar);
        const id = calendarIdOf(calendar);
        const batch = batches.get(id);
        if (batch) {
          batch.depth++;
          return;
        }
        invalidateCalendar(calendar);
        batches.set(id, { depth: 1, needsRefresh: false, overflow: false, changes: [] });
      },
      onEndBatch(calendar) {
        const snapshotConflictResolved = endTrackedBatch(calendar);
        const id = calendarIdOf(calendar);
        const batch = batches.get(id);
        if (!batch) {
          changed(calendar);
        } else if (--batch.depth === 0) {
          batches.delete(id);
          // An overflow has already emptied the queue.
          if (batch.changes.length > 0) {
            notifyItemChanges(batch.changes);
          }
          // A batch can replace a calendar's contents: an .ics reload adds the
          // current items and reports nothing about those that are gone. The
          // onLoad() that follows is then the only sign of it, so it must not
          // be taken for an echo of the notifications.
          recentItemLoads.delete(id);
          if (batch.needsRefresh || batch.overflow) {
            notify();
          }
        }
        if (snapshotConflictResolved) {
          notify();
        }
      },
      onLoad(calendar) {
        const id = calendarIdOf(calendar);
        const expiry = id === null ? 0 : (recentItemLoads.get(id) || 0);
        if (!batches.has(id) && expiry > Date.now()) {
          recentItemLoads.delete(id);
          debugInfo("ignored redundant onLoad following direct item notifications", id);
          return;
        }
        changed(calendar);
      },
      onAddItem(item) { itemChanged("add", item, null); },
      onModifyItem(newItem, oldItem) { itemChanged("modify", newItem, oldItem); },
      onDeleteItem(item) { itemChanged("remove", null, item); },
      onError(calendar, code, message) {
        // A provider error is a diagnostic, not a change to the calendar's items.
        // Treating it as one would re-read the calendar and reset the retry
        // budget every time a provider keeps reporting the same failure.
        debugError("calendar provider error", calendarIdOf(calendar) || "unknown calendar", code, message || "");
      },
      onPropertyChanged(calendar, name) {
        if (watched(name)) {
          changed(calendar);
        }
      },
      onPropertyDeleting(calendar, name) {
        if (watched(name)) {
          changed(calendar);
        }
      }
    };

    const managerObserver = {
      QueryInterface: ChromeUtils.generateQI(["calICalendarManagerObserver"]),
      onCalendarRegistered(calendar) { changed(calendar); },
      onCalendarUnregistering(calendar) { changed(calendar); },
      onCalendarDeleting(calendar) { changed(calendar); }
    };
    return { calendarObserver, managerObserver };
  }

  return { createObservers };
};
