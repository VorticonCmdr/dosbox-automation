# This file is part of the dosbox-automation Project.
# License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
#

"""Integration tests for the ZMBV video capture REST endpoints."""

import struct
import time
from pathlib import Path

import pytest


def test_capture_status_when_idle(dosbox_e2e):
    # A fresh instance: the status keeps the last capture's numbers past
    # its stop, so on the shared one this only held when run first.
    r = dosbox_e2e().client.capture_status()
    assert r.status_code == 200
    body = r.json()
    assert body["capturing"] is False
    assert body["frames"] == 0
    assert body["bytes_written"] == 0
    assert body["elapsed_ms"] == 0
    assert "path" not in body


def test_capture_start_stop(dosbox):
    r = dosbox.capture_start()
    assert r.status_code == 200

    r = dosbox.capture_status()
    assert r.status_code == 200
    assert r.json()["capturing"] is True

    r = dosbox.capture_stop()
    assert r.status_code == 200

    r = dosbox.capture_status()
    assert r.status_code == 200
    assert r.json()["capturing"] is False


def test_capture_status_reports_path_frames_and_elapsed_after_a_run(dosbox):
    r = dosbox.capture_start()
    assert r.status_code == 200

    time.sleep(0.5)

    r = dosbox.capture_status()
    assert r.status_code == 200
    body = r.json()
    assert body["path"].endswith(".avi")
    assert body["frames"] > 0
    assert body["bytes_written"] > 0
    assert body["elapsed_ms"] > 0

    dosbox.capture_stop()

    # Retained past the stop, since checking status right after stopping
    # is the normal sequence.
    r = dosbox.capture_status()
    assert r.status_code == 200
    stopped_body = r.json()
    assert stopped_body["capturing"] is False
    assert stopped_body["path"] == body["path"]
    assert stopped_body["frames"] > 0

    # elapsed_ms is frozen at the recording's real duration, not still
    # climbing with wall-clock time since the stop.
    time.sleep(0.5)
    r = dosbox.capture_status()
    assert r.json()["elapsed_ms"] == stopped_body["elapsed_ms"]


def test_capture_start_with_mode_and_compression(dosbox):
    r = dosbox.capture_start(mode="raw", compression=3)
    assert r.status_code == 200
    assert r.json()["compression"] == 3

    r = dosbox.capture_status()
    assert r.json()["compression_level"] == 3

    dosbox.capture_stop()

    # Restore the default so this test doesn't leak state into others.
    dosbox.capture_start(mode="raw", compression=9)
    dosbox.capture_stop()


def test_capture_start_with_compression_rejected_while_recording(dosbox):
    r = dosbox.capture_start()
    assert r.status_code == 200

    r = dosbox.capture_start(compression=5)
    assert r.status_code == 409

    dosbox.capture_stop()


def test_capture_double_start(dosbox):
    r = dosbox.capture_start()
    assert r.status_code == 200

    # The running capture keeps its own mode; a second start must not
    # answer 200 with a mode that was never applied.
    r = dosbox.capture_start(mode="rendered")
    assert r.status_code == 409
    assert dosbox.capture_status().json()["capturing"] is True
    assert dosbox.capture_status().json()["mode"] == "raw"

    r = dosbox.capture_stop()
    assert r.status_code == 200
    assert r.json()["status"] == "stopped"


def test_capture_stop_when_not_recording(dosbox):
    r = dosbox.capture_stop()
    assert r.status_code == 200
    assert r.json()["status"] == "not_capturing"


def test_capture_from_lua(dosbox):
    time.sleep(2.1)  # rate limiter
    r = dosbox.script_load(
        "dosbox.capture_start()\n"
        "dosbox.wait_frames(10)\n"
        "dosbox.capture_stop()\n"
        "dosbox.output.done = 'yes'\n",
        name="capture-lua",
    )
    assert r.status_code == 200

    dosbox.script_start()
    data = dosbox.wait_script_done()
    assert data["state"] == "completed"
    assert data["output"]["done"] == "yes"


