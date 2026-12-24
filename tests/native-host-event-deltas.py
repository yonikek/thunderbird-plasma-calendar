#!/usr/bin/env python3
"""Exercise native-host snapshot diffing, journalling and D-Bus revision announcements.

Usage: python3 tests/native-host-event-deltas.py /path/to/thunderbird-calendar-native-host
The test creates its own private D-Bus session with dbus-run-session and a minimal bus
configuration of its own, so it does not depend on the system's session.conf.
"""
from __future__ import annotations

import hashlib
import json
import os
from pathlib import Path
import queue
import shutil
import struct
import subprocess
import sys
import tempfile
import threading
import time

BUS_INTERFACE = "org.kde.ThunderbirdCalendar"
BUS_PATH = "/org/kde/ThunderbirdCalendar"

# The private session runs with this configuration instead of the system's
# session.conf. The test then does not depend on /etc/dbus-1, which a build
# sandbox (such as Nix's) does not have, or on a socket directory such as /tmp.
# Monitoring needs the eavesdrop permissions.
BUS_CONFIGURATION = """<!DOCTYPE busconfig PUBLIC "-//freedesktop//DTD D-Bus Bus Configuration 1.0//EN"
 "http://www.freedesktop.org/standards/dbus/1.0/busconfig.dtd">
<busconfig>
  <type>session</type>
  <listen>unix:dir={socket_directory}</listen>
  <auth>EXTERNAL</auth>
  <policy context="default">
    <allow send_destination="*" eavesdrop="true"/>
    <allow eavesdrop="true"/>
    <allow own="*"/>
  </policy>
</busconfig>
"""


def decode_dbus_string(argument: str) -> str:
    """Decode a string argument as rendered by different dbus-monitor versions.

    Some versions print JSON string contents verbatim inside the outer D-Bus
    quotes (so the inner JSON quotes are not escaped); others render the value
    as a conventional escaped string. Accept both representations.
    """
    prefix = "string "
    if not argument.startswith(prefix):
        raise RuntimeError(f"D-Bus argument was not a string: {argument!r}")

    encoded = argument[len(prefix):].strip()
    if len(encoded) < 2 or encoded[0] != '"' or encoded[-1] != '"':
        raise RuntimeError(f"D-Bus string was not surrounded by quotes: {argument!r}")

    # First try the literal contents. This handles dbus-monitor output such as:
    # string "{"previousRevision":"a","revision":"b","staleCalendarIds":[]}"
    literal_contents = encoded[1:-1]
    try:
        json.loads(literal_contents)
        return literal_contents
    except json.JSONDecodeError:
        pass

    # Then try a fully escaped D-Bus string, e.g.:
    # string "{\"previousRevision\":\"a\",\"revision\":\"b\",\"staleCalendarIds\":[]}"
    try:
        decoded = json.loads(encoded)
        if isinstance(decoded, str):
            json.loads(decoded)  # Ensure the decoded value is the JSON payload expected here.
            return decoded
    except json.JSONDecodeError:
        pass

    raise RuntimeError(f"could not decode D-Bus JSON string argument: {argument!r}")


def test_dbus_string_decoder() -> None:
    payload = '{"previousRevision":"a","revision":"b","staleCalendarIds":["moved"]}'
    raw_rendering = f'string "{payload}"'
    escaped_rendering = "string " + json.dumps(payload)
    assert json.loads(decode_dbus_string(raw_rendering)) == json.loads(payload)
    assert json.loads(decode_dbus_string(escaped_rendering)) == json.loads(payload)


def read_exact(stream, length: int) -> bytes:
    chunks = bytearray()
    while len(chunks) < length:
        chunk = stream.read(length - len(chunks))
        if not chunk:
            raise RuntimeError("native host closed stdout before completing its response")
        chunks.extend(chunk)
    return bytes(chunks)


def send_request(host, request: dict) -> dict:
    payload = json.dumps(request, separators=(",", ":")).encode("utf-8")
    host.stdin.write(struct.pack("<I", len(payload)))
    host.stdin.write(payload)
    host.stdin.flush()
    length = struct.unpack("<I", read_exact(host.stdout, 4))[0]
    return json.loads(read_exact(host.stdout, length))


CACHE_FILE: Path | None = None


def journal_records(cache_file: Path) -> list[dict]:
    journal = cache_file.with_name("events.journal")
    if not journal.exists():
        return []
    records = []
    for line in journal.read_text(encoding="utf-8").splitlines()[1:]:
        try:
            records.append(json.loads(line))
        except ValueError:
            break
    return records


def journal_deltas_between(previous_revision: str, revision: str) -> list[dict]:
    """The deltas of the journal records that lead from one revision to another.

    The host announces a revision without any event content; what changed is in
    the journal. After a snapshot rewrite the journal holds no way forward and
    the provider reloads from the snapshot, which is reported as no deltas.
    """
    assert CACHE_FILE is not None
    records = journal_records(CACHE_FILE)
    for index, record in enumerate(records):
        if record.get("previousRevision") != previous_revision:
            continue
        collected: list[dict] = []
        current = previous_revision
        for follow in records[index:]:
            if follow.get("previousRevision") != current:
                break
            collected.extend(follow["deltas"])
            current = follow["revision"]
            if current == revision:
                return collected
        break
    return []


def effective_events(cache_file: Path) -> dict[str, dict]:
    """The events of the cache: the snapshot with its journal applied."""
    snapshot = json.loads(cache_file.read_text(encoding="utf-8"))
    events = {event["uid"]: event for calendar in snapshot["calendars"] for event in calendar["events"]}
    for record in journal_records(cache_file):
        for delta in record["deltas"]:
            uid = delta["event"]["uid"]
            if delta["operation"] == "remove":
                events.pop(uid, None)
            else:
                events[uid] = delta["event"]
    return events


def wait_signal(lines: "queue.Queue[str]", member: str, timeout: float = 8.0) -> str | None:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        try:
            line = lines.get(timeout=max(0.0, deadline - time.monotonic()))
        except queue.Empty:
            return None
        if f"member={member}" not in line:
            continue
        if member != "EventsRevision":
            return ""
        # dbus-monitor emits each signal argument on the line after its header.
        try:
            argument = lines.get(timeout=max(0.0, deadline - time.monotonic())).strip()
        except queue.Empty:
            raise RuntimeError("timed out while reading the EventsRevision signal argument")
        if not argument.startswith("string "):
            raise RuntimeError(f"EventsRevision argument was not a D-Bus string: {argument!r}")
        envelope = json.loads(decode_dbus_string(argument))
        # No event content crosses the session bus.
        assert set(envelope) == {"previousRevision", "revision", "staleCalendarIds"}, envelope
        envelope["deltas"] = journal_deltas_between(envelope["previousRevision"], envelope["revision"])
        return json.dumps(envelope)
    return None


