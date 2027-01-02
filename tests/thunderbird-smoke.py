#!/usr/bin/env python3
"""Smoke test: the built extension in a real, headless Thunderbird.

The other extension tests mock Thunderbird, so they cannot notice that its
calendar interfaces or observer behaviour have changed. This one installs the
XPI into a throwaway profile, edits real calendars through Marionette
(Thunderbird's built-in automation protocol) and checks what the real native
host stores. A relay between Thunderbird and the host records the messages,
which shows whether a change was sent directly or in a full snapshot.

Everything runs under a temporary HOME. Nothing uses the network or the
user's D-Bus session.

Usage: python3 tests/thunderbird-smoke.py --thunderbird /usr/bin/thunderbird \
           --host build/bin/thunderbird-calendar-native-host \
           --xpi build/thunderbird-plasma-calendar.xpi
"""
from __future__ import annotations

import argparse
import datetime
import json
import os
import re
import socket
import subprocess
import sys
import tempfile
import time
from pathlib import Path

HOST_NAME = "org.kde.plasma.thunderbird_calendar"
EXTENSION_ID = "thunderbird-calendar-bridge@kde.org"
# Longer than the extension's debounce before a full snapshot (2.5 s).
QUIET_SECONDS = 4.0

PREFERENCES = {
    "xpinstall.signatures.required": False,
    "calendar.timezone.local": "UTC",
    "devtools.console.stdout.chrome": True,
    "devtools.console.stdout.content": True,
    "mail.shell.checkDefaultClient": False,
    "mail.provider.suppress_dialog_on_startup": True,
    "app.update.disabledForTesting": True,
    "datareporting.policy.dataSubmissionEnabled": False,
    # No network: point every request at a closed local port.
    "services.settings.server": "data:,#remote-settings-dummy/v1",
    "network.proxy.type": 1,
    "network.proxy.http": "127.0.0.1",
    "network.proxy.http_port": 9,
    "network.proxy.ssl": "127.0.0.1",
    "network.proxy.ssl_port": 9,
}

# Passes every frame on to the real host unchanged, and writes a copy of each
# request and response to a log.
RELAY = r'''#!{python}
import json, struct, subprocess, sys, threading

host = subprocess.Popen([{host!r}], stdin=subprocess.PIPE, stdout=subprocess.PIPE)
log = open({log!r}, "a")
lock = threading.Lock()

def relay(source, target, direction):
    while True:
        header = source.read(4)
        if len(header) < 4:
            break
        payload = source.read(struct.unpack("<I", header)[0])
        with lock:
            log.write(json.dumps([direction, json.loads(payload)]) + "\n")
            log.flush()
        target.write(header + payload)
        target.flush()
    target.close()

threading.Thread(target=relay, args=(sys.stdin.buffer, host.stdin, "request"), daemon=True).start()
relay(host.stdout, sys.stdout.buffer, "response")
sys.exit(host.wait())
'''

# Helpers available to every script that runs inside Thunderbird.
PRELUDE = """
const { cal } = ChromeUtils.importESModule("resource:///modules/calendar/calUtils.sys.mjs");
const { CalEvent } = ChromeUtils.importESModule("resource:///modules/CalEvent.sys.mjs");
const { CalTodo } = ChromeUtils.importESModule("resource:///modules/CalTodo.sys.mjs");
const calendarNamed = name => {
  const found = cal.manager.getCalendars().filter(calendar => calendar.name === name);
  if (found.length !== 1) { throw new Error(`${found.length} calendars are named ${name}`); }
  return found[0];
};
"""


# A new profile already has a disabled calendar called "Home", so these names
# must not be ones that Thunderbird uses itself.
WORK = "Smoke work"
HOME = "Smoke home"


class Failure(Exception):
    pass


