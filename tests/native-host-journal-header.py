#!/usr/bin/env python3
"""Request IDs and journal-header handling of the native host.

* Every request needs a non-empty string requestId; others are rejected with
  INVALID_REQUEST and the host keeps serving requests.
* A journal that belongs to an older snapshot is superseded by the snapshot and
  reset: the snapshot is committed before the journal is reset, so a crash
  between the two leaves an old journal behind.
* A journal that does not start with a valid header cannot be used; the host
  asks for a full snapshot, which replaces it.

Usage: python3 tests/native-host-journal-header.py /path/to/thunderbird-calendar-native-host
"""
from __future__ import annotations

import json
import os
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

STALE_REVISION = "0" * 64


def make_event(uid: str, title: str) -> dict:
    return {
        "uid": uid, "title": title, "description": "", "location": "",
        "start": "2026-11-21T09:00:00.000Z", "end": "2026-11-21T10:00:00.000Z",
        "allDay": False, "kind": "event", "color": "#123456",
    }


def make_snapshot(events: list[dict]) -> dict:
    return {
        "generatedAt": "2026-11-21T05:00:00.000Z",
        "rangeStart": "2026-05-01T00:00:00.000Z",
        "rangeEnd": "2027-11-01T00:00:00.000Z",
        "calendars": [{"id": "cal", "name": "cal", "color": "#123456", "type": "memory",
                       "status": "ok", "events": events}],
    }


class Host:
    def __init__(self, path: str, env: dict) -> None:
        self.process = subprocess.Popen(
            [path], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env)

    def send(self, request: dict) -> dict:
        payload = json.dumps(request, separators=(",", ":")).encode("utf-8")
        self.process.stdin.write(struct.pack("<I", len(payload)) + payload)
        self.process.stdin.flush()
        header = self.process.stdout.read(4)
        if len(header) != 4:
            raise SystemExit(f"the host closed its output: {self.process.stderr.read().decode(errors='replace')}")
        (length,) = struct.unpack("<I", header)
        return json.loads(self.process.stdout.read(length))

    def close(self) -> None:
        self.process.stdin.close()
        diagnostics = self.process.stderr.read().decode("utf-8", errors="replace")
        self.process.wait(timeout=10)
        if self.process.returncode != 0:
            raise SystemExit(f"the host exited with {self.process.returncode}: {diagnostics}")


def change(request_id: str, title: str) -> dict:
    return {"type": "eventChanges", "requestId": request_id, "changes": [
        {"operation": "modify", "calendarId": "cal", "event": make_event("cal:1:", title)}]}


def full_snapshot(request_id: str, events: list[dict]) -> dict:
    return {"type": "snapshot", "requestId": request_id, "snapshot": make_snapshot(events)}


def main() -> int:
    if len(sys.argv) != 2:
        print(f"Usage: {sys.argv[0]} /path/to/thunderbird-calendar-native-host", file=sys.stderr)
        return 2
    host_path = sys.argv[1]

    with tempfile.TemporaryDirectory(prefix="tb-calendar-header-test-") as root:
        runtime = Path(root) / "runtime"
        runtime.mkdir(mode=0o700)
        env = os.environ.copy()
        env["XDG_CACHE_HOME"] = root
        env["XDG_RUNTIME_DIR"] = str(runtime)
        # The host announces every change on the session bus. Point it at a bus that does
        # not exist, so that the test never reaches the user's real session.
        env["DBUS_SESSION_BUS_ADDRESS"] = f"unix:path={runtime}/no-session-bus"
        cache = Path(root) / "plasma-thunderbird-calendar"
        snapshot_file = cache / "events.json"
        journal_file = cache / "events.journal"

        # --- Request IDs ---------------------------------------------------
        host = Host(host_path, env)
        for label, bad in (("missing", {}), ("empty", {"requestId": ""}), ("not a string", {"requestId": 5}),
                           ("null", {"requestId": None})):
            response = host.send({"type": "snapshot", "snapshot": make_snapshot([make_event("cal:1:", "One")]), **bad})
            assert response.get("ok") is False, (label, response)
            assert response.get("code") == "INVALID_REQUEST", (label, response)
            assert not snapshot_file.exists(), f"a request with a {label} requestId must not be applied"
        response = host.send(full_snapshot("valid-1", [make_event("cal:1:", "One")]))
        assert response.get("ok") is True and response.get("requestId") == "valid-1", response
        response = host.send(change("valid-2", "Two"))
        assert response.get("ok") is True and response.get("requestId") == "valid-2", response
        host.close()
        revision = json.loads(snapshot_file.read_text(encoding="utf-8"))["contentRevision"]
        assert journal_file.read_text(encoding="utf-8").count("\n") == 2, "header and one record expected"

        def seed_journal(header: dict) -> None:
            journal_file.write_text(json.dumps(header, sort_keys=True, separators=(",", ":")) + "\n",
                                    encoding="utf-8")

        # --- A journal of an older snapshot is superseded --------------------
        seed_journal({"type": "header", "baseRevision": STALE_REVISION})
        host = Host(host_path, env)
        response = host.send(change("superseded", "After superseding the journal"))
        assert response.get("ok") is True, response
        host.close()
        lines = journal_file.read_text(encoding="utf-8").splitlines()
        header = json.loads(lines[0])
        assert header["baseRevision"] == revision, header
        assert len(lines) == 2, lines
        # The snapshot itself is untouched by superseding the journal.
        assert json.loads(snapshot_file.read_text(encoding="utf-8"))["contentRevision"] == revision

        # --- A journal without a valid header cannot be used ------------------
        for label, bad_header in (("not a header", {"type": "record", "baseRevision": revision}),
                                  ("no base revision", {"type": "header"}),
                                  ("base revision not a string", {"type": "header", "baseRevision": 7})):
            seed_journal(bad_header)
            host = Host(host_path, env)
            response = host.send(change(f"rejected-{label}", "Must not be applied"))
            assert response.get("ok") is False, (label, response)
            assert response.get("code") == "FULL_SNAPSHOT_REQUIRED", (label, response)
            # A full snapshot replaces the unusable cache; direct changes work again.
            response = host.send(full_snapshot(f"replace-{label}", [make_event("cal:1:", "Replaced")]))
            assert response.get("ok") is True, (label, response)
            response = host.send(change(f"after-{label}", "After replacement"))
            assert response.get("ok") is True, (label, response)
            host.close()
            revision = json.loads(snapshot_file.read_text(encoding="utf-8"))["contentRevision"]
            header = json.loads(journal_file.read_text(encoding="utf-8").splitlines()[0])
            assert header["baseRevision"] == revision, (label, header)

    print("Native host protocol test passed: requestId is mandatory; a journal of an older snapshot is "
          "superseded; a journal without a valid header is replaced by a full snapshot.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
