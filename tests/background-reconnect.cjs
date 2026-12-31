/* SPDX-License-Identifier: GPL-2.0-or-later */
"use strict";

// A host that stops answering must be abandoned and reconnected. Calling
// port.disconnect() does not fire that port's own onDisconnect event in a real
// browser, so the model here deliberately does not either.

const assert = require("node:assert/strict");
const fs = require("node:fs");
const path = require("node:path");
const vm = require("node:vm");

const source = fs.readFileSync(path.join(__dirname, "../extension/background.js"), "utf8");
const timers = new Map();
const ports = [];
let nextTimerId = 1;
let hostAnswers = false;

function fakeSetTimeout(callback, delay = 0) {
  const id = nextTimerId++;
  timers.set(id, { callback, delay: Number(delay) || 0 });
  return id;
}

function fakeClearTimeout(id) {
  timers.delete(id);
}

async function settle() {
  for (let i = 0; i < 3; i++) {
    await Promise.resolve();
    await new Promise(resolve => setImmediate(resolve));
  }
}

async function runTimer(delay) {
  const entry = [...timers.entries()].find(([, timer]) => timer.delay === delay);
  assert.ok(entry, `expected a pending timer with delay ${delay} ms; pending: ${[...timers.values()].map(t => t.delay).join(", ")}`);
  const [id, timer] = entry;
  timers.delete(id);
  timer.callback();
  await settle();
}

function makePort() {
  const port = {
    messages: [],
    disconnected: false,
    onMessage: { addListener(callback) { port.deliver = callback; } },
    onDisconnect: { addListener(callback) { port.remoteClose = callback; } },
    postMessage(message) {
      assert.equal(port.disconnected, false, "never post to a port that was disconnected");
      port.messages.push(JSON.parse(JSON.stringify(message)));
      if (hostAnswers) {
        queueMicrotask(() => port.deliver({ ok: true, requestId: message.requestId }));
      }
    },
    // Like a real browser: the caller's own onDisconnect does not fire.
    disconnect() { port.disconnected = true; }
  };
  ports.push(port);
  return port;
}

const settings = {
  lookBehindDays: 90, lookAheadDays: 360,
  exportDescriptions: true, exportLocations: false,
  truncateDescriptions: true, truncateLocations: false,
  maxDescriptionChars: 300, maxLocationChars: 200,
  queryTimeoutSeconds: 60, enableDebugLogs: false
};

const context = {
  browser: {
    runtime: { connectNative() { return makePort(); }, lastError: null, onMessage: { addListener() {} } },
    storage: { onChanged: { addListener() {} } },
    tbCalendarBridge: {
      onChanged: { addListener() {} },
      onItemChanges: { addListener() {} },
      setDebugLogging() {},
      async getSnapshot(start, end) {
        return { generatedAt: new Date().toISOString(), rangeStart: start, rangeEnd: end, calendars: [] };
      }
    }
  },
  CalendarSettings: { DEFAULTS: { ...settings }, async load() { return settings; } },
  console: { log() {}, warn() {}, error() {} },
  Date, Map, Set, Promise, Object, String, Number, Math, Error, Array, JSON,
  TextEncoder, performance, queueMicrotask,
  setTimeout: fakeSetTimeout,
  clearTimeout: fakeClearTimeout,
  setInterval() { return -1; },
  clearInterval() {}
};
vm.createContext(context);
vm.runInContext(source, context);

(async () => {
  await settle();
  assert.equal(ports.length, 1, "the extension connects at startup");
  assert.equal(ports[0].messages[0]?.type, "snapshot", "the first snapshot is sent to the host");

  // The host never answers: the acknowledgement times out.
  await runTimer(60000);
  assert.equal(ports[0].disconnected, true, "the unresponsive connection is closed");
  assert.equal(vm.runInContext("nativePort", context), null);
  assert.equal(ports.length, 1, "no new connection is made until the reconnect timer fires");
  assert.ok([...timers.values()].some(timer => timer.delay === 15000),
    "a reconnect is scheduled after the timeout; without it the extension stays disconnected");

  // The reconnect happens. The new host does not answer yet, so its snapshot
  // request stays pending while late traffic from the abandoned port arrives.
  await runTimer(15000);
  assert.equal(ports.length, 2, "the extension reconnects after abandoning the unresponsive host");
  assert.equal(vm.runInContext("nativePort", context), ports[1]);
  assert.equal(ports[1].messages[0]?.type, "snapshot", "the new connection starts with a full snapshot");
  const requestId = ports[1].messages[0].requestId;
  assert.equal(vm.runInContext("pendingAcks.size", context), 1, "the new snapshot is waiting for its acknowledgement");

  // Late messages from the abandoned connection are ignored, even one that
  // carries the pending request's ID, and even one without any request ID.
  ports[0].deliver({ ok: true });
  ports[0].deliver({ ok: true, requestId });
  ports[0].deliver({ ok: false, error: "late failure from the abandoned host", requestId });
  await settle();
  assert.equal(vm.runInContext("pendingAcks.size", context), 1,
    "messages from an abandoned connection must not resolve or reject the current request");

  // A response without a request ID cannot be matched to anything, even on
  // the current connection; there is no fallback to "the only pending request".
  ports[1].deliver({ ok: true });
  await settle();
  assert.equal(vm.runInContext("pendingAcks.size", context), 1, "a response without a request ID is ignored");

  // The genuine acknowledgement on the current connection still works.
  hostAnswers = true;
  ports[1].deliver({ ok: true, requestId });
  await settle();
  assert.equal(vm.runInContext("pendingAcks.size", context), 0, "the current connection's acknowledgement resolves the request");

  // A late disconnect event from the abandoned port must not tear down the new one.
  ports[0].remoteClose();
  await settle();
  assert.equal(vm.runInContext("nativePort", context), ports[1], "a stale port event leaves the current connection alone");
  assert.equal(ports[1].disconnected, false);

  // A genuine disconnect from the host side still reconnects.
  ports[1].remoteClose();
  await settle();
  assert.equal(vm.runInContext("nativePort", context), null);
  await runTimer(15000);
  assert.equal(ports.length, 3, "a host-side disconnect also reconnects");
  console.log("Background reconnect test passed: an acknowledgement timeout abandons the host and reconnects; stale port events are ignored.");
})().catch(error => {
  console.error(error);
  process.exitCode = 1;
});
