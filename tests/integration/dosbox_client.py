import base64
import http.client
import subprocess
import time
from pathlib import Path
from urllib.parse import urlsplit

import requests


def kill_and_reap(proc):
    """Kill the child if it is still running, then collect its exit status."""
    if proc.poll() is None:
        proc.kill()
    try:
        proc.wait(timeout=3)
    except subprocess.TimeoutExpired:
        pass


class DosboxClient:
    """Thin wrapper for the dosbox-automation REST API."""

    def __init__(self, base_url: str, token: str = "", timeout: float = 10.0):
        self.base_url = base_url.rstrip("/")
        self.timeout = timeout
        self.session = requests.Session()
        self.session.headers["Host"] = "127.0.0.1"
        if token:
            self.session.headers["Authorization"] = f"Bearer {token}"

    def _url(self, path: str) -> str:
        return f"{self.base_url}{path}"

    def _get(self, path: str, **kwargs) -> requests.Response:
        return self.session.get(self._url(path), timeout=self.timeout, **kwargs)

    def _post(self, path: str, **kwargs) -> requests.Response:
        return self.session.post(self._url(path), timeout=self.timeout, **kwargs)

    def _put(self, path: str, **kwargs) -> requests.Response:
        return self.session.put(self._url(path), timeout=self.timeout, **kwargs)

    def _delete(self, path: str, **kwargs) -> requests.Response:
        return self.session.delete(self._url(path), timeout=self.timeout, **kwargs)

    # --- Status & Info ---

    def status(self) -> requests.Response:
        return self._get("/api/v1/status")

    def program_state(self) -> requests.Response:
        return self._get("/api/v1/program/state")

    def dosbox_info(self) -> requests.Response:
        return self._get("/api/v1/dosbox/info")

    # --- CPU ---

    def cpu_state(self) -> requests.Response:
        return self._get("/api/v1/cpu/state")

    # --- DOS ---

    def dos_internals(self) -> requests.Response:
        return self._get("/api/v1/dos/internals")

    # --- Input ---

    def input_sequence(self, events: list[dict]) -> requests.Response:
        return self._post("/api/v1/input/sequence", json={"events": events})

    def input_sequence_raw(self, body: str) -> requests.Response:
        return self._post(
            "/api/v1/input/sequence",
            data=body,
            headers={"Content-Type": "application/json"},
        )

    def press_key(self, key: str, pressed: bool = True) -> requests.Response:
        return self.input_sequence(
            [{"type": "key", "key": key, "pressed": pressed}]
        )

    def type_string(self, text: str, delay_ms: float = 80) -> requests.Response:
        key_map = {c: f"KBD_{c}" for c in "abcdefghijklmnopqrstuvwxyz0123456789"}
        key_map[" "] = "KBD_space"
        key_map["\n"] = "KBD_enter"
        key_map["\r"] = "KBD_enter"
        key_map["\\"] = "KBD_backslash"
        key_map["."] = "KBD_period"
        key_map[","] = "KBD_comma"
        key_map["-"] = "KBD_minus"
        key_map["="] = "KBD_equals"
        key_map["/"] = "KBD_slash"

        shifted = {
            ":": "KBD_semicolon",
            "!": "KBD_1",
            "@": "KBD_2",
            "#": "KBD_3",
            "$": "KBD_4",
            "%": "KBD_5",
            "^": "KBD_6",
            "&": "KBD_7",
            "*": "KBD_8",
            "(": "KBD_9",
            ")": "KBD_0",
            "_": "KBD_minus",
            "+": "KBD_equals",
            "?": "KBD_slash",
        }

        events = []
        t = 0.0
        for ch in text:
            lower = ch.lower()
            need_shift = ch in shifted or (ch.isalpha() and ch.isupper())
            k = shifted.get(ch) or key_map.get(lower)
            if k:
                if need_shift:
                    events.append({"t": t, "type": "key", "key": "KBD_leftshift", "pressed": True})
                events.append({"t": t, "type": "key", "key": k, "pressed": True})
                events.append(
                    {"t": t + delay_ms / 2, "type": "key", "key": k, "pressed": False}
                )
                if need_shift:
                    events.append({"t": t + delay_ms / 2, "type": "key", "key": "KBD_leftshift", "pressed": False})
                t += delay_ms
        return self.input_sequence(events)

    def replay_status(self) -> requests.Response:
        return self._get("/api/v1/input/replay/status")

    def replay_cancel(self) -> requests.Response:
        return self._delete("/api/v1/input/replay")

    def mouse_position(self) -> requests.Response:
        return self._get("/api/v1/input/mouse")

    def mouse_set_position(self, x, y) -> requests.Response:
        return self._post("/api/v1/input/mouse", json={"x": x, "y": y})

    def mouse_set_position_raw(self, body: str) -> requests.Response:
        return self._post(
            "/api/v1/input/mouse",
            data=body,
            headers={"Content-Type": "application/json"},
        )

    # --- Recording ---

    def recording_start(self) -> requests.Response:
        return self._post("/api/v1/input/record/start")

    def recording_pause(self) -> requests.Response:
        return self._post("/api/v1/input/record/pause")

    def recording_stop(self, name: str | None = None,
                        include_events: bool | None = None) -> requests.Response:
        params = {}
        if name is not None:
            params["name"] = name
        if include_events is not None:
            params["include_events"] = "true" if include_events else "false"
        return self._post("/api/v1/input/record/stop", params=params)

    def recording_status(self) -> requests.Response:
        return self._get("/api/v1/input/record/status")

    def recordings_list(self) -> requests.Response:
        return self._get("/api/v1/input/recordings")

    def recording_delete(self, name: str) -> requests.Response:
        return self._delete(f"/api/v1/input/recordings/{name}")

    def input_sequence_from_recording(self, name: str) -> requests.Response:
        return self._post("/api/v1/input/sequence", json={"recording": name})

    # --- Video capture ---

    def capture_video_start(self, mode: str = "raw") -> requests.Response:
        return self._post("/api/v1/capture/video/start", json={"mode": mode})

    def capture_video_stop(self) -> requests.Response:
        return self._post("/api/v1/capture/video/stop")

    def capture_compression(self) -> requests.Response:
        return self._get("/api/v1/capture/video/compression")

    def capture_compression_set(self, **levels) -> requests.Response:
        return self._put("/api/v1/capture/video/compression", json=levels)

    def capture_compression_set_raw(self, body: dict) -> requests.Response:
        return self._put("/api/v1/capture/video/compression", json=body)

    # --- Video ---

    def frame(self, fmt: str = "jpeg", quality: int = 98, mode: str = None,
              png_level: int = None, scale: int = None,
              crop: tuple[int, int, int, int] = None) -> requests.Response:
        params = {"format": fmt, "quality": str(quality)}
        if mode is not None:
            params["mode"] = mode
        if png_level is not None:
            params["png_level"] = str(png_level)
        if scale is not None:
            params["scale"] = str(scale)
        if crop is not None:
            x, y, w, h = crop
            params["crop_x"] = str(x)
            params["crop_y"] = str(y)
            params["crop_w"] = str(w)
            params["crop_h"] = str(h)
        return self._get("/api/v1/video/frame", params=params)

    def frame_info(self) -> requests.Response:
        return self._get("/api/v1/video/frame/info")

    def screen_text(self) -> requests.Response:
        return self._get("/api/v1/video/text")

    def capture_frame(self, path: Path, fmt: str = "jpeg") -> Path:
        r = self.frame(fmt=fmt)
        r.raise_for_status()
        path.write_bytes(r.content)
        return path

    # --- Drive ---

    def drive_list(self) -> requests.Response:
        return self._get("/api/v1/drive")

    def drive_swap(self, drive: str, image: str) -> requests.Response:
        return self._post("/api/v1/drive/swap", json={"drive": drive, "image": image})

    def drive_swap_raw(self, body: str) -> requests.Response:
        return self._post(
            "/api/v1/drive/swap",
            data=body,
            headers={"Content-Type": "application/json"},
        )

    def drive_mount(self, drive: str, path: str, readonly: bool = False,
                    label: str = None) -> requests.Response:
        body = {"drive": drive, "path": path}
        if readonly:
            body["readonly"] = readonly
        if label is not None:
            body["label"] = label
        return self._post("/api/v1/drive/mount", json=body)

    def drive_mount_raw(self, body: str) -> requests.Response:
        return self._post(
            "/api/v1/drive/mount",
            data=body,
            headers={"Content-Type": "application/json"},
        )

    # --- Mount Policy ---

    def mount_lock(self) -> requests.Response:
        return self._post("/api/v1/mount/lock")

    def mount_lock_status(self) -> requests.Response:
        return self._get("/api/v1/mount/lock")

    # --- Memory ---

    def memory_read(self, offset: int, length: int) -> requests.Response:
        return self._get(f"/api/v1/memory/{offset}/{length}")

    def memory_read_json(self, offset: int, length: int) -> requests.Response:
        return self._get(
            f"/api/v1/memory/{offset}/{length}",
            headers={"Accept": "application/json"},
        )

    def memory_read_segment_json(self, segment, offset: int, length: int) -> requests.Response:
        # segment may be a register name (cs/ss/ds/es/fs/gs, resolved on
        # the emulation thread) or a numeric paragraph value.
        return self._get(
            f"/api/v1/memory/{segment}/{offset}/{length}",
            headers={"Accept": "application/json"},
        )

    def memory_write(
        self, offset: int, data: bytes, if_match: bytes | None = None
    ) -> requests.Response:
        headers = {"Content-Type": "application/octet-stream"}
        if if_match is not None:
            headers["If-Match"] = base64.b64encode(if_match).decode()
        return self._put(f"/api/v1/memory/{offset}", data=data, headers=headers)

    def memory_write_segment(self, segment, offset: int, data: bytes) -> requests.Response:
        return self._put(
            f"/api/v1/memory/{segment}/{offset}",
            data=data,
            headers={"Content-Type": "application/octet-stream"},
        )

    def memory_allocate(
        self, size: int, area: str = "CONV", strategy: str = "BEST_FIT"
    ) -> requests.Response:
        return self._post(
            "/api/v1/memory/allocate",
            json={"size": size, "area": area, "strategy": strategy},
        )

    def memory_free(self, addr: int) -> requests.Response:
        return self._post("/api/v1/memory/free", json={"addr": addr})

    def memory_snapshot(self, start: int, end: int) -> requests.Response:
        return self._post(
            "/api/v1/memory/snapshot", json={"start": start, "end": end}
        )

    def memory_diff(
        self,
        handle: int,
        op: str,
        width: int | None = None,
        limit: int | None = None,
    ) -> requests.Response:
        body = {"handle": handle, "op": op}
        if width is not None:
            body["width"] = width
        if limit is not None:
            body["limit"] = limit
        return self._post("/api/v1/memory/diff", json=body)

    # --- Batch ---

    def batch(self, ops: list, on_error: str | None = None) -> requests.Response:
        body = {"ops": ops}
        if on_error is not None:
            body["on_error"] = on_error
        return self._post("/api/v1/batch", json=body)

    # --- Control ---

    def shutdown(self) -> requests.Response:
        return self._post("/api/v1/control/shutdown")

    # --- Helpers ---

    def wait_ready(self, timeout: float = 10.0):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            try:
                # /status is served before the emulation loop starts.
                # A bridged read proves the emulator can actually run commands.
                r = self.cpu_state()
                if r.status_code == 200:
                    return
                if r.status_code != 503 or not r.json().get("retryable"):
                    raise RuntimeError(f"DOSBox readiness failed: {r.status_code}: {r.text}")
            except (requests.ConnectionError, requests.Timeout):
                pass
            time.sleep(0.2)
        raise TimeoutError(f"DOSBox webserver not ready after {timeout}s")

    def wait_program(self, name: str, timeout: float = 15.0):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            r = self.program_state()
            if r.status_code == 200:
                state = r.json()
                if name.lower() in state.get("segment_name", "").lower():
                    return state
            time.sleep(0.5)
        raise TimeoutError(f"Program '{name}' not detected after {timeout}s")

    def wait_shell(self, timeout: float = 15.0):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            r = self.program_state()
            if r.status_code == 200:
                state = r.json()
                if state.get("is_shell"):
                    return state
            time.sleep(0.5)
        raise TimeoutError(f"Shell not detected after {timeout}s")

    def get_with_host(self, path: str, host: str) -> requests.Response:
        headers = {"Host": host}
        if "Authorization" in self.session.headers:
            headers["Authorization"] = self.session.headers["Authorization"]
        return self.session.get(
            self._url(path),
            timeout=self.timeout,
            headers=headers,
        )

    def get_raw_path(self, path: str, with_token: bool = True):
        """GET a request target exactly as given.

        requests folds dot segments out of the path before sending, so a
        traversal test that goes through it never puts ".." on the wire.
        Returns (status, body bytes).
        """
        target = urlsplit(self.base_url)
        conn = http.client.HTTPConnection(
            target.hostname, target.port, timeout=self.timeout
        )
        try:
            conn.putrequest("GET", path, skip_host=True)
            conn.putheader("Host", "127.0.0.1")
            if with_token and "Authorization" in self.session.headers:
                conn.putheader("Authorization",
                               self.session.headers["Authorization"])
            conn.endheaders()
            response = conn.getresponse()
            return response.status, response.read()
        finally:
            conn.close()

    def get_without_token(self, path: str) -> requests.Response:
        headers = {"Host": "127.0.0.1"}
        return requests.get(
            self._url(path), timeout=self.timeout, headers=headers
        )

    # --- Lua Scripting ---

    def script_load(self, source: str, name: str = "test",
                    seed: int | None = None,
                    debug: bool = False) -> requests.Response:
        params = {"name": name}
        if seed is not None:
            params["seed"] = str(seed)
        if debug:
            params["debug"] = "true"
        return self._post(
            "/api/v1/script/load",
            params=params,
            data=source,
            headers={"Content-Type": "text/plain"},
        )

    def script_start(self) -> requests.Response:
        return self._post("/api/v1/script/start")

    def script_stop(self) -> requests.Response:
        return self._post("/api/v1/script/stop")

    def script_status(self) -> requests.Response:
        return self._get("/api/v1/script/status")

    def script_log(self) -> requests.Response:
        return self._get("/api/v1/script/log")

    def wait_script_done(self, timeout: float = 30.0) -> dict:
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            r = self.script_status()
            if r.status_code == 200:
                data = r.json()
                if data["state"] in ("completed", "error"):
                    return data
            time.sleep(0.2)
        # Stop the still-running script before giving up. A module-scoped
        # fixture is shared across tests, so a script left running would make
        # every later script_load return 400 "a script is already running" and
        # cascade failures through the rest of the file.
        try:
            self.script_stop()
        except requests.RequestException:
            pass
        raise TimeoutError(f"Script did not finish within {timeout}s")

    # --- Video Capture ---

    def capture_start(self, mode: str | None = None,
                       compression: int | None = None) -> requests.Response:
        body = {}
        if mode is not None:
            body["mode"] = mode
        if compression is not None:
            body["compression"] = compression
        if body:
            return self._post("/api/v1/capture/video/start", json=body)
        return self._post("/api/v1/capture/video/start")

    def capture_stop(self) -> requests.Response:
        return self._post("/api/v1/capture/video/stop")

    def capture_status(self) -> requests.Response:
        return self._get("/api/v1/capture/video/status")
