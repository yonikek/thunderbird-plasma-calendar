#!/usr/bin/env python3
"""Switching off description or location export removes them from the cache.

That includes the events the host keeps for a calendar that could not be read,
the previous forms of events recorded in the journal, and direct changes that
were prepared before the setting was switched off.

Usage: python3 tests/native-host-export-options.py /path/to/thunderbird-calendar-native-host
"""
from __future__ import annotations

import json
import os
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

SECRETS = {"description": "SECRET-DESCRIPTION", "location": "SECRET-LOCATION"}


def event(uid: str, with_fields: tuple[str, ...]) -> dict:
    return {
        "uid": uid, "title": uid,
        **{field: (value if field in with_fields else "") for field, value in SECRETS.items()},
        "start": "2026-11-21T09:00:00.000Z", "end": "2026-11-21T10:00:00.000Z",
        "allDay": False, "kind": "event", "color": "#123456",
    }


def snapshot(events: list[dict], enabled: tuple[str, ...], **calendar) -> dict:
    return {"type": "snapshot", "snapshot": {
        "generatedAt": "2026-11-21T05:00:00.000Z",
        "exportOptions": {"descriptions": "description" in enabled, "locations": "location" in enabled},
        "calendars": [{"id": "a", "name": "a", "status": "ok", "events": events, **calendar}],
    }}


def converse(binary: str, env: dict, messages: list[dict]) -> None:
    """Runs one host process for these messages."""
    frames = b""
    for number, message in enumerate(messages):
        payload = json.dumps(dict(message, requestId=str(number))).encode()
        frames += struct.pack("<I", len(payload)) + payload
    completed = subprocess.run([binary], input=frames, capture_output=True, env=env, timeout=30, check=True)
    output, offset, responses = completed.stdout, 0, []
    while offset < len(output):
        (length,) = struct.unpack_from("<I", output, offset)
        responses.append(json.loads(output[offset + 4:offset + 4 + length]))
        offset += 4 + length
    if len(responses) != len(messages) or not all(response.get("ok") for response in responses):
        raise SystemExit(f"a request was rejected: {responses}")


def run(binary: str, *sessions: list[dict]) -> str:
    """Sends each session to its own host, one after another on the same cache,
    and returns everything left on disk."""
    with tempfile.TemporaryDirectory(prefix="tb-calendar-export-options-test-") as directory:
        env = os.environ.copy()
        env["XDG_CACHE_HOME"] = f"{directory}/cache"
        env["XDG_RUNTIME_DIR"] = f"{directory}/runtime"
        os.mkdir(env["XDG_RUNTIME_DIR"], 0o700)
        # Never reach the user's real session bus.
        env["DBUS_SESSION_BUS_ADDRESS"] = f"unix:path={directory}/no-session-bus"
        for messages in sessions:
            converse(binary, env, messages)
        cache = Path(directory, "cache", "plasma-thunderbird-calendar")
        return "".join(path.read_text() for path in sorted(cache.iterdir()))


def check(stored: str, enabled: tuple[str, ...], when: str) -> None:
    for field, value in SECRETS.items():
        if (value in stored) != (field in enabled):
            state = "is still on disk" if value in stored else "was lost"
            raise SystemExit(f"{when}: the {field} {state}")