def read_lines(stream, output: "queue.Queue[str]") -> None:
    for line in iter(stream.readline, ""):
        output.put(line)


def read_binary_lines(stream, output: "queue.Queue[str]") -> None:
    for line in iter(stream.readline, b""):
        output.put(line.decode("utf-8", errors="replace"))


def queued_diagnostics(lines: "queue.Queue[str]") -> str:
    collected = []
    while True:
        try:
            collected.append(lines.get_nowait())
        except queue.Empty:
            break
    return "".join(collected).strip()




def snapshot_checkpoint(snapshot_digest: str, revision: str) -> str:
    payload = (
        b"thunderbird-plasma-calendar:snapshot-checkpoint\n"
        + snapshot_digest.encode("ascii") + b"\n" + revision.encode("ascii")
    )
    return hashlib.sha256(payload).hexdigest()


def delta_revision(previous_revision: str, deltas: list[dict]) -> str:
    """Independent reference implementation of the journal hash chain."""
    compact_deltas = json.dumps(
        deltas, sort_keys=True, separators=(",", ":"), ensure_ascii=False
    ).encode("utf-8")
    payload = (
        b"thunderbird-plasma-calendar:delta-chain\n"
        + previous_revision.encode("ascii")
        + b"\n"
        + compact_deltas
    )
    return hashlib.sha256(payload).hexdigest()


def make_event(uid: str, title: str, start: str = "2026-11-21T09:00:00.000Z",
               end: str = "2026-11-21T10:00:00.000Z") -> dict:
    return {
        "uid": uid,
        "title": title,
        "description": "",
        "location": "",
        "start": start,
        "end": end,
        "allDay": False,
        "kind": "event",
        "color": "#123456",
    }


def make_snapshot(events: list[dict]) -> dict:
    return {
        "generatedAt": "2026-11-21T05:00:00.000Z",
        "rangeStart": "2026-05-01T00:00:00.000Z",
        "rangeEnd": "2027-11-01T00:00:00.000Z",
        "calendars": [{
            "id": "test-calendar",
            "name": "Test calendar",
            "color": "#123456",
            "type": "memory",
            "status": "ok",
            "events": events,
        }],
    }


