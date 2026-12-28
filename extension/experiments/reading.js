/* SPDX-License-Identifier: GPL-2.0-or-later */
"use strict";

// Reading calendars for a snapshot, in slices that keep Thunderbird responsive.
// Loaded by implementation.js, which passes in what comes from elsewhere.
this.createReader = ({
  cal, calendarColour, clearTimeout, itemFilter, recurrenceString, serializeItem, setTimeout
}) => {
  const SLICE_MS = 10;

  const CHUNK_DAYS = 30;

  // A shared yielder bounds synchronous work across the concurrent calendar
  // workers. Calls under the time budget do not allocate Promises or await.
  function createYielder() {
    const stats = { yields: 0, longestBlockMs: 0 };
    const now = () => typeof performance !== "undefined" && typeof performance.now === "function"
      ? performance.now() : Date.now();
    let sliceStart = now();
    let pendingYield = null;

    return {
      stats,
      resetAfterProviderWait() {
        if (!pendingYield) {
          sliceStart = now();
        }
      },
      shouldYield() {
        return Boolean(pendingYield) || now() - sliceStart >= SLICE_MS;
      },
      async yieldNow() {
        if (!pendingYield) {
          const elapsed = now() - sliceStart;
          if (elapsed < SLICE_MS) {
            return;
          }
          stats.longestBlockMs = Math.max(stats.longestBlockMs, elapsed);
          stats.yields++;
          pendingYield = new Promise(resolve => setTimeout(resolve, 0)).then(() => {
            sliceStart = now();
          }).finally(() => {
            pendingYield = null;
          });
        }
        await pendingYield;
      },
      finish() {
        if (!pendingYield) {
          stats.longestBlockMs = Math.max(stats.longestBlockMs, now() - sliceStart);
        }
        return stats;
      }
    };
  }

  function splitRange(start, end) {
    const chunkMs = CHUNK_DAYS * 86400000;
    const chunks = [];
    for (let from = start.getTime(); from < end.getTime(); from += chunkMs) {
      chunks.push([new Date(from), new Date(Math.min(from + chunkMs, end.getTime()))]);
    }
    return chunks;
  }

  function cancelQuery(stream, iterator, reason) {
    try {
      const result = iterator && typeof iterator.return === "function"
        ? iterator.return() : null;
      if (result && typeof result.catch === "function") {
        result.catch(() => {});
      }
    } catch (error) {
      // Cancellation is best-effort; the query timeout still bounds the caller.
    }
    try {
      if (stream && typeof stream.cancel === "function") {
        const result = stream.cancel(reason);
        if (result && typeof result.catch === "function") {
          result.catch(() => {});
        }
      }
    } catch (error) {
      // A stream can be locked by its async iterator, making direct cancel invalid.
    }
  }

  async function readChunk(calendar, from, to, calendarEntry, exportOptions, seen, yielder, timing, logTiming, timeoutMs) {
    const stream = calendar.getItems(
      itemFilter(exportOptions),
      0,
      cal.dtz.jsDateToDateTime(from),
      cal.dtz.jsDateToDateTime(to)
    );
    const iterator = cal.iterate.streamValues(stream)[Symbol.asyncIterator]();
    const queryStarted = Date.now();
    let timedOut = false;
    let timer = null;
    let rejectTimeout;

    const timeoutPromise = new Promise((resolve, reject) => {
      rejectTimeout = reject;
      timer = setTimeout(() => {
        timedOut = true;
        const error = new Error(`calendar query timed out after ${timeoutMs} ms`);
        cancelQuery(stream, iterator, error);
        rejectTimeout(error);
      }, timeoutMs);
    });

    const readPromise = (async () => {
      for (;;) {
        const waitStarted = logTiming ? Date.now() : 0;
        const next = await iterator.next();
        yielder.resetAfterProviderWait();
        if (logTiming) {
          timing.providerMs += Date.now() - waitStarted;
        }
        if (timedOut) {
          return;
        }
        if (next.done) {
          return;
        }

        for (const item of next.value) {
          const recurrence = recurrenceString(item);
          const dedupeKey = `${item.id}\u0000${recurrence}`;
          if (!seen.has(dedupeKey)) {
            seen.add(dedupeKey);
            const serialiseStart = logTiming ? Date.now() : 0;
            const serialized = serializeItem(
              item, calendarEntry.id, calendarEntry.color, exportOptions, recurrence
            );
            if (logTiming) {
              timing.serialiseMs += Date.now() - serialiseStart;
            }
            if (serialized) {
              calendarEntry.events.push(serialized);
              timing.items++;
            }
          }
          if (yielder.shouldYield()) {
            await yielder.yieldNow();
          }
        }
      }
    })();

    try {
      await Promise.race([readPromise, timeoutPromise]);
    } catch (error) {
      timedOut = true;
      cancelQuery(stream, iterator, error);
      throw error;
    } finally {
      if (timer !== null) {
        clearTimeout(timer);
      }
      yielder.resetAfterProviderWait();
      // Avoid an unhandled rejection if the provider finishes after a timeout.
      readPromise.catch(() => {});
      if (logTiming) {
        timing.queryMs += Date.now() - queryStarted;
      }
    }
  }

  async function mapWithConcurrency(items, limit, callback) {
    const results = new Array(items.length);
    let nextIndex = 0;
    const workerCount = Math.min(limit, items.length);
    const workers = Array.from({ length: workerCount }, async () => {
      for (;;) {
        const index = nextIndex++;
        if (index >= items.length) {
          return;
        }
        results[index] = await callback(items[index], index);
      }
    });
    await Promise.all(workers);
    return results;
  }

  function makeCalendarEntry(calendar) {
    return {
      id: String(calendar.id),
      name: String(calendar.name || calendar.id),
      color: calendarColour(calendar),
      type: String(calendar.type || "unknown"),
      events: []
    };
  }

  function staleEntry(current, previous, errorText) {
    if (previous && previous.entry && Array.isArray(previous.entry.events)) {
      return {
        ...previous.entry,
        name: current.name,
        color: current.color,
        type: current.type,
        stale: true,
        retryable: true,
        status: "stale",
        error: errorText
      };
    }
    return {
      ...current,
      events: [],
      stale: true,
      retryable: true,
      status: "error",
      error: errorText
    };
  }

  return {
    createYielder, splitRange, readChunk, mapWithConcurrency, makeCalendarEntry, staleEntry
  };
};
