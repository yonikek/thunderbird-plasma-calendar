#!/usr/bin/env python3
"""Cache files deleted while the host runs must be written again.

Clearing ~/.cache (or only one of the two files) must not leave the host
appending to a journal that nothing can be replayed from. After every request
that follows a deletion, the snapshot and journal on disk must again describe
the complete state.

Usage: python3 tests/native-host-cache-removed.py /path/to/thunderbird-calendar-native-host
"""
from __future__ import annotations

import json
import os
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path


def event(uid: str, title: str) -> dict:
    return {
        "uid": uid, "title": title, "description": "", "location": "",
        "start": "2026-11-21T09:00:00.000Z", "end": "2026-11-21T10:00:00.000Z",
        "allDay": False, "kind": "event", "color": "#123456",
    }


def snapshot(events: list[dict]) -> dict:
    return {"type": "snapshot", "snapshot": {
        "generatedAt": "2026-11-21T05:00:00.000Z",
        "calendars": [{"id": "a", "name": "a", "status": "ok", "events": events}],
    }}


def add(new: dict) -> dict:
    return {"type": "eventChanges", "changes": [{"operation": "add", "calendarId": "a", "event": new}]}


class Host:
    def __init__(self, binary: str, directory: str) -> None:
        env = os.environ.copy()
        env["XDG_CACHE_HOME"] = f"{directory}/cache"
        env["XDG_RUNTIME_DIR"] = f"{directory}/runtime"
        os.mkdir(env["XDG_RUNTIME_DIR"], 0o700)
        # Never reach the user's real session bus.
        env["DBUS_SESSION_BUS_ADDRESS"] = f"unix:path={directory}/no-session-bus"
        self.cache = Path(directory, "cache", "plasma-thunderbird-calendar")
        self.process = subprocess.Popen(
            [binary], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, env=env)
        self.requests = 0

    def send(self, message: dict) -> None:
        self.requests += 1
        payload = json.dumps(dict(message, requestId=str(self.requests))).encode()
        self.process.stdin.write(struct.pack("<I", len(payload)) + payload)
        self.process.stdin.flush()
        (length,) = struct.unpack("<I", self.process.stdout.read(4))
        response = json.loads(self.process.stdout.read(length))
        if response.get("ok") is not True:
            raise SystemExit(f"request was rejected: {response}")

    def titles_on_disk(self, when: str) -> list[str]:
        """The state a reader recovers: the snapshot plus the journal that continues it."""
        events_path = self.cache / "events.json"
        journal_path = self.cache / "events.journal"
        if not events_path.exists() or not journal_path.exists():
            found = sorted(path.name for path in self.cache.glob("*")) if self.cache.exists() else []
            raise SystemExit(f"{when}: expected both cache files, found {found}")
        stored = json.loads(events_path.read_text())
        lines = [json.loads(line) for line in journal_path.read_text().splitlines()]
        if not lines or lines[0].get("type") != "header":
            raise SystemExit(f"{when}: the journal has no header")
        if lines[0]["baseRevision"] != stored["contentRevision"]:
            raise SystemExit(f"{when}: the journal does not continue the snapshot")
        titles = {item["uid"]: item["title"] for item in stored["calendars"][0]["events"]}
        for record in lines[1:]:
            for delta in record["deltas"]:
                if delta["operation"] == "remove":
                    titles.pop(delta["event"]["uid"])
                else:
                    titles[delta["event"]["uid"]] = delta["event"]["title"]
        return sorted(titles.values())


def require_titles(host: Host, expected: list[str], when: str) -> None:
    actual = host.titles_on_disk(when)
    if actual != expected:
        raise SystemExit(f"{when}: expected {expected} on disk, found {actual}")


def main() -> int:
    if len(sys.argv) != 2:
        print(f"Usage: {sys.argv[0]} /path/to/thunderbird-calendar-native-host", file=sys.stderr)
        return 2

    one, two, three = event("a:1:", "One"), event("a:2:", "Two"), event("a:3:", "Three")

    def remove_directory(cache: Path) -> None:
        shutil.rmtree(cache)

    def remove_snapshot(cache: Path) -> None:
        (cache / "events.json").unlink()

    def remove_journal(cache: Path) -> None:
        (cache / "events.journal").unlink()

    for name, delete in (("directory", remove_directory), ("snapshot", remove_snapshot),
                         ("journal", remove_journal)):
        # A direct change after the deletion. There is a journalled change
        # beforehand, which exists only in the journal and in memory.
        for request, expected in (
                (add(three), ["One", "Three", "Two"]),
                (add(two), ["One", "Two"]),                          # changes nothing
                (snapshot([one, two, three]), ["One", "Three", "Two"]),
                (snapshot([one, two]), ["One", "Two"])):             # changes nothing
            with tempfile.TemporaryDirectory(prefix="tb-calendar-cache-removed-test-") as directory:
                host = Host(sys.argv[1], directory)
                host.send(snapshot([one]))
                host.send(add(two))
                delete(host.cache)
                host.send(request)
                when = f"{name} deleted, then {request['type']} giving {expected}"
                require_titles(host, expected, when)
                # And the host carries on normally.
                host.send(add(event("a:4:", "Four")))
                require_titles(host, sorted(expected + ["Four"]), when + ", then another change")
                host.process.stdin.close()
                host.process.wait(timeout=30)

    print("Native host cache-removal test passed: deleted cache files are written again.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
