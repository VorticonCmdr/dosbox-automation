import os
import secrets
import shutil
import socket
import subprocess
import sys
import textwrap
import threading
import time
from pathlib import Path

import pytest
import requests

from dosbox_bin import default_dosbox_bin
from dosbox_client import DosboxClient, kill_and_reap


def expected_config_dir(work_dir):
    """Where the engine actually creates its config dir for a HOME/
    XDG_CONFIG_HOME override pointed at work_dir, mirroring
    get_or_create_config_dir() (src/misc/cross.cpp) per platform.

    macOS ignores XDG_CONFIG_HOME entirely and always resolves to
    ~/Library/Preferences/dosbox-automation (confirmed live: the engine
    logs "WEBSERVER: Token written to <HOME>/Library/Preferences/..."
    even with XDG_CONFIG_HOME set) - only Linux/BSD and Windows honor
    XDG_CONFIG_HOME, which is what these fixtures set to work_dir/.config.
    """
    if sys.platform == "darwin":
        return work_dir / "Library" / "Preferences" / "dosbox-automation"
    return work_dir / ".config" / "dosbox-automation"


SETTING_SECTIONS = {
    "cpu_cycles": "cpu",
    "cpu_cycles_protected": "cpu",
    "cpu_throttle": "cpu",
    "cpu_type": "cpu",
    "keyboard_layout": "dos",
    "machine": "dosbox",
    "memsize": "dosbox",
    "output": "sdl",
    "joysticktype": "joystick",
}

DOSBOX_BIN = default_dosbox_bin()

WORKSPACE = Path(__file__).resolve().parents[2] / ".workspace" / "test-runs"

# Work dirs of dosbox_e2e instances are removed when their test passes
# and kept when it fails. Only dirs carrying this marker are ever
# removed, so nothing a person put under test-runs by hand is touched.
RUN_DIR_PREFIX = "e2e-"
RUN_DIR_MARKER = ".e2e-run"
KEPT_RUN_DIRS = 20
# A dir younger than this may belong to a session running in parallel.
MIN_PRUNE_AGE_S = 600


def is_own_run_dir(path):
    """True for a work dir this file created and may therefore remove."""
    return (
        path.parent == WORKSPACE
        and path.name.startswith(RUN_DIR_PREFIX)
        and not path.is_symlink()
        and (path / RUN_DIR_MARKER).is_file()
    )


def prune_old_run_dirs(keep=KEPT_RUN_DIRS, min_age_s=MIN_PRUNE_AGE_S):
    """Remove all but the newest kept run dirs of earlier, failed tests."""
    if not WORKSPACE.is_dir():
        return []

    def modified(path):
        try:
            return path.stat().st_mtime
        except OSError:
            return 0.0

    own = sorted(
        (p for p in WORKSPACE.glob(RUN_DIR_PREFIX + "*") if is_own_run_dir(p)),
        key=modified, reverse=True,
    )
    cutoff = time.time() - min_age_s
    removed = []
    for path in own[keep:]:
        if modified(path) > cutoff:
            continue
        shutil.rmtree(path, ignore_errors=True)
        removed.append(path)
    return removed


def pytest_sessionstart(session):
    prune_old_run_dirs()


@pytest.hookimpl(hookwrapper=True)
def pytest_runtest_makereport(item, call):
    # Lets a fixture's teardown see whether its test passed.
    outcome = yield
    report = outcome.get_result()
    if report.when == "call":
        item.call_report = report


def find_free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


class StderrCapture(threading.Thread):
    """Read stderr line by line, buffer output and optionally write to file."""

    def __init__(self, pipe, log_path=None):
        super().__init__(daemon=True)
        self.pipe = pipe
        self.ready = threading.Event()
        self.lines = []
        self._log_fh = open(log_path, "w") if log_path else None

    def run(self):
        for raw_line in self.pipe:
            line = raw_line.decode(errors="replace").rstrip()
            self.lines.append(line)
            if self._log_fh:
                self._log_fh.write(line + "\n")
                self._log_fh.flush()
            if "WEBSERVER:" in line and ("API token" in line or "Token written" in line):
                self.ready.set()
        if self._log_fh:
            self._log_fh.close()

    def get_output(self) -> str:
        return "\n".join(self.lines)


