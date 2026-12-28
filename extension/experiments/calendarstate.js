/* SPDX-License-Identifier: GPL-2.0-or-later */
"use strict";

// Per-calendar bookkeeping: the versions that guard the cache of calendar
// reads, and the provider batches that are open.
// Loaded by implementation.js, which passes in what comes from elsewhere.
this.createCalendarState = () => {
  // Snapshot reads and provider batches share a lightweight generation guard.
  // A read that overlaps a batch is never cached as a complete calendar view;
  // after the batch closes, a full refresh is requested to repair any partial
  // result. This is deliberately metadata-only, not another event collection.
  const activeCalendarBatchDepth = new Map();

  let activeGlobalBatchDepth = 0;

  const snapshotReads = new Set();

  const snapshotBatchConflicts = new Set();

  // Counts the batches that have started, per calendar and for batches that
  // cannot be attributed to one. A read compares the value it saw when it began
  // with the value when it finished: a batch that started and ended entirely
  // within the read leaves no other trace, yet the read may mix states from
  // before and after the sync.
  const batchGenerations = new Map();

  let globalBatchGeneration = 0;

  function batchGenerationOf(calendarId) {
    return `${globalBatchGeneration}:${batchGenerations.get(calendarId) || 0}`;
  }

  function isCalendarBatchActive(calendarId) {
    return activeGlobalBatchDepth > 0 || (activeCalendarBatchDepth.get(calendarId) || 0) > 0;
  }

  function beginTrackedBatch(calendar) {
    const id = calendarIdOf(calendar);
    if (id === null) {
      activeGlobalBatchDepth++;
      globalBatchGeneration++;
      for (const readingId of snapshotReads) {
        snapshotBatchConflicts.add(readingId);
      }
      return;
    }
    activeCalendarBatchDepth.set(id, (activeCalendarBatchDepth.get(id) || 0) + 1);
    batchGenerations.set(id, (batchGenerations.get(id) || 0) + 1);
    if (snapshotReads.has(id) || activeGlobalBatchDepth > 0) {
      snapshotBatchConflicts.add(id);
    }
  }

  function endTrackedBatch(calendar) {
    const id = calendarIdOf(calendar);
    if (id === null) {
      activeGlobalBatchDepth = Math.max(0, activeGlobalBatchDepth - 1);
    } else {
      const depth = activeCalendarBatchDepth.get(id) || 0;
      if (depth <= 1) {
        activeCalendarBatchDepth.delete(id);
      } else {
        activeCalendarBatchDepth.set(id, depth - 1);
      }
    }

    let refreshNeeded = false;
    for (const conflictId of Array.from(snapshotBatchConflicts)) {
      if (!isCalendarBatchActive(conflictId)) {
        snapshotBatchConflicts.delete(conflictId);
        refreshNeeded = true;
      }
    }
    return refreshNeeded;
  }

  // ---- Per-calendar cache -------------------------------------------------
  // Invalidation marks an entry dirty by advancing its version, but deliberately
  // retains the old successful entry. If the next provider read fails, that
  // last-known-good event list can still be exported as stale data.
  const cache = new Map(); // id -> { key, version, entry }
  const calendarVersions = new Map();

  let globalVersion = 0;

  function versionOf(calendarId) {
    return `${globalVersion}:${calendarVersions.get(calendarId) || 0}`;
  }

  function cacheKey(startIso, endIso, options) {
    return [
      startIso,
      endIso,
      options.includeDescriptions ? 1 : 0,
      options.includeLocations ? 1 : 0,
      options.truncateDescriptions ? 1 : 0,
      options.truncateLocations ? 1 : 0,
      options.includeTasks ? 1 : 0,
      options.includeUndatedTasks ? 1 : 0,
      options.includeCompletedTasks ? 1 : 0,
      options.maxDescriptionChars,
      options.maxLocationChars
    ].join("|");
  }

  function calendarIdOf(calendar) {
    try {
      return calendar && calendar.id !== undefined && calendar.id !== null
        ? String(calendar.id) : null;
    } catch (error) {
      return null;
    }
  }

  function invalidate(calendar) {
    const id = calendarIdOf(calendar);
    if (id === null) {
      globalVersion++;
      return;
    }
    calendarVersions.set(id, (calendarVersions.get(id) || 0) + 1);
  }

  // Drops what is cached about calendars, once they are no longer observed.
  function forgetCalendarState() {
    cache.clear();
    calendarVersions.clear();
    batchGenerations.clear();
    globalVersion++;
  }

  return {
    snapshotReads, snapshotBatchConflicts, batchGenerations, batchGenerationOf,
    isCalendarBatchActive, beginTrackedBatch, endTrackedBatch, cache, calendarVersions, versionOf,
    cacheKey, calendarIdOf, invalidate, forgetCalendarState
  };
};
