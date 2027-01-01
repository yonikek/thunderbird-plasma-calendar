/* SPDX-License-Identifier: GPL-2.0-or-later */
"use strict";

// Runs the real options page script (extension/options/options.js) and the real
// settings module against a minimal fake DOM whose elements are the ids found in
// options.html, and a fake storage. This covers the wiring between the controls,
// the dependent-control rules, saving and its status messages.

const assert = require("node:assert/strict");
const fs = require("node:fs");
const path = require("node:path");
const vm = require("node:vm");

const extension = path.join(__dirname, "../extension");
const html = fs.readFileSync(path.join(extension, "options/options.html"), "utf8");
const settingsSource = fs.readFileSync(path.join(extension, "settings.js"), "utf8");
const optionsSource = fs.readFileSync(path.join(extension, "options/options.js"), "utf8");

class FakeElement {
  constructor(id) {
    this.id = id;
    this.value = "";
    this.checked = false;
    this.disabled = false;
    this.hidden = false;
    this.textContent = "";
    this.title = "";
    this.attributes = {};
    this.listeners = {};
  }
  addEventListener(type, listener) {
    (this.listeners[type] ||= []).push(listener);
  }
  setAttribute(name, value) {
    this.attributes[name] = String(value);
  }
  getAttribute(name) {
    return this.attributes[name];
  }
  // Delivers an event to every listener, waiting for those that save.
  async fire(type) {
    const event = { type, target: this, defaultPrevented: false, preventDefault() { this.defaultPrevented = true; } };
    for (const listener of this.listeners[type] || []) {
      await listener(event);
    }
    return event;
  }
}

const settle = async () => {
  for (let i = 0; i < 5; i++) {
    await new Promise(resolve => setImmediate(resolve));
  }
};

// A fresh page, with the given stored values; failSave makes storage refuse writes.
// slowFirstWrite delays the first write, so that saves that are not kept in order finish out of order.
async function openPage(stored = {}, { failSave = false, slowFirstWrite = false } = {}) {
  const elements = {};
  for (const [, id] of html.matchAll(/\bid="([^"]+)"/g)) {
    elements[id] = new FakeElement(id);
  }
  elements.advancedSettings.hidden = /<section id="advancedSettings"[^>]*\shidden/.test(html);

  const values = { ...stored };
  const writes = [];
  let writeCount = 0;
  const browser = {
    storage: {
      local: {
        async get(keys) {
          return Object.fromEntries(keys.filter(key => key in values).map(key => [key, values[key]]));
        },
        async set(update) {
          if (failSave) {
            throw new Error("storage is unavailable");
          }
          if (slowFirstWrite && writeCount++ === 0) {
            await new Promise(resolve => setTimeout(resolve, 30));
          }
          writes.push({ ...update });
          Object.assign(values, update);
        }
      }
    }
  };
  const document = {
    getElementById(id) {
      return elements[id] || null;
    }
  };
  const context = { browser, document };
  vm.createContext(context);
  vm.runInContext(settingsSource, context);
  vm.runInContext(optionsSource, context);
  await settle();
  const settings = vm.runInContext("CalendarSettings", context);
  return { el: elements, values, writes, settings };
}

const type = async (page, key, text) => {
  page.el[key].value = text;
  await page.el[key].fire("input");
  await page.el[key].fire("change");
  await settle();
};