class Marionette:
    def __init__(self, port: int, process: subprocess.Popen) -> None:
        deadline = time.monotonic() + 90
        while True:
            try:
                self.socket = socket.create_connection(("127.0.0.1", port), timeout=60)
                break
            except OSError:
                if process.poll() is not None or time.monotonic() > deadline:
                    raise Failure("Thunderbird did not open its Marionette port")
                time.sleep(0.5)
        self.buffer = b""
        self.number = 0
        self._receive()  # the greeting
        session = self.command("WebDriver:NewSession", {})
        self.version = session["capabilities"].get("browserVersion", "unknown")

    def _receive(self):
        while True:
            length, colon, rest = self.buffer.partition(b":")
            if colon and len(rest) >= int(length):
                self.buffer = rest[int(length):]
                return json.loads(rest[:int(length)])
            data = self.socket.recv(65536)
            if not data:
                raise Failure("Thunderbird closed the Marionette connection")
            self.buffer += data

    def command(self, name: str, parameters: dict):
        self.number += 1
        message = json.dumps([0, self.number, name, parameters]).encode()
        self.socket.sendall(str(len(message)).encode() + b":" + message)
        _, _, error, result = self._receive()
        if error:
            raise Failure(f"{name} failed: {error.get('message')}\n{error.get('stacktrace', '')}")
        return result

    def run(self, script: str, *arguments):
        """Runs an async function body inside Thunderbird."""
        wrapped = f"return (async (...args) => {{ {PRELUDE} {script} }})(...arguments);"
        return self.command("WebDriver:ExecuteScript", {"script": wrapped, "args": list(arguments)})["value"]


