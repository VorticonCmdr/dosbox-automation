"""Contract tests for the dosbox-automation webserver API.

Every endpoint is exercised against a live headless DOSBox instance.
These tests define the API contract — any failure after a rebase
indicates cherry-pick damage.
"""

import base64
import json
import re
import socket
import struct
import subprocess
import threading
import time
from io import BytesIO
from urllib.parse import urlsplit

import pytest
from PIL import Image


# ---------------------------------------------------------------------------
# Status & info endpoints
# ---------------------------------------------------------------------------

def test_dosbox_is_running(dosbox):
    r = dosbox.status()
    assert r.status_code == 200
    data = r.json()
    assert data["running"] is True


def test_status_shape(dosbox):
    r = dosbox.status()
    assert r.status_code == 200
    data = r.json()
    assert "running" in data
    assert "shutdown_requested" in data
    assert "is_booted" in data
    assert "program" in data
    assert "canonical_name" in data
    assert "is_shell" in data
    assert data["shutdown_requested"] is False
    assert data["is_shell"] is True


def test_program_state_at_shell(dosbox):
    r = dosbox.program_state()
    assert r.status_code == 200
    data = r.json()
    assert "segment_name" in data
    assert "canonical_name" in data
    assert "is_shell" in data
    assert "is_booted" in data
    assert data["is_shell"] is True


def test_dosbox_info(dosbox):
    r = dosbox.dosbox_info()
    assert r.status_code == 200
    data = r.json()
    assert "version" in data
    assert len(data["version"]) > 0
    assert "configHome" not in data
    assert "configWebserver" not in data


def test_dosbox_info_reports_instance_identity(dosbox):
    # aug-3.6: lets a client tell a stale token on the same process
    # apart from a genuine restart (a different process behind the
    # same URL).
    r = dosbox.dosbox_info()
    assert r.status_code == 200
    data = r.json()
    assert len(data["instance_id"]) == 32
    int(data["instance_id"], 16)  # 128 bits of hex, not a label
    assert data["pid"] > 0
    assert data["started_at_unix"] > 0
    assert data["uptime_ms"] >= 0


def test_dosbox_info_instance_id_is_stable_across_calls(dosbox):
    first = dosbox.dosbox_info().json()
    second = dosbox.dosbox_info().json()
    assert first["instance_id"] == second["instance_id"]
    assert first["pid"] == second["pid"]
    assert first["started_at_unix"] == second["started_at_unix"]
    assert second["uptime_ms"] >= first["uptime_ms"]


def test_dosbox_info_reports_features(dosbox):
    r = dosbox.dosbox_info()
    assert r.status_code == 200
    data = r.json()
    assert "features" in data
    features = data["features"]
    for key in ("memory", "input", "cpu_registers", "port_io", "freeze"):
        assert features.get(key) is True, f"{key} should be true"
    assert features["cpu_control"] is True
    # "debugger" is the one feature that depends on how this binary was
    # built (C_DEBUGGER), so it can't be hardcoded - this repo's own
    # build-debugger/ tree (used by 4.4's CI matrix) builds with it on,
    # which would fail a hardcoded False here. capabilities.debugger.
    # limits.built already reports the same C_DEBUGGER value the engine
    # computed features["debugger"] from (capabilities.cpp), so this
    # checks the two agree instead of assuming a value.
    assert features["debugger"] == data["capabilities"]["debugger"]["limits"]["built"]


# ---------------------------------------------------------------------------
# CPU & DOS internals
# ---------------------------------------------------------------------------

def test_cpu_state(dosbox):
    r = dosbox.cpu_state()
    assert r.status_code == 200
    data = r.json()
    regs = data["registers"]
    for name in ("eax", "ebx", "ecx", "edx", "esi", "edi", "esp", "ebp",
                 "eip", "flags", "cs", "ds", "es", "ss", "fs", "gs"):
        assert name in regs, f"Missing register: {name}"
        assert isinstance(regs[name], int)


def test_dos_internals(dosbox):
    r = dosbox.dos_internals()
    assert r.status_code == 200
    data = r.json()
    assert "listOfLists" in data
    assert "dosSwappableArea" in data
    assert "firstShell" in data
    assert data["listOfLists"] > 0
    assert data["dosSwappableArea"] > 0
    assert data["firstShell"] > 0


# ---------------------------------------------------------------------------
# Input injection — valid inputs
# ---------------------------------------------------------------------------

def test_input_keypress(dosbox):
    r = dosbox.press_key("KBD_a")
    assert r.status_code == 200
    data = r.json()
    assert data["status"] == "ok"
    assert data["events_scheduled"] == 1


def test_input_empty_events(dosbox):
    r = dosbox.input_sequence([])
    assert r.status_code == 200
    assert r.json()["events_scheduled"] == 0


def test_input_mouse_move(dosbox):
    r = dosbox.input_sequence([{
        "type": "mouse_move", "x_rel": 5.0, "y_rel": -3.0,
    }])
    assert r.status_code == 200
    assert r.json()["status"] == "ok"


def test_input_mouse_button(dosbox):
    r = dosbox.input_sequence([{
        "type": "mouse_button", "button": "left", "pressed": True,
    }])
    assert r.status_code == 200


def test_input_mouse_wheel(dosbox):
    r = dosbox.input_sequence([{
        "type": "mouse_wheel", "delta": 1.0,
    }])
    assert r.status_code == 200


def test_input_timed_events(dosbox):
    r = dosbox.input_sequence([
        {"t": 0, "type": "key", "key": "KBD_h", "pressed": True},
        {"t": 50, "type": "key", "key": "KBD_h", "pressed": False},
        {"t": 100, "type": "key", "key": "KBD_i", "pressed": True},
        {"t": 150, "type": "key", "key": "KBD_i", "pressed": False},
    ])
    assert r.status_code == 200
    assert r.json()["events_scheduled"] == 4


def test_input_delay_ms_relative_timing(dosbox):
    # delay_ms is the hand-written form: wait relative to the previous
    # event instead of an absolute timeline position. A 409 means an
    # earlier test's timed chain is still draining; that is the
    # documented busy contract, so retry briefly.
    events = [
        {"type": "mouse_move", "x_rel": -4000, "y_rel": -4000},
        {"type": "mouse_move", "x_rel": 160, "y_rel": 105, "delay_ms": 100},
        {"type": "mouse_button", "button": "left", "pressed": True,
         "delay_ms": 100},
        {"type": "mouse_button", "button": "left", "pressed": False,
         "delay_ms": 50},
    ]
    deadline = time.monotonic() + 5.0
    while True:
        r = dosbox.input_sequence(events)
        if r.status_code != 409 or time.monotonic() > deadline:
            break
        time.sleep(0.1)
    assert r.status_code == 200
    assert r.json()["events_scheduled"] == 4


def test_input_mouse_move_x_abs_warps_and_ignores_x_rel(dosbox):
    # x_abs/y_abs on a mouse_move event warp the DOS driver's cursor
    # directly (item 2.14); x_rel/y_rel on the same event are ignored
    # once both are given. Multiples of 8 sidestep the driver's own
    # position granularity masking so the landed position is exact.
    #
    # Same busy-retry as test_input_delay_ms_relative_timing just above:
    # that test's own delay_ms chain can still be draining on this shared
    # instance when this test starts, and a 409 means exactly that.
    events = [{
        "type": "mouse_move",
        "x_rel": 2000.0, "y_rel": 2000.0, "x_abs": 96, "y_abs": 48,
    }]
    deadline = time.monotonic() + 5.0
    while True:
        r = dosbox.input_sequence(events)
        if r.status_code != 409 or time.monotonic() > deadline:
            break
        time.sleep(0.1)
    assert r.status_code == 200
    wait_replay_finished(dosbox)
    pos = _wait_mouse_position(dosbox, lambda p: (p["x"], p["y"]) == (96, 48))
    # The shell's built-in mouse driver is up on this instance; without
    # it there would be no position to check and the test would say nothing.
    assert pos["driver_started"] is True
    assert pos["x"] == 96
    assert pos["y"] == 48


# ---------------------------------------------------------------------------
# Input injection — validation errors
# ---------------------------------------------------------------------------

def test_input_missing_events_key(dosbox):
    r = dosbox.input_sequence_raw(json.dumps({"wrong": []}))
    assert r.status_code == 400
    assert "events" in r.json()["error"].lower()


def test_input_events_not_array(dosbox):
    r = dosbox.input_sequence_raw(json.dumps({"events": "not-array"}))
    assert r.status_code == 400


def test_input_unknown_key(dosbox):
    r = dosbox.input_sequence([{"type": "key", "key": "KBD_NONEXISTENT"}])
    assert r.status_code == 400
    assert "KBD_NONEXISTENT" in r.json()["error"]


def test_input_unknown_event_type(dosbox):
    r = dosbox.input_sequence([{"type": "teleport"}])
    assert r.status_code == 400
    assert "teleport" in r.json()["error"]


def test_input_unknown_button(dosbox):
    r = dosbox.input_sequence([{"type": "mouse_button", "button": "extra"}])
    assert r.status_code == 400
    assert "extra" in r.json()["error"]


def test_input_unknown_field_rejected(dosbox):
    # 'x'/'y' instead of 'x_rel'/'y_rel' must fail loudly, not inject
    # silent zero-motion events (found on the first MCP field test)
    r = dosbox.input_sequence([{"type": "mouse_move", "x": 160, "y": 105}])
    assert r.status_code == 400
    error = r.json()["error"]
    assert "'x'" in error
    assert "x_rel" in error  # the error must name the correct field


def test_input_unknown_field_rejected_for_key_event(dosbox):
    r = dosbox.input_sequence([
        {"type": "key", "key": "KBD_a", "presed": True},  # typo
    ])
    assert r.status_code == 400
    assert "'presed'" in r.json()["error"]


def test_input_t_and_delay_ms_conflict(dosbox):
    r = dosbox.input_sequence([
        {"type": "key", "key": "KBD_a", "t": 100, "delay_ms": 100},
    ])
    assert r.status_code == 400
    assert "not both" in r.json()["error"]


def test_input_negative_delay_rejected(dosbox):
    r = dosbox.input_sequence([
        {"type": "key", "key": "KBD_a", "delay_ms": -5},
    ])
    assert r.status_code == 400
    r = dosbox.input_sequence([
        {"type": "key", "key": "KBD_a", "t": -5},
    ])
    assert r.status_code == 400