(async () => {
  // Every control the script looks up exists in the markup: a missing id would
  // stop the script before it wires anything.
  {
    const page = await openPage();
    const { settings } = page;
    for (const key of Object.keys(settings.DEFAULTS)) {
      assert.ok(page.el[key], `options.html has no control #${key}`);
    }
    for (const key of settings.NUMERIC_KEYS) {
      assert.ok(page.el[`${key}Range`], `options.html has no slider #${key}Range`);
    }
  }

  // The task choices default as documented, and the two that depend on tasks
  // being exported are disabled without it.
  {
    const page = await openPage();
    assert.equal(page.el.exportTasks.checked, true);
    assert.equal(page.el.exportUndatedTasks.checked, true);
    assert.equal(page.el.exportCompletedTasks.checked, false);
    assert.equal(page.el.exportCompletedTasks.disabled, false);
    // The detail settings say that they cover tasks while tasks are exported.
    assert.equal(page.el.detailsHeading.textContent, "Event and task details");
    assert.equal(page.el.descriptionsSubject.textContent, "event and task");
    assert.equal(page.el.locationsSubject.textContent, "event and task");
    page.el.exportTasks.checked = false;
    await page.el.exportTasks.fire("change");
    await settle();
    assert.equal(page.values.exportTasks, false, "switching tasks off is saved");
    assert.equal(page.el.exportUndatedTasks.disabled, true);
    assert.equal(page.el.exportCompletedTasks.disabled, true);
    assert.equal(page.el.detailsHeading.textContent, "Event details");
    assert.equal(page.el.descriptionsSubject.textContent, "event");
    assert.equal(page.el.locationsSubject.textContent, "event");
    assert.equal(page.values.exportUndatedTasks, true, "the dependent choices are remembered");
  }

  // Cancelled and declined items are hidden unless switched off.
  {
    const page = await openPage();
    assert.equal(page.el.hideCancelled.checked, true);
    assert.equal(page.el.hideDeclined.checked, true);
    page.el.hideDeclined.checked = false;
    await page.el.hideDeclined.fire("change");
    await settle();
    assert.equal(page.values.hideDeclined, false, "showing declined meetings is saved");
    assert.equal(page.el.hideCancelled.checked, true, "the other choice is separate");
  }

  // Stored values are shown; missing and invalid ones fall back to the defaults.
  {
    const page = await openPage({ lookBehindDays: 30, exportLocations: true, maxDescriptionChars: 99999, queryTimeoutSeconds: "abc" });
    assert.equal(page.el.lookBehindDays.value, "30");
    assert.equal(page.el.lookBehindDaysRange.value, "30");
    assert.equal(page.el.lookAheadDays.value, "360", "a missing value shows its default");
    assert.equal(page.el.exportLocations.checked, true);
    assert.equal(page.el.exportDescriptions.checked, true, "a missing flag shows its default");
    assert.equal(page.el.maxDescriptionChars.value, "1000", "a stored value above the limit is shown clamped");
    assert.equal(page.el.queryTimeoutSeconds.value, "60", "a stored value that is not a number shows its default");
    assert.equal(page.writes.length, 0, "opening the page must not write anything");
  }

  // Limits are applied to both controls of each numeric setting.
  {
    const page = await openPage();
    for (const key of page.settings.NUMERIC_KEYS) {
      const { min, max } = page.settings.LIMITS[key];
      for (const control of [page.el[key], page.el[`${key}Range`]]) {
        assert.equal(control.min, String(min), `${control.id} min`);
        assert.equal(control.max, String(max), `${control.id} max`);
        assert.equal(control.step, "1", `${control.id} step`);
        assert.equal(control.title, `${min} to ${max}`, `${control.id} title`);
      }
    }
  }

  // The length controls are enabled only while their text is exported and truncated.
  {
    const page = await openPage();
    const lengthControls = prefix => [page.el[`max${prefix}Chars`], page.el[`max${prefix}CharsRange`]];
    assert.ok(lengthControls("Description").every(control => !control.disabled), "descriptions are exported and truncated by default");
    assert.ok(lengthControls("Location").every(control => control.disabled), "locations are neither exported nor truncated by default");

    page.el.exportLocations.checked = true;
    await page.el.exportLocations.fire("change");
    await settle();
    assert.ok(lengthControls("Location").every(control => control.disabled), "exporting is not enough without truncating");
    page.el.truncateLocations.checked = true;
    await page.el.truncateLocations.fire("change");
    await settle();
    assert.ok(lengthControls("Location").every(control => !control.disabled), "exported and truncated locations have a length");

    page.el.exportDescriptions.checked = false;
    await page.el.exportDescriptions.fire("change");
    await settle();
    assert.ok(lengthControls("Description").every(control => control.disabled), "unexported descriptions have no length");
    assert.equal(page.values.exportDescriptions, false, "the toggle is saved");
    assert.equal(page.values.truncateLocations, true);
  }

  // The slider and the number field follow each other, and the slider is clamped.
  {
    const page = await openPage();
    page.el.lookAheadDaysRange.value = "500";
    await page.el.lookAheadDaysRange.fire("input");
    assert.equal(page.el.lookAheadDays.value, "500", "moving the slider updates the number");
    assert.equal(page.writes.length, 0, "moving the slider does not save until it is released");

    page.el.lookAheadDays.value = "5000";
    await page.el.lookAheadDays.fire("input");
    assert.equal(page.el.lookAheadDaysRange.value, "1095", "the slider stops at the maximum");
    page.el.lookAheadDays.value = "-4";
    await page.el.lookAheadDays.fire("input");
    assert.equal(page.el.lookAheadDaysRange.value, "1", "the slider stops at the minimum");
    page.el.lookAheadDays.value = "";
    await page.el.lookAheadDays.fire("input");
    assert.equal(page.el.lookAheadDaysRange.value, "1", "an empty field leaves the slider alone");
    page.el.lookAheadDays.value = "abc";
    await page.el.lookAheadDays.fire("input");
    assert.equal(page.el.lookAheadDaysRange.value, "1", "text leaves the slider alone");
  }

  // Saving: a value in range is saved as typed; one outside the range is
  // clamped, shown clamped and reported.
  {
    const page = await openPage();
    await type(page, "lookBehindDays", "45");
    assert.equal(page.values.lookBehindDays, 45);
    assert.equal(page.el.status.textContent, "Saved.");

    await type(page, "lookAheadDays", "99999");
    assert.equal(page.values.lookAheadDays, 1095, "an excessive value is clamped");
    assert.equal(page.el.lookAheadDays.value, "1095", "the clamped value is shown");
    assert.equal(page.el.lookAheadDaysRange.value, "1095");
    assert.match(page.el.status.textContent, /outside the allowed range/);

    await type(page, "queryTimeoutSeconds", "");
    assert.equal(page.values.queryTimeoutSeconds, 60, "an empty field returns to the default");
    assert.match(page.el.status.textContent, /adjusted/);
  }

  // Releasing the slider saves its value.
  {
    const page = await openPage();
    page.el.maxDescriptionCharsRange.value = "120";
    await page.el.maxDescriptionCharsRange.fire("input");
    await page.el.maxDescriptionCharsRange.fire("change");
    await settle();
    assert.equal(page.values.maxDescriptionChars, 120);
  }

  // Quick successive edits are saved in order: the last edit wins.
  {
    const page = await openPage({}, { slowFirstWrite: true });
    page.el.lookBehindDays.value = "10";
    const first = page.el.lookBehindDays.fire("change");
    page.el.lookBehindDays.value = "20";
    const second = page.el.lookBehindDays.fire("change");
    await Promise.all([first, second]);
    await new Promise(resolve => setTimeout(resolve, 80));
    await settle();
    assert.equal(page.values.lookBehindDays, 20);
    assert.equal(page.writes.at(-1).lookBehindDays, 20, "the last write is the last edit");
  }

  // The form submits without reloading the page, and saves.
  {
    const page = await openPage();
    page.el.lookBehindDays.value = "7";
    const event = await page.el.form.fire("submit");
    await settle();
    assert.equal(event.defaultPrevented, true, "submitting must not reload the page");
    assert.equal(page.values.lookBehindDays, 7);
  }

  // Restore defaults shows and saves every default.
  {
    const page = await openPage({ lookBehindDays: 5, lookAheadDays: 6, exportDescriptions: false, exportLocations: true, enableDebugLogs: true });
    await page.el.reset.fire("click");
    await settle();
    for (const [key, value] of Object.entries(page.settings.DEFAULTS)) {
      assert.equal(page.values[key], value, `${key} is saved as its default`);
      if (typeof value === "boolean") {
        assert.equal(page.el[key].checked, value, `${key} is shown as its default`);
      } else {
        assert.equal(page.el[key].value, String(value), `${key} is shown as its default`);
      }
    }
    assert.equal(page.el.status.textContent, "Saved.");
  }

  // The advanced section toggles, and says so to assistive technology.
  {
    const page = await openPage();
    assert.equal(page.el.advancedSettings.hidden, true, "the advanced section starts hidden");
    await page.el.toggleAdvanced.fire("click");
    assert.equal(page.el.advancedSettings.hidden, false);
    assert.equal(page.el.toggleAdvanced.getAttribute("aria-expanded"), "true");
    assert.equal(page.el.toggleAdvanced.textContent, "Hide advanced settings");
    await page.el.toggleAdvanced.fire("click");
    assert.equal(page.el.advancedSettings.hidden, true);
    assert.equal(page.el.toggleAdvanced.getAttribute("aria-expanded"), "false");
    assert.equal(page.el.toggleAdvanced.textContent, "Show advanced settings");
  }

  // A storage failure is reported and does not break later saves.
  {
    const page = await openPage({}, { failSave: true });
    await type(page, "lookBehindDays", "12");
    assert.match(page.el.status.textContent, /^Could not save: .*storage is unavailable/);
    await type(page, "lookBehindDays", "13");
    assert.match(page.el.status.textContent, /^Could not save:/, "a later save is attempted, and reported again");
  }

  console.log("Options page tests passed: stored values shown, limits applied, dependent controls, slider and field in step, saving and status messages, ordered saves, submit, restore defaults, advanced toggle and storage failures.");
})().catch(error => {
  console.error(error);
  process.exitCode = 1;
});