class Smoke:
    def __init__(self, marionette: Marionette, cache: Path, traffic: Path) -> None:
        self.tb = marionette
        self.cache = cache
        self.traffic = traffic

    # --- What the host was sent and what it stored -------------------------

    def messages(self) -> list:
        if not self.traffic.exists():
            return []
        # The last line may still be being written.
        return [json.loads(line) for line in self.traffic.read_text().split("\n")[:-1]]

    def traffic_summary(self) -> list[str]:
        lines = []
        for direction, message in self.messages():
            if direction == "response":
                if message.get("ok") is not True:
                    lines.append(f"  rejected: {message.get('code')} {message.get('error')}")
            elif message["type"] == "snapshot":
                calendars = {calendar["name"]: [event["title"] for event in calendar["events"]]
                             for calendar in message["snapshot"]["calendars"]}
                lines.append(f"snapshot {calendars}")
            else:
                changes = [f"{change['operation']} {change['event']['title']}" for change in message["changes"]]
                lines.append(f"eventChanges {changes}")
        return lines

    def requests(self, since: int = 0) -> list[dict]:
        return [message for direction, message in self.messages()[since:] if direction == "request"]

    def sent_directly(self, since: int, title: str) -> list[str]:
        """The operations on events of this title that were sent as direct changes."""
        return [change["operation"]
                for request in self.requests(since) if request["type"] == "eventChanges"
                for change in request["changes"] if change["event"]["title"] == title]

    def stored(self) -> dict[str, list[dict]]:
        """Events by calendar name, as a reader recovers them: snapshot plus journal."""
        try:
            snapshot = json.loads((self.cache / "events.json").read_text())
            lines = [json.loads(line)
                     for line in (self.cache / "events.journal").read_text().split("\n")[:-1]]
        except (OSError, ValueError):
            return {}
        calendars = {calendar["id"]: (calendar["name"], {event["uid"]: event for event in calendar["events"]})
                     for calendar in snapshot["calendars"]}
        if lines and lines[0]["baseRevision"] == snapshot["contentRevision"]:
            for record in lines[1:]:
                for delta in record["deltas"]:
                    events = calendars[delta["calendarId"]][1]
                    if delta["operation"] == "remove":
                        events.pop(delta["event"]["uid"], None)
                    else:
                        events[delta["event"]["uid"]] = delta["event"]
        return {name: sorted(events.values(), key=lambda event: (event["start"], event["title"]))
                for name, events in calendars.values()}

    def titles(self, calendar: str) -> list[str] | None:
        events = self.stored().get(calendar)
        return None if events is None else [event["title"] for event in events]

    def wait_for(self, what: str, condition, timeout: float = 40.0) -> None:
        deadline = time.monotonic() + timeout
        while not condition():
            if time.monotonic() > deadline:
                summary = {name: [event["title"] for event in events] for name, events in self.stored().items()}
                raise Failure(f"timed out waiting for {what}; the cache holds {summary}")
            time.sleep(0.2)

    def expect_titles(self, what: str, calendar: str, expected: list[str]) -> None:
        self.wait_for(f"{what} ({calendar}: {expected})", lambda: self.titles(calendar) == expected)

    def settle(self) -> int:
        """Waits until nothing is being sent, and returns the position in the log."""
        deadline = time.monotonic() + 60
        count, since = len(self.messages()), time.monotonic()
        while time.monotonic() - since < QUIET_SECONDS:
            if time.monotonic() > deadline:
                raise Failure("the extension never stopped sending")
            time.sleep(0.2)
            current = len(self.messages())
            if current != count:
                count, since = current, time.monotonic()
        return count

    # --- Editing calendars inside Thunderbird ------------------------------

    def create_calendar(self, name: str) -> None:
        self.tb.run("""
            const calendar = cal.manager.createCalendar("storage", Services.io.newURI("moz-storage-calendar://"));
            calendar.name = args[0];
            cal.manager.registerCalendar(calendar);
        """, name)
        self.expect_titles("the new calendar", name, [])

    def add(self, calendar: str, component: str) -> None:
        self.tb.run("""
            const Item = args[1].startsWith("BEGIN:VTODO") ? CalTodo : CalEvent;
            await calendarNamed(args[0]).addItem(new Item(args[1]));
        """, calendar, component)

    def set_options(self, **values) -> None:
        """Changes the extension's settings, as its options page does."""
        self.tb.run("""
            const { ExtensionStorageIDB } = ChromeUtils.importESModule("resource://gre/modules/ExtensionStorageIDB.sys.mjs");
            const { extension } = WebExtensionPolicy.getByID(args[0]);
            await ExtensionStorageIDB.selectBackend({ extension });
            const database = await ExtensionStorageIDB.open(ExtensionStorageIDB.getStoragePrincipal(extension));
            const changes = await database.set(args[1]);
            if (changes) { ExtensionStorageIDB.notifyListeners(extension.id, changes); }
        """, EXTENSION_ID, values)

    def on_disk(self, text: str) -> bool:
        """Whether the text is anywhere in the cache files, journal records included."""
        return any(text.encode() in path.read_bytes() for path in self.cache.iterdir() if path.is_file())

    def details(self, calendar: str) -> dict[str, tuple[str, str]]:
        """Description and location by title."""
        return {event["title"]: (event["description"], event["location"])
                for event in self.stored().get(calendar, [])}

    def expect_details(self, what: str, calendar: str, expected: dict[str, tuple[str, str]]) -> None:
        self.wait_for(f"{what} ({calendar}: {expected}, found {self.details(calendar)})",
                      lambda: self.details(calendar) == expected)

    def expect_set(self, what: str, calendar: str, expected: set[str]) -> None:
        def matches() -> bool:
            titles = self.titles(calendar)
            return titles is not None and sorted(titles) == sorted(expected)

        self.wait_for(f"{what} ({calendar}: {sorted(expected)})", matches)

    def change(self, calendar: str, item_id: str, body: str, *arguments) -> None:
        """Runs `body` with the calendar and the stored item as `calendar` and `item`."""
        self.tb.run(f"""
            const calendar = calendarNamed(args[0]);
            const item = await calendar.getItem(args[1]);
            if (!item) {{ throw new Error(`no item ${{args[1]}}`); }}
            {body}
        """, calendar, item_id, *arguments)


def component(kind: str, uid: str, title: str, *lines: str) -> str:
    return "\r\n".join([f"BEGIN:{kind}", f"UID:{uid}", f"SUMMARY:{title}", *lines, f"END:{kind}", ""])


