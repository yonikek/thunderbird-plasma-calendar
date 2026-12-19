#!/usr/bin/env python3
"""A stale, empty calendar must not erase events the host already knows.

When a provider is still loading or fails before anything is read, the
extension reports the calendar as stale with no events. The host keeps the
events it has for that calendar instead of emitting removals for them. A
calendar that is genuinely empty (not stale) is still emptied.

Usage: python3 tests/native-host-stale-calendars.py /path/to/thunderbird-calendar-native-host
"""
from __future__ import annotations

import json
import os
import struct
import subprocess
import sys
import tempfile


def make_event(uid: str, title: str) -> dict:
    return {
        "uid": uid, "title": title, "description": "", "location": "",
        "start": "2026-11-21T09:00:00.000Z", "end": "2026-11-21T10:00:00.000Z",
        "allDay": False, "kind": "event", "color": "#123456",
    }


def snapshot(calendars: list[dict]) -> dict:
    return {
        "generatedAt": "2026-11-21T05:00:00.000Z",
        "rangeStart": "2026-05-01T00:00:00.000Z",
        "rangeEnd": "2027-11-01T00:00:00.000Z",
        "calendars": calendars,
    }


def calendar(calendar_id: str, events: list[dict], **extra) -> dict:
    entry = {"id": calendar_id, "name": calendar_id, "color": "#123456",
             "type": "memory", "status": "ok", "events": events}
    entry.update(extra)
    return entry


def frame(request_id: str, snap: dict) -> bytes:
    payload = json.dumps(
        # debugLogs makes the host include hostTimingsMs, which carries the delta count.
        {"type": "snapshot", "requestId": request_id, "debugLogs": True, "snapshot": snap},
        separators=(",", ":"),
    ).encode("utf-8")
    return struct.pack("<I", len(payload)) + payload


def read_responses(stdout: bytes) -> list[dict]:
    responses = []
    offset = 0
    while offset < len(stdout):
        (length,) = struct.unpack_from("<I", stdout, offset)
        offset += 4
        responses.append(json.loads(stdout[offset:offset + length]))
        offset += length
    return responses


def main() -> int:
    if len(sys.argv) != 2:
        print(f"Usage: {sys.argv[0]} /path/to/thunderbird-calendar-native-host", file=sys.stderr)
        return 2

    two_events = [make_event("a:1:", "One"), make_event("a:2:", "Two")]
    stale_empty = {"stale": True, "retryable": True, "status": "error", "error": "provider offline"}
    frames = [
        # 1. Two events become known. With no cache yet this is a full replacement, not a delta.
        ("known", snapshot([calendar("a", two_events)])),
        # 2. The provider fails before reading anything: stale and empty.
        ("stale-empty", snapshot([calendar("a", [], **stale_empty)])),
        # 2b. Stale only through its status (no stale flag): equally preserved.
        ("status-stale-empty", snapshot([calendar("a", [], status="stale")])),
        # 3. The calendar really is empty now: not stale, so it is emptied.
        ("really-empty", snapshot([calendar("a", [])])),
        # 4. Stale and empty again, but nothing is known any more: nothing to keep.
        ("stale-nothing-known", snapshot([calendar("a", [], **stale_empty)])),
    ]

    with tempfile.TemporaryDirectory(prefix="tb-calendar-stale-test-") as cache_home:
        env = os.environ.copy()
        env["XDG_CACHE_HOME"] = cache_home
        runtime_dir = os.path.join(cache_home, "runtime")
        os.mkdir(runtime_dir, 0o700)
        env["XDG_RUNTIME_DIR"] = runtime_dir
        # The host announces every change on the session bus. Point it at a bus that does
        # not exist, so that the test never reaches the user's real session.
        env["DBUS_SESSION_BUS_ADDRESS"] = f"unix:path={runtime_dir}/no-session-bus"
        completed = subprocess.run(
            [sys.argv[1]], input=b"".join(frame(name, snap) for name, snap in frames),
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env, check=False, timeout=30,
        )

    if completed.returncode != 0:
        print(completed.stderr.decode("utf-8", errors="replace"), file=sys.stderr)
        raise SystemExit(f"native host exited with status {completed.returncode}")
    responses = read_responses(completed.stdout)
    if len(responses) != len(frames):
        raise SystemExit(f"expected {len(frames)} responses, received {len(responses)}")
    for (name, _), response in zip(frames, responses):
        if response.get("ok") is not True:
            raise SystemExit(f"snapshot '{name}' was rejected: {response}")

    for (name, _), response in zip(frames, responses):
        if "eventDeltaCount" not in response.get("hostTimingsMs", {}):
            raise SystemExit(f"the response to '{name}' did not report eventDeltaCount: {response}")
    deltas = {name: response["hostTimingsMs"]["eventDeltaCount"]
              for (name, _), response in zip(frames, responses)}
    # The first snapshot, with no cache on disk, is a full replacement: the host
    # reports it with EventsChanged and computes no event deltas. Deltas start
    # with the second snapshot.
    if deltas["known"] != 0:
        raise SystemExit(f"the first snapshot should produce no event deltas, saw {deltas['known']}")
    if deltas["stale-empty"] != 0:
        raise SystemExit(
            f"a stale, empty calendar erased known events: {deltas['stale-empty']} removals were emitted")
    if deltas["status-stale-empty"] != 0:
        raise SystemExit(
            f"a calendar that is stale by status alone erased known events: {deltas['status-stale-empty']} removals")
    if deltas["really-empty"] != 2:
        raise SystemExit(
            f"a genuinely empty calendar should remove its 2 events, saw {deltas['really-empty']}")
    if deltas["stale-nothing-known"] != 0:
        raise SystemExit(
            f"a stale, empty calendar with nothing known produced changes: {deltas['stale-nothing-known']}")

    print("Native host stale-calendar test passed: stale empty calendars keep their known events; genuinely empty calendars are emptied.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
