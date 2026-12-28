/* SPDX-License-Identifier: GPL-2.0-or-later */
"use strict";

// Everything lives inside this closure so helper names cannot collide with
// globals from other experiments. Thunderbird looks up the API class below.
var tbCalendarBridge = (() => {
  const { ExtensionCommon } = ChromeUtils.importESModule(
    "resource://gre/modules/ExtensionCommon.sys.mjs"
  );

  const { cal } = ChromeUtils.importESModule(
    "resource:///modules/calendar/calUtils.sys.mjs"
  );

  const { setTimeout, clearTimeout } = ChromeUtils.importESModule(
    "resource://gre/modules/Timer.sys.mjs"
  );

  const MAX_CONCURRENT_CALENDARS = 3;

  const DEFAULT_QUERY_TIMEOUT_SECONDS = 60;

  // Settings of the latest snapshot request, shared with the other files.
  const state = {
    debugLogsEnabled: false,
    liveObserverConfig: null
  };

  function debugError(...args) {
    if (state.debugLogsEnabled) {
      console.error("Thunderbird Plasma Calendar:", ...args);
    }
  }

  function debugInfo(...args) {
    if (state.debugLogsEnabled) {
      console.log("Thunderbird Plasma Calendar:", ...args);
    }
  }

  function parseRange(startIso, endIso) {
    const start = new Date(startIso);
    const end = new Date(endIso);
    if (Number.isNaN(start.getTime()) || Number.isNaN(end.getTime()) || end <= start) {
      throw new Error("Invalid snapshot date range");
    }
    return { start, end };
  }

  // The rest of the implementation is in the files beside this one. They are
  // loaded on first use, because only then is the extension's location known.
  // Thunderbird refuses to run scripts straight from the XPI, so their folder
  // is first mapped to a resource:// address that only Thunderbird can see.
  const RESOURCE_NAME = "thunderbird-plasma-calendar";
  const resourceHandler = () => Services.io.getProtocolHandler("resource")
    .QueryInterface(Ci.nsISubstitutingProtocolHandler);

  let snapshotReads, snapshotBatchConflicts, batchGenerations, batchGenerationOf,
    isCalendarBatchActive, beginTrackedBatch, endTrackedBatch, cache, calendarVersions, versionOf,
    cacheKey, calendarIdOf, invalidate, forgetCalendarState, calendarColour, itemDateTimes,
    recurrenceString, itemFilter, serializeItem, createObservers, createYielder, splitRange,
    readChunk, mapWithConcurrency, makeCalendarEntry, staleEntry;

  let loaded = false;

  function loadModules(extension) {
    if (loaded) {
      return;
    }
    resourceHandler().setSubstitution(
      RESOURCE_NAME, Services.io.newURI("experiments/", null, extension.rootURI));
    const load = file => {
      const scope = {};
      Services.scriptloader.loadSubScript(`resource://${RESOURCE_NAME}/${file}.js`, scope);
      return scope;
    };
    ({
      snapshotReads, snapshotBatchConflicts, batchGenerations, batchGenerationOf,
      isCalendarBatchActive, beginTrackedBatch, endTrackedBatch, cache, calendarVersions, versionOf,
      cacheKey, calendarIdOf, invalidate, forgetCalendarState
    } = load("calendarstate").createCalendarState());
    ({ calendarColour, itemDateTimes, recurrenceString, itemFilter, serializeItem } =
      load("serialization").createSerialization({ cal }));
    ({ createObservers } = load("observers").createObserverSupport({
      beginTrackedBatch, calendarColour, calendarIdOf, debugError, debugInfo, endTrackedBatch,
      itemDateTimes, recurrenceString, serializeItem, setTimeout, state
    }));
    ({ createYielder, splitRange, readChunk, mapWithConcurrency, makeCalendarEntry, staleEntry } =
      load("reading").createReader({
        cal, calendarColour, clearTimeout, itemFilter, recurrenceString, serializeItem, setTimeout
      }));
    loaded = true;
  }

  const listeners = new Set();

  const itemChangeListeners = new Set();

  let tracker = null;

  function ensureTracker() {
    if (tracker) {
      return;
    }
    tracker = createObservers(() => {
      for (const notify of listeners) {
        notify();
      }
    }, invalidate, changes => {
      for (const notify of itemChangeListeners) {
        notify(changes);
      }
    });
    cal.manager.addCalendarObserver(tracker.calendarObserver);
    cal.manager.addObserver(tracker.managerObserver);
  }

  function removeTracker() {
    if (tracker) {
      try {
        cal.manager.removeCalendarObserver(tracker.calendarObserver);
        cal.manager.removeObserver(tracker.managerObserver);
      } catch (error) {
        debugError("could not remove calendar observers:", error);
      }
      tracker = null;
    }
    listeners.clear();
    itemChangeListeners.clear();
    state.liveObserverConfig = null;
    forgetCalendarState();
  }

  return class extends ExtensionCommon.ExtensionAPI {
    onShutdown(isAppShutdown) {
      removeTracker();
      if (!isAppShutdown) {
        try {
          Services.obs.notifyObservers(null, "startupcache-invalidate", null);
        } catch (error) {
          // Startup-cache invalidation is best-effort during extension upgrades.
        }
      }
      if (loaded) {
        resourceHandler().setSubstitution(RESOURCE_NAME, null);
      }
    }

    getAPI(context) {
      loadModules(context.extension);
      ensureTracker();
      return {
        tbCalendarBridge: {
          setDebugLogging(enabled) {
            state.debugLogsEnabled = enabled === true;
          },

          async getSnapshot(startIso, endIso, options) {
            const range = parseRange(startIso, endIso);
            const chunks = splitRange(range.start, range.end);
            const exportOptions = {
              includeDescriptions: !options || options.includeDescriptions !== false,
              includeLocations: Boolean(options && options.includeLocations === true),
              truncateDescriptions: !options || options.truncateDescriptions !== false,
              truncateLocations: Boolean(options && options.truncateLocations === true),
              includeTasks: !options || options.includeTasks !== false,
              includeUndatedTasks: !options || options.includeUndatedTasks !== false,
              includeCompletedTasks: Boolean(options && options.includeCompletedTasks === true),
              maxDescriptionChars: Math.min(1000, Math.max(1, Number(options && options.maxDescriptionChars) || 300)),
              maxLocationChars: Math.min(1000, Math.max(1, Number(options && options.maxLocationChars) || 200)),
              queryTimeoutSeconds: Math.min(300, Math.max(5,
                Number(options && options.queryTimeoutSeconds) || DEFAULT_QUERY_TIMEOUT_SECONDS))
            };
            state.debugLogsEnabled = Boolean(options && options.enableDebugLogs === true);
            state.liveObserverConfig = {
              rangeStart: cal.dtz.jsDateToDateTime(range.start),
              rangeEnd: cal.dtz.jsDateToDateTime(range.end),
              options: exportOptions
            };
            const useCache = !options || options.useCache !== false;
            const timeoutMs = exportOptions.queryTimeoutSeconds * 1000;
            const logTiming = state.debugLogsEnabled;
            const yielder = createYielder();
            const timing = {
              providerMs: 0,
              queryMs: 0,
              serialiseMs: 0,
              items: 0,
              queries: 0,
              read: 0,
              cached: 0,
              failed: 0,
              stale: 0,
              overtaken: 0
            };
            const key = cacheKey(startIso, endIso, exportOptions);
            const liveCalendars = cal.manager.getCalendars();

            const results = await mapWithConcurrency(
              liveCalendars,
              MAX_CONCURRENT_CALENDARS,
              async calendar => {
                let current;
                try {
                  current = makeCalendarEntry(calendar);
                } catch (error) {
                  debugError("could not read calendar metadata:", error);
                  return null;
                }
                const id = current.id;
                const versionBefore = versionOf(id);
                const batchGenerationBefore = batchGenerationOf(id);
                const previous = cache.get(id);

                try {
                  if (isCalendarBatchActive(id)) {
                    snapshotBatchConflicts.add(id);
                    timing.stale++;
                    const stale = staleEntry(current, previous && previous.key === key ? previous : null,
                      "Snapshot deferred because the calendar provider is inside a batch operation.");
                    stale.retryable = false;
                    return stale;
                  }

                  if (calendar.getProperty("disabled") === true) {
                    current.status = "disabled";
                    cache.set(id, { key, version: versionBefore, entry: current });
                    return current;
                  }

                  if (useCache && previous && previous.key === key && previous.version === versionBefore) {
                    timing.cached++;
                    return previous.entry;
                  }

                  timing.read++;
                  const seen = new Set();
                  snapshotReads.add(id);
                  try {
                    for (const [from, to] of chunks) {
                      if (yielder.shouldYield()) {
                        await yielder.yieldNow();
                      }
                      timing.queries++;
                      await readChunk(
                        calendar, from, to, current, exportOptions, seen,
                        yielder, timing, logTiming, timeoutMs
                      );
                    }
                  } finally {
                    snapshotReads.delete(id);
                  }

                  const overlappedBatch = batchGenerationOf(id) !== batchGenerationBefore || isCalendarBatchActive(id);
                  if (overlappedBatch || versionOf(id) !== versionBefore) {
                    if (overlappedBatch) {
                      // A provider batch began during the read, whether or not it has
                      // finished since. What was read may mix the states before and
                      // after the sync, so it is not exported as fresh data. The end
                      // of the batch has already requested a repair refresh.
                      timing.stale++;
                      const stale = staleEntry(current, previous && previous.key === key ? previous : null,
                        "A provider batch overlapped the read; a follow-up refresh is pending.");
                      stale.retryable = false;
                      return stale;
                    }
                    // An ordinary change arrived while the calendar was being read.
                    // The read completed, so export what it found as ordinary data.
                    // It is not cached, so the next refresh reads the calendar again,
                    // and the change itself has already requested one. It is
                    // deliberately not marked stale: that would hide the whole
                    // calendar for users who do not show stale events, and show it
                    // again moments later.
                    current.status = "ok";
                    timing.overtaken++;
                    return current;
                  }

                  current.status = "ok";
                  cache.set(id, { key, version: versionBefore, entry: current });
                  return current;
                } catch (error) {
                  timing.failed++;
                  const errorText = String(error && error.message ? error.message : error);
                  debugError(`unable to read calendar ${current.name} (${id}):`, error);
                  timing.stale += previous && previous.key === key ? 1 : 0;
                  return staleEntry(current, previous && previous.key === key ? previous : null, errorText);
                }
              }
            );

            const calendars = results.filter(Boolean);
            const liveIds = new Set(calendars.map(entry => entry.id));
            // Forget everything kept for calendars that no longer exist. Each
            // map is pruned by its own keys: a calendar can have a version or
            // batch counter without ever having produced a cached read.
            for (const tracked of [cache, calendarVersions, batchGenerations]) {
              for (const id of Array.from(tracked.keys())) {
                if (!liveIds.has(id)) {
                  tracked.delete(id);
                }
              }
            }

            const stats = yielder.finish();
            if (logTiming) {
              const eventCount = calendars.reduce((count, entry) => count + entry.events.length, 0);
              debugInfo(
                `read ${eventCount} events in ${timing.queries} queries from ${timing.read} calendars ` +
                `(${timing.cached} cached, ${timing.failed} failed, ${timing.stale} stale, ${timing.overtaken} changed while read); ` +
                `provider waits ${timing.providerMs} ms, queries ${timing.queryMs} ms, ` +
                `serialising ${timing.serialiseMs} ms, ${stats.yields} yields, ` +
                `longest measured synchronous slice ${stats.longestBlockMs} ms; ` +
                `tracking ${cache.size} cached results, ${calendarVersions.size} versions, ` +
                `${batchGenerations.size} batch counters`
              );
            }

            return {
              generatedAt: new Date().toISOString(),
              rangeStart: startIso,
              rangeEnd: endIso,
              calendars
            };
          },

          onChanged: new ExtensionCommon.EventManager({
            context,
            name: "tbCalendarBridge.onChanged",
            register(fire) {
              const notify = () => {
                try {
                  fire.async();
                } catch (error) {
                  debugError("change notification failed:", error);
                }
              };
              ensureTracker();
              listeners.add(notify);
              return () => listeners.delete(notify);
            }
          }).api(),

          onItemChanges: new ExtensionCommon.EventManager({
            context,
            name: "tbCalendarBridge.onItemChanges",
            register(fire) {
              const notify = changes => {
                try {
                  if (Array.isArray(changes) && changes.length > 0) {
                    fire.async(changes);
                  }
                } catch (error) {
                  debugError("direct item-change notification failed:", error);
                }
              };
              ensureTracker();
              itemChangeListeners.add(notify);
              return () => itemChangeListeners.delete(notify);
            }
          }).api()
        }
      };
    }
  };
})();