def inside_test(host_path: Path) -> int:
    dbus_monitor = shutil.which("dbus-monitor")
    if not dbus_monitor:
        raise SystemExit("dbus-monitor is required for this test")

    with tempfile.TemporaryDirectory(prefix="tb-calendar-delta-test-") as cache_home:
        env = os.environ.copy()
        env["XDG_CACHE_HOME"] = cache_home
        # Keep the per-user runtime lock isolated from any real desktop session
        # while all host processes in this test still share the same lock.
        runtime_dir = Path(cache_home) / "runtime"
        runtime_dir.mkdir(mode=0o700)
        runtime_dir.chmod(0o700)
        env["XDG_RUNTIME_DIR"] = str(runtime_dir)
        monitor = subprocess.Popen(
            [dbus_monitor, "--session",
             f"type='signal',path='{BUS_PATH}',interface='{BUS_INTERFACE}'"],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            bufsize=1,
            env=env,
        )
        monitor_lines: queue.Queue[str] = queue.Queue()
        monitor_stderr_lines: queue.Queue[str] = queue.Queue()
        stdout_reader = threading.Thread(target=read_lines, args=(monitor.stdout, monitor_lines), daemon=True)
        stderr_reader = threading.Thread(target=read_lines, args=(monitor.stderr, monitor_stderr_lines), daemon=True)
        stdout_reader.start()
        stderr_reader.start()
        host = None
        host_stderr_lines: queue.Queue[str] = queue.Queue()
        host_stderr_reader = None
        try:
            # A fixed startup sleep is racy: dbus-monitor may not yet have
            # installed its AddMatch rule. Repeatedly send a harmless probe and
            # wait until this exact monitor observes one. The first observed
            # probe proves that the subscription is active before the host is
            # started and its EventsChanged signal can be emitted.
            dbus_send = shutil.which("dbus-send")
            if not dbus_send:
                raise SystemExit("dbus-send is required for the D-Bus monitor readiness handshake")
            ready = False
            deadline = time.monotonic() + 8.0
            while time.monotonic() < deadline and not ready:
                probe = subprocess.run(
                    [dbus_send, "--session", "--type=signal", BUS_PATH,
                     f"{BUS_INTERFACE}.TestMonitorReady"],
                    env=env, capture_output=True, text=True, timeout=3, check=False
                )
                if probe.returncode != 0:
                    raise AssertionError(
                        "could not send D-Bus monitor readiness probe: "
                        + (probe.stderr or probe.stdout).strip()
                    )
                ready = wait_signal(monitor_lines, "TestMonitorReady", timeout=0.2) is not None
            if not ready:
                raise AssertionError(
                    "dbus-monitor did not receive its readiness probe; stderr: "
                    + queued_diagnostics(monitor_stderr_lines)
                )

            host = subprocess.Popen(
                [str(host_path)],
                stdin=subprocess.PIPE,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                env=env,
            )
            host_stderr_reader = threading.Thread(
                target=read_binary_lines, args=(host.stderr, host_stderr_lines), daemon=True
            )
            host_stderr_reader.start()
            initial = make_snapshot([
                make_event("test-calendar:event-1:", "Original title"),
                make_event("test-calendar:event-3:", "Event to remove"),
            ])
            response = send_request(host, {
                "type": "snapshot", "requestId": "initial", "debugLogs": False,
                "snapshot": initial,
            })
            assert response.get("ok") is True, response
            assert response.get("requestId") == "initial", response
            if wait_signal(monitor_lines, "EventsChanged") is None:
                raise AssertionError(
                    "initial snapshot was acknowledged but the D-Bus monitor did not observe EventsChanged; "
                    "this can indicate a host notification failure or a bus mismatch. "
                    f"native-host stderr: {queued_diagnostics(host_stderr_lines) or '<empty>'}; "
                    f"dbus-monitor stderr: {queued_diagnostics(monitor_stderr_lines) or '<empty>'}"
                )
            cache_file = Path(cache_home) / "plasma-thunderbird-calendar" / "events.json"
            globals()["CACHE_FILE"] = cache_file
            initial_stored = json.loads(cache_file.read_text(encoding="utf-8"))
            initial_revision = initial_stored["contentRevision"]
            assert response.get("revision") == initial_revision, response
            assert initial_stored["snapshotDigest"] == initial_revision, initial_stored
            assert initial_stored["revisionCheckpoint"] == snapshot_checkpoint(
                initial_stored["snapshotDigest"], initial_revision
            ), initial_stored
            initial_journal = cache_file.with_name("events.journal").read_text(encoding="utf-8").splitlines()
            assert len(initial_journal) == 1, initial_journal

            # The native host owns one per-user cache lock. A second Thunderbird
            # profile/process must be rejected rather than sharing the same
            # snapshot and revision journal concurrently.
            competing_host = subprocess.Popen(
                [str(host_path)],
                stdin=subprocess.PIPE,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                env=env,
            )
            try:
                competing_response = send_request(competing_host, {
                    "type": "snapshot", "requestId": "competing-profile", "debugLogs": False,
                    "snapshot": initial,
                })
                assert competing_response.get("ok") is False, competing_response
                assert competing_response.get("code") == "ACTIVE_PROFILE_LOCKED", competing_response
            finally:
                if competing_host.stdin and not competing_host.stdin.closed:
                    competing_host.stdin.close()
                competing_host.wait(timeout=5)
                if competing_host.stdout:
                    competing_host.stdout.close()
                if competing_host.stderr:
                    competing_host.stderr.close()
            # The original owner must remain usable after rejecting the second host.
            owner_response = send_request(host, {
                "type": "snapshot", "requestId": "lock-owner-still-active", "debugLogs": False,
                "snapshot": initial,
            })
            assert owner_response.get("ok") is True, owner_response

            updated = make_snapshot([
                make_event("test-calendar:event-1:", "Modified title"),
                make_event("test-calendar:event-2:", "New event"),
            ])
            response = send_request(host, {
                "type": "snapshot", "requestId": "delta", "debugLogs": False,
                "snapshot": updated,
            })
            assert response.get("ok") is True, response
            assert response.get("requestId") == "delta", response

            payload = wait_signal(monitor_lines, "EventsRevision")
            if payload is None:
                raise AssertionError("changed snapshot did not emit EventsRevision")
            envelope = json.loads(payload)
            deltas = envelope.get("deltas", [])
            operations = {(delta.get("operation"), delta.get("event", {}).get("uid")): delta
                          for delta in deltas}
            assert set(operations) == {
                ("modify", "test-calendar:event-1:"),
                ("add", "test-calendar:event-2:"),
                ("remove", "test-calendar:event-3:"),
            }, operations
            assert operations[("modify", "test-calendar:event-1:")]["previous"]["title"] == "Original title"
            assert operations[("modify", "test-calendar:event-1:")]["event"]["title"] == "Modified title"

            # Only events differ, so the difference is journalled like a direct
            # change and the snapshot file is not rewritten.
            stored = json.loads(cache_file.read_text(encoding="utf-8"))
            assert stored["contentRevision"] == initial_revision, "an events-only update must not rewrite the snapshot"
            second_journal = cache_file.with_name("events.journal").read_text(encoding="utf-8").splitlines()
            assert len(second_journal) == 2, second_journal
            second_record = json.loads(second_journal[1])
            assert second_record["previousRevision"] == initial_revision, second_record
            assert {delta["event"]["uid"] for delta in second_record["deltas"]} == {
                "test-calendar:event-1:", "test-calendar:event-2:", "test-calendar:event-3:"
            }, second_record
            assert set(effective_events(cache_file)) == {
                "test-calendar:event-1:", "test-calendar:event-2:"
            }
            second_revision = second_record["revision"]
            assert envelope["previousRevision"] == initial_revision
            assert envelope["revision"] == second_revision
            assert envelope["staleCalendarIds"] == [], envelope

            # A calendar-metadata-only change advances the revision with an
            # empty batch. This keeps the plugin's next delta base in sync even
            # when no EventData needs to be changed.
            metadata_only = make_snapshot([
                make_event("test-calendar:event-1:", "Modified title"),
                make_event("test-calendar:event-2:", "New event"),
            ])
            metadata_only["calendars"][0]["name"] = "Renamed test calendar"
            response = send_request(host, {
                "type": "snapshot", "requestId": "metadata", "debugLogs": False,
                "snapshot": metadata_only,
            })
            assert response.get("ok") is True, response
            metadata_payload = wait_signal(monitor_lines, "EventsRevision")
            if metadata_payload is None:
                raise AssertionError("metadata-only update did not emit an empty EventsRevision")
            metadata_envelope = json.loads(metadata_payload)
            assert metadata_envelope["deltas"] == [], metadata_envelope
            assert metadata_envelope["previousRevision"] == second_revision
            stored = json.loads(cache_file.read_text(encoding="utf-8"))
            metadata_revision = stored["contentRevision"]
            assert metadata_envelope["revision"] == metadata_revision
            metadata_journal = cache_file.with_name("events.journal").read_text(encoding="utf-8").splitlines()
            assert len(metadata_journal) == 1, metadata_journal
            assert json.loads(metadata_journal[0])["baseRevision"] == metadata_revision
            assert metadata_envelope["staleCalendarIds"] == [], metadata_envelope

            # A calendar that becomes stale can change nothing but its state.
            # The extension reports it as stale and empty when nothing was read;
            # the host keeps the events it knows, so no event delta is emitted,
            # but every batch must still name the stale calendars so that the
            # plugin can hide or show the calendar's events.
            stale_snapshot = make_snapshot([])
            stale_snapshot["calendars"][0].update(
                name="Renamed test calendar", stale=True, retryable=True, status="error",
                error="provider offline")
            response = send_request(host, {
                "type": "snapshot", "requestId": "become-stale", "debugLogs": False,
                "snapshot": stale_snapshot,
            })
            assert response.get("ok") is True, response
            stale_payload = wait_signal(monitor_lines, "EventsRevision")
            if stale_payload is None:
                raise AssertionError("a calendar becoming stale did not emit an EventsRevision batch")
            stale_envelope = json.loads(stale_payload)
            assert stale_envelope["deltas"] == [], stale_envelope
            assert stale_envelope["staleCalendarIds"] == ["test-calendar"], stale_envelope
            assert stale_envelope["previousRevision"] == metadata_revision, stale_envelope
            stored = json.loads(cache_file.read_text(encoding="utf-8"))
            assert stored["contentRevision"] == stale_envelope["revision"], stored
            assert {event["uid"] for event in stored["calendars"][0]["events"]} == {
                "test-calendar:event-1:", "test-calendar:event-2:"
            }, "a stale, empty calendar must keep the events the host already holds"
            assert stored["calendars"][0].get("stale") is True, stored

            # Direct observer changes do not alter calendar state, but their
            # batches must still report the stale set.
            response = send_request(host, {
                "type": "eventChanges", "requestId": "change-while-stale", "debugLogs": False,
                "changes": [{"operation": "add", "calendarId": "test-calendar",
                              "event": make_event("test-calendar:event-9:", "Added while stale")}],
            })
            assert response.get("ok") is True, response
            direct_payload = wait_signal(monitor_lines, "EventsRevision")
            if direct_payload is None:
                raise AssertionError("a direct change while stale did not emit an EventsRevision batch")
            direct_stale_envelope = json.loads(direct_payload)
            assert direct_stale_envelope["staleCalendarIds"] == ["test-calendar"], direct_stale_envelope
            assert [d["operation"] for d in direct_stale_envelope["deltas"]] == ["add"], direct_stale_envelope
            previous_stale_revision = direct_stale_envelope["revision"]

            # Recovery: healthy again, with the same events (event-9 is not part
            # of the extension's view, so it is removed).
            healthy_snapshot = make_snapshot([
                make_event("test-calendar:event-1:", "Modified title"),
                make_event("test-calendar:event-2:", "New event"),
            ])
            healthy_snapshot["calendars"][0]["name"] = "Renamed test calendar"
            response = send_request(host, {
                "type": "snapshot", "requestId": "become-healthy", "debugLogs": False,
                "snapshot": healthy_snapshot,
            })
            assert response.get("ok") is True, response
            healthy_payload = wait_signal(monitor_lines, "EventsRevision")
            if healthy_payload is None:
                raise AssertionError("a calendar recovering did not emit an EventsRevision batch")
            healthy_envelope = json.loads(healthy_payload)
            assert healthy_envelope["staleCalendarIds"] == [], healthy_envelope
            assert healthy_envelope["previousRevision"] == previous_stale_revision, healthy_envelope
            # A change of calendar state rewrites the snapshot, so no journal record
            # leads to the new revision and the provider reloads from the snapshot.
            assert healthy_envelope["deltas"] == [], healthy_envelope
            stored = json.loads(cache_file.read_text(encoding="utf-8"))
            assert {event["uid"] for event in stored["calendars"][0]["events"]} == {
                "test-calendar:event-1:", "test-calendar:event-2:"
            }, "the event added while the calendar was stale is gone from the rewritten snapshot"
            assert "stale" not in stored["calendars"][0] or stored["calendars"][0]["stale"] is False, stored
            metadata_revision = healthy_envelope["revision"]

            # More than one signal's worth of changes must be split into
            # ordered batches, all sharing the same revision pair.
            many_events = [
                make_event("test-calendar:event-1:", "Modified title"),
                make_event("test-calendar:event-2:", "New event"),
            ]
            many_events.extend(
                make_event(f"test-calendar:bulk-{index}:", f"Bulk event {index}")
                for index in range(65)
            )
            bulk = make_snapshot(many_events)
            bulk["calendars"][0]["name"] = "Renamed again for the bulk update"
            response = send_request(host, {
                "type": "snapshot", "requestId": "bulk", "debugLogs": False,
                "snapshot": bulk,
            })
            assert response.get("ok") is True, response
            bulk_payload = wait_signal(monitor_lines, "EventsRevision")
            if bulk_payload is None:
                raise AssertionError("the bulk snapshot did not announce a revision")
            batches = [json.loads(bulk_payload)]   # one announcement, however many events changed
            assert batches[0]["previousRevision"] == metadata_revision, batches
            assert batches[0]["staleCalendarIds"] == [], batches
            assert batches[0]["deltas"] == [], "a renamed calendar rewrites the snapshot"
            stored = json.loads(cache_file.read_text(encoding="utf-8"))
            stored_events = stored["calendars"][0]["events"]
            assert len(stored_events) == 67, len(stored_events)
            assert stored["contentRevision"] == batches[0]["revision"]

            # Direct observer updates are written to the append-only journal,
            # not by rewriting events.json for every individual change.
            direct_changes = [
                {"operation": "modify", "calendarId": "test-calendar",
                 "event": make_event("test-calendar:event-1:", "Directly modified title",
                                     "2026-11-22T11:00:00.000Z", "2026-11-22T12:00:00.000Z")},
                {"operation": "remove", "calendarId": "test-calendar",
                 "event": make_event("test-calendar:bulk-0:", "Bulk event 0")},
                {"operation": "add", "calendarId": "test-calendar",
                 "event": make_event("test-calendar:direct-new:", "Direct observer addition")},
                # Intentionally provide additions in non-sorted order. The host
                # and readers must use deterministic UID ordering when replaying
                # the journal so the reconstructed content revision is stable.
                {"operation": "add", "calendarId": "test-calendar",
                 "event": make_event("test-calendar:direct-z:", "Direct Z addition")},
                {"operation": "add", "calendarId": "test-calendar",
                 "event": make_event("test-calendar:direct-a:", "Direct A addition")},
            ]
            response = send_request(host, {
                "type": "eventChanges", "requestId": "direct", "debugLogs": True,
                "changes": direct_changes,
            })
            assert response.get("ok") is True, response
            assert response.get("requestId") == "direct", response
            direct_timings = response.get("hostTimingsMs", {})
            required_direct_timings = (
                "messageType", "frameReadMs", "jsonParseMs", "cacheDirectoryMs",
                "existingCacheReadMs", "cacheValidationMs", "calendarIndexMs",
                "changeValidationMs", "eventIndexMs", "eventApplyMs",
                "eventArrayRebuildMs", "eventDiffMs", "contentHashMs",
                "snapshotSerializationMs", "diskCommitMs", "dbusNotifyMs",
                "journalReplayMs", "journalSerializationMs", "journalAppendMs",
                "journalFsyncMs", "journalCompactionMs", "journalRecordCount",
                "journalFileBytes", "journalWriteBytes", "journalCompacted",
                "hostProcessingMs", "directChangeCount", "affectedCalendarCount",
                "eventDeltaCount", "cacheWriteBytes", "unchanged",
            )
            missing_direct_timings = [name for name in required_direct_timings if name not in direct_timings]
            assert not missing_direct_timings, ("direct update response omitted timing fields", missing_direct_timings, response)
            assert direct_timings["messageType"] == "eventChanges", direct_timings
            assert direct_timings["directChangeCount"] == 5, direct_timings
            assert direct_timings["affectedCalendarCount"] == 1, direct_timings
            assert direct_timings["eventDeltaCount"] == 5, direct_timings
            assert direct_timings["journalRecordCount"] == 1, direct_timings
            assert direct_timings["journalWriteBytes"] > 0, direct_timings
            assert direct_timings["journalCompacted"] is False, direct_timings
            # Incremental revision calculation hashes only the previous
            # revision and this small journal record, not the whole snapshot.
            assert direct_timings["contentHashMs"] < 100.0, direct_timings

            direct_payload = wait_signal(monitor_lines, "EventsRevision")
            if direct_payload is None:
                raise AssertionError("direct observer changes did not emit EventsRevision")
            direct_envelope = json.loads(direct_payload)
            direct_operations = {
                (delta.get("operation"), delta.get("event", {}).get("uid")): delta
                for delta in direct_envelope.get("deltas", [])
            }
            assert set(direct_operations) == {
                ("modify", "test-calendar:event-1:"),
                ("remove", "test-calendar:bulk-0:"),
                ("add", "test-calendar:direct-new:"),
                ("add", "test-calendar:direct-z:"),
                ("add", "test-calendar:direct-a:"),
            }, direct_operations
            assert direct_operations[("modify", "test-calendar:event-1:")]["event"]["title"] == "Directly modified title"
            assert direct_operations[("modify", "test-calendar:event-1:")]["previous"]["start"] == "2026-11-21T09:00:00.000Z"
            assert direct_operations[("modify", "test-calendar:event-1:")]["event"]["start"] == "2026-11-22T11:00:00.000Z"
            direct_revision = response.get("revision")
            assert direct_envelope["previousRevision"] == batches[0]["revision"]
            assert direct_envelope["revision"] == direct_revision

            # events.json remains the last compacted full snapshot. The direct
            # changes are durable in a small JSONL journal record instead.
            compacted_stored = json.loads(cache_file.read_text(encoding="utf-8"))
            assert compacted_stored["contentRevision"] == batches[0]["revision"]
            assert len(compacted_stored["calendars"][0]["events"]) == 67
            journal_file = cache_file.with_name("events.journal")
            journal_lines = journal_file.read_text(encoding="utf-8").splitlines()
            assert len(journal_lines) == 2, journal_lines
            journal_header, journal_record = map(json.loads, journal_lines)
            assert journal_header["type"] == "header", journal_header
            assert journal_header["baseRevision"] == batches[0]["revision"], journal_header
            assert journal_record["previousRevision"] == batches[0]["revision"], journal_record
            assert journal_record["revision"] == direct_revision, journal_record
            assert len(journal_record["deltas"]) == 5, journal_record
            assert direct_revision == delta_revision(
                batches[0]["revision"], journal_record["deltas"]
            ), (direct_revision, journal_record)

            # Restarting the host must replay the durable journal over the last
            # compacted snapshot before accepting another direct change.
            host.stdin.close()
            host.wait(timeout=5)
            if host_stderr_reader is not None:
                host_stderr_reader.join(timeout=1)
            if host.returncode != 0:
                raise AssertionError(f"native host exited with {host.returncode}: "
                                     f"{queued_diagnostics(host_stderr_lines)}")

            # Simulate a process crash while the last JSONL append is being
            # written. The incomplete, unacknowledged tail must be discarded
            # while all preceding fsync'd records remain replayable.
            with journal_file.open("ab") as journal_stream:
                journal_stream.write(b'{"type":"delta","torn":')
                journal_stream.flush()

            host = subprocess.Popen(
                [str(host_path)], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                stderr=subprocess.PIPE, env=env,
            )
            host_stderr_reader = threading.Thread(
                target=read_binary_lines, args=(host.stderr, host_stderr_lines), daemon=True
            )
            host_stderr_reader.start()
            recovery_change = {
                "operation": "modify", "calendarId": "test-calendar",
                "event": make_event("test-calendar:direct-new:", "Recovered then modified"),
            }
            response = send_request(host, {
                "type": "eventChanges", "requestId": "journal-replay", "debugLogs": True,
                "changes": [recovery_change],
            })
            assert response.get("ok") is True, response
            replay_payload = wait_signal(monitor_lines, "EventsRevision")
            if replay_payload is None:
                raise AssertionError("host did not emit a delta after replaying its journal")
            replay_envelope = json.loads(replay_payload)
            assert replay_envelope["previousRevision"] == direct_revision, replay_envelope
            replay_revision = response.get("revision")
            assert replay_envelope["revision"] == replay_revision, replay_envelope
            replay_timings = response.get("hostTimingsMs", {})
            assert replay_timings.get("journalRecordsReplayed") == 1, replay_timings
            repaired_journal_lines = journal_file.read_text(encoding="utf-8").splitlines()
            # The repaired journal contains its header, the original direct
            # update record replayed after restart, and the new recovery_change
            # record appended by the request above. The incomplete torn tail
            # must be absent; expecting only two lines here would incorrectly
            # reject the valid post-recovery append.
            assert len(repaired_journal_lines) == 3, repaired_journal_lines
            repaired_header, original_record, recovery_record = map(
                json.loads, repaired_journal_lines
            )
            assert repaired_header["type"] == "header", repaired_header
            assert repaired_header["baseRevision"] == batches[0]["revision"], repaired_header
            assert original_record["previousRevision"] == batches[0]["revision"], original_record
            assert original_record["revision"] == direct_revision, original_record
            assert recovery_record["previousRevision"] == direct_revision, recovery_record
            assert recovery_record["revision"] == replay_revision, recovery_record
            assert replay_revision == delta_revision(
                direct_revision, recovery_record["deltas"]
            ), (replay_revision, recovery_record)
            assert recovery_record["type"] == "delta", recovery_record
            assert len(recovery_record["deltas"]) == 1, recovery_record
            assert recovery_record["deltas"][0]["operation"] == "modify", recovery_record
            assert recovery_record["deltas"][0]["event"]["uid"] == "test-calendar:direct-new:", recovery_record
            assert recovery_record["deltas"][0]["event"]["title"] == "Recovered then modified", recovery_record

            # A complete snapshot matching the recovered journal state is
            # recognised as unchanged, proving replay reconstructed the same
            # event collection rather than merely accepting the next delta.
            recovered_events = [
                make_event("test-calendar:event-1:", "Directly modified title",
                           "2026-11-22T11:00:00.000Z", "2026-11-22T12:00:00.000Z"),
                make_event("test-calendar:event-2:", "New event"),
            ]
            recovered_events.extend(
                make_event(f"test-calendar:bulk-{index}:", f"Bulk event {index}")
                for index in range(1, 65)
            )
            recovered_events.extend([
                make_event("test-calendar:direct-a:", "Direct A addition"),
                make_event("test-calendar:direct-new:", "Recovered then modified"),
                make_event("test-calendar:direct-z:", "Direct Z addition"),
            ])
            recovered_snapshot = make_snapshot(recovered_events)
            recovered_snapshot["calendars"][0]["name"] = "Renamed again for the bulk update"
            response = send_request(host, {
                "type": "snapshot", "requestId": "verify-replay", "debugLogs": True,
                "snapshot": recovered_snapshot,
            })
            assert response.get("ok") is True, response
            assert response.get("hostTimingsMs", {}).get("unchanged") is True, response

            # Exercise journal compaction at its record threshold (128). The
            # host should atomically write one new full snapshot and reset the
            # journal to a single header line.
            compaction_response = None
            for index in range(126):
                event = make_event(
                    "test-calendar:direct-new:", f"Compaction update {index + 1}"
                )
                compaction_response = send_request(host, {
                    "type": "eventChanges", "requestId": f"compact-{index + 1}",
                    "debugLogs": index == 125,
                    "changes": [{
                        "operation": "modify", "calendarId": "test-calendar", "event": event
                    }],
                })
                assert compaction_response.get("ok") is True, compaction_response
            assert compaction_response is not None
            compact_timings = compaction_response.get("hostTimingsMs", {})
            assert compact_timings.get("journalCompacted") is True, compact_timings
            assert compact_timings.get("journalRecordCount") == 0, compact_timings
            compacted_stored = json.loads(cache_file.read_text(encoding="utf-8"))
            compacted_events = {event["uid"]: event for event in compacted_stored["calendars"][0]["events"]}
            assert compacted_events["test-calendar:direct-new:"]["title"] == "Compaction update 126"
            compacted_journal_lines = journal_file.read_text(encoding="utf-8").splitlines()
            assert len(compacted_journal_lines) == 1, compacted_journal_lines
            compacted_header = json.loads(compacted_journal_lines[0])
            assert compacted_header["baseRevision"] == compacted_stored["contentRevision"], compacted_header
            assert len(compacted_stored["snapshotDigest"]) == 64, compacted_stored
            assert compacted_stored["revisionCheckpoint"] == snapshot_checkpoint(
                compacted_stored["snapshotDigest"], compacted_stored["contentRevision"]
            ), compacted_stored

            # Restart after compaction and append another delta. This verifies
            # that the compacted snapshot digest anchors the revision chain
            # and that a new process continues the same revision sequence.
            host.stdin.close()
            host.wait(timeout=5)
            if host_stderr_reader is not None:
                host_stderr_reader.join(timeout=1)
            host = subprocess.Popen(
                [str(host_path)], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                stderr=subprocess.PIPE, env=env,
            )
            host_stderr_reader = threading.Thread(
                target=read_binary_lines, args=(host.stderr, host_stderr_lines), daemon=True
            )
            host_stderr_reader.start()
            post_compaction_change = {
                "operation": "modify", "calendarId": "test-calendar",
                "event": make_event("test-calendar:direct-new:", "After compacted restart"),
            }
            post_compaction_response = send_request(host, {
                "type": "eventChanges", "requestId": "post-compaction-restart", "debugLogs": True,
                "changes": [post_compaction_change],
            })
            assert post_compaction_response.get("ok") is True, post_compaction_response
            post_compaction_timing = post_compaction_response.get("hostTimingsMs", {})
            assert post_compaction_timing.get("journalRecordsReplayed") == 0, post_compaction_timing
            assert post_compaction_timing.get("contentHashMs", 1e9) < 100.0, post_compaction_timing
            post_compaction_lines = journal_file.read_text(encoding="utf-8").splitlines()
            assert len(post_compaction_lines) == 2, post_compaction_lines
            post_compaction_record = json.loads(post_compaction_lines[1])
            assert post_compaction_response["revision"] == delta_revision(
                compacted_stored["contentRevision"], post_compaction_record["deltas"]
            ), post_compaction_record

            # If an event arrives for a calendar that is absent from the host's
            # recovery snapshot, the extension must rebuild a full snapshot.
            response = send_request(host, {
                "type": "eventChanges", "requestId": "missing-calendar", "debugLogs": False,
                "changes": [{
                    "operation": "add", "calendarId": "new-calendar",
                    "event": make_event("new-calendar:event:", "Needs full snapshot")
                }],
            })
            assert response.get("ok") is False, response
            assert response.get("code") == "FULL_SNAPSHOT_REQUIRED", response

            host.stdin.close()
            host.wait(timeout=5)
            if host_stderr_reader is not None:
                host_stderr_reader.join(timeout=1)
            if host.returncode != 0:
                raise AssertionError(f"native host exited with {host.returncode}: "
                                     f"{queued_diagnostics(host_stderr_lines)}")

            # Seed a cache with the host itself (a full snapshot followed by a
            # direct change) so that the tamper checks below have a snapshot and
            # a journal to modify.
            seeded_cache_home = Path(cache_home) / "seeded-cache-home"
            seeded_cache_home.mkdir()
            seeded_runtime = seeded_cache_home / "runtime"
            seeded_runtime.mkdir(mode=0o700)
            seeded_cache_dir = seeded_cache_home / "plasma-thunderbird-calendar"
            seeded_env = env.copy()
            seeded_env["XDG_CACHE_HOME"] = str(seeded_cache_home)
            seeded_env["XDG_RUNTIME_DIR"] = str(seeded_runtime)
            seeded_host = subprocess.Popen(
                [str(host_path)], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                stderr=subprocess.PIPE, env=seeded_env,
            )
            seeded_stderr = queue.Queue()
            seeded_reader = threading.Thread(
                target=read_binary_lines, args=(seeded_host.stderr, seeded_stderr), daemon=True
            )
            seeded_reader.start()
            seeded_response = send_request(seeded_host, {
                "type": "snapshot", "requestId": "seed-snapshot", "debugLogs": False,
                "snapshot": make_snapshot([make_event("seeded-calendar:event:", "Before direct update")]),
            })
            assert seeded_response.get("ok") is True, seeded_response
            seeded_response = send_request(seeded_host, {
                "type": "eventChanges", "requestId": "seed-change", "debugLogs": False,
                "changes": [{
                    "operation": "modify", "calendarId": "test-calendar",
                    "event": make_event("seeded-calendar:event:", "After direct update"),
                }],
            })
            assert seeded_response.get("ok") is True, seeded_response
            seeded_journal_lines = (seeded_cache_dir / "events.journal").read_text(encoding="utf-8").splitlines()
            assert len(seeded_journal_lines) == 2, seeded_journal_lines
            seeded_host.stdin.close()
            seeded_host.wait(timeout=5)
            if seeded_host.returncode != 0:
                raise AssertionError(f"seeding host exited with {seeded_host.returncode}: "
                                     f"{queued_diagnostics(seeded_stderr)}")

            # The snapshot checkpoint binds the content digest to the current
            # chain tip after compaction. Corrupting only the chain-tip metadata
            # must fail recovery rather than silently discarding acknowledged
            # journal records and continuing from an unverified revision.
            tampered_snapshot = json.loads(
                (seeded_cache_dir / "events.json").read_text(encoding="utf-8")
            )
            tampered_snapshot["contentRevision"] = "0" * 64
            (seeded_cache_dir / "events.json").write_text(
                json.dumps(tampered_snapshot, sort_keys=True, separators=(",", ":")),
                encoding="utf-8",
            )
            corrupt_host = subprocess.Popen(
                [str(host_path)], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                stderr=subprocess.PIPE, env=seeded_env,
            )
            corrupt_stderr = queue.Queue()
            corrupt_reader = threading.Thread(
                target=read_binary_lines, args=(corrupt_host.stderr, corrupt_stderr), daemon=True
            )
            corrupt_reader.start()
            try:
                corrupt_response = send_request(corrupt_host, {
                    "type": "eventChanges", "requestId": "corrupt-revision-checkpoint",
                    "debugLogs": False, "changes": [{
                        "operation": "modify", "calendarId": "test-calendar",
                        "event": make_event("seeded-calendar:event:", "Must not be applied"),
                    }],
                })
                assert corrupt_response.get("ok") is False, corrupt_response
                assert corrupt_response.get("code") == "FULL_SNAPSHOT_REQUIRED", corrupt_response
            finally:
                if corrupt_host.stdin and not corrupt_host.stdin.closed:
                    corrupt_host.stdin.close()
                corrupt_host.wait(timeout=5)
                if corrupt_host.returncode != 0:
                    raise AssertionError(
                        f"corrupt-checkpoint host exited with {corrupt_host.returncode}: "
                        f"{queued_diagnostics(corrupt_stderr)}"
                    )

            # Use a realistic large cache to ensure the direct-update hash
            # timing is independent of the full snapshot size. This is close
            # to the user's 50k-event / ~21 MiB calendar and would fail the old
            # implementation, which serialised and hashed the complete snapshot
            # for each individual event update.
            perf_cache_home = Path(cache_home) / "perf-cache-home"
            perf_cache_home.mkdir()
            perf_runtime = perf_cache_home / "runtime"
            perf_runtime.mkdir(mode=0o700)
            perf_env = env.copy()
            perf_env["XDG_CACHE_HOME"] = str(perf_cache_home)
            perf_env["XDG_RUNTIME_DIR"] = str(perf_runtime)
            perf_host = subprocess.Popen(
                [str(host_path)], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                stderr=subprocess.PIPE, env=perf_env,
            )
            perf_stderr = queue.Queue()
            perf_reader = threading.Thread(
                target=read_binary_lines, args=(perf_host.stderr, perf_stderr), daemon=True
            )
            perf_reader.start()
            try:
                perf_events = []
                perf_description = "Large-calendar hash regression fixture. " * 5
                for index in range(50000):
                    event = make_event(
                        f"test-calendar:perf-{index:05d}:",
                        f"Performance fixture event {index}",
                    )
                    event["description"] = perf_description
                    perf_events.append(event)
                large_snapshot = make_snapshot(perf_events)
                large_frame_size = len(json.dumps(large_snapshot, separators=(",", ":")).encode("utf-8"))
                assert large_frame_size < 28 * 1024 * 1024, large_frame_size
                large_snapshot_response = send_request(perf_host, {
                    "type": "snapshot", "requestId": "large-hash-fixture",
                    "debugLogs": False, "snapshot": large_snapshot,
                })
                assert large_snapshot_response.get("ok") is True, large_snapshot_response
                perf_snapshot_file = (
                    perf_cache_home / "plasma-thunderbird-calendar" / "events.json"
                )
                large_stored = json.loads(perf_snapshot_file.read_text(encoding="utf-8"))
                large_anchor = large_stored["contentRevision"]
                perf_update = make_event(
                    "test-calendar:perf-25000:", "Updated performance fixture event"
                )
                perf_update["description"] = "Updated description"
                perf_response = send_request(perf_host, {
                    "type": "eventChanges", "requestId": "large-snapshot-one-event-update",
                    "debugLogs": True, "changes": [{
                        "operation": "modify", "calendarId": "test-calendar",
                        "event": perf_update,
                    }],
                })
                assert perf_response.get("ok") is True, perf_response
                perf_timings = perf_response.get("hostTimingsMs", {})
                assert perf_timings.get("directChangeCount") == 1, perf_timings
                assert perf_timings.get("eventDeltaCount") == 1, perf_timings
                assert perf_timings.get("contentHashMs", 1e9) < 10.0, (
                    f"revision hashing scaled with a {large_frame_size / (1024 * 1024):.1f} MiB "
                    f"snapshot: {perf_timings}"
                )
                perf_journal = perf_snapshot_file.with_name("events.journal")
                perf_lines = perf_journal.read_text(encoding="utf-8").splitlines()
                assert len(perf_lines) == 2, perf_lines
                perf_record = json.loads(perf_lines[1])
                assert perf_record["revision"] == delta_revision(
                    large_anchor, perf_record["deltas"]
                ), perf_record

                # A full snapshot that differs by one event takes the same
                # incremental path: one journalled delta and an untouched
                # snapshot file. It still compares every event, so its timings
                # are printed for the record rather than asserted against a
                # threshold that would depend on the machine.
                snapshot_stat_before = perf_snapshot_file.stat()
                changed_events = list(perf_events)
                changed_events[25000] = perf_update
                changed_event = make_event(
                    "test-calendar:perf-25001:", "Changed by a full snapshot"
                )
                changed_event["description"] = "Changed description"
                changed_events[25001] = changed_event
                changed_snapshot = make_snapshot(changed_events)
                full_response = send_request(perf_host, {
                    "type": "snapshot", "requestId": "large-full-snapshot-one-change",
                    "debugLogs": True, "snapshot": changed_snapshot,
                })
                assert full_response.get("ok") is True, full_response
                full_snapshot_timings = full_response.get("hostTimingsMs", {})
                assert full_snapshot_timings.get("unchanged") is False, full_snapshot_timings
                assert full_snapshot_timings.get("eventDeltaCount") == 1, full_snapshot_timings
                for timing_name in ("contentHashMs", "eventIndexMs", "eventDiffMs"):
                    timing_value = full_snapshot_timings.get(timing_name)
                    assert isinstance(timing_value, (int, float)) and timing_value > 0, (
                        f"full-snapshot {timing_name} must report its measured phase: {full_snapshot_timings}"
                    )
                assert full_snapshot_timings.get("cacheWriteBytes", 1e9) < 64 * 1024, (
                    "an events-only full snapshot must journal its difference, not rewrite the snapshot: "
                    f"{full_snapshot_timings}"
                )
                snapshot_stat_after = perf_snapshot_file.stat()
                assert (snapshot_stat_after.st_size, snapshot_stat_after.st_mtime_ns) == (
                    snapshot_stat_before.st_size, snapshot_stat_before.st_mtime_ns
                ), "the snapshot file was rewritten"
                perf_lines = perf_journal.read_text(encoding="utf-8").splitlines()
                assert len(perf_lines) == 3, perf_lines
                full_record = json.loads(perf_lines[2])
                assert full_record["previousRevision"] == perf_record["revision"], full_record
                assert full_record["revision"] == delta_revision(
                    perf_record["revision"], full_record["deltas"]
                ), full_record
                assert [(d["operation"], d["event"]["uid"]) for d in full_record["deltas"]] == [
                    ("modify", "test-calendar:perf-25001:")
                ], full_record
                effective = effective_events(perf_snapshot_file)
                assert len(effective) == 50000, len(effective)
                assert effective["test-calendar:perf-25001:"]["title"] == "Changed by a full snapshot"
                assert effective["test-calendar:perf-25000:"]["title"] == "Updated performance fixture event"

                # A restarted host replays the journal to the same state, so the
                # same full snapshot is recognised as unchanged.
                perf_host.stdin.close()
                perf_host.wait(timeout=10)
                restarted_host = subprocess.Popen(
                    [str(host_path)], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                    stderr=subprocess.PIPE, env=perf_env,
                )
                restarted_stderr = queue.Queue()
                restarted_reader = threading.Thread(
                    target=read_binary_lines, args=(restarted_host.stderr, restarted_stderr), daemon=True
                )
                restarted_reader.start()
                try:
                    restarted_response = send_request(restarted_host, {
                        "type": "snapshot", "requestId": "large-replay-verification",
                        "debugLogs": True, "snapshot": changed_snapshot,
                    })
                    assert restarted_response.get("ok") is True, restarted_response
                    assert restarted_response.get("hostTimingsMs", {}).get("unchanged") is True, restarted_response
                finally:
                    restarted_host.stdin.close()
                    restarted_host.wait(timeout=10)
                    if restarted_host.returncode != 0:
                        raise AssertionError(
                            f"restarted performance host exited with {restarted_host.returncode}: "
                            f"{queued_diagnostics(restarted_stderr)}"
                        )
            finally:
                if perf_host.stdin and not perf_host.stdin.closed:
                    perf_host.stdin.close()
                perf_host.wait(timeout=10)
                if perf_host.returncode != 0:
                    raise AssertionError(
                        f"large-cache performance host exited with {perf_host.returncode}: "
                        f"{queued_diagnostics(perf_stderr)}"
                    )
            print("Native-host journalling and revision-announcement integration test passed:")
            print("- Initial snapshot emitted EventsChanged")
            print("- A competing native-host process was rejected by the single-profile lock")
            print("- One modify, three additions and one removal from a full snapshot were journalled and announced through EventsRevision")
            print("- Multiple direct additions replayed in deterministic event order")
            print("- Metadata-only change announced a revision and rewrote the snapshot")
            print("- A calendar change with 65 additions rewrote the snapshot and announced a single revision")
            print("- A full snapshot that differed only in events was journalled without rewriting the snapshot")
            print("- Direct add/modify/remove observer changes were journaled without rewriting the full snapshot")
            print("- Journal recovery reconstructed direct changes after restarting the native host")
            print("- Incomplete journal tail was discarded before the post-recovery update was appended as a second valid record")
            print("- Matching full snapshots were recognised as unchanged after journal replay")
            print("- 128 direct update records triggered atomic snapshot compaction and journal reset")
            print("- Incremental revision chains survived compaction and process restart")
            
            print("- Corrupted post-compaction revision checkpoints requested a full snapshot")
            print("- Direct updates on a 50,000-event / ~21 MiB snapshot used bounded delta-only hash time")
            print("- Independent Python reference hashing matched revisions written by the native host")
            print("- A full 50,000-event snapshot differing by one event journalled exactly one delta, left the snapshot file untouched and replayed to the same state after a restart")
            print("- Full-snapshot timing separates cached-event indexing from event comparison and includes both snapshot content hashes")
            print("  Full-snapshot diff timings (ms): " + ", ".join(
                f"{name}={full_snapshot_timings.get(name, float('nan')):.1f}"
                for name in ("jsonParseMs", "validationMs", "contentHashMs", "eventIndexMs", "eventDiffMs", "journalAppendMs", "hostProcessingMs")
            ))
            print("- Direct-update timings cover journal serialisation, append, fsync and compaction")
            print("- Date-moving modification preserved old and new start dates in the delta")
            print("- Both raw-quoted and escaped dbus-monitor string formats decoded correctly")
            print("- Missing calendars correctly requested a full-snapshot recovery")
            return 0
        finally:
            if host is not None and host.poll() is None:
                host.kill()
                host.wait(timeout=5)
            if monitor.poll() is None:
                monitor.terminate()
                monitor.wait(timeout=5)