def scenarios(smoke: Smoke, directory: Path) -> None:
    day = datetime.date.today() + datetime.timedelta(days=7)

    def stamp(offset: int, hour: int) -> str:
        return f"{day + datetime.timedelta(days=offset):%Y%m%d}T{hour:02d}0000Z"

    def timed(uid: str, title: str, offset: int = 0, *lines: str) -> str:
        return component("VEVENT", uid, title, f"DTSTART:{stamp(offset, 10)}", f"DTEND:{stamp(offset, 11)}", *lines)

    print("the extension connects to the host and sends a snapshot")
    smoke.wait_for("the first snapshot", lambda: (smoke.cache / "events.json").exists(), timeout=90)

    print("new calendars are picked up")
    smoke.create_calendar(WORK)
    smoke.create_calendar(HOME)
    mark = smoke.settle()

    print("an added event is sent directly, with its details")
    smoke.add(WORK, timed("one", "Meeting", 0, "DESCRIPTION:Agenda", "LOCATION:Room 1"))
    smoke.expect_titles("the added event", WORK, ["Meeting"])
    if smoke.sent_directly(mark, "Meeting") != ["add"]:
        raise Failure(f"expected one direct add, saw {smoke.sent_directly(mark, 'Meeting')}")
    event = smoke.stored()[WORK][0]
    expected = {"start": f"{day.isoformat()}T10:00:00.000Z", "end": f"{day.isoformat()}T11:00:00.000Z",
                "allDay": False, "kind": "event", "description": "Agenda", "location": ""}
    actual = {key: event.get(key) for key in expected}
    if actual != expected:
        raise Failure(f"unexpected event contents: {actual}, expected {expected}")

    print("edits and deletions are sent directly")
    mark = smoke.settle()
    smoke.change(WORK, "one", """
        const changed = item.clone(); changed.title = "Review"; await calendar.modifyItem(changed, item);
    """)
    smoke.expect_titles("the edited event", WORK, ["Review"])
    smoke.change(WORK, "one", "await calendar.deleteItem(item);")
    smoke.expect_titles("the deleted event", WORK, [])
    if smoke.sent_directly(mark, "Review") != ["modify", "remove"]:
        raise Failure(f"expected a direct modify and remove, saw {smoke.sent_directly(mark, 'Review')}")

    print("all-day events and tasks")
    after = day + datetime.timedelta(days=2)
    smoke.add(HOME, component("VEVENT", "holiday", "Holiday",
                                f"DTSTART;VALUE=DATE:{day:%Y%m%d}", f"DTEND;VALUE=DATE:{after:%Y%m%d}"))
    smoke.add(HOME, component("VTODO", "task", "Task", f"DUE:{stamp(3, 12)}"))
    smoke.expect_titles("the all-day event and the task", HOME, ["Holiday", "Task"])
    holiday, task = smoke.stored()[HOME]
    if (holiday["allDay"], holiday["start"], holiday["end"]) != (True, day.isoformat(), after.isoformat()):
        raise Failure(f"unexpected all-day event: {holiday}")
    if task["kind"] != "todo":
        raise Failure(f"unexpected task: {task}")

    print("recurring events: the series, one edited occurrence, one deleted")
    smoke.add(WORK, timed("series", "Standup", 0, "RRULE:FREQ=DAILY;COUNT=3"))
    smoke.expect_titles("the three occurrences", WORK, ["Standup"] * 3)
    smoke.change(WORK, "series", """
        const occurrence = item.recurrenceInfo.getOccurrenceFor(cal.createDateTime(args[2]));
        const changed = occurrence.clone(); changed.title = "Retro"; await calendar.modifyItem(changed, occurrence);
    """, stamp(1, 10))
    smoke.expect_titles("the edited occurrence", WORK, ["Standup", "Retro", "Standup"])
    smoke.change(WORK, "series", """
        const changed = item.clone();
        changed.recurrenceInfo.removeOccurrenceAt(cal.createDateTime(args[2]));
        await calendar.modifyItem(changed, item);
    """, stamp(2, 10))
    smoke.expect_titles("the deleted occurrence", WORK, ["Standup", "Retro"])
    smoke.change(WORK, "series", "await calendar.deleteItem(item);")
    smoke.expect_titles("the deleted series", WORK, [])

    print("a calendar in a batch holds back only its own changes")
    mark = smoke.settle()
    smoke.tb.run("calendarNamed('Smoke work').startBatch();")
    smoke.add(WORK, timed("held", "Held", 1))
    smoke.add(HOME, timed("free", "Free", 4))
    smoke.expect_titles("the other calendar's event", HOME, ["Holiday", "Task", "Free"])
    if smoke.sent_directly(mark, "Held"):
        raise Failure("an event was sent while its calendar was still in a batch")
    smoke.tb.run("calendarNamed('Smoke work').endBatch();")
    smoke.expect_titles("the held event", WORK, ["Held"])
    if smoke.sent_directly(mark, "Held") != ["add"]:
        raise Failure(f"expected the batch to end with one direct add, saw {smoke.sent_directly(mark, 'Held')}")

    print("an .ics calendar follows changes to its file")
    ics = directory / "smoke.ics"

    def write_ics(*components: str) -> None:
        ics.write_text("BEGIN:VCALENDAR\r\nVERSION:2.0\r\nPRODID:-//smoke//test//EN\r\n"
                       + "".join(components) + "END:VCALENDAR\r\n", newline="")

    write_ics(timed("feed-1", "First", 0), timed("feed-2", "Second", 1))
    smoke.tb.run("""
        const file = Cc["@mozilla.org/file/local;1"].createInstance(Ci.nsIFile);
        file.initWithPath(args[0]);
        const calendar = cal.manager.createCalendar("ics", Services.io.newFileURI(file));
        calendar.name = "Feed";
        cal.manager.registerCalendar(calendar);
    """, str(ics))
    smoke.expect_titles("the .ics calendar", "Feed", ["First", "Second"])
    smoke.settle()
    write_ics(timed("feed-2", "Second, moved", 2), timed("feed-3", "Third", 3))
    smoke.tb.run("calendarNamed('Feed').refresh();")
    smoke.expect_titles("the reloaded .ics calendar", "Feed", ["Second, moved", "Third"])
    smoke.settle()
    write_ics()
    smoke.tb.run("calendarNamed('Feed').refresh();")
    smoke.expect_titles("the emptied .ics calendar", "Feed", [])

    print("task settings, and completing and reopening a task")
    tasks = "Smoke tasks"
    smoke.create_calendar(tasks)
    mark = smoke.settle()
    smoke.add(tasks, timed("tasks-event", "Appointment"))
    smoke.add(tasks, component("VTODO", "dated", "Dated", f"DUE:{stamp(1, 12)}"))
    # Thunderbird records when a task was created. CREATED is optional in
    # iCalendar, and without it an undated task has no day to appear on.
    smoke.add(tasks, component("VTODO", "undated", "Undated", f"CREATED:{stamp(0, 8)}"))
    smoke.add(tasks, component("VTODO", "no-date", "No date at all"))
    smoke.add(tasks, component("VTODO", "done", "Done", f"DUE:{stamp(1, 12)}", "STATUS:COMPLETED"))
    # By default, undated tasks are exported and completed ones are not.
    smoke.expect_set("the default task settings", tasks, {"Appointment", "Dated", "Undated"})
    smoke.settle()

    mark = smoke.settle()
    smoke.change(tasks, "dated", """
        const changed = item.clone(); changed.isCompleted = true; await calendar.modifyItem(changed, item);
    """)
    smoke.expect_set("a completed task to go", tasks, {"Appointment", "Undated"})
    smoke.change(tasks, "dated", """
        const changed = item.clone(); changed.isCompleted = false; await calendar.modifyItem(changed, item);
    """)
    smoke.expect_set("a reopened task to return", tasks, {"Appointment", "Dated", "Undated"})
    if smoke.sent_directly(mark, "Dated") != ["remove", "add"]:
        raise Failure(f"expected a direct remove and add, saw {smoke.sent_directly(mark, 'Dated')}")

    smoke.set_options(exportCompletedTasks=True)
    smoke.expect_set("completed tasks switched on", tasks, {"Appointment", "Dated", "Undated", "Done"})
    smoke.set_options(exportUndatedTasks=False)
    smoke.expect_set("undated tasks switched off", tasks, {"Appointment", "Dated", "Done"})
    smoke.set_options(exportTasks=False)
    smoke.expect_set("tasks switched off", tasks, {"Appointment"})
    mark = smoke.settle()
    smoke.add(tasks, component("VTODO", "later", "Later", f"DUE:{stamp(2, 12)}"))
    smoke.add(tasks, timed("tasks-event-2", "Lunch", 1))
    smoke.expect_set("an event but no task added", tasks, {"Appointment", "Lunch"})
    if smoke.sent_directly(mark, "Later"):
        raise Failure("a task was sent although tasks are switched off")
    smoke.set_options(exportTasks=True, exportUndatedTasks=True, exportCompletedTasks=False)
    smoke.expect_set("the default settings again", tasks, {"Appointment", "Lunch", "Dated", "Undated", "Later"})

    print("switching descriptions and locations off and on, and limiting their length")
    details = "Smoke details"
    smoke.create_calendar(details)
    smoke.settle()
    note, place = "private-note-about-the-meeting", "private-room-on-the-third-floor"
    task_note = "private-note-about-the-task"
    smoke.add(details, timed("detail-event", "Briefing", 0, f"DESCRIPTION:{note}", f"LOCATION:{place}"))
    smoke.add(details, component("VTODO", "detail-task", "Prepare", f"DUE:{stamp(1, 12)}",
                                 f"DESCRIPTION:{task_note}"))
    full = {"Briefing": (note, ""), "Prepare": (task_note, "")}
    smoke.expect_details("descriptions, and no locations by default", details, full)
    smoke.settle()
    # A change leaves the earlier form of the event in the journal.
    smoke.change(details, "detail-event", """
        const changed = item.clone(); changed.title = "Debriefing"; await calendar.modifyItem(changed, item);
    """)
    full = {"Debriefing": (note, ""), "Prepare": (task_note, "")}
    smoke.expect_details("the renamed event", details, full)

    def expect_gone(what: str, *texts: str) -> None:
        smoke.wait_for(what, lambda: not any(smoke.on_disk(text) for text in texts))

    smoke.set_options(exportDescriptions=False)
    smoke.expect_details("no descriptions", details, {"Debriefing": ("", ""), "Prepare": ("", "")})
    expect_gone("descriptions to leave every cache file", note, task_note)
    smoke.set_options(exportDescriptions=True)
    smoke.expect_details("descriptions again", details, full)

    smoke.set_options(exportLocations=True)
    smoke.expect_details("locations switched on", details,
                         {"Debriefing": (note, place), "Prepare": (task_note, "")})
    smoke.set_options(exportLocations=False)
    smoke.expect_details("locations switched off", details, full)
    expect_gone("locations to leave every cache file", place)

    smoke.set_options(maxDescriptionChars=13)
    smoke.expect_details("shortened descriptions", details,
                         {"Debriefing": ("private-note\u2026", ""), "Prepare": ("private-note\u2026", "")})
    expect_gone("the longer descriptions to leave every cache file", note, task_note)
    smoke.set_options(truncateDescriptions=False)
    smoke.expect_details("whole descriptions again", details, full)
    smoke.set_options(truncateDescriptions=True, maxDescriptionChars=300)

    print("cancelled events and declined meetings")
    meetings = "Smoke meetings"
    smoke.create_calendar(meetings)
    # Replies are recognised by the address of the identity the calendar uses,
    # which has to belong to a mail account.
    smoke.tb.run("""
        const { MailServices } = ChromeUtils.importESModule("resource:///modules/MailServices.sys.mjs");
        const account = MailServices.accounts.createAccount();
        account.incomingServer = MailServices.accounts.createIncomingServer("me", "example.invalid", "imap");
        const identity = MailServices.accounts.createIdentity();
        identity.email = "me@example.com";
        account.addIdentity(identity);
        calendarNamed(args[0]).setProperty("imip.identity.key", identity.key);
    """, meetings)
    smoke.settle()

    def invitation(uid: str, title: str, reply: str, offset: int) -> str:
        return timed(uid, title, offset, "ORGANIZER:mailto:boss@example.com",
                     f"ATTENDEE;PARTSTAT={reply}:mailto:me@example.com")

    smoke.add(meetings, timed("plan", "Planning", 0))
    smoke.add(meetings, timed("off", "Called off", 1, "STATUS:CANCELLED"))
    smoke.add(meetings, invitation("yes", "Accepted", "ACCEPTED", 2))
    smoke.add(meetings, invitation("no", "Declined", "DECLINED", 3))
    smoke.add(meetings, invitation("maybe", "Unanswered", "NEEDS-ACTION", 4))
    usual = {"Planning", "Accepted", "Unanswered"}
    smoke.expect_set("cancelled and declined items are hidden", meetings, usual)
    smoke.settle()

    cancel = """const changed = item.clone(); changed.status = args[2]; await calendar.modifyItem(changed, item);"""
    smoke.change(meetings, "plan", cancel, "CANCELLED")
    smoke.expect_set("a meeting that is cancelled goes", meetings, usual - {"Planning"})
    smoke.change(meetings, "plan", cancel, "CONFIRMED")
    smoke.expect_set("and returns when it is on again", meetings, usual)

    # What the right-click Attendance menu runs. It records the reply in a
    # different place for an invitation than for a meeting of one's own, so the
    # test must not write the reply itself.
    def answer(item_id: str, reply: str) -> None:
        smoke.change(meetings, item_id, """
            const window = Services.wm.getMostRecentWindow("mail:3pane");
            const choice = { respvalue: args[2], respmode: "NONE", scope: "this-occurrence" };
            window.setContextPartstat(
                { getAttribute: name => choice[name], hasAttribute: name => name in choice }, [item]);
        """, reply)

    answer("yes", "DECLINED")
    smoke.expect_set("declining a meeting hides it", meetings, usual - {"Accepted"})
    answer("yes", "TENTATIVE")
    smoke.expect_set("answering maybe shows it again", meetings, usual)

    smoke.add(meetings, timed("own", "My own", 5, "ORGANIZER:mailto:me@example.com",
                              "ATTENDEE;PARTSTAT=NEEDS-ACTION:mailto:colleague@example.com"))
    smoke.expect_set("a meeting one organized", meetings, usual | {"My own"})
    answer("own", "DECLINED")
    smoke.expect_set("declining one's own meeting hides it", meetings, usual)
    answer("own", "ACCEPTED")
    smoke.expect_set("and accepting it again shows it", meetings, usual | {"My own"})
    smoke.change(meetings, "own", "await calendar.deleteItem(item);")
    smoke.expect_set("the own meeting is gone", meetings, usual)

    smoke.add(meetings, timed("weekly", "Weekly", 6, "RRULE:FREQ=DAILY;COUNT=3"))
    smoke.wait_for("the series", lambda: (smoke.titles(meetings) or []).count("Weekly") == 3)
    smoke.change(meetings, "weekly", """
        const occurrence = item.recurrenceInfo.getOccurrenceFor(cal.createDateTime(args[2]));
        const changed = occurrence.clone(); changed.status = "CANCELLED"; await calendar.modifyItem(changed, occurrence);
    """, stamp(7, 10))
    smoke.wait_for("one cancelled occurrence to go", lambda: (smoke.titles(meetings) or []).count("Weekly") == 2)
    smoke.change(meetings, "weekly", "await calendar.deleteItem(item);")
    smoke.expect_set("the series is gone", meetings, usual)

    smoke.set_options(hideCancelled=False)
    smoke.expect_set("cancelled events switched on", meetings, usual | {"Called off"})
    smoke.set_options(hideDeclined=False)
    smoke.expect_set("declined meetings switched on", meetings, usual | {"Called off", "Declined"})
    smoke.set_options(hideCancelled=True, hideDeclined=True)
    smoke.expect_set("both hidden again", meetings, usual)

    print("disabled and removed calendars lose their events")
    smoke.tb.run("calendarNamed('Smoke home').setProperty('disabled', true);")
    smoke.expect_titles("the disabled calendar", HOME, [])
    smoke.tb.run("cal.manager.removeCalendar(calendarNamed('Feed'));")
    smoke.wait_for("the removed calendar to disappear", lambda: "Feed" not in smoke.stored())

    # The items of a calendar that has just appeared can be sent before the
    # snapshot that introduces it. The host then asks for that snapshot, which
    # is how the protocol is meant to recover; any other rejection is a fault.
    rejected = [message for direction, message in smoke.messages()
                if direction == "response" and message.get("ok") is not True
                and message.get("code") != "FULL_SNAPSHOT_REQUIRED"]
    if rejected:
        raise Failure(f"the host rejected requests: {rejected}")