def test_input_mouse_move_x_abs_without_y_abs_rejected(dosbox):
    r = dosbox.input_sequence([{"type": "mouse_move", "x_abs": 100}])
    assert r.status_code == 400
    assert "y_abs" in r.json()["error"]


def test_input_mouse_move_x_abs_out_of_range_rejected(dosbox):
    r = dosbox.input_sequence([
        {"type": "mouse_move", "x_abs": 70000, "y_abs": 50},
    ])
    assert r.status_code == 400


# ---------------------------------------------------------------------------
# Replay status and cancel
# ---------------------------------------------------------------------------

def wait_replay_finished(client, timeout=10):
    # Replay delays advance in emulated time. A busy host can need more wall
    # time, so wait for completion instead of assuming a fixed sleep is enough.
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        response = client.replay_status()
        assert response.status_code == 200, response.text
        data = response.json()
        if not data["active"]:
            return data
        time.sleep(0.05)
    pytest.fail(f"Replay did not finish within {timeout}s: {data}")

def test_replay_status_when_idle(dosbox_e2e):
    # Needs a genuinely fresh instance, not the shared module-scoped
    # `dosbox` fixture other tests in this file also use: replay_cancel()
    # deliberately preserves the last run's total/dispatched/remaining for
    # post-mortem inspection (see test_replay_cancel_stops_a_running_sequence,
    # which asserts dispatched < total survives a cancel) - so cancelling
    # on a shared instance other tests have already used wouldn't actually
    # leave these fields at zero.
    client = dosbox_e2e().client
    r = client.replay_status()
    assert r.status_code == 200
    data = r.json()
    assert data["active"] is False
    assert data["total"] == 0
    assert data["dispatched"] == 0
    assert data["remaining"] == 0
    assert "current_frame" in data


def test_replay_status_reports_progress_for_pic_sequence(dosbox):
    # Two events a second apart (no 'frame' field -> PIC-timed engine),
    # so there's a real window to observe mid-flight progress in.
    r = dosbox.input_sequence([
        {"type": "key", "key": "KBD_a", "pressed": True, "delay_ms": 0},
        {"type": "key", "key": "KBD_a", "pressed": False, "delay_ms": 1000},
    ])
    assert r.status_code == 200

    time.sleep(0.2)
    r = dosbox.replay_status()
    assert r.status_code == 200
    data = r.json()
    assert data["active"] is True
    assert data["engine"] == "pic"
    assert data["total"] == 2
    assert data["dispatched"] == 1
    assert data["remaining"] == 1
    assert data["elapsed_ms"] > 0

    # Let it finish, then confirm the finished run's numbers are
    # retained (not zeroed) and frozen (not still climbing).
    data = wait_replay_finished(dosbox)
    assert data["active"] is False
    assert data["dispatched"] == 2
    assert data["total"] == 2
    frozen_elapsed = data["elapsed_ms"]

    time.sleep(0.3)
    r = dosbox.replay_status()
    assert r.json()["elapsed_ms"] == frozen_elapsed


def test_replay_status_reports_progress_for_frame_sequence(dosbox):
    # A 'frame' field on any event routes the whole sequence through the
    # frame-timed engine instead of the PIC-timed one.
    r = dosbox.input_sequence([
        {"type": "key", "key": "KBD_b", "pressed": True, "frame": 0, "t": 0},
        {"type": "key", "key": "KBD_b", "pressed": False, "frame": 200, "t": 3000},
    ])
    assert r.status_code == 200

    time.sleep(0.1)
    r = dosbox.replay_status()
    data = r.json()
    assert data["active"] is True
    assert data["engine"] == "frame"

    dosbox.replay_cancel()


def test_replay_cancel_stops_a_running_sequence(dosbox):
    r = dosbox.input_sequence([
        {"type": "key", "key": "KBD_c", "pressed": True, "delay_ms": 0},
        {"type": "key", "key": "KBD_c", "pressed": False, "delay_ms": 5000},
    ])
    assert r.status_code == 200
    time.sleep(0.1)

    r = dosbox.replay_cancel()
    assert r.status_code == 200
    assert r.json()["cancelled"] is True

    r = dosbox.replay_status()
    data = r.json()
    assert data["active"] is False
    assert data["dispatched"] < data["total"]

    # The queue was actually drained, not just marked inactive - a new
    # sequence must be free to start right away rather than 409ing.
    r = dosbox.input_sequence([
        {"type": "key", "key": "KBD_c", "pressed": True},
        {"type": "key", "key": "KBD_c", "pressed": False},
    ])
    assert r.status_code == 200
    wait_replay_finished(dosbox)


def test_replay_cancel_when_nothing_active(dosbox):
    r = dosbox.replay_cancel()
    assert r.status_code == 200
    assert r.json()["cancelled"] is False


# ---------------------------------------------------------------------------
# Mouse position
# ---------------------------------------------------------------------------

def test_mouse_position_shape(dosbox):
    r = dosbox.mouse_position()
    assert r.status_code == 200
    data = r.json()
    assert "driver_started" in data
    assert "x" in data
    assert "y" in data
    assert set(data["buttons"].keys()) == {"left", "right", "middle"}


def test_mouse_set_position_round_trips(dosbox):
    # Multiples of 8 sidestep the driver's own position granularity
    # masking (see get_pos_x/get_pos_y) so the landed position is exact.
    assert dosbox.mouse_position().json()["driver_started"] is True

    # Start from somewhere else, so landing on the target is the call's doing.
    assert dosbox.mouse_set_position(200, 104).status_code == 200
    assert dosbox.mouse_position().json()["x"] == 200

    r = dosbox.mouse_set_position(96, 48)
    assert r.status_code == 200, r.text
    data = r.json()
    assert data["status"] == "ok"
    assert data["x"] == 96
    assert data["y"] == 48
    pos = dosbox.mouse_position().json()
    assert pos["x"] == 96
    assert pos["y"] == 48


def test_mouse_set_position_clamps_out_of_screen_range(dosbox):
    # Within the 0..65535 wire range but almost certainly past the
    # driver's actual screen resolution - must clamp, not error.
    r = dosbox.mouse_set_position(60000, 60000)
    assert r.status_code in (200, 409)
    if r.status_code == 200:
        data = r.json()
        assert data["x"] < 60000
        assert data["y"] < 60000


def test_mouse_set_position_rejects_out_of_wire_range(dosbox):
    r = dosbox.mouse_set_position(70000, 50)
    assert r.status_code == 400


def test_mouse_set_position_rejects_negative(dosbox):
    r = dosbox.mouse_set_position(-1, 50)
    assert r.status_code == 400


def test_mouse_set_position_rejects_fractional(dosbox):
    r = dosbox.mouse_set_position(10.5, 50)
    assert r.status_code == 400


def test_mouse_set_position_accepts_integral_float(dosbox):
    r = dosbox.mouse_set_position(96.0, 48.0)
    assert r.status_code in (200, 409)


def test_mouse_set_position_missing_field(dosbox):
    r = dosbox.mouse_set_position_raw(json.dumps({"x": 10}))
    assert r.status_code == 400


def test_mouse_set_position_does_not_leave_a_stale_relative_delta(dosbox):
    # Regression test for an adversarial-review finding on item 2.14:
    # MOUSEDOS_SetPosition used to warp the cursor without clearing
    # pending.x_rel/y_rel, so a relative delta queued just before the
    # warp (from a real host move, or an x_rel/y_rel event batched
    # alongside the x_abs one) silently re-applied on top of the
    # just-set position the next time any unrelated movement occurred.
    # Coordinates are multiples of 8 to sidestep the driver's own
    # position granularity masking.
    r = dosbox.mouse_set_position(96, 48)
    assert r.status_code == 200

    r = dosbox.input_sequence([
        {"type": "mouse_move", "x_rel": 500, "y_rel": 0},
        {"type": "mouse_move", "x_abs": 400, "y_abs": 104},
    ])
    assert r.status_code == 200
    time.sleep(0.3)

    pos = dosbox.mouse_position().json()
    assert pos["driver_started"] is True
    assert pos["x"] == 400
    assert pos["y"] == 104

    # A subsequent, unrelated small move used to be where the stale
    # x_rel=500 got silently flushed on top of the warped position.
    r = dosbox.input_sequence([{"type": "mouse_move", "x_rel": 8, "y_rel": 0}])
    assert r.status_code == 200
    time.sleep(0.3)

    pos = dosbox.mouse_position().json()
    assert pos["x"] == 408, (
        f"stale relative delta re-applied: expected x=408, got x={pos['x']}"
    )


# ---------------------------------------------------------------------------
# Recording lifecycle
# ---------------------------------------------------------------------------

def test_recording_lifecycle(dosbox):
    # Start
    r = dosbox.recording_start()
    assert r.status_code == 200
    assert r.json()["status"] == "recording"

    # Status while recording
    r = dosbox.recording_status()
    assert r.status_code == 200
    assert r.json()["recording"] is True
    assert r.json()["paused"] is False

    # Pause
    r = dosbox.recording_pause()
    assert r.status_code == 200
    assert r.json()["status"] == "paused"

    # Status while paused
    r = dosbox.recording_status()
    assert r.json()["paused"] is True
    assert r.json()["recording"] is True

    # Resume
    r = dosbox.recording_pause()
    assert r.status_code == 200
    assert r.json()["status"] == "recording"

    # Stop (empty)
    r = dosbox.recording_stop()
    assert r.status_code == 200
    data = r.json()
    assert "event_count" in data
    assert "duration_ms" in data
    assert "events" in data
    assert isinstance(data["events"], list)


def test_recording_error_stop_when_not_recording(dosbox):
    r = dosbox.recording_stop()
    assert r.status_code == 409
    assert "not recording" in r.json()["error"].lower()


def test_recording_error_pause_when_not_recording(dosbox):
    r = dosbox.recording_pause()
    assert r.status_code == 409
    assert "not recording" in r.json()["error"].lower()


def test_recording_error_start_when_already_recording(dosbox):
    dosbox.recording_start()
    try:
        r = dosbox.recording_start()
        assert r.status_code == 409
        assert "already" in r.json()["error"].lower()
    finally:
        dosbox.recording_stop()