def _wait_capture(client, predicate, timeout=10.0):
    deadline = time.monotonic() + timeout
    body = {}
    while time.monotonic() < deadline:
        body = client.capture_status().json()
        if predicate(body):
            return body
        time.sleep(0.05)
    pytest.fail(f"capture status never got there: {body}")


# These need a capture that keeps going. The free space guard would
# stop it on a nearly full disk, which is not what they are about.
NO_FREE_SPACE_GUARD = ["capture_min_free_space_mb=0"]


def test_capture_status_is_reset_when_the_next_capture_starts(dosbox_e2e):
    # While the next capture waited for its first frame, the status
    # still gave the path and the counts of the one before.
    client = dosbox_e2e(extra_sets=NO_FREE_SPACE_GUARD).client

    assert client.capture_start().status_code == 200
    first = _wait_capture(client, lambda b: b["frames"] > 2 and "path" in b)
    assert client.capture_stop().status_code == 200
    stopped = _wait_capture(client, lambda b: b["capturing"] is False)
    assert stopped["path"] == first["path"]
    assert stopped["frames"] >= first["frames"]

    assert client.capture_start().status_code == 200
    try:
        after = client.capture_status().json()
        assert after["capturing"] is True
        assert after.get("path") != first["path"]
        assert after["frames"] < stopped["frames"]
        assert after["bytes_written"] < stopped["bytes_written"]

        second = _wait_capture(client, lambda b: "path" in b)
        assert second["path"] != first["path"]
    finally:
        client.capture_stop()


def _riff_chunks(data, start, end):
    pos = start
    while pos + 8 <= end:
        tag = data[pos:pos + 4]
        size = struct.unpack_from("<I", data, pos + 4)[0]
        yield tag, pos + 8, size
        pos += 8 + size + (size & 1)


def _avi_audio(path):
    """(rate, length in sample frames, bytes in all 01wb chunks) of an AVI."""
    data = Path(path).read_bytes()
    assert data[:4] == b"RIFF" and data[8:12] == b"AVI "

    audio_header = None
    audio_bytes = 0
    for tag, body, size in _riff_chunks(data, 12, len(data)):
        if tag != b"LIST":
            continue
        kind = data[body:body + 4]
        if kind == b"hdrl":
            for tag2, body2, size2 in _riff_chunks(data, body + 4, body + size):
                if tag2 != b"LIST" or data[body2:body2 + 4] != b"strl":
                    continue
                for tag3, body3, _ in _riff_chunks(data, body2 + 4, body2 + size2):
                    if tag3 == b"strh" and data[body3:body3 + 4] == b"auds":
                        # AVISTREAMHEADER: dwScale, dwRate, dwStart, dwLength
                        audio_header = struct.unpack_from("<IIII", data, body3 + 20)
        elif kind == b"movi":
            for tag2, _, size2 in _riff_chunks(data, body + 4, body + size):
                if tag2 == b"01wb":
                    audio_bytes += size2
    assert audio_header is not None, "no audio stream header"
    scale, rate, _, length = audio_header
    return scale, rate, length, audio_bytes


def test_avi_audio_stream_length_matches_the_audio_written(dosbox_e2e):
    # The header gave the size of the last audio chunk, not of all of them.
    client = dosbox_e2e(extra_sets=NO_FREE_SPACE_GUARD).client

    assert client.capture_start().status_code == 200
    running = _wait_capture(client, lambda b: b["frames"] > 20 and "path" in b)
    assert client.capture_stop().status_code == 200
    _wait_capture(client, lambda b: b["capturing"] is False)

    scale, rate, length, audio_bytes = _avi_audio(running["path"])
    # Players divide by the rate, with or without sound in the file
    assert scale > 0
    assert rate > 0
    # 16-bit stereo: four bytes to the sample frame
    assert length * 4 == audio_bytes