def wait_for_emulation_ready(client, proc, capture, timeout=15):
    """Do not leak the child process when startup fails before fixture yield."""
    try:
        client.wait_ready(timeout=timeout)
    except BaseException:
        kill_and_reap(proc)
        capture.join(timeout=2)
        raise


def reset_input_state(client, timeout=10.0):
    """Cancel any input chain and release what is held, wait until idle.

    Also stops a recording or a video capture a test left running. Tests
    on a shared instance start from the same input state this way,
    whatever ran before them.
    """
    client.replay_cancel()
    deadline = time.monotonic() + timeout
    while True:
        state = client.replay_status().json()
        held = state.get("held", {})
        if not state["active"] and not held.get("keys") and not held.get("buttons"):
            break
        if time.monotonic() > deadline:
            raise TimeoutError(f"input did not go idle: {state}")
        # A chain can dispatch a press between the cancel and the status.
        client.replay_cancel()
        time.sleep(0.02)

    if client.recording_status().json().get("recording"):
        client.recording_stop()
    if client.capture_status().json().get("capturing"):
        client.capture_stop()


@pytest.fixture(autouse=True)
def shared_instance_reset(request):
    """Put the module's shared instance back into a known state after a test."""
    uses_shared = "dosbox" in request.fixturenames
    client = request.getfixturevalue("dosbox") if uses_shared else None
    yield
    if client is None:
        return
    try:
        reset_input_state(client)
    except requests.ConnectionError:
        # The instance is gone; the test that lost it has already failed
        # and the next one will say so too.
        pass


@pytest.fixture(scope="module")
def dosbox(tmp_path_factory):
    """Start a headless DOSBox with webserver enabled, yield API client."""

    port = find_free_port()
    token = secrets.token_hex(32)

    work_dir = WORKSPACE / f"run-{port}"

    env = {
        **os.environ,
        # SDL3's "offscreen" driver aborts on macOS (no real display to
        # get a GL context from). "dummy" is the portable headless
        # choice - dosbox-mcp's lifecycle.py and run_riptide_demo.py in
        # this same repo already settled on it for the same reason.
        "SDL_VIDEODRIVER": "dummy",
        "SDL_AUDIODRIVER": "dummy",
        "HOME": str(work_dir),
        # HOME redirects the config dir on POSIX only; XDG_CONFIG_HOME
        # does it on Windows too (token file and logs must stay in the
        # per-test work dir on every platform)
        "XDG_CONFIG_HOME": str(work_dir / ".config"),
        "DOSBOX_API_TOKEN": token,
    }

    cmd = [
        DOSBOX_BIN,
        "--noprimaryconf",
        "--nolocalconf",
        "--set", "webserver_enabled=true",
        "--set", f"webserver_port={port}",
    ]

    proc = None
    capture = None

    # Whatever happens between here and the end of the test module, the
    # child must not outlive the fixture, nor its work dir.
    try:
        work_dir.mkdir(parents=True, exist_ok=True)
        proc = subprocess.Popen(
            cmd,
            env=env,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.PIPE,
            cwd=str(work_dir),
        )

        capture = StderrCapture(proc.stderr)
        capture.start()

        if not capture.ready.wait(timeout=15):
            pytest.fail(
                f"DOSBox webserver did not start within 15s:\n"
                f"{capture.get_output()[:2000]}"
            )

        client = DosboxClient(
            f"http://127.0.0.1:{port}", token=token
        )

        try:
            client.wait_ready(timeout=15)
            client.wait_shell(timeout=10)
        except (TimeoutError, RuntimeError):
            pytest.fail(
                f"DOSBox failed to reach shell:\n{capture.get_output()[:2000]}"
            )

        yield client

        try:
            client.shutdown()
            proc.wait(timeout=5)
        except Exception:
            # kill_and_reap() below deals with a child that is still up
            pass
    finally:
        if proc is not None:
            kill_and_reap(proc)
        if capture is not None:
            capture.join(timeout=2)
        shutil.rmtree(work_dir, ignore_errors=True)