def test_recording_round_trip(dosbox):
    """Start recording, inject keys, stop, verify the lifecycle works.

    API-injected keys are excluded from recording by design (the
    in_replay_dispatch flag prevents a replay from re-recording
    itself). So this test verifies the recording lifecycle and
    data shape, not that injected keys appear in the capture.
    """
    dosbox.recording_start()
    time.sleep(0.3)

    dosbox.press_key("KBD_a", pressed=True)
    time.sleep(0.1)
    dosbox.press_key("KBD_a", pressed=False)
    time.sleep(0.3)

    r = dosbox.recording_stop()
    assert r.status_code == 200
    data = r.json()
    assert "event_count" in data
    assert "duration_ms" in data
    assert "events" in data
    assert isinstance(data["events"], list)
    assert data["duration_ms"] >= 0


def test_recording_status_and_stop_report_truncated_field(dosbox):
    dosbox.recording_start()
    r = dosbox.recording_status()
    assert r.json()["truncated"] is False

    r = dosbox.recording_stop()
    assert r.json()["truncated"] is False


# ---------------------------------------------------------------------------
# Named recording store
# ---------------------------------------------------------------------------

def test_named_recording_save_list_replay_delete(dosbox):
    # API-injected keys aren't recorded (see test_recording_round_trip),
    # so this exercises the store's plumbing - not that real captured
    # events survive the round trip, which is covered by construction
    # (the store only ever holds what StopRecordingCommand handed it).
    dosbox.recording_start()
    r = dosbox.recording_stop(name="it-named-1")
    assert r.status_code == 200
    data = r.json()
    assert data["name"] == "it-named-1"

    r = dosbox.recordings_list()
    assert r.status_code == 200
    names = [rec["name"] for rec in r.json()["recordings"]]
    assert "it-named-1" in names

    r = dosbox.input_sequence_from_recording("it-named-1")
    assert r.status_code == 200
    assert r.json()["status"] == "ok"

    # Not consumed by replay - still there for a second replay.
    r = dosbox.input_sequence_from_recording("it-named-1")
    assert r.status_code == 200

    r = dosbox.recording_delete("it-named-1")
    assert r.status_code == 200
    assert r.json()["status"] == "deleted"

    r = dosbox.recording_delete("it-named-1")
    assert r.status_code == 404


def test_named_recording_replay_unknown_name_is_404(dosbox):
    r = dosbox.input_sequence_from_recording("does-not-exist")
    assert r.status_code == 404


def test_named_recording_delete_unknown_name_is_404(dosbox):
    r = dosbox.recording_delete("does-not-exist")
    assert r.status_code == 404


def test_input_sequence_rejects_events_and_recording_together(dosbox):
    r = dosbox.input_sequence_raw(
        json.dumps({"events": [], "recording": "whatever"}))
    assert r.status_code == 400


def test_recording_stop_invalid_name_leaves_recording_running(dosbox):
    dosbox.recording_start()
    try:
        r = dosbox.recording_stop(name="bad name with spaces")
        assert r.status_code == 400

        r = dosbox.recording_status()
        assert r.json()["recording"] is True
    finally:
        dosbox.recording_stop()


def test_recording_stop_include_events_false_omits_events(dosbox):
    dosbox.recording_start()
    r = dosbox.recording_stop(include_events=False)
    assert r.status_code == 200
    assert "events" not in r.json()


def test_named_recording_store_capacity_rejects_new_name_when_full(dosbox):
    limits = dosbox.dosbox_info().json()["capabilities"]["input"]["limits"]
    cap = limits["max_stored_recordings"]

    names = []
    try:
        for i in range(cap):
            name = f"it-cap-{i}"
            dosbox.recording_start()
            r = dosbox.recording_stop(name=name)
            assert r.status_code == 200
            names.append(name)

        dosbox.recording_start()
        r = dosbox.recording_stop(name="it-cap-overflow")
        assert r.status_code == 503
        assert r.json()["error_code"] == "registry_full"

        # Recording must still be running - the refusal happens before
        # the stop, not after losing the data.
        assert dosbox.recording_status().json()["recording"] is True
        dosbox.recording_stop()

        # Overwriting an existing name is still allowed at capacity.
        dosbox.recording_start()
        r = dosbox.recording_stop(name=names[0])
        assert r.status_code == 200
    finally:
        for name in names:
            dosbox.recording_delete(name)


# ---------------------------------------------------------------------------
# Video frame capture
# ---------------------------------------------------------------------------

def test_frame_jpeg(dosbox):
    r = dosbox.frame(fmt="jpeg")
    assert r.status_code == 200
    assert "image/jpeg" in r.headers.get("Content-Type", "")
    img = Image.open(BytesIO(r.content))
    assert img.width > 0
    assert img.height > 0
    assert img.mode == "RGB"


def test_frame_png(dosbox):
    r = dosbox.frame(fmt="png")
    assert r.status_code == 200
    assert "image/png" in r.headers.get("Content-Type", "")
    assert r.content[:4] == b"\x89PNG"
    img = Image.open(BytesIO(r.content))
    assert img.width > 0
    assert img.height > 0


def test_frame_raw(dosbox):
    r = dosbox.frame(fmt="raw")
    assert r.status_code == 200
    assert "application/octet-stream" in r.headers.get("Content-Type", "")
    header = struct.unpack_from("<IIiB H", r.content)
    width, height, pitch, pf, pal_count = header
    assert width > 0
    assert height > 0
    assert abs(pitch) >= width


def test_frame_info_shape(dosbox):
    r = dosbox.frame_info()
    assert r.status_code == 200
    data = r.json()
    assert "width" in data
    assert "height" in data
    assert "pixel_format" in data
    assert "pitch" in data
    assert "is_paletted" in data
    assert data["width"] > 0
    assert data["height"] > 0


def test_frame_quality_parameter(dosbox):
    r_low = dosbox.frame(fmt="jpeg", quality=10)
    r_high = dosbox.frame(fmt="jpeg", quality=98)
    assert r_low.status_code == 200
    assert r_high.status_code == 200
    assert len(r_low.content) < len(r_high.content)


def test_frame_accept_header_png(dosbox):
    r = dosbox.session.get(
        dosbox._url("/api/v1/video/frame"),
        headers={"Accept": "image/png", "Host": "127.0.0.1"},
        timeout=dosbox.timeout,
    )
    assert r.status_code == 200
    assert "image/png" in r.headers.get("Content-Type", "")


def test_frame_capture_to_file(dosbox, tmp_path):
    path = dosbox.capture_frame(tmp_path / "shot.jpg")
    assert path.exists()
    assert path.stat().st_size > 1000
    img = Image.open(path)
    assert img.width == 720
    assert img.height == 400


def test_frame_mode_rendered(dosbox):
    # Post-shader capture: a different pipeline stage than the default
    # (raw/native DOS framebuffer), reachable even headless since the
    # present loop still runs.
    r = dosbox.frame(fmt="png", mode="rendered")
    assert r.status_code == 200
    img = Image.open(BytesIO(r.content))
    assert img.width > 0
    assert img.height > 0


@pytest.mark.parametrize("mode", ["raw", "rendered"])
def test_frame_returns_structured_image_not_noise(dosbox, mode):
    # A DOS text mode uses at most 16 colours and the capture path scales
    # without blending, so a real frame lands well under this. Whatever the
    # screen happens to show, a capture that came back as arbitrary memory
    # would run into the thousands.
    #
    # Note this exercises the success path only. The read-failure branches in
    # ReadPixelsPostShader, which used to hand back their buffer unwritten,
    # need a failing SDL or GL call to reach and nothing here provokes one.
    max_colors = 64

    r = dosbox.frame(fmt="png", mode=mode)
    assert r.status_code == 200

    img = Image.open(BytesIO(r.content)).convert("RGB")

    # getcolors() returns None once the image exceeds maxcolors
    assert (
        img.getcolors(maxcolors=max_colors) is not None
    ), f"{mode} capture has more than {max_colors} distinct colours"


def test_frame_mode_rejects_unknown_value(dosbox):
    r = dosbox.frame(fmt="png", mode="bogus")
    assert r.status_code == 400
    assert r.json()["error_code"] == "invalid_argument"


def test_frame_png_level_parameter(dosbox):
    r_fast = dosbox.frame(fmt="png", png_level=0)
    r_small = dosbox.frame(fmt="png", png_level=9)
    assert r_fast.status_code == 200
    assert r_small.status_code == 200
    assert r_fast.content[:4] == b"\x89PNG"
    assert len(r_small.content) < len(r_fast.content)


def test_frame_png_level_default_is_smaller_than_level_one(dosbox):
    # The old hardcoded default (level 1); the new default (6, no
    # explicit png_level) must actually be smaller, not just accepted.
    r_old_default = dosbox.frame(fmt="png", png_level=1)
    r_new_default = dosbox.frame(fmt="png")
    assert len(r_new_default.content) < len(r_old_default.content)


def test_frame_scale_downsamples_by_the_exact_divisor(dosbox):
    info = dosbox.frame_info().json()
    r = dosbox.frame(fmt="png", scale=2)
    assert r.status_code == 200
    img = Image.open(BytesIO(r.content))
    assert img.width == info["width"] // 2
    assert img.height == info["height"] // 2


def test_frame_scale_rejects_a_non_divisor_value(dosbox):
    r = dosbox.frame(fmt="png", scale=3)
    assert r.status_code == 400
    assert r.json()["error_code"] == "invalid_argument"


def test_frame_scale_rejects_raw_format(dosbox):
    r = dosbox.frame(fmt="raw", scale=2)
    assert r.status_code == 400
    assert r.json()["error_code"] == "invalid_argument"


def test_frame_scale_one_is_accepted_for_raw_format(dosbox):
    # scale=1 is a no-op regardless of format - only a real scale
    # request is incompatible with raw's unconverted pixel data.
    r = dosbox.frame(fmt="raw", scale=1)
    assert r.status_code == 200


def test_frame_crop_returns_exactly_the_requested_rectangle(dosbox):
    r = dosbox.frame(fmt="png", crop=(10, 5, 100, 50))
    assert r.status_code == 200
    img = Image.open(BytesIO(r.content))
    assert img.width == 100
    assert img.height == 50


