# Diagnostics

Tools for investigating problems. For common problems and their usual fixes see [Troubleshooting](../README.md#troubleshooting) in the README.

The extension's own debug logging is enabled with **Enable debug logs** in the add-on's advanced settings and written to Thunderbird's Error Console (Ctrl+Shift+J). The two sections below cover the native host and the Plasma provider.

## Native-host timing logs

1. Rebuild and reinstall the project so Thunderbird launches the updated native host. Rebuilding only the XPI does not update the host executable.
2. Enable **Enable debug logs** in the Thunderbird extension settings.
3. Open Thunderbird's Error Console with Ctrl+Shift+J.
4. Create, modify or delete an event. Direct updates report `native host direct-update phases (ms)`; full refreshes report `native host phases (ms)`. The diagnostics include validation, event indexing/application, revision hashing, journal serialisation, append, `fsync`, compaction, D-Bus notification and bytes written.

For a direct update, compare the extension's acknowledgement duration with the host's processing time. `wait before message` is idle time between requests, not processing time for the current message.

## Plasma-side logs

The Plasma provider's diagnostics use the Qt logging category `org.kde.thunderbirdcalendar`. Debug and info messages are **off by default**, so they cost almost nothing (a flag check; the message arguments are not evaluated). Warnings, such as a rejected snapshot or a missed revision that could not be recovered, are always written to the user journal.

Turn the diagnostics on only while investigating a problem: with a large calendar they write one journal line per `eventRemoved()` and `eventModified()` emission, which is itself slow. Choose one of these:

- **Persistently**, in `~/.config/QtProject/qtlogging.ini` (create the file if necessary):

  ```ini
  [Rules]
  org.kde.thunderbirdcalendar.debug=true
  ```

  Then restart Plasma Shell (`systemctl --user restart plasma-plasmashell`) or log out and back in. Remove the rule and restart again to turn the diagnostics off.

- **For one session**, from a terminal. This replaces the running shell and ties it to that terminal:

  ```sh
  QT_LOGGING_RULES='org.kde.thunderbirdcalendar.debug=true' plasmashell --replace
  ```

The category is not registered with `kdebugsettings`, so it does not appear in that tool; use one of the methods above. Other rules in `QT_LOGGING_RULES` or `qtlogging.ini` are unaffected.

Start the capture before restarting Plasma Shell so the log includes the provider's startup message:

```sh
journalctl --user -f -o short-precise \
  | grep --line-buffered -F 'Thunderbird Calendar [Plasma]' \
  | tee "$HOME/thunderbird-plasma-calendar-plasma.log"
```

Then restart Plasma Shell as described above, from another terminal. Reproduce the operation and stop the capture with Ctrl+C. With the category enabled, the provider logs every `loadEventsForDateRange()` request with a monotonically increasing request number, requested start/end dates, whether the range matches the previous request, the number of consecutive repeated-range requests and the elapsed time since the previous request. Each publication is correlated with its request number (or with the notification that caused it), loaded revision and event count. Loading runs on a worker thread, and each finished load logs its worker time split into snapshot reading, selection/revision setup, event filtering/conversion and event-fingerprint indexing (`load finished for …`). Signals to Plasma are then delivered in time-sliced batches, and these lines describe them:

- `reconciled missed updates from the recovery snapshot; reason …` and `applied calendar configuration; …` report how the loaded view differs from what Plasma has been shown: `removed`, `added`, `changed`, and `unchanged, not re-sent`. Only the first three produce signals.
- `signal delivery timings for …` reports the cost of the signals of one batch, as before: counts, total, average and maximum milliseconds per signal, and the slowest signal's index.
- `emission finished for <source> signals N slices S longest slice ms X signal delivery ms Y wall ms Z` closes each batch. `signals` counts the signals queued, `slices` the event-loop turns they took, and `longest slice ms` the longest time the shell's main thread was held by this batch in one go. This is the number to watch for responsiveness; `wall ms` is the time from the start of the batch to its last signal, during which the shell stays responsive between slices.
- `dropping N signals that were waiting for delivery, replaced by …` appears when Plasma asks for another date range while signals of the old range are still waiting. This helps distinguish time spent preparing a publication in the plugin from time spent in directly connected Plasma receivers. It does not suppress repeated requests or publications. The provider also reports the number of `eventRemoved()`, `eventModified()` and `dataReady()` emissions, plus total, average and maximum time spent inside each signal emission. These timings include synchronous work performed by direct-connected receivers; they do not include work deferred by queued connections. For removal and modification loops it logs progress before the first signal and every 50 signals, and it logs before each `dataReady()` call, so the log can still show progress if a receiving Plasma slot stalls. Every `eventRemoved()` emission also gets an individual duration record after the synchronous receiver returns, including its position in the operation, expected count when known, source and elapsed milliseconds. If a receiver never returns, that individual timing record cannot be written; the preceding progress message remains available. These diagnostics include revision IDs and counts, not event titles, descriptions or locations.

For a Plasma Shell crash, also capture the **unfiltered** user journal around the crash and inspect the core dump; the filtered command above intentionally excludes KDE, Qt and systemd crash messages:

```sh
journalctl --user -b --since "YYYY-MM-DD HH:MM:SS" \
  --until "YYYY-MM-DD HH:MM:SS" -o short-precise
coredumpctl info plasmashell
```