class DosboxInstance:
    """A running headless DOSBox instance with its working directory."""

    def __init__(self, client, proc, capture_thread, work_dir,
                 conf_path=None):
        self.client = client
        self.proc = proc
        self.capture_thread = capture_thread
        self.work_dir = work_dir
        self.conf_path = conf_path

    def shutdown(self):
        """Stop the instance. Never raises: the child is killed if asking fails."""
        try:
            self.client.shutdown()
            self.proc.wait(timeout=5)
        except Exception:
            # kill_and_reap() below deals with a child that is still up
            pass
        finally:
            kill_and_reap(self.proc)
            self.capture_thread.join(timeout=2)
            # Clean up temp config if it was placed outside work_dir.
            remove_file(self.conf_path)


def remove_file(path):
    if path is None:
        return
    try:
        path.unlink(missing_ok=True)
    except OSError:
        pass


def start_dosbox_instance(work_dir, autoexec_lines=None, extra_sets=None,
                          conf_dir=None, allowed_image_roots=None,
                          allowed_bases=None, settings=None):
    """Start a headless DOSBox instance with optional autoexec and config.

    conf_dir: directory for the config file. The mount policy's conf
    anchor is the config file's parent, so placing the config next to
    disk images lets MOUNT reach them. Defaults to work_dir.

    allowed_image_roots: list of paths to whitelist for API image mounting
    (drive swap). Written into the primary config as mount_allowed_image_roots.

    allowed_bases: extra directory roots to whitelist for API directory
    mounting (drive mount), appended to the resource_dir root every
    instance already gets for the bundled Y: drive's own auto-mount.

    Returns a DosboxInstance with client, process, and work_dir.
    """
    port = find_free_port()
    token = secrets.token_hex(32)

    work_dir.mkdir(parents=True, exist_ok=True)
    if work_dir.parent == WORKSPACE and work_dir.name.startswith(RUN_DIR_PREFIX):
        (work_dir / RUN_DIR_MARKER).touch()

    # A config file is what makes its directory the mount policy's conf
    # anchor, so a caller that names conf_dir gets one even when it has
    # nothing to put in it.
    wants_conf_anchor = conf_dir is not None
    if conf_dir is None:
        conf_dir = work_dir

    # The bundled Y: drive (resources/drives/y with debug.com etc) is
    # auto-mounted by DOSBox on startup. When the webserver is enabled,
    # the mount policy blocks it because the relative build path falls
    # outside the conf anchor. Write a primary config that whitelists
    # the build resource directory so the internal auto-mount succeeds.
    dosbox_bin = Path(DOSBOX_BIN).resolve()
    resource_dir = dosbox_bin.parent / "resources"
    config_dir = expected_config_dir(work_dir)
    config_dir.mkdir(parents=True, exist_ok=True)
    primary_conf = config_dir / "dosbox-automation.conf"

    base_dirs = [resource_dir, *(allowed_bases or [])]
    primary_lines = [f"mount_allowed_bases = {';'.join(str(p) for p in base_dirs)}"]
    if allowed_image_roots:
        roots_str = ";".join(str(p) for p in allowed_image_roots)
        primary_lines.append(f"mount_allowed_image_roots = {roots_str}")

    primary_conf.write_text(
        "[webserver]\n" + "\n".join(primary_lines) + "\n"
    )

    # When running visible, disable joystick (Stadia controller bug).
    # The OSD draws on every output backend since the GL draw path
    # landed, so no output override is needed anymore.
    visible = os.environ.get("DOSBOX_VISIBLE")
    if visible:
        if settings is None:
            settings = {}
        settings.setdefault("joysticktype", "none")

    # Write a config file with settings and autoexec.
    conf_path = None
    if autoexec_lines or settings or wants_conf_anchor:
        conf_path = conf_dir / f"test-{secrets.token_hex(4)}.conf"
        conf_parts = []
        if settings:
            sections = {}
            for key, value in settings.items():
                section = SETTING_SECTIONS.get(key, "dosbox")
                sections.setdefault(section, []).append(f"{key} = {value}")
            for section, lines in sections.items():
                conf_parts.append(f"[{section}]")
                conf_parts.extend(lines)
                conf_parts.append("")
        if autoexec_lines:
            conf_parts.append("[autoexec]")
            conf_parts.extend(autoexec_lines)
        conf_path.write_text("\n".join(conf_parts) + "\n")

    env = {
        **os.environ,
        "HOME": str(work_dir),
        "XDG_CONFIG_HOME": str(work_dir / ".config"),
        "DOSBOX_API_TOKEN": token,
    }

    if not visible:
        env["SDL_VIDEODRIVER"] = "dummy"
        env["SDL_AUDIODRIVER"] = "dummy"

    cmd = [
        DOSBOX_BIN,
        "--noprimaryconf",
        "--nolocalconf",
        "--set", "webserver_enabled=true",
        "--set", f"webserver_port={port}",
        "--set", f"capture_dir={work_dir / 'capture'}",
    ]

    if extra_sets:
        for s in extra_sets:
            cmd.extend(["--set", s])

    if conf_path:
        cmd.extend(["-conf", str(conf_path)])

    try:
        proc = subprocess.Popen(
            cmd,
            env=env,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.PIPE,
            cwd=str(work_dir),
        )
    except BaseException:
        remove_file(conf_path)
        raise

    # From here on a failed start must not leave the child behind.
    capture = None
    try:
        stderr_log = work_dir / "dosbox-stderr.log"
        capture = StderrCapture(proc.stderr, log_path=stderr_log)
        capture.start()

        if not capture.ready.wait(timeout=15):
            raise RuntimeError(
                f"DOSBox webserver did not start:\n{capture.get_output()[:2000]}"
            )

        client = DosboxClient(f"http://127.0.0.1:{port}", token=token)
        wait_for_emulation_ready(client, proc, capture)
    except BaseException:
        kill_and_reap(proc)
        if capture is not None:
            capture.join(timeout=2)
        remove_file(conf_path)
        raise

    return DosboxInstance(client, proc, capture, work_dir,
                          conf_path=conf_path)


