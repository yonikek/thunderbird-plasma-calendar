/* SPDX-License-Identifier: GPL-2.0-or-later */
"use strict";

// What the background script tells the options page about the link to Plasma:
// the connection, the last export and the last error.

const assert = require("node:assert/strict");
const fs = require("node:fs");
const path = require("node:path");
const vm = require("node:vm");

const extension = path.join(__dirname, "../extension");
const source = fs.readFileSync(path.join(extension, "background.js"), "utf8");

const settle = async () => {
  for (let i = 0; i < 8; i++) {
    await new Promise(resolve => setImmediate(resolve));
  }
};

// A background script whose host answers as `answer` says; undefined leaves a
// request unanswered.
async function start({ answer = () => ({ ok: true }), calendars = [] } = {}) {
  const ports = [];
  const timers = new Map();
  let timerId = 0;
  const listeners = {};
  const world = { answer, calendars, ports };
  const makePort = () => {
    const port = {
      error: null,
      onMessage: { addListener(callback) { port.deliver = callback; } },
      onDisconnect: { addListener(callback) { port.close = callback; } },
      postMessage(message) {
        const response = world.answer(message);
        if (response) {
          queueMicrotask(() => port.deliver({ ...response, requestId: message.requestId }));
        }
      },
      disconnect() {}
    };
    ports.push(port);
    return port;
  };
  const settings = {
    lookBehindDays: 90, lookAheadDays: 360, exportDescriptions: true, exportLocations: false,
    truncateDescriptions: true, truncateLocations: false, exportTasks: true, exportUndatedTasks: true,
    exportCompletedTasks: false, maxDescriptionChars: 300, maxLocationChars: 200,
    queryTimeoutSeconds: 60, enableDebugLogs: false
  };
  const context = {
    browser: {
      runtime: {
        connectNative: makePort,
        lastError: null,
        onMessage: { addListener(callback) { listeners.message = callback; } }
      },
      storage: { onChanged: { addListener() {} } },
      tbCalendarBridge: {
        onChanged: { addListener(callback) { listeners.refresh = callback; } },
        onItemChanges: { addListener(callback) { listeners.items = callback; } },
        setDebugLogging() {},
        async getSnapshot() { return { calendars: world.calendars.map(calendar => ({ events: [], ...calendar })) }; }
      }
    },
    CalendarSettings: { DEFAULTS: settings, async load() { return settings; } },
    console: { log() {}, warn() {}, error() {} },
    setTimeout(callback, delay) { timers.set(++timerId, { callback, delay }); return timerId; },
    clearTimeout(id) { timers.delete(id); },
    setInterval() {},
    performance: { now: () => 0 },
    TextEncoder, Date, Map, Set, Promise, queueMicrotask
  };
  vm.createContext(context);
  vm.runInContext(source, context);
  await settle();

  world.status = () => listeners.message({ type: "getStatus" });
  world.listeners = listeners;
  world.run = async delay => {
    const found = [...timers].find(([, timer]) => timer.delay === delay);
    assert.ok(found, `no ${delay} ms timer`);
    timers.delete(found[0]);
    found[1].callback();
    await settle();
  };
  world.port = () => ports.at(-1);
  return world;
}

const change = { operation: "add", calendarId: "a", event: { uid: "a:1:" } };

(async () => {
  {
    const world = await start({ answer: () => undefined });
    let status = await world.status();
    assert.equal(status.connection, "connecting");
    assert.equal(status.lastExport, null);
    assert.equal(status.problem, null);
    assert.equal(world.listeners.message({ type: "something else" }), undefined, "other messages are left alone");

    // A host that exits without a word, as one that cannot run does.
    world.port().close();
    await settle();
    status = await world.status();
    assert.equal(status.connection, "disconnected");
    assert.match(status.problem.message, /without answering/);
  }
  {
    const world = await start({ answer: () => undefined });
    world.port().error = { message: "No such native application x" };
    world.port().close();
    await settle();
    const status = await world.status();
    assert.equal(status.problem.message, "No such native application x", "the reason is on the port");
    assert.equal(status.problem.source, "connection");
  }
  {
    const world = await start({ answer: () => undefined });
    await world.run(60000);
    const status = await world.status();
    assert.equal(status.connection, "disconnected");
    assert.match(status.problem.message, /did not acknowledge/);
  }
  {
    const world = await start();
    let status = await world.status();
    assert.equal(status.connection, "connected");
    assert.ok(status.lastExport > 0, "the first snapshot is an export");
    assert.equal(status.problem, null);

    // A lost connection, and its repair.
    world.port().close();
    await settle();
    status = await world.status();
    assert.equal(status.problem.message, "The native host stopped.");
    await world.run(15000);
    status = await world.status();
    assert.equal(status.connection, "connected");
    assert.equal(status.problem, null, "a working connection clears the problem");

    // A snapshot the host rejects for good.
    world.answer = () => ({ ok: false, code: "INVALID_SNAPSHOT", error: "bad snapshot" });
    world.listeners.refresh();
    await world.run(2500);
    status = await world.status();
    assert.equal(status.connection, "connected", "a rejection is still an answer");
    assert.equal(status.problem.message, "bad snapshot");
    // A direct change that works does not repair that.
    world.answer = () => ({ ok: true });
    world.listeners.items([change]);
    await world.run(120);
    assert.equal((await world.status()).problem.message, "bad snapshot");
    world.listeners.refresh();
    await world.run(2500);
    assert.equal((await world.status()).problem, null, "a stored snapshot does");

    world.answer = () => ({ ok: false, code: "ACTIVE_PROFILE_LOCKED", error: "locked" });
    world.listeners.items([change]);
    await world.run(120);
    assert.match((await world.status()).problem.message, /Another Thunderbird profile/);
  }
  {
    // Calendars that cannot be read are reported although the export worked; one
    // that is only waiting for a sync is not.
    const world = await start({ calendars: [
      { id: "a", name: "Work", retryable: true, status: "error", error: "offline" },
      { id: "b", name: "Home", retryable: false, stale: true }
    ] });
    const status = await world.status();
    assert.ok(status.lastExport > 0);
    assert.equal(status.problem.message, "Could not read Work: offline");
  }
  console.log("Background status test passed.");
})().catch(error => {
  console.error(error);
  process.exit(1);
});
