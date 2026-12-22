#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The native host's limit on events.json.

The limit is 64 MiB. A test lowers it through THUNDERBIRD_CALENDAR_TEST_MAX_SNAPSHOT_BYTES
(the variable cannot raise it), so that the refusals are reached without building
a huge snapshot.

* A snapshot above the limit is refused with SNAPSHOT_TOO_LARGE, nothing is
  written, and the host keeps serving requests.
* A cache file above the limit is not used: direct changes cannot be applied
  to it, and the next full snapshot replaces it.

Usage: python3 tests/native-host-snapshot-limit.py /path/to/thunderbird-calendar-native-host
"""
from __future__ import annotations

import json
import os
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

LIMIT = 4096
LIMIT_VARIABLE = "THUNDERBIRD_CALENDAR_TEST_MAX_SNAPSHOT_BYTES"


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


def full_snapshot(request_id: str, events: list[dict]) -> dict:
    return {"type": "snapshot", "requestId": request_id, "snapshot": make_snapshot(events)}


def change(request_id: str, title: str) -> dict:
    return {"type": "eventChanges", "requestId": request_id, "changes": [
        {"operation": "modify", "calendarId": "cal", "event": make_event("cal:0:", title)}]}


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


def main() -> int:
    if len(sys.argv) != 2:
        print(f"Usage: {sys.argv[0]} /path/to/thunderbird-calendar-native-host", file=sys.stderr)
        return 2
    host_path = sys.argv[1]
    small = [make_event("cal:0:", "Small")]
    large = [make_event(f"cal:{i}:", f"Event {i} " + "x" * 100) for i in range(60)]

    with tempfile.TemporaryDirectory(prefix="tb-calendar-snapshot-limit-test-") as root:
        runtime = Path(root) / "runtime"
        runtime.mkdir(mode=0o700)
        default_env = os.environ.copy()
        default_env.pop(LIMIT_VARIABLE, None)
        default_env["XDG_CACHE_HOME"] = root
        default_env["XDG_RUNTIME_DIR"] = str(runtime)
        # The host announces every change on the session bus. Point it at a bus that does
        # not exist, so that the test never reaches the user's real session.
        default_env["DBUS_SESSION_BUS_ADDRESS"] = f"unix:path={runtime}/no-session-bus"
        limited_env = dict(default_env, **{LIMIT_VARIABLE: str(LIMIT)})
        snapshot_file = Path(root) / "plasma-thunderbird-calendar" / "events.json"

        # --- A snapshot above the limit is refused ----------------------------
        host = Host(host_path, limited_env)
        response = host.send(full_snapshot("too-large", large))
        assert response.get("ok") is False, response
        assert response.get("code") == "SNAPSHOT_TOO_LARGE", response
        assert "limit" in response.get("error", "").lower(), response
        assert not snapshot_file.exists(), "a refused snapshot must not be written"
        # The host keeps serving, and a snapshot below the limit is accepted.
        response = host.send(full_snapshot("small", small))
        assert response.get("ok") is True and response.get("requestId") == "small", response
        host.close()
        assert 0 < snapshot_file.stat().st_size <= LIMIT, snapshot_file.stat().st_size

        # --- A cache file above the limit is not used --------------------------
        # Build one with the default limit: a larger snapshot over a different
        # calendar list is a rewrite, not a journal record.
        other = make_snapshot(large)
        other["calendars"][0]["name"] = "renamed"
        host = Host(host_path, default_env)
        response = host.send({"type": "snapshot", "requestId": "large", "snapshot": other})
        assert response.get("ok") is True, response
        host.close()
        assert snapshot_file.stat().st_size > LIMIT, "the test needs a cache file above the lowered limit"

        # Control: with the default limit the cache is usable and a direct change applies.
        host = Host(host_path, default_env)
        response = host.send(change("control", "Control"))
        assert response.get("ok") is True, response
        host.close()

        # With the lowered limit the same cache is unusable: direct changes need a full snapshot.
        host = Host(host_path, limited_env)
        response = host.send(change("oversized-cache", "Must not be applied"))
        assert response.get("ok") is False, response
        assert response.get("code") == "FULL_SNAPSHOT_REQUIRED", response
        # The next full snapshot replaces the oversized file.
        response = host.send(full_snapshot("replace", small))
        assert response.get("ok") is True, response
        response = host.send(change("after-replace", "Applied"))
        assert response.get("ok") is True, response
        host.close()
        assert snapshot_file.stat().st_size <= LIMIT, snapshot_file.stat().st_size

    print("Native host snapshot limit test passed: an oversized snapshot is refused with SNAPSHOT_TOO_LARGE, "
          "an oversized cache file is not used and is replaced by the next full snapshot.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