def test_frame_crop_rejects_a_rectangle_that_does_not_fit(dosbox):
    info = dosbox.frame_info().json()
    r = dosbox.frame(fmt="png", crop=(info["width"] - 1, 0, 100, 10))
    assert r.status_code == 400
    body = r.json()
    assert body["error_code"] == "invalid_argument"
    assert "does not fit" in body["error"]


def test_frame_crop_applies_to_raw_format_too(dosbox):
    r = dosbox.frame(fmt="raw", crop=(0, 0, 8, 4))
    assert r.status_code == 200
    header_size = struct.calcsize("<IIiBH")
    width, height, pitch, pf, pal_count = struct.unpack_from("<IIiBH", r.content)
    assert width == 8
    assert height == 4
    # Tightly packed now (no source row padding carried through): pitch
    # is exactly width * bytes-per-pixel for whichever pixel format this
    # frame actually is, and the body's exact byte count follows from
    # that - not just bounded above by the widest possible format.
    bytes_per_pixel = -(-pf // 8)  # ceil(bits / 8), matching get_bits_per_pixel
    assert pitch == width * bytes_per_pixel
    palette_size = pal_count * 3
    data_size = height * pitch
    assert len(r.content) == header_size + palette_size + data_size


def test_frame_crop_and_scale_compose(dosbox):
    r = dosbox.frame(fmt="png", crop=(0, 0, 200, 100), scale=2)
    assert r.status_code == 200
    img = Image.open(BytesIO(r.content))
    assert img.width == 100
    assert img.height == 50


# ---------------------------------------------------------------------------
# Video capture compression levels
# ---------------------------------------------------------------------------

def test_capture_compression_get_shape(dosbox):
    r = dosbox.capture_compression()
    assert r.status_code == 200
    data = r.json()
    assert isinstance(data["raw"], int)
    assert isinstance(data["rendered"], int)
    assert 0 <= data["raw"] <= 9
    assert 0 <= data["rendered"] <= 9


def test_capture_compression_set_and_restore(dosbox):
    before = dosbox.capture_compression().json()

    r = dosbox.capture_compression_set(raw=3, rendered=1)
    assert r.status_code == 200
    data = r.json()
    assert data["raw"] == 3
    assert data["rendered"] == 1

    # Partial update touches only the named mode
    r = dosbox.capture_compression_set(rendered=5)
    assert r.status_code == 200
    data = r.json()
    assert data["raw"] == 3
    assert data["rendered"] == 5

    r = dosbox.capture_compression_set_raw(before)
    assert r.status_code == 200
    assert r.json() == before


def test_capture_compression_set_validation(dosbox):
    r = dosbox.capture_compression_set_raw({})
    assert r.status_code == 400

    r = dosbox.capture_compression_set(raw=10)
    assert r.status_code == 400

    r = dosbox.capture_compression_set(raw=-1)
    assert r.status_code == 400

    r = dosbox.capture_compression_set(rendered="fast")
    assert r.status_code == 400


def test_capture_compression_set_rejected_while_recording(dosbox):
    r = dosbox.capture_video_start(mode="raw")
    assert r.status_code == 200
    try:
        r = dosbox.capture_compression_set(raw=1)
        assert r.status_code == 409
    finally:
        r = dosbox.capture_video_stop()
        assert r.status_code == 200

    # After stopping, setting works again
    before = dosbox.capture_compression().json()
    r = dosbox.capture_compression_set_raw(before)
    assert r.status_code == 200


# ---------------------------------------------------------------------------
# Drive swap validation
# ---------------------------------------------------------------------------

def test_drive_swap_missing_drive(dosbox):
    r = dosbox.drive_swap_raw(json.dumps({"image": "/tmp/fake.img"}))
    assert r.status_code == 400


def test_drive_swap_missing_image(dosbox):
    r = dosbox.drive_swap_raw(json.dumps({"drive": "A"}))
    assert r.status_code == 400


def test_drive_swap_invalid_drive_letter(dosbox):
    r = dosbox.drive_swap("1", "/tmp/fake.img")
    assert r.status_code == 400


def test_drive_swap_nonexistent_file(dosbox):
    r = dosbox.drive_swap("A", "/tmp/does-not-exist-ever.img")
    assert r.status_code == 400


# ---------------------------------------------------------------------------
# Memory operations
# ---------------------------------------------------------------------------

def test_memory_read_binary(dosbox):
    r = dosbox.memory_read(0, 16)
    assert r.status_code == 200
    assert len(r.content) == 16


def test_memory_read_json(dosbox):
    r = dosbox.memory_read_json(0, 16)
    assert r.status_code == 200
    data = r.json()
    assert "registers" in data
    assert "memory" in data
    assert "addr" in data["memory"]
    assert "data" in data["memory"]
    decoded = base64.b64decode(data["memory"]["data"])
    assert len(decoded) == 16


def test_memory_read_segment_by_register_name(dosbox):
    regs = dosbox.cpu_state().json()["registers"]
    r = dosbox.memory_read_segment_json("cs", 0, 16)
    assert r.status_code == 200
    data = r.json()
    assert data["memory"]["addr"] == regs["cs"] * 16


def test_memory_read_segment_by_numeric_paragraph(dosbox):
    r = dosbox.memory_read_segment_json(0x1000, 0x50, 16)
    assert r.status_code == 200
    data = r.json()
    assert data["memory"]["addr"] == 0x1000 * 16 + 0x50


def test_memory_write_segment_resolves_to_the_same_address_the_linear_route_reads(dosbox):
    regs = dosbox.cpu_state().json()["registers"]
    r = dosbox.memory_write_segment("ss", 0, b"\x99")
    assert r.status_code == 200

    linear_addr = regs["ss"] * 16
    readback = dosbox.memory_read(linear_addr, 1)
    assert readback.content == b"\x99"


def test_memory_write_if_match_succeeds_when_bytes_match(dosbox):
    offset = 0x9000  # well clear of anything the BIOS/DOS touches at boot
    original = dosbox.memory_read(offset, 4).content
    new_bytes = bytes((b + 1) % 256 for b in original)

    r = dosbox.memory_write(offset, new_bytes, if_match=original)
    assert r.status_code == 200

    assert dosbox.memory_read(offset, 4).content == new_bytes


def test_memory_write_if_match_conflicts_when_bytes_differ(dosbox):
    offset = 0x9010
    original = dosbox.memory_read(offset, 4).content
    wrong_expected = bytes((b + 1) % 256 for b in original)
    attempted = bytes((b + 2) % 256 for b in original)

    r = dosbox.memory_write(offset, attempted, if_match=wrong_expected)
    assert r.status_code == 412
    data = r.json()
    assert base64.b64decode(data["memory"]["data"]) == original

    # The mismatch must have blocked the write entirely.
    assert dosbox.memory_read(offset, 4).content == original


def test_memory_allocate_and_free(dosbox):
    r = dosbox.memory_allocate(256, area="CONV")
    assert r.status_code == 200
    data = r.json()
    assert "addr" in data
    assert data["addr"] > 0

    r = dosbox.memory_free(data["addr"])
    assert r.status_code == 200


def test_memory_allocate_invalid_area(dosbox):
    r = dosbox.session.post(
        dosbox._url("/api/v1/memory/allocate"),
        json={"size": 256, "area": "FAKE"},
        timeout=dosbox.timeout,
    )
    assert r.status_code == 400


def test_memory_allocate_xms_non_bestfit(dosbox):
    r = dosbox.session.post(
        dosbox._url("/api/v1/memory/allocate"),
        json={"size": 256, "area": "XMS", "strategy": "FIRST_FIT"},
        timeout=dosbox.timeout,
    )
    assert r.status_code == 400


# ---------------------------------------------------------------------------
# Memory snapshot / diff
# ---------------------------------------------------------------------------

def test_memory_snapshot_returns_handle_and_size(dosbox):
    r = dosbox.memory_snapshot(0x9020, 0x9024)
    assert r.status_code == 200
    data = r.json()
    assert data["start"] == 0x9020
    assert data["end"] == 0x9024
    assert data["bytes"] == 4
    assert "handle" in data


def test_memory_snapshot_span_too_large_rejected(dosbox):
    r = dosbox.memory_snapshot(0, 16 * 1024 * 1024 + 1)
    assert r.status_code == 400


def test_memory_diff_changed_finds_modified_byte(dosbox):
    offset = 0x9030
    dosbox.memory_write(offset, b"\x00\x00\x00\x00")
    handle = dosbox.memory_snapshot(offset, offset + 4).json()["handle"]

    dosbox.memory_write(offset + 1, b"\x05")
    r = dosbox.memory_diff(handle, "changed")
    assert r.status_code == 200
    data = r.json()
    assert data["total"] == 1
    assert data["matches"][0]["addr"] == offset + 1
    assert data["matches"][0]["value"] == 5


def test_memory_diff_equals_is_a_synonym_for_unchanged(dosbox):
    offset = 0x9040
    dosbox.memory_write(offset, b"\x07\x07\x07\x07")
    handle = dosbox.memory_snapshot(offset, offset + 4).json()["handle"]

    r = dosbox.memory_diff(handle, "equals")
    assert r.status_code == 200
    assert r.json()["total"] == 4


def test_memory_diff_refine_narrows_across_rounds(dosbox):
    offset = 0x9050
    dosbox.memory_write(offset, b"\x00\x00\x00\x00")
    handle = dosbox.memory_snapshot(offset, offset + 4).json()["handle"]

    # Round 1: bytes 0 and 2 change.
    dosbox.memory_write(offset, b"\x05\x00\x09\x00")
    round1 = dosbox.memory_diff(handle, "changed").json()
    assert round1["candidates"] == 2

    # Round 2: only byte 0 increases further.
    dosbox.memory_write(offset, b"\x0a\x00\x09\x00")
    round2 = dosbox.memory_diff(handle, "increased").json()
    assert round2["total"] == 1
    assert round2["matches"][0]["addr"] == offset


def test_memory_diff_width_locks_in_after_first_round(dosbox):
    offset = 0x9060
    dosbox.memory_write(offset, b"\x00\x00\x00\x00")
    handle = dosbox.memory_snapshot(offset, offset + 4).json()["handle"]

    dosbox.memory_diff(handle, "unchanged", width=2)
    r = dosbox.memory_diff(handle, "unchanged", width=4)
    assert r.status_code == 400


def test_memory_diff_unknown_handle_is_404(dosbox):
    r = dosbox.memory_diff(999999999, "changed")
    assert r.status_code == 404


def test_memory_diff_bad_op_rejected(dosbox):
    offset = 0x9070
    dosbox.memory_write(offset, b"\x00\x00")
    handle = dosbox.memory_snapshot(offset, offset + 2).json()["handle"]
    r = dosbox.memory_diff(handle, "bogus")
    assert r.status_code == 400


def test_memory_diff_handle_removed_once_exhausted(dosbox):
    offset = 0x9080
    dosbox.memory_write(offset, b"\x00\x00")
    handle = dosbox.memory_snapshot(offset, offset + 2).json()["handle"]

    dosbox.memory_write(offset, b"\x01\x01")
    dosbox.memory_diff(handle, "changed")  # narrows to 2 candidates

    # Nothing decreases - the candidate set drops to zero and the
    # handle is removed.
    r = dosbox.memory_diff(handle, "decreased")
    assert r.status_code == 200
    assert r.json()["candidates"] == 0

    r = dosbox.memory_diff(handle, "changed")
    assert r.status_code == 404


# ---------------------------------------------------------------------------
# Host validation
# ---------------------------------------------------------------------------

def test_host_validation_rejects_bad_host(dosbox):
    r = dosbox.get_with_host("/api/v1/status", "evil.example.com")
    assert r.status_code == 403


def test_host_validation_accepts_localhost(dosbox):
    r = dosbox.get_with_host("/api/v1/status", "localhost")
    assert r.status_code == 200


# ---------------------------------------------------------------------------
# Token authentication
# ---------------------------------------------------------------------------

def test_token_auth_rejects_no_token(dosbox):
    r = dosbox.get_without_token("/api/v1/status")
    assert r.status_code == 401


def test_token_auth_rejects_wrong_token(dosbox):
    import requests as req
    r = req.get(
        dosbox._url("/api/v1/status"),
        headers={
            "Host": "127.0.0.1",
            "Authorization": "Bearer 0000000000000000000000000000000000000000000000000000000000000000",
        },
        timeout=dosbox.timeout,
    )
    assert r.status_code == 401


def test_security_headers_present(dosbox):
    r = dosbox.status()
    assert r.status_code == 200
    assert r.headers.get("X-Content-Type-Options") == "nosniff"


def test_options_preflight_rejected(dosbox):
    import requests as req
    r = req.options(
        dosbox._url("/api/v1/status"),
        headers={
            "Host": "127.0.0.1",
            "Authorization": f"Bearer {dosbox.session.headers.get('Authorization', '').replace('Bearer ', '')}",
        },
        timeout=dosbox.timeout,
    )
    assert r.status_code == 403


def test_event_array_size_cap(dosbox):
    giant = [{"type": "key", "key": "KBD_a", "pressed": True}] * 32001
    r = dosbox.input_sequence(giant)
    assert r.status_code == 400
    assert "max" in r.json()["error"].lower()


def test_event_array_at_limit(dosbox):
    events = [{"type": "key", "key": "KBD_a", "pressed": True}] * 32000
    r = dosbox.input_sequence(events)
    assert r.status_code == 200
    # 32000 key events take a while to play out; do not leave them running
    # under the tests that follow.
    assert dosbox.replay_cancel().status_code == 200


def test_drive_swap_no_path_leak(dosbox):
    r = dosbox.drive_swap("A", "/tmp/does-not-exist-ever.img")
    assert r.status_code == 400
    assert r.json().get("error_code") == "outside_whitelist", r.text
    assert "/tmp" not in r.text
    assert "does-not-exist-ever" not in r.text


# ---------------------------------------------------------------------------
# Batch
# ---------------------------------------------------------------------------


def test_batch_applies_ops_in_order_and_visibly_within_the_same_batch(dosbox):
    r = dosbox.batch([
        {"op": "cpu_write", "register": "ebx", "value": 4242},
        {"op": "cpu_read"},
    ])
    assert r.status_code == 200
    body = r.json()
    assert body["aborted"] is False
    assert body["results"][0]["status"] == "ok"
    assert body["results"][1]["registers"]["ebx"] == 4242


def test_batch_mem_write_then_mem_read_round_trips(dosbox):
    r = dosbox.batch([
        {"op": "mem_write", "offset": 0x8000, "data": "aGVsbG8="},
        {"op": "mem_read", "offset": 0x8000, "len": 5},
    ])
    assert r.status_code == 200
    body = r.json()
    assert body["results"][1]["data"] == "aGVsbG8="


def test_batch_mem_cas_conflict_reports_the_actual_bytes(dosbox):
    dosbox.batch([{"op": "mem_write", "offset": 0x8100, "data": "aGVsbG8="}])
    r = dosbox.batch([
        {"op": "mem_cas", "offset": 0x8100, "data": "d29ybGQ=", "expected": "d3Jvbmc="},
    ])
    assert r.status_code == 200
    result = r.json()["results"][0]
    assert result["status"] == "conflict"
    assert result["data"] == "aGVsbG8="


def test_batch_mem_cas_success_writes_through(dosbox):
    dosbox.batch([{"op": "mem_write", "offset": 0x8200, "data": "aGVsbG8="}])
    r = dosbox.batch([
        {"op": "mem_cas", "offset": 0x8200, "data": "d29ybGQ=", "expected": "aGVsbG8="},
    ])
    assert r.status_code == 200
    assert r.json()["results"][0]["status"] == "ok"

    verify = dosbox.batch([{"op": "mem_read", "offset": 0x8200, "len": 5}])
    assert verify.json()["results"][0]["data"] == "d29ybGQ="


def test_batch_default_on_error_abort_skips_remaining_ops(dosbox):
    r = dosbox.batch([
        {"op": "mem_cas", "offset": 0x8300, "data": "AA==", "expected": "//8="},
        {"op": "cpu_write", "register": "ecx", "value": 1},
    ])
    body = r.json()
    assert body["aborted"] is True
    assert body["results"][0]["status"] == "conflict"
    assert body["results"][1]["status"] == "skipped"


def test_batch_on_error_continue_still_runs_the_rest(dosbox):
    r = dosbox.batch(
        [
            {"op": "mem_cas", "offset": 0x8400, "data": "AA==", "expected": "//8="},
            {"op": "cpu_write", "register": "edx", "value": 7},
        ],
        on_error="continue",
    )
    body = r.json()
    assert body["aborted"] is False
    assert body["results"][0]["status"] == "conflict"
    assert body["results"][1]["status"] == "ok"


def test_batch_freeze_set_then_clear(dosbox):
    r = dosbox.batch([
        {"op": "freeze_set", "address": 0x9000, "value": 42, "width": 1},
        {"op": "freeze_clear", "address": 0x9000},
    ])
    body = r.json()
    assert body["results"][0]["status"] == "ok"
    assert body["results"][1]["status"] == "ok"


def test_batch_freeze_clear_not_found(dosbox):
    r = dosbox.batch([{"op": "freeze_clear", "address": 0x9999999}])
    assert r.json()["results"][0]["status"] == "not_found"


def test_batch_port_read_and_write(dosbox):
    r = dosbox.batch([
        {"op": "port_write", "port": 0x61, "value": 0, "width": 1},
        {"op": "port_read", "port": 0x61, "width": 1},
    ])
    assert r.status_code == 200
    for result in r.json()["results"]:
        assert result["status"] == "ok"


def test_batch_rejects_more_than_max_ops(dosbox):
    ops = [{"op": "cpu_read"}] * 65
    r = dosbox.batch(ops)
    assert r.status_code == 400
    assert r.json()["error_code"] == "invalid_argument"


def test_batch_rejects_an_empty_ops_array(dosbox):
    r = dosbox.batch([])
    assert r.status_code == 400


def test_batch_rejects_an_unknown_op(dosbox):
    r = dosbox.batch([{"op": "debug_pause"}])
    assert r.status_code == 400
    assert "ops[0" in r.json()["error"]


def test_batch_rejects_mem_write_with_an_expected_field(dosbox):
    r = dosbox.batch([
        {"op": "mem_write", "offset": 0, "data": "AA==", "expected": "AA=="},
    ])
    assert r.status_code == 400


def test_batch_rejects_read_bytes_over_the_aggregate_cap(dosbox):
    r = dosbox.batch([
        {"op": "mem_read", "offset": 0, "len": 600000},
        {"op": "mem_read", "offset": 0, "len": 600000},
    ])
    assert r.status_code == 400
    assert "mem_read" in r.json()["error"]


def test_batch_out_of_range_register_relative_address_is_a_per_op_status(dosbox):
    # A huge offset added to a live segment base can legitimately exceed
    # the emulated machine's memory - only knowable once the register's
    # value is read on the emulation thread, so this must be a per-op
    # 'out_of_range' status, not a 500 or a malformed response.
    r = dosbox.batch([
        {"op": "mem_read", "segment": "ds", "offset": 4_000_000_000, "len": 16},
    ])
    assert r.status_code == 200
    result = r.json()["results"][0]
    assert result["status"] == "out_of_range"


def test_batch_capability_reports_the_documented_limits(dosbox):
    info = dosbox.session.get(
        dosbox._url("/api/v1/dosbox/info"), timeout=dosbox.timeout
    ).json()
    limits = info["capabilities"]["batch"]["limits"]
    assert limits["max_ops"] == 64
    assert limits["max_read_bytes"] == 1024 * 1024
    assert limits["max_write_bytes"] == 256 * 1024
    assert info["features"]["batch"] is True


# ---------------------------------------------------------------------------
# Input: validation, typed counts, releases on cancel
# ---------------------------------------------------------------------------

def test_input_key_event_without_a_key_is_rejected(dosbox):
    # Used to be scheduled as KBD_NONE and reported as one event typed.
    r = dosbox.input_sequence([{"type": "key", "pressed": True}])
    assert r.status_code == 400
    assert "key" in r.json()["error"]

    r = dosbox.input_sequence([{"type": "key", "key": 30}])
    assert r.status_code == 400


@pytest.mark.parametrize("event", [
    {"type": "mouse_move", "x_rel": 1e300},
    {"type": "mouse_move", "y_rel": -1e39},
    {"type": "mouse_move", "x_rel": 32768},
    {"type": "mouse_move", "x_rel": "5"},
    {"type": "mouse_wheel", "delta": 1e300},
    {"type": "mouse_wheel", "delta": None},
])
def test_input_mouse_delta_out_of_range_is_rejected(dosbox, event):
    r = dosbox.input_sequence([event])
    assert r.status_code == 400
    assert dosbox.replay_status().json()["active"] is False


def test_input_type_reports_what_was_typed_and_what_was_skipped(dosbox):
    # \x01 and the two bytes of the UTF-8 e-acute have no key on the US
    # layout; 'chars' keeps counting the bytes received.
    r = dosbox._post("/api/v1/input/type", json={"text": "a\x01b\u00e9", "cps": 200})
    assert r.status_code == 200
    data = r.json()
    assert data["chars"] == 5
    assert data["typed"] == 2
    assert data["skipped"] == 3
    wait_replay_finished(dosbox)

    # Backspace over the two letters so the prompt is clean again.
    r = dosbox.input_sequence([
        {"type": "key", "key": "KBD_backspace", "pressed": True},
        {"type": "key", "key": "KBD_backspace", "pressed": False, "delay_ms": 30},
        {"type": "key", "key": "KBD_backspace", "pressed": True, "delay_ms": 30},
        {"type": "key", "key": "KBD_backspace", "pressed": False, "delay_ms": 30},
    ])
    assert r.status_code == 200
    wait_replay_finished(dosbox)


def test_replay_cancel_releases_a_held_mouse_button(dosbox):
    if not dosbox.mouse_position().json()["driver_started"]:
        pytest.skip("INT 33h driver not started, button state is not readable")

    def wait_left_button(expected, timeout=5):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            if dosbox.mouse_position().json()["buttons"]["left"] is expected:
                return True
            time.sleep(0.05)
        return False

    r = dosbox.input_sequence([
        {"type": "mouse_button", "button": "left", "pressed": True, "delay_ms": 0},
        {"type": "mouse_button", "button": "left", "pressed": False,
         "delay_ms": 60000},
    ])
    assert r.status_code == 200
    try:
        assert wait_left_button(True), "press never reached the driver"
    finally:
        r = dosbox.replay_cancel()
    assert r.json()["cancelled"] is True

    # The release was still a minute away in the queue; the cancel has to
    # send it, or the guest keeps seeing the button down.
    assert wait_left_button(False), "button still held after cancel"


def test_sequence_that_ends_with_a_key_down_leaves_it_down(dosbox):
    # A lone press is how a client holds a key across requests; only a
    # cancelled or aborted chain releases on its own.
    if not dosbox.mouse_position().json()["driver_started"]:
        pytest.skip("INT 33h driver not started, button state is not readable")

    r = dosbox.input_sequence(
        [{"type": "mouse_button", "button": "right", "pressed": True}])
    assert r.status_code == 200
    wait_replay_finished(dosbox)
    try:
        deadline = time.monotonic() + 5
        held = False
        while time.monotonic() < deadline and not held:
            held = dosbox.mouse_position().json()["buttons"]["right"]
            time.sleep(0.05)
        assert held

        # Finishing did not release it, and status says who holds it.
        assert dosbox.mouse_position().json()["buttons"]["right"] is True
        assert dosbox.replay_status().json()["held"]["buttons"] == ["right"]
    finally:
        dosbox.input_sequence(
            [{"type": "mouse_button", "button": "right", "pressed": False}])
        wait_replay_finished(dosbox)


# ---------------------------------------------------------------------------
# Video: format validation and representation-specific ETags
# ---------------------------------------------------------------------------

@pytest.mark.parametrize("fmt", ["gif", "PNG", "jpg", "png,raw"])
def test_frame_rejects_unknown_format(dosbox, fmt):
    # Used to come back as a JPEG with a 200.
    r = dosbox._get("/api/v1/video/frame", params={"format": fmt})
    assert r.status_code == 400
    assert "format" in r.json()["error"]


def test_frame_etag_differs_per_representation(dosbox):
    etags = set()
    variants = [
        {"format": "jpeg"},
        {"format": "jpeg", "quality": "50"},
        {"format": "png"},
        {"format": "raw"},
        {"format": "png", "scale": "2"},
        {"format": "png", "crop_x": "0", "crop_y": "0",
         "crop_w": "8", "crop_h": "8"},
    ]
    for params in variants:
        r = dosbox._get("/api/v1/video/frame", params=params)
        assert r.status_code == 200
        assert r.headers.get("Vary") == "Accept"
        etags.add(r.headers["ETag"])
    # The screen is idle at the prompt (bar the cursor), so the frame is
    # the same one throughout; a blink in between only adds distinct tags.
    assert len(etags) == len(variants)


def test_frame_etag_of_one_representation_does_not_validate_another(dosbox):
    for _ in range(5):
        jpeg = dosbox._get("/api/v1/video/frame", params={"format": "jpeg"})
        assert jpeg.status_code == 200
        etag = jpeg.headers["ETag"]

        png = dosbox._get("/api/v1/video/frame", params={"format": "png"},
                          headers={"If-None-Match": etag})
        # A 304 here would tell the client its cached JPEG bytes are the
        # current PNG.
        assert png.status_code == 200
        assert png.content[:4] == b"\x89PNG"

        same = dosbox._get("/api/v1/video/frame", params={"format": "jpeg"},
                           headers={"If-None-Match": etag})
        if same.status_code == 304:
            assert same.headers["ETag"] == etag
            assert same.headers.get("Vary") == "Accept"
            return
        # The cursor blinked between the two requests; try again.
    pytest.fail("frame never held still for two consecutive requests")


def test_frame_info_hash_is_the_content_hash_not_the_etag(dosbox):
    r = dosbox.frame_info()
    assert r.status_code == 200
    frame_hash = r.json()["frame_hash"]
    assert len(frame_hash) == 16
    # frame_hash is what a screen_change wait takes as baseline, so it
    # stays the plain frame hash; the ETag is specific to this JSON
    # representation.
    assert r.headers["ETag"].strip('"') != frame_hash


# ---------------------------------------------------------------------------
# Inputs a finished sequence left held
# ---------------------------------------------------------------------------

def test_replay_status_lists_a_key_left_held_until_it_is_released(dosbox):
    dosbox.replay_cancel()
    assert dosbox.replay_status().json()["held"] == {"keys": [], "buttons": []}

    r = dosbox.press_key("KBD_leftshift", pressed=True)
    assert r.status_code == 200
    data = wait_replay_finished(dosbox)
    try:
        assert data["held"]["keys"] == ["KBD_leftshift"]
        assert data["held"]["buttons"] == []
    finally:
        dosbox.press_key("KBD_leftshift", pressed=False)
        data = wait_replay_finished(dosbox)

    # Released by a later sequence, so it is nobody's to release any more.
    assert data["held"]["keys"] == []


def test_replay_cancel_releases_what_a_finished_sequence_left_held(dosbox):
    if not dosbox.mouse_position().json()["driver_started"]:
        pytest.skip("INT 33h driver not started, button state is not readable")

    def wait_right_button(expected, timeout=5):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            if dosbox.mouse_position().json()["buttons"]["right"] is expected:
                return True
            time.sleep(0.05)
        return False

    r = dosbox.input_sequence(
        [{"type": "mouse_button", "button": "right", "pressed": True}])
    assert r.status_code == 200
    wait_replay_finished(dosbox)
    try:
        assert wait_right_button(True), "press never reached the driver"

        r = dosbox.replay_cancel()
        assert r.status_code == 200
        data = r.json()
        # No chain was running, so nothing was cancelled, but the button
        # the finished sequence left down is let go.
        assert data["cancelled"] is False
        assert data["released"] == {"keys": [], "buttons": ["right"]}
        assert wait_right_button(False), "button still held after DELETE"
        assert dosbox.replay_status().json()["held"]["buttons"] == []

        # Nothing left: a second call has nothing to release.
        assert dosbox.replay_cancel().json()["released"] == {
            "keys": [], "buttons": []}
    finally:
        dosbox.input_sequence(
            [{"type": "mouse_button", "button": "right", "pressed": False}])
        wait_replay_finished(dosbox)


def test_replay_cancel_reports_what_the_cancelled_chain_held(dosbox):
    r = dosbox.input_sequence([
        {"type": "key", "key": "KBD_leftctrl", "pressed": True, "delay_ms": 0},
        {"type": "key", "key": "KBD_leftctrl", "pressed": False,
         "delay_ms": 60000},
    ])
    assert r.status_code == 200
    try:
        deadline = time.monotonic() + 5
        held = []
        while time.monotonic() < deadline and not held:
            held = dosbox.replay_status().json()["held"]["keys"]
            time.sleep(0.05)
        assert held == ["KBD_leftctrl"]
    finally:
        r = dosbox.replay_cancel()
    data = r.json()
    assert data["cancelled"] is True
    assert data["released"]["keys"] == ["KBD_leftctrl"]
    assert dosbox.replay_status().json()["held"]["keys"] == []


# ---------------------------------------------------------------------------
# Sequence timing: frame on some events only, delays past one PIC hop
# ---------------------------------------------------------------------------

def test_input_sequence_rejects_frame_on_only_some_events(dosbox):
    r = dosbox.input_sequence([
        {"type": "key", "key": "KBD_a", "pressed": True, "frame": 0},
        {"type": "key", "key": "KBD_a", "pressed": False, "t": 500},
    ])
    assert r.status_code == 400
    assert "'frame'" in r.json()["error"]
    assert "1 of 2" in r.json()["error"]
    assert dosbox.replay_status().json()["active"] is False


def test_pic_sequence_waits_out_a_delay_longer_than_one_hop(dosbox):
    # 2.5 s is more than the PIC takes in one event at high cycle counts,
    # so the engine gets there in several hops. The release must come
    # neither early nor never.
    dosbox.replay_cancel()
    r = dosbox.input_sequence([
        {"type": "key", "key": "KBD_leftalt", "pressed": True, "delay_ms": 0},
        {"type": "key", "key": "KBD_leftalt", "pressed": False,
         "delay_ms": 2500},
    ])
    assert r.status_code == 200
    try:
        time.sleep(0.5)
        data = dosbox.replay_status().json()
        assert data["active"] is True
        assert data["dispatched"] == 1
        assert data["held"]["keys"] == ["KBD_leftalt"]

        data = wait_replay_finished(dosbox, timeout=30)
        assert data["dispatched"] == 2
        assert data["held"]["keys"] == []
    finally:
        dosbox.replay_cancel()


# ---------------------------------------------------------------------------
# Recorded mouse movement: position fields, cursor anchor
# ---------------------------------------------------------------------------

def _wait_mouse_position(dosbox, predicate, timeout=5):
    deadline = time.monotonic() + timeout
    position = dosbox.mouse_position().json()
    while time.monotonic() < deadline and not predicate(position):
        time.sleep(0.05)
        position = dosbox.mouse_position().json()
    return position


def test_mouse_move_with_normalised_position_places_the_cursor(dosbox):
    if not dosbox.mouse_position().json()["driver_started"]:
        pytest.skip("INT 33h driver not started, cursor position is not readable")

    def move_to(x_norm, y_norm):
        r = dosbox.input_sequence([{
            "type": "mouse_move", "x_rel": 0, "y_rel": 0,
            "x_norm": x_norm, "y_norm": y_norm,
            # As found in a recording dump; taken and not used.
            "host_x_abs": 12345.0, "host_y_abs": 54321.0,
        }])
        assert r.status_code == 200, r.text
        wait_replay_finished(dosbox)

    def at_origin(position):
        return position["x"] == 0 and position["y"] == 0

    def off_origin(position):
        return position["x"] > 0 and position["y"] > 0

    # Each move starts from the origin, so a position off it can only be
    # the move that was just sent, not one still waiting for its IRQ.
    move_to(0.0, 0.0)
    assert at_origin(_wait_mouse_position(dosbox, at_origin))

    move_to(1.0, 1.0)
    far = _wait_mouse_position(dosbox, off_origin)
    assert off_origin(far)

    move_to(0.0, 0.0)
    assert at_origin(_wait_mouse_position(dosbox, at_origin))

    # Half way, whatever the window size or capture state of this
    # instance: within a couple of text cells of the middle of the range.
    move_to(0.5, 0.5)
    middle = _wait_mouse_position(dosbox, off_origin)
    assert abs(middle["x"] - far["x"] / 2) <= 16
    assert abs(middle["y"] - far["y"] / 2) <= 16


@pytest.mark.parametrize("event", [
    {"type": "mouse_move", "x_norm": 0.5},
    {"type": "mouse_move", "x_norm": 1.5, "y_norm": 0.5},
    {"type": "mouse_move", "x_norm": "0.5", "y_norm": 0.5},
    {"type": "mouse_move", "x_norm": 0.5, "y_norm": 0.5, "x_abs": 1, "y_abs": 1},
    {"type": "mouse_move", "host_x_abs": "left"},
    {"type": "key", "key": "KBD_a", "x_norm": 0.5, "y_norm": 0.5},
])
def test_mouse_move_position_fields_are_validated(dosbox, event):
    r = dosbox.input_sequence([event])
    assert r.status_code == 400
    assert dosbox.replay_status().json()["active"] is False


def test_recording_anchors_the_cursor_ahead_of_the_first_mouse_event(dosbox):
    if not dosbox.mouse_position().json()["driver_started"]:
        pytest.skip("INT 33h driver not started, there is no cursor to anchor")

    assert dosbox.mouse_set_position(64, 48).status_code == 200
    start = dosbox.mouse_position().json()

    dosbox.recording_start()
    try:
        # A script's mouse_move is recorded like a host mouse move; moves
        # sent through /input/sequence are not.
        r = dosbox.script_load("dosbox.mouse_move(8, 0)", name="anchor-move")
        assert r.status_code == 200, r.text
        assert dosbox.script_start().status_code == 200
        dosbox.wait_script_done()
    finally:
        r = dosbox.recording_stop(name="it-anchor-1")
    try:
        assert r.status_code == 200
        moves = [e for e in r.json()["events"] if e["type"] == "mouse_move"]
        assert len(moves) >= 2

        anchor = moves[0]
        assert (anchor["x_abs"], anchor["y_abs"]) == (start["x"], start["y"])
        assert "host_x_abs" not in anchor
        assert moves[1]["x_rel"] == 8
        assert "x_abs" not in moves[1]
        # Timed with the event it anchors, so replay still strips the
        # dead time before the first input.
        assert anchor["frame"] == moves[1]["frame"]

        # Somewhere else entirely: replay starts from the anchor, not here.
        assert dosbox.mouse_set_position(320, 160).status_code == 200
        r = dosbox.input_sequence_from_recording("it-anchor-1")
        assert r.status_code == 200
        wait_replay_finished(dosbox)
        replayed = _wait_mouse_position(
            dosbox, lambda p: p["x"] != 320 and p["y"] == start["y"])
        assert replayed["y"] == start["y"]
        assert start["x"] <= replayed["x"] < 320

        # The dump is a valid /input/sequence body as it is.
        r = dosbox.input_sequence(moves)
        assert r.status_code == 200, r.text
        wait_replay_finished(dosbox)
    finally:
        dosbox.recording_delete("it-anchor-1")


# ---------------------------------------------------------------------------
# Keys without a scancode, strict numbers, replay status
# ---------------------------------------------------------------------------

@pytest.mark.parametrize("name", ["KBD_NONE", "KBD_LAST", "kbd_none", ""])
def test_input_key_without_a_scancode_is_rejected(dosbox, name):
    # KBD_NONE was in the key table and ended the emulator when dispatched.
    for pressed in (True, False):
        r = dosbox.input_sequence(
            [{"type": "key", "key": name, "pressed": pressed}])
        assert r.status_code == 400, r.text
        assert "Unknown key" in r.json()["error"]
    wait_replay_finished(dosbox)
    assert dosbox.status().status_code == 200


def test_input_key_without_a_scancode_is_rejected_behind_valid_events(dosbox):
    before = dosbox.replay_status().json()
    r = dosbox.input_sequence([
        {"type": "key", "key": "KBD_a", "pressed": True, "frame": 0},
        {"type": "key", "key": "KBD_NONE", "pressed": True, "frame": 1},
    ])
    assert r.status_code == 400
    # Nothing of it was queued
    assert dosbox.replay_status().json()["total"] == before["total"]
    assert dosbox.status().status_code == 200


@pytest.mark.parametrize("frame", [
    "2.7", "2.0", "1e30", "-1e30", "1e400", "true", '"3"', "null", "[3]",
    "-1", "1000000001", "18446744073709551616",
])
def test_input_frame_must_be_a_plain_integer(dosbox, frame):
    # 2.7 used to be cut down to 2; converting 1e30 is undefined behaviour.
    r = dosbox.input_sequence_raw(
        '{"events": [{"type": "key", "key": "KBD_a", "frame": %s}]}' % frame)
    assert r.status_code == 400, r.text
    assert dosbox.status().status_code == 200


@pytest.mark.parametrize("field", ["t", "delay_ms"])
@pytest.mark.parametrize("value", ["true", '"5"', "null", "[5]", "{}"])
def test_input_time_must_be_a_number(dosbox, field, value):
    r = dosbox.input_sequence_raw(
        '{"events": [{"type": "key", "key": "KBD_a", "%s": %s}]}'
        % (field, value))
    assert r.status_code == 400, r.text
    assert field in r.json()["error"]


def test_a_request_that_queues_nothing_leaves_the_replay_status_alone(dosbox):
    r = dosbox.input_sequence([
        {"type": "key", "key": "KBD_leftshift", "pressed": True, "t": 0},
        {"type": "key", "key": "KBD_leftshift", "pressed": False, "t": 20},
    ])
    assert r.status_code == 200, r.text
    finished = wait_replay_finished(dosbox)
    assert finished["total"] == 2
    assert finished["dispatched"] == 2

    r = dosbox.input_sequence([])
    assert r.status_code == 200, r.text
    # Not one character of this maps to a key
    r = dosbox._post("/api/v1/input/type", json={"text": "\u0001\u0002\u20ac"})
    assert r.status_code == 200, r.text

    after = dosbox.replay_status().json()
    assert after["active"] is False
    assert after["total"] == 2
    assert after["dispatched"] == 2
    assert after["engine"] == finished["engine"]


# ---------------------------------------------------------------------------
# Wait: strict numbers
# ---------------------------------------------------------------------------

@pytest.mark.parametrize("body", [
    {"for": "memory", "addr": 0x500, "value": 0, "width": 2.9},
    {"for": "memory", "addr": 0x500, "value": 0, "width": "2"},
    {"for": "memory", "addr": 0x500, "value": 0, "width": True},
    {"for": "memory", "addr": 0x500, "value": 0, "width": 3},
    {"for": "memory", "addr": 0x500, "value": 0, "width": 0},
    {"for": "memory", "addr": 1280.5, "value": 0},
    {"for": "memory", "addr": -1, "value": 0},
    {"for": "memory", "addr": 1e30, "value": 0},
    {"for": "memory", "addr": 0x500, "value": 0.5},
    {"for": "memory", "addr": 0x500, "value": 256},
    {"for": "memory", "addr": 0x500, "value": 65536, "width": 2},
    {"for": "memory", "addr": 0x500, "value": 0, "timeout_ms": 100.5},
    {"for": "memory", "addr": 0x500, "value": 0, "timeout_ms": "100"},
    {"for": "memory", "addr": 0x500, "value": 0, "timeout_ms": 1e30},
    {"for": "frames", "count": 1.5},
    {"for": "frames", "count": True},
    {"for": "frames", "count": 1e30},
    {"for": "frames", "count": 0},
])
def test_wait_numbers_must_be_plain_integers_in_range(dosbox, body):
    r = dosbox._post("/api/v1/wait", json=body)
    assert r.status_code == 400, r.text
    assert "error" in r.json()


def test_wait_memory_still_takes_valid_integers(dosbox):
    data = dosbox.memory_read(0x500, 2).content
    value = data[0] | (data[1] << 8)
    r = dosbox._post("/api/v1/wait", json={
        "for": "memory", "addr": 0x500, "value": value, "width": 2,
        "timeout_ms": 1000})
    assert r.status_code == 200, r.text
    assert r.json()["satisfied"] is True


# ---------------------------------------------------------------------------
# DOS internals, frame errors, directory browser
# ---------------------------------------------------------------------------

def test_dos_internals_mcb_type_is_a_letter(dosbox):
    r = dosbox.dos_internals()
    assert r.status_code == 200
    blocks = r.json()["memoryMap"]
    assert blocks
    for block in blocks:
        assert block["type"] in ("M", "Z"), block
    # The chain ends with the one Z block
    assert [b["type"] for b in blocks].count("Z") == 1
    assert blocks[-1]["type"] == "Z"


@pytest.mark.parametrize("params", [
    {"format": "gif"},
    {"format": "png", "crop_x": "0", "crop_y": "0",
     "crop_w": "100000", "crop_h": "8"},
    {"format": "png", "scale": "0"},
    {"format": "jpeg", "quality": "abc"},
])
def test_frame_error_carries_no_etag(dosbox, params):
    r = dosbox._get("/api/v1/video/frame", params=params)
    assert r.status_code == 400, r.text
    assert "ETag" not in r.headers


def test_mount_directories_empty_path_is_not_the_list_of_bases(dosbox):
    listing = dosbox._get("/api/v1/mount/directories")
    assert listing.status_code == 200

    # An empty value is a path like any other, and it is outside.
    r = dosbox._get("/api/v1/mount/directories", params={"path": ""})
    assert r.status_code == 403, r.text
    assert "entries" not in r.json()


# ---------------------------------------------------------------------------
# Directory mounts made through the API
# ---------------------------------------------------------------------------

def _dir_free_bytes(client, drive):
    client.wait_shell()
    wait_replay_finished(client)
    assert client.type_string(f"cls\ndir {drive}:\n", delay_ms=40).status_code == 200
    wait_replay_finished(client)
    deadline = time.monotonic() + 10
    text = ""
    while time.monotonic() < deadline:
        text = client.screen_text().json().get("text", "")
        lines = [line for line in text.splitlines() if line.strip()]
        # The listing ends with the free space, in whatever language the
        # host is set to, and the prompt comes back after it.
        if (len(lines) > 3 and lines[0].rstrip().endswith(f"dir {drive}:")
                and lines[-1].rstrip().endswith(">")):
            match = re.search(r"\d[\d.,' ]*\d|\d", lines[-2].split(")")[-1])
            assert match, text
            return int(re.sub(r"\D", "", match.group(0)))
        time.sleep(0.1)
    pytest.fail(f"no listing after dir {drive}:\n{text}")


def test_api_mounted_directory_reports_free_space(dosbox_e2e, tmp_path):
    # Mounted with a zero geometry, INT 21h AH=36h said 0 bytes free and
    # installers refused the drive.
    data_dir = tmp_path / "data"
    data_dir.mkdir()
    (data_dir / "HELLO.TXT").write_text("hi")

    inst = dosbox_e2e(allowed_bases=[data_dir],
                      autoexec_lines=[f'mount e "{data_dir}"'])
    client = inst.client
    r = client.drive_mount("D", str(data_dir))
    assert r.status_code == 200, r.text

    api_free = _dir_free_bytes(client, "d")
    assert api_free > 0
    # The same as a drive the guest's own MOUNT made
    assert _dir_free_bytes(client, "e") == api_free


# ---------------------------------------------------------------------------
# Shutdown with a client that will not go away
# ---------------------------------------------------------------------------

def _connect(client):
    target = urlsplit(client.base_url)
    # The listen backlog is short, so a burst of connects on a busy host
    # can get one reset before the server has accepted the earlier ones.
    for _ in range(20):
        try:
            return socket.create_connection(
                (target.hostname, target.port), timeout=5)
        except ConnectionResetError:
            time.sleep(0.05)
    return socket.create_connection((target.hostname, target.port), timeout=5)


def _trickle(sock, stop):
    try:
        while not stop.wait(0.2):
            sock.sendall(b"a")
    except OSError:
        pass


def _shutdown_seconds(inst):
    started = time.monotonic()
    assert inst.client.shutdown().status_code == 200
    try:
        inst.proc.wait(timeout=20)
    except subprocess.TimeoutExpired:
        pytest.fail("the emulator was still running 20 s after shutdown")
    return time.monotonic() - started


# Each read of a request has its own timeout, so a client sending a byte
# now and then was never timed out, and quitting waited on it for good.
def test_a_trickling_client_does_not_hold_up_shutdown(dosbox_e2e):
    inst = dosbox_e2e()
    stop = threading.Event()
    socks = []
    threads = []
    try:
        for _ in range(4):
            sock = _connect(inst.client)
            sock.sendall(b"GET / HTTP/1.1\r\nHost: 127.0.0.1\r\nX: ")
            thread = threading.Thread(target=_trickle, args=(sock, stop))
            thread.start()
            socks.append(sock)
            threads.append(thread)
        # One that sends nothing at all, and one in the middle of a body
        socks.append(_connect(inst.client))
        body = _connect(inst.client)
        body.sendall(b"POST /api/v1/input/sequence HTTP/1.1\r\n"
                     b"Host: 127.0.0.1\r\n"
                     b"Content-Length: 1000\r\n\r\n{")
        socks.append(body)
        time.sleep(0.5)

        assert _shutdown_seconds(inst) < 3.0
    finally:
        stop.set()
        for thread in threads:
            thread.join(timeout=2)
        for sock in socks:
            sock.close()


def test_a_client_that_does_not_read_does_not_hold_up_shutdown(dosbox_e2e):
    inst = dosbox_e2e()
    token = inst.client.session.headers["Authorization"]
    socks = []
    try:
        for _ in range(4):
            sock = _connect(inst.client)
            # Small receive buffer, many large answers, none of it read
            sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
            request = (
                "GET /api/v1/memory/0?len=1048576 HTTP/1.1\r\n"
                "Host: 127.0.0.1\r\n"
                f"Authorization: {token}\r\n\r\n"
            ).encode()
            sock.sendall(request * 8)
            socks.append(sock)
        time.sleep(0.5)

        assert _shutdown_seconds(inst) < 3.0
    finally:
        for sock in socks:
            sock.close()


def test_stalled_connections_do_not_starve_other_clients(dosbox_e2e):
    inst = dosbox_e2e()
    socks = []
    try:
        for _ in range(16):
            sock = _connect(inst.client)
            sock.sendall(b"GET / HTTP/1.1\r\nHost: 127.0.0.1\r\nX: ")
            socks.append(sock)
        started = time.monotonic()
        assert inst.client.status().status_code == 200
        assert time.monotonic() - started < 2.0
    finally:
        for sock in socks:
            sock.close()


# ---------------------------------------------------------------------------
# Releases that come from outside the running chain
# ---------------------------------------------------------------------------

def _run_script(client, source, name):
    # One load every two seconds is all the server takes
    deadline = time.monotonic() + 10
    r = client.script_load(source, name=name)
    while r.status_code == 429 and time.monotonic() < deadline:
        time.sleep(0.25)
        r = client.script_load(source, name=name)
    assert r.status_code == 200, r.text
    assert client.script_start().status_code == 200
    client.wait_script_done()


@pytest.mark.parametrize("timing", [
    ({"delay_ms": 0}, {"delay_ms": 20000}),
    ({"frame": 0}, {"frame": 4000}),
])
def test_a_release_from_a_script_clears_what_a_running_chain_holds(dosbox, timing):
    # Only the set of a finished chain was cleared: a running one went on
    # listing the key and released it a second time when cancelled.
    dosbox.replay_cancel()
    first, last = timing
    r = dosbox.input_sequence([
        {"type": "key", "key": "KBD_leftalt", "pressed": True, **first},
        {"type": "key", "key": "KBD_leftalt", "pressed": False, **last},
    ])
    assert r.status_code == 200, r.text
    try:
        deadline = time.monotonic() + 5
        data = {}
        while time.monotonic() < deadline:
            data = dosbox.replay_status().json()
            if data["held"]["keys"]:
                break
            time.sleep(0.02)
        assert data["held"]["keys"] == ["KBD_leftalt"]
        assert data["active"] is True

        _run_script(dosbox, 'dosbox.key("KBD_leftalt", false)', "let-go")

        data = dosbox.replay_status().json()
        assert data["active"] is True
        assert data["dispatched"] == 1
        assert data["held"]["keys"] == []
    finally:
        r = dosbox.replay_cancel()
    assert r.status_code == 200
    assert dosbox.replay_status().json()["held"]["keys"] == []


def test_recording_anchors_the_cursor_again_after_a_pause(dosbox):
    if not dosbox.mouse_position().json()["driver_started"]:
        pytest.skip("INT 33h driver not started, there is no cursor to anchor")

    assert dosbox.mouse_set_position(64, 48).status_code == 200
    dosbox.recording_start()
    try:
        _run_script(dosbox, "dosbox.mouse_move(8, 0)", "before-pause")

        r = dosbox.recording_pause()
        assert r.status_code == 200
        assert r.json()["status"] == "paused"
        # Not recorded: the cursor is somewhere else when recording resumes
        assert dosbox.mouse_set_position(320, 160).status_code == 200
        resumed_at = dosbox.mouse_position().json()
        r = dosbox.recording_pause()
        assert r.json()["status"] == "recording"

        _run_script(dosbox, "dosbox.mouse_move(8, 0)", "after-pause")
    finally:
        r = dosbox.recording_stop()
    assert r.status_code == 200
    moves = [e for e in r.json()["events"] if e["type"] == "mouse_move"]
    anchors = [e for e in moves if "x_abs" in e]
    assert len(anchors) == 2, moves
    assert (anchors[1]["x_abs"], anchors[1]["y_abs"]) == (
        resumed_at["x"], resumed_at["y"])
    # Ahead of the move it anchors, which is its own event
    index = moves.index(anchors[1])
    assert moves[index + 1]["x_rel"] == 8
    assert "x_abs" not in moves[index + 1]


def test_batch_cpu_read_carries_the_emulated_time(dosbox):
    first = dosbox.batch([{"op": "cpu_read"}])
    assert first.status_code == 200, first.text
    time.sleep(0.3)
    second = dosbox.batch([{"op": "cpu_read"}])
    assert second.status_code == 200, second.text

    t1 = first.json()["results"][0]["emulated_time_ms"]
    t2 = second.json()["results"][0]["emulated_time_ms"]
    assert isinstance(t1, float) and isinstance(t2, float)
    assert t2 > t1 >= 0