@pytest.fixture
def dosbox_e2e(request, tmp_path):
    """Factory fixture: call with autoexec lines to get a per-test DOSBox.

    Usage:
        instance = dosbox_e2e(["mount c /path/to/hd", "imgmount a disk.img -t floppy"])
        client = instance.client
        # ... run test ...
        # fixture handles shutdown
    """
    instances = []

    def _factory(autoexec_lines=None, extra_sets=None, work_dir=None,
                 conf_dir=None, allowed_image_roots=None,
                 allowed_bases=None, settings=None):
        if work_dir is None:
            work_dir = WORKSPACE / f"e2e-{secrets.token_hex(4)}"
        inst = start_dosbox_instance(
            work_dir, autoexec_lines, extra_sets, conf_dir=conf_dir,
            allowed_image_roots=allowed_image_roots,
            allowed_bases=allowed_bases,
            settings=settings,
        )
        instances.append(inst)
        return inst

    yield _factory

    for inst in instances:
        inst.shutdown()

    # The work dir holds the stderr log and captures: worth keeping for
    # a failed test, clutter for a passed one. Tests that collect
    # provenance from it have done so by now.
    report = getattr(request.node, "call_report", None)
    if report is not None and report.failed:
        return
    for inst in instances:
        if is_own_run_dir(inst.work_dir):
            shutil.rmtree(inst.work_dir, ignore_errors=True)
