/* SPDX-License-Identifier: GPL-2.0-or-later */
"use strict";

// The status section of the options page (extension/options/status.js) against
// a fake DOM whose elements are the ids in options.html.

const assert = require("node:assert/strict");
const fs = require("node:fs");
const path = require("node:path");
const vm = require("node:vm");

const options = path.join(__dirname, "../extension/options");
const html = fs.readFileSync(path.join(options, "options.html"), "utf8");
const source = fs.readFileSync(path.join(options, "status.js"), "utf8");

const settle = async () => {
  for (let i = 0; i < 4; i++) {
    await new Promise(resolve => setImmediate(resolve));
  }
};

(async () => {
  assert.match(html, /<script src="status\.js">/, "the page loads the script");
  const elements = Object.fromEntries([...html.matchAll(/\bid="([^"]+)"/g)]
    .map(([, id]) => [id, { textContent: "", hidden: false }]));
  let answer;
  let poll;
  const context = {
    document: { getElementById: id => elements[id] || null },
    browser: { runtime: { async sendMessage(message) {
      assert.equal(message.type, "getStatus");
      if (answer instanceof Error) {
        throw answer;
      }
      return answer;
    } } },
    setInterval(callback) { poll = callback; },
    Date
  };
  const show = async status => {
    answer = status;
    await poll();
    await settle();
  };

  answer = { connection: "connecting", lastExport: null, problem: null };
  vm.createContext(context);
  vm.runInContext(source, context);
  await settle();
  assert.match(elements.connectionStatus.textContent, /^Connecting/);
  assert.match(elements.exportStatus.textContent, /Nothing has been exported/);
  assert.equal(elements.problemStatus.hidden, true);
  assert.equal(elements.statusHelp.hidden, true);

  const time = new Date(2026, 11, 30, 12, 34, 56).getTime();
  await show({ connection: "connected", lastExport: time, problem: null });
  assert.match(elements.connectionStatus.textContent, /^Connected/);
  assert.ok(elements.exportStatus.textContent.includes(new Date(time).toLocaleTimeString()));

  await show({ connection: "disconnected", lastExport: time,
    problem: { source: "connection", message: "No such native application", time } });
  assert.match(elements.connectionStatus.textContent, /^Not connected/);
  assert.equal(elements.problemStatus.hidden, false);
  assert.match(elements.problemStatus.textContent, /No such native application/);
  assert.equal(elements.statusHelp.hidden, false, "installation advice for a connection problem");

  await show({ connection: "connected", lastExport: time,
    problem: { source: "calendars", message: "Could not read Work", time } });
  assert.equal(elements.statusHelp.hidden, true);

  await show(new Error("no background page"));
  assert.match(elements.connectionStatus.textContent, /unavailable: no background page/);
  console.log("Options status test passed.");
})().catch(error => {
  console.error(error);
  process.exit(1);
});
