/* SPDX-License-Identifier: GPL-2.0-or-later */
"use strict";

// The status section of the options page: what the background script knows
// about the link to Plasma, asked for again while the page is open.
(() => {
  const connection = document.getElementById("connectionStatus");
  const lastExport = document.getElementById("exportStatus");
  const problem = document.getElementById("problemStatus");
  const help = document.getElementById("statusHelp");
  const CONNECTION_TEXT = {
    connected: "Connected to the native host.",
    connecting: "Connecting to the native host…",
    disconnected: "Not connected to the native host."
  };
  const time = value => new Date(value).toLocaleTimeString();

  function show(status) {
    connection.textContent = CONNECTION_TEXT[status.connection] || "Unknown.";
    lastExport.textContent = status.lastExport
      ? `Last export to Plasma: ${time(status.lastExport)}.`
      : "Nothing has been exported since Thunderbird started.";
    problem.hidden = !status.problem;
    problem.textContent = status.problem
      ? `Last error (${time(status.problem.time)}): ${status.problem.message}`
      : "";
    help.hidden = !status.problem || status.problem.source !== "connection";
  }

  async function update() {
    try {
      const status = await browser.runtime.sendMessage({ type: "getStatus" });
      if (status) {
        show(status);
      }
    } catch (error) {
      connection.textContent = `Status is unavailable: ${error.message || error}`;
    }
  }

  update();
  setInterval(update, 2000);
})();