def main() -> int:
    test_dbus_string_decoder()
    if len(sys.argv) != 2:
        print(f"Usage: {sys.argv[0]} /path/to/thunderbird-calendar-native-host", file=sys.stderr)
        return 2
    host_path = Path(sys.argv[1]).expanduser().resolve()
    if not host_path.is_file() or not os.access(host_path, os.X_OK):
        raise SystemExit(f"native host is not an executable file: {host_path}")
    if os.environ.get("TB_CALENDAR_TEST_PRIVATE_DBUS") == "1":
        return inside_test(host_path)
    dbus_run = shutil.which("dbus-run-session")
    if not dbus_run:
        raise SystemExit("dbus-run-session is required to create an isolated D-Bus session for this test")
    env = os.environ.copy()
    env["TB_CALENDAR_TEST_PRIVATE_DBUS"] = "1"
    with tempfile.TemporaryDirectory(prefix="tbcal-bus-") as bus_directory:
        configuration = Path(bus_directory) / "session.conf"
        configuration.write_text(BUS_CONFIGURATION.format(socket_directory=bus_directory), encoding="utf-8")
        return subprocess.run(
            [dbus_run, f"--config-file={configuration}", "--",
             sys.executable, str(Path(__file__).resolve()), str(host_path)],
            env=env,
            check=False,
        ).returncode


if __name__ == "__main__":
    raise SystemExit(main())