def main() -> int:
    if len(sys.argv) != 2:
        print(f"Usage: {sys.argv[0]} /path/to/thunderbird-calendar-native-host", file=sys.stderr)
        return 2

    both = ("description", "location")
    stale = {"stale": True, "status": "error", "error": "provider offline"}
    for enabled in (("location",), ("description",), ()):
        known = snapshot([event("a:1:", both), event("a:2:", both)], both)
        names = "+".join(enabled) or "nothing"

        # A calendar that reads normally.
        check(run(sys.argv[1], [known, snapshot([event("a:1:", enabled), event("a:2:", enabled)], enabled)]),
              enabled, f"healthy calendar, exporting {names}")
        # A calendar that cannot be read: the host keeps its events.
        stored = run(sys.argv[1], [known, snapshot([], enabled, **stale)])
        check(stored, enabled, f"unreadable calendar, exporting {names}")
        if "a:1:" not in stored or "a:2:" not in stored:
            raise SystemExit("the events of the unreadable calendar were not kept")
        # A removal journalled earlier still records the whole event.
        removal = {"type": "eventChanges", "changes": [
            {"operation": "remove", "calendarId": "a", "event": event("a:2:", both)}]}
        check(run(sys.argv[1], [known, removal, snapshot([event("a:1:", enabled)], enabled)]),
              enabled, f"after a journalled removal, exporting {names}")

        # A change queued before the setting was switched off arrives after the
        # new snapshot, still carrying every field.
        off = snapshot([event("a:1:", enabled)], enabled)
        for operation, uid in (("modify", "a:1:"), ("add", "a:2:")):
            late = {"type": "eventChanges", "changes": [
                {"operation": operation, "calendarId": "a", "event": dict(event(uid, both), title="late")}]}
            for when, sessions in (("", ([known, off, late],)),
                                   (" after a host restart", ([known, off], [late]))):
                stored = run(sys.argv[1], *sessions)
                check(stored, enabled, f"late {operation}{when}, exporting {names}")
                if '"late"' not in stored:
                    raise SystemExit(f"late {operation}{when}: the rest of the change was lost")

    # Nothing switched off: kept events and direct changes keep their details.
    edit = {"type": "eventChanges", "changes": [
        {"operation": "add", "calendarId": "a", "event": event("a:2:", both)}]}
    check(run(sys.argv[1], [snapshot([event("a:1:", ())], both), edit]),
          both, "direct change with everything exported")
    check(run(sys.argv[1], [snapshot([event("a:1:", both)], both), snapshot([], both, **stale)]),
          both, "unreadable calendar with everything exported")

    # Tasks that are switched off leave the cache in the same ways.
    def task(uid: str, **state) -> dict:
        return {**event(uid, ()), "kind": "todo", "completed": False, "undated": False, **state}

    tasks = [event("a:event:", ()), task("a:open:"), task("a:done:", completed=True),
             task("a:undated:", undated=True)]

    def with_tasks(items: list[dict], options: dict, **calendar) -> dict:
        message = snapshot(items, (), **calendar)
        message["snapshot"]["exportOptions"].update(options)
        return message

    everything = {"tasks": True, "undatedTasks": True, "completedTasks": True}
    for options, gone in (({"tasks": False}, {"a:open:", "a:done:", "a:undated:"}),
                          ({"completedTasks": False}, {"a:done:"}),
                          ({"undatedTasks": False}, {"a:undated:"})):
        options = {**everything, **options}
        kept = [item for item in tasks if item["uid"] not in gone]
        late = {"type": "eventChanges", "changes": [
            {"operation": "add" if item["uid"] in gone else "modify", "calendarId": "a",
             "event": dict(item, title="late " + item["uid"])} for item in tasks]}
        for when, messages in (
                ("an unreadable calendar", [with_tasks(tasks, everything), with_tasks([], options, **stale)]),
                ("late changes", [with_tasks(tasks, everything), with_tasks(kept, options), late])):
            stored = run(sys.argv[1], messages)
            for item in tasks:
                if (item["uid"] in stored) == (item["uid"] in gone):
                    state = "is still on disk" if item["uid"] in gone else "was lost"
                    raise SystemExit(f"{when}, {options}: {item['uid']} {state}")

    # So do cancelled and declined events once they are hidden.
    flagged = [event("a:plain:", ()), {**event("a:cancelled:", ()), "cancelled": True},
               {**event("a:declined:", ()), "declined": True}, task("a:task:", cancelled=True)]
    shown = {**everything, "cancelled": True, "declined": True}
    for hidden, gone in (("cancelled", {"a:cancelled:", "a:task:"}), ("declined", {"a:declined:"})):
        options = {**shown, hidden: False}
        late = {"type": "eventChanges", "changes": [
            {"operation": "modify", "calendarId": "a", "event": item} for item in flagged]}
        for when, messages in (
                ("an unreadable calendar", [with_tasks(flagged, shown), with_tasks([], options, **stale)]),
                ("late changes", [with_tasks(flagged, shown),
                                  with_tasks([i for i in flagged if i["uid"] not in gone], options), late])):
            stored = run(sys.argv[1], messages)
            for item in flagged:
                if (item["uid"] in stored) == (item["uid"] in gone):
                    state = "is still on disk" if item["uid"] in gone else "was lost"
                    raise SystemExit(f"{when}, hiding {hidden}: {item['uid']} {state}")

    # A shorter length limit reaches the same events. The limit counts UTF-16
    # units, never splits a surrogate pair and drops space before the ellipsis.
    def limited(limit: int, fields: dict, **calendar) -> dict:
        message = snapshot([dict(event("a:1:", ()), **fields)] if fields else [], both, **calendar)
        message["snapshot"]["exportOptions"].update(maxDescriptionChars=limit, maxLocationChars=limit)
        return message

    for full, shortened in (("0123456789-TAIL", "012345678\u2026"),
                            ("01234567 9-TAIL", "01234567\u2026"),
                            ("01234567\U0001F600-TAIL", "01234567\u2026")):
        fields = {"description": full, "location": full}
        late = {"type": "eventChanges", "changes": [
            {"operation": "modify", "calendarId": "a", "event": dict(event("a:1:", ()), title="late", **fields)}]}
        for when, messages in (
                ("an unreadable calendar", [limited(0, fields), limited(10, {}, **stale)]),
                ("a late change", [limited(0, fields), limited(10, {"description": shortened,
                                                                   "location": shortened}), late])):
            stored = run(sys.argv[1], messages)
            if "TAIL" in stored:
                raise SystemExit(f"{when}: the longer text is still on disk")
            # The host writes text as UTF-8.
            if stored.count(shortened) < 2:
                raise SystemExit(f"{when}: expected {shortened!r} for both fields, found {stored!r}")

    print("Native host export-options test passed: fields that are switched off leave the cache.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