def extension_errors(log: str) -> list[str]:
    """Errors that Thunderbird printed about the extension."""
    return [line for line in log.splitlines()
            if ("console.error" in line and "Thunderbird Plasma Calendar" in line)
            or (line.startswith("JavaScript error:") and "moz-extension://" in line)
            or "An unexpected error occurred" in line and "tbCalendarBridge" in line]


def free_port() -> int:
    with socket.socket() as listener:
        listener.bind(("127.0.0.1", 0))
        return listener.getsockname()[1]


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--thunderbird", required=True, help="the Thunderbird executable")
    parser.add_argument("--host", required=True, help="the built native host")
    parser.add_argument("--xpi", required=True, help="the built extension")
    options = parser.parse_args()

    with tempfile.TemporaryDirectory(prefix="tb-calendar-smoke-", ignore_cleanup_errors=True) as temporary:
        directory = Path(temporary)
        for name in ("home/.mozilla/native-messaging-hosts", "profile", "cache", "config", "data", "runtime"):
            (directory / name).mkdir(parents=True)
        os.chmod(directory / "runtime", 0o700)

        traffic = directory / "traffic.jsonl"
        relay = directory / "relay.py"
        relay.write_text(RELAY.format(python=sys.executable, host=str(Path(options.host).resolve()),
                                      log=str(traffic)))
        relay.chmod(0o755)
        (directory / "home/.mozilla/native-messaging-hosts" / f"{HOST_NAME}.json").write_text(json.dumps({
            "name": HOST_NAME, "description": "smoke test", "path": str(relay), "type": "stdio",
            "allowed_extensions": [EXTENSION_ID],
        }))

        port = free_port()
        preferences = dict(PREFERENCES, **{"marionette.port": port})
        (directory / "profile/user.js").write_text("".join(
            f"user_pref({json.dumps(key)}, {json.dumps(value)});\n" for key, value in preferences.items()))

        environment = dict(
            os.environ,
            HOME=str(directory / "home"),
            XDG_CACHE_HOME=str(directory / "cache"),
            XDG_CONFIG_HOME=str(directory / "config"),
            XDG_DATA_HOME=str(directory / "data"),
            XDG_RUNTIME_DIR=str(directory / "runtime"),
            # Never reach the user's real session bus.
            DBUS_SESSION_BUS_ADDRESS=f"unix:path={directory}/no-session-bus",
            TZ="UTC",
            # Lets Marionette run scripts with Thunderbird's own privileges. Newer
            # releases refuse the "chrome" context without it.
            MOZ_REMOTE_ALLOW_SYSTEM_ACCESS="1",
        )
        log_path = directory / "thunderbird.log"
        with log_path.open("w") as log:
            process = subprocess.Popen(
                [options.thunderbird, "--headless", "--marionette", "--no-remote", "--profile", str(directory / "profile")],
                env=environment, stdout=log, stderr=subprocess.STDOUT, start_new_session=True)
        failure = None
        smoke = None
        try:
            marionette = Marionette(port, process)
            print("Thunderbird", marionette.version, flush=True)
            marionette.command("Marionette:SetContext", {"value": "chrome"})
            marionette.command("Addon:Install", {"path": str(Path(options.xpi).resolve()), "temporary": True})
            smoke = Smoke(marionette, directory / "cache/plasma-thunderbird-calendar", traffic)
            scenarios(smoke, directory)
            try:
                marionette.command("Marionette:Quit", {})
                process.wait(timeout=30)
            except (Failure, OSError, subprocess.TimeoutExpired):
                pass
        except (Failure, OSError) as error:
            failure = str(error)
        finally:
            if process.poll() is None:
                # The launcher may be a script, so stop the whole process group.
                os.killpg(process.pid, 9)
                process.wait()

        output = log_path.read_text(errors="replace")
        errors = extension_errors(output)
        if errors and not failure:
            failure = "the extension reported errors:\n" + "\n".join(errors[:20])
        if failure:
            print(f"Thunderbird smoke test failed: {failure}", file=sys.stderr)
            if smoke:
                print("--- last messages to the host ---", *smoke.traffic_summary()[-15:], sep="\n", file=sys.stderr)
            # The toolkit's warnings about the missing display say nothing.
            relevant = [line for line in output.splitlines()
                        if line.strip() and not re.search("Gtk|gtk_|GTK|GDK|glxtest|GFX1", line)]
            print("--- end of the Thunderbird log ---", *relevant[-40:], sep="\n", file=sys.stderr)
            return 1

    print("Thunderbird smoke test passed.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
