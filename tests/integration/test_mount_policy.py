# This file is part of the dosbox-automation Project.
# License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
#

"""Mount policy integration tests for the dosbox-automation REST API.

Exercises the mount security wall against a live headless DOSBox binary.
Tests drive swap (image mounting via API), the mount lock latch, and
autoexec-driven mounts. Verifies that symlinks, traversal, system paths,
and out-of-whitelist paths are all rejected.

Each test that needs its own DOSBox instance uses the dosbox_e2e fixture.
Tests that only need API calls against the shared module instance use the
dosbox fixture directly.
"""

import os
import struct
import time
from pathlib import Path

import pytest


# -- Helpers --


@pytest.mark.parametrize("require_auth", [True, False])
@pytest.mark.parametrize("command,denial", [
    ("mount a", "outside allowed directories"),
    ("boot", "BOOT: Blocked - policy violation"),
])
def test_guest_image_command_cannot_bypass_roots(
    dosbox_e2e, tmp_path, command, denial, require_auth,
):
    """Guest commands obey image roots even with token-free browser access."""
    game_dir = (tmp_path / "game").resolve()
    game_dir.mkdir()
    disk = write_floppy_image((tmp_path / "outside" / "disk.img").resolve())
    marker = "POLICY_DONE"
    inst = dosbox_e2e(
        conf_dir=game_dir,
        autoexec_lines=["@echo off", f'{command} "{disk}"', f"echo {marker}"],
        extra_sets=[f"webserver_require_auth={str(require_auth).lower()}"],
    )

    deadline = time.monotonic() + 15
    while time.monotonic() < deadline:
        response = inst.client.screen_text()
        assert response.status_code == 200, response.text
        if marker in response.json().get("text", ""):
            break
        time.sleep(0.05)
    else:
        pytest.fail(f"Autoexec did not finish:\n{inst.capture_thread.get_output()}")

    assert denial in inst.capture_thread.get_output()
    assert not any(
        drive["letter"] == "A" and drive["mounted"]
        for drive in inst.client.drive_list().json()["drives"]
    )

def create_fat12_floppy(path: Path, files: dict[str, bytes] | None = None) -> Path:
    """Write an empty, valid FAT12 1.44M floppy image.

    Built here so the tests need no mtools. `files` are 8.3 names with
    contents of at most one sector each, placed in the root directory.
    Layout per the Microsoft FAT specification, section 3 (boot sector
    and BPB) and section 6 (directory entries).
    """
    sector_size = 512
    total_sectors = 2880
    fat_sectors = 9
    root_entries = 224
    image = bytearray(total_sectors * sector_size)

    boot = struct.pack(
        "<3s8sHBHBHHBHHHII",
        b"\xEB\x3C\x90", b"MSDOS5.0",
        sector_size, 1, 1, 2, root_entries, total_sectors, 0xF0,
        fat_sectors, 18, 2, 0, 0,
    )
    boot += struct.pack("<BBBI11s8s", 0, 0, 0x29, 0x12345678,
                        b"NO NAME    ", b"FAT12   ")
    image[:len(boot)] = boot
    image[510:512] = b"\x55\xAA"

    fat = bytearray(fat_sectors * sector_size)
    fat[0:3] = b"\xF0\xFF\xFF"

    root_start = (1 + 2 * fat_sectors) * sector_size
    data_start = root_start + root_entries * 32
    for index, (name, content) in enumerate((files or {}).items()):
        assert len(content) <= sector_size, name
        cluster = 2 + index
        # A single-cluster chain: 0xFFF, packed 12 bit as in section 4.1
        offset = cluster * 3 // 2
        if cluster % 2:
            fat[offset] |= 0xF0
            fat[offset + 1] = 0xFF
        else:
            fat[offset] = 0xFF
            fat[offset + 1] |= 0x0F
        stem, _, ext = name.partition(".")
        entry = struct.pack(
            "<8s3sB10xHHHI",
            stem.upper().ljust(8).encode("ascii"),
            ext.upper().ljust(3).encode("ascii"),
            0x20, 0, 0x21, cluster, len(content),
        )
        image[root_start + index * 32:root_start + index * 32 + 32] = entry
        position = data_start + (cluster - 2) * sector_size
        image[position:position + len(content)] = content

    for copy in range(2):
        start = (1 + copy * fat_sectors) * sector_size
        image[start:start + len(fat)] = fat

    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(image)
    return path


def wait_replay_idle(client, timeout: float = 10.0) -> None:
    deadline = time.monotonic() + timeout
    while client.replay_status().json()["active"]:
        assert time.monotonic() < deadline, "input chain did not drain"
        time.sleep(0.02)


def type_and_wait_for(client, command: str, expected: str, timeout: float = 10.0) -> str:
    """Type a command at the prompt, return the screen once it shows `expected`."""
    client.wait_shell()
    wait_replay_idle(client)
    assert client.type_string(command + "\n", delay_ms=40).status_code == 200
    wait_replay_idle(client)
    deadline = time.monotonic() + timeout
    text = ""
    while time.monotonic() < deadline:
        text = client.screen_text().json().get("text", "")
        if expected in text:
            return text
        time.sleep(0.1)
    pytest.fail(f"{expected!r} did not show up after {command!r}:\n{text}")


def write_floppy_image(path: Path) -> Path:
    """Write a 1.44M file that passes ValidateDiskImageStructure (known floppy size).

    Not a real FAT filesystem - only for tests that verify rejection before
    the mount attempt (symlink, traversal, system path, etc).
    """
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(bytes(1474560))
    return path


def assert_denied(r, error_code: str, status: int = 400) -> None:
    """The request was refused for the stated reason, not just refused."""
    assert r.status_code == status, f"Expected {status}, got {r.status_code}: {r.text}"
    assert r.json().get("error_code") == error_code, r.text


def assert_drive_unmounted(client, letter: str) -> None:
    entry = next(d for d in client.drive_list().json()["drives"]
                 if d["letter"] == letter)
    assert entry["mounted"] is False, entry


# -----------------------------------------------------------------------
# Drive swap: positive case - valid image under conf anchor
# -----------------------------------------------------------------------

def test_drive_swap_valid_image(dosbox_e2e, tmp_path):
    """A valid floppy image under the conf anchor swaps in and the guest reads it."""
    game_dir = tmp_path / "game"
    game_dir.mkdir()
    disk = create_fat12_floppy(game_dir / "disk.img", {"FIRST.TXT": b"one"})

    inst = dosbox_e2e(
        autoexec_lines=[f"mount a {disk} -t floppy"],
        conf_dir=game_dir,
    )
    type_and_wait_for(inst.client, "dir a:", "FIRST")

    disk2 = create_fat12_floppy(game_dir / "disk2.img", {"SECOND.TXT": b"two"})
    r = inst.client.drive_swap("A", str(disk2))
    assert r.status_code == 200, f"Expected 200, got {r.status_code}: {r.text}"
    assert r.json().get("drive") == "A"

    entry = next(d for d in inst.client.drive_list().json()["drives"]
                 if d["letter"] == "A")
    assert entry["mounted"] is True

    type_and_wait_for(inst.client, "cls", "")
    text = type_and_wait_for(inst.client, "dir a:", "SECOND")
    assert "FIRST" not in text


def test_drive_swap_valid_image_under_an_allowed_image_root(dosbox_e2e, tmp_path):
    """mount_allowed_image_roots opens a directory the conf anchor does not cover."""
    game_dir = tmp_path / "game"
    game_dir.mkdir()
    image_dir = tmp_path / "images"
    disk = create_fat12_floppy(image_dir / "disk.img")

    inst = dosbox_e2e(conf_dir=game_dir)
    assert_denied(inst.client.drive_swap("A", str(disk)), "outside_whitelist")

    inst = dosbox_e2e(conf_dir=game_dir, allowed_image_roots=[image_dir])
    r = inst.client.drive_swap("A", str(disk))
    assert r.status_code == 200, f"Expected 200, got {r.status_code}: {r.text}"


# -----------------------------------------------------------------------
# Drive swap: image outside allowed roots
# -----------------------------------------------------------------------

def test_drive_swap_outside_roots(dosbox_e2e, tmp_path):
    """An image outside the conf anchor and allowed_image_roots is rejected."""
    game_dir = tmp_path / "game"
    game_dir.mkdir()
    elsewhere = tmp_path / "elsewhere"
    elsewhere.mkdir()
    outside_disk = write_floppy_image(elsewhere / "sneaky.img")

    inst = dosbox_e2e(conf_dir=game_dir)
    r = inst.client.drive_swap("A", str(outside_disk))
    assert_denied(r, "outside_whitelist")
    assert_drive_unmounted(inst.client, "A")


# -----------------------------------------------------------------------
# Drive swap: symlink to valid image
# -----------------------------------------------------------------------

def test_drive_swap_symlink_rejected(dosbox_e2e, tmp_path):
    """A symlink to a valid image must be rejected (symlink component)."""
    game_dir = tmp_path / "game"
    game_dir.mkdir()
    real_disk = write_floppy_image(game_dir / "real.img")
    link = game_dir / "link.img"
    link.symlink_to(real_disk)

    inst = dosbox_e2e(conf_dir=game_dir)
    r = inst.client.drive_swap("A", str(link))
    assert_denied(r, "symlink_component")
    assert_drive_unmounted(inst.client, "A")

    # The image itself is fine: only the link is what gets it refused.
    r = inst.client.drive_swap("A", str(real_disk))
    assert r.json().get("error_code") != "symlink_component", r.text


# -----------------------------------------------------------------------
# Drive swap: system path
# -----------------------------------------------------------------------

@pytest.mark.skipif(not os.path.exists("/etc/passwd"), reason="/etc/passwd not available")
def test_drive_swap_system_path_rejected(dosbox_e2e, tmp_path):
    """/etc/passwd is refused like any other path outside the image roots.

    The system_path reason is only told for a path inside a root, see
    test_drive_swap_outside_paths_are_indistinguishable.
    """
    game_dir = tmp_path / "game"
    game_dir.mkdir()

    inst = dosbox_e2e(conf_dir=game_dir)
    r = inst.client.drive_swap("A", "/etc/passwd")
    assert_denied(r, "outside_whitelist")
    assert "root:" not in r.text


# -----------------------------------------------------------------------
# Drive swap: traversal path
# -----------------------------------------------------------------------

def test_drive_swap_traversal_rejected(dosbox_e2e, tmp_path):
    """A path with ../ attempting to escape the conf anchor is rejected."""
    game_dir = tmp_path / "game"
    game_dir.mkdir()
    # Put a valid image outside the conf anchor
    elsewhere = tmp_path / "elsewhere"
    elsewhere.mkdir()
    write_floppy_image(elsewhere / "escape.img")

    inst = dosbox_e2e(conf_dir=game_dir)
    traversal = str(game_dir / ".." / "elsewhere" / "escape.img")
    r = inst.client.drive_swap("A", traversal)
    assert_denied(r, "outside_whitelist")
    assert_drive_unmounted(inst.client, "A")


# -----------------------------------------------------------------------
# Drive swap: nonexistent file
# -----------------------------------------------------------------------

def test_drive_swap_nonexistent(dosbox_e2e, tmp_path):
    """A path inside the image roots that does not exist is rejected as such."""
    game_dir = tmp_path / "game"
    game_dir.mkdir()

    inst = dosbox_e2e(conf_dir=game_dir)
    r = inst.client.drive_swap("A", str(game_dir / "nope.img"))
    assert_denied(r, "does_not_resolve")


# -----------------------------------------------------------------------
# Drive swap: not a disk image (structural validation)
# -----------------------------------------------------------------------

def test_drive_swap_junk_file_rejected(dosbox_e2e, tmp_path):
    """A regular file that is not a disk image must be rejected."""
    game_dir = tmp_path / "game"
    game_dir.mkdir()
    junk = game_dir / "readme.txt"
    junk.write_text("This is not a disk image.\n")

    inst = dosbox_e2e(conf_dir=game_dir)
    r = inst.client.drive_swap("A", str(junk))
    assert_denied(r, "not_a_disk_image")
    assert_drive_unmounted(inst.client, "A")


# -----------------------------------------------------------------------
# Drive swap: directory instead of file
# -----------------------------------------------------------------------

def test_drive_swap_directory_rejected(dosbox_e2e, tmp_path):
    """Passing a directory path to drive swap must be rejected."""
    game_dir = tmp_path / "game"
    game_dir.mkdir()
    subdir = game_dir / "subdir"
    subdir.mkdir()

    inst = dosbox_e2e(conf_dir=game_dir)
    r = inst.client.drive_swap("A", str(subdir))
    assert_denied(r, "not_regular_file")


# -----------------------------------------------------------------------
# Drive swap: no path echo in error response
# -----------------------------------------------------------------------

def test_drive_swap_no_path_echo(dosbox_e2e, tmp_path):
    """Error responses must not echo the requested path back to the caller.

    Checked for a path outside the roots and for every refusal that is
    told apart inside them, where the policy has looked the path up.
    """
    game_dir = tmp_path / "game"
    game_dir.mkdir()
    (game_dir / "a_directory").mkdir()
    (game_dir / "junk.bin").write_text("not a disk image\n")
    write_floppy_image(game_dir / "real.img")
    (game_dir / "link.img").symlink_to(game_dir / "real.img")

    inst = dosbox_e2e(conf_dir=game_dir)
    cases = {
        "/etc/shadow": "outside_whitelist",
        str(game_dir / "no_such.img"): "does_not_resolve",
        str(game_dir / "a_directory"): "not_regular_file",
        str(game_dir / "junk.bin"): "not_a_disk_image",
        str(game_dir / "link.img"): "symlink_component",
    }
    for hostile, error_code in cases.items():
        r = inst.client.drive_swap("A", hostile)
        assert_denied(r, error_code)
        assert hostile not in r.text, f"Error response echoed the path: {r.text}"
        assert str(game_dir) not in r.text, f"Error response echoed the root: {r.text}"


# -----------------------------------------------------------------------
# Drive swap: empty or invalid drive letter
# -----------------------------------------------------------------------

def test_drive_swap_invalid_drive_letter(dosbox_e2e, tmp_path):
    """Drive swap with a non-alpha drive letter is rejected at parse time."""
    game_dir = tmp_path / "game"
    game_dir.mkdir()
    disk = write_floppy_image(game_dir / "disk.img")

    inst = dosbox_e2e(conf_dir=game_dir)
    r = inst.client.drive_swap("1", str(disk))
    assert_denied(r, "invalid_drive_letter")


def test_drive_swap_empty_drive(dosbox_e2e, tmp_path):
    """Drive swap with empty drive field is rejected."""
    game_dir = tmp_path / "game"
    game_dir.mkdir()
    disk = write_floppy_image(game_dir / "disk.img")

    inst = dosbox_e2e(conf_dir=game_dir)
    r = inst.client.drive_swap("", str(disk))
    assert_denied(r, "invalid_drive_letter")


def test_drive_swap_virtual_drive_refused(dosbox_e2e, tmp_path):
    """Swapping an image onto the internal Z: drive is refused, Z: stays."""
    game_dir = tmp_path / "game"
    game_dir.mkdir()
    disk = write_floppy_image(game_dir / "disk.img")

    inst = dosbox_e2e(conf_dir=game_dir, allowed_image_roots=[game_dir])
    r = inst.client.drive_swap("Z", str(disk))
    assert r.status_code == 409, f"Expected 409, got {r.status_code}: {r.text}"
    assert r.json().get("error_code") == "virtual_drive"

    listing = inst.client.drive_list().json()
    entry = next(d for d in listing["drives"] if d["letter"] == "Z")
    assert entry["mounted"] is True
    assert entry["type"] == "virtual"


# -----------------------------------------------------------------------
# Mount lock: initial state is unlocked
# -----------------------------------------------------------------------

def test_mount_lock_initially_unlocked(dosbox_e2e, tmp_path):
    """A fresh DOSBox instance starts with mounts unlocked."""
    game_dir = tmp_path / "game"
    game_dir.mkdir()

    inst = dosbox_e2e(conf_dir=game_dir)
    r = inst.client.mount_lock_status()
    assert r.status_code == 200
    assert r.json()["locked"] is False


# -----------------------------------------------------------------------
# Mount lock: lock and verify
# -----------------------------------------------------------------------

def test_mount_lock_engages(dosbox_e2e, tmp_path):
    """Posting to mount/lock sets the one-way latch."""
    game_dir = tmp_path / "game"
    game_dir.mkdir()

    inst = dosbox_e2e(conf_dir=game_dir)

    r = inst.client.mount_lock()
    assert r.status_code == 200
    assert r.json()["status"] == "locked"

    r = inst.client.mount_lock_status()
    assert r.status_code == 200
    assert r.json()["locked"] is True


# -----------------------------------------------------------------------
# Mount lock: drive swap rejected after lock
# -----------------------------------------------------------------------

def test_drive_swap_rejected_after_lock(dosbox_e2e, tmp_path):
    """Once the mount lock is engaged, drive swap returns 403."""
    game_dir = tmp_path / "game"
    game_dir.mkdir()
    disk = write_floppy_image(game_dir / "disk.img")

    inst = dosbox_e2e(conf_dir=game_dir)

    # Lock first
    inst.client.mount_lock()

    # Now try to swap
    r = inst.client.drive_swap("A", str(disk))
    assert_denied(r, "mount_locked", status=403)


# -----------------------------------------------------------------------
# Mount lock: idempotent (double lock does not error)
# -----------------------------------------------------------------------

def test_mount_lock_idempotent(dosbox_e2e, tmp_path):
    """Locking twice does not crash or return an error."""
    game_dir = tmp_path / "game"
    game_dir.mkdir()

    inst = dosbox_e2e(conf_dir=game_dir)

    r1 = inst.client.mount_lock()
    assert r1.status_code == 200
    r2 = inst.client.mount_lock()
    assert r2.status_code == 200

    r = inst.client.mount_lock_status()
    assert r.json()["locked"] is True


# -----------------------------------------------------------------------
# Drive swap: symlink in intermediate directory component
# -----------------------------------------------------------------------

def test_drive_swap_symlink_in_parent_rejected(dosbox_e2e, tmp_path):
    """A symlink used as an intermediate directory component is rejected."""
    game_dir = tmp_path / "game"
    game_dir.mkdir()
    real_subdir = game_dir / "real_sub"
    real_subdir.mkdir()
    write_floppy_image(real_subdir / "disk.img")

    link_subdir = game_dir / "link_sub"
    link_subdir.symlink_to(real_subdir)

    inst = dosbox_e2e(conf_dir=game_dir)
    r = inst.client.drive_swap("A", str(link_subdir / "disk.img"))
    assert_denied(r, "symlink_component")
    assert_drive_unmounted(inst.client, "A")


# -----------------------------------------------------------------------
# Drive swap: null byte injection
# -----------------------------------------------------------------------

def test_drive_swap_null_byte_rejected(dosbox_e2e, tmp_path):
    """A path with embedded null bytes must not reach the filesystem.

    The OS would stop at the NUL, so the part in front of it names a
    real image inside the root: cut short, the swap would go through.
    """
    game_dir = tmp_path / "game"
    game_dir.mkdir()
    disk = create_fat12_floppy(game_dir / "disk.img")

    inst = dosbox_e2e(conf_dir=game_dir)
    for path in (f"{disk}\x00/etc/passwd", f"{disk}\x00", "/tmp/safe.img\x00/etc/passwd"):
        r = inst.client.drive_swap("A", path)
        assert_denied(r, "outside_whitelist")
    assert_drive_unmounted(inst.client, "A")


# -----------------------------------------------------------------------
# Drive swap: very long path
# -----------------------------------------------------------------------

def test_drive_swap_very_long_path(dosbox_e2e, tmp_path):
    """An excessively long path should be rejected, not cause a crash."""
    game_dir = tmp_path / "game"
    game_dir.mkdir()

    inst = dosbox_e2e(conf_dir=game_dir)
    for long_path in ("/tmp/" + "A" * 8192 + ".img",
                      str(game_dir / ("A" * 8192 + ".img"))):
        r = inst.client.drive_swap("A", long_path)
        assert_denied(r, "outside_whitelist")
    assert inst.client.status().status_code == 200


# -----------------------------------------------------------------------
# Drive swap: device paths (Linux)
# -----------------------------------------------------------------------

@pytest.mark.skipif(not os.path.exists("/dev/null"), reason="no /dev/null")
def test_drive_swap_dev_null_rejected(dosbox_e2e, tmp_path):
    """/dev/null lies outside the image roots and is refused as that."""
    game_dir = tmp_path / "game"
    game_dir.mkdir()

    inst = dosbox_e2e(conf_dir=game_dir)
    r = inst.client.drive_swap("A", "/dev/null")
    assert_denied(r, "outside_whitelist")


@pytest.mark.skipif(not hasattr(os, "mkfifo"), reason="no FIFOs on this platform")
def test_drive_swap_special_file_inside_root_rejected(dosbox_e2e, tmp_path):
    """A FIFO inside the image root is not a regular file."""
    game_dir = tmp_path / "game"
    game_dir.mkdir()
    fifo = game_dir / "pipe.img"
    os.mkfifo(fifo)

    inst = dosbox_e2e(conf_dir=game_dir)
    r = inst.client.drive_swap("A", str(fifo))
    assert_denied(r, "not_regular_file")


@pytest.mark.skipif(not os.path.exists("/dev/sda"), reason="/dev/sda not available")
def test_drive_swap_block_device_rejected(dosbox_e2e, tmp_path):
    """Block devices must not be mountable via the API."""
    game_dir = tmp_path / "game"
    game_dir.mkdir()

    inst = dosbox_e2e(conf_dir=game_dir)
    r = inst.client.drive_swap("A", "/dev/sda")
    assert_denied(r, "outside_whitelist")


# -----------------------------------------------------------------------
# Drive swap: proc/sys filesystem (Linux)
# -----------------------------------------------------------------------

@pytest.mark.skipif(not os.path.exists("/proc/self/environ"),
                    reason="/proc not available")
def test_drive_swap_proc_rejected(dosbox_e2e, tmp_path):
    """/proc lies outside the image roots and is refused as that."""
    game_dir = tmp_path / "game"
    game_dir.mkdir()

    inst = dosbox_e2e(conf_dir=game_dir)
    r = inst.client.drive_swap("A", "/proc/self/environ")
    assert_denied(r, "outside_whitelist")


# -----------------------------------------------------------------------
# Drive swap: JSON format attacks
# -----------------------------------------------------------------------

def test_drive_swap_missing_fields(dosbox_e2e, tmp_path):
    """Missing required JSON fields returns 400."""
    game_dir = tmp_path / "game"
    game_dir.mkdir()

    inst = dosbox_e2e(conf_dir=game_dir)

    assert_denied(inst.client.drive_swap_raw('{"drive": "A"}'), "missing_field")
    assert_denied(inst.client.drive_swap_raw('{"image": "/tmp/x.img"}'), "missing_field")


def test_drive_swap_malformed_json(dosbox_e2e, tmp_path):
    """Malformed JSON body must not crash the server."""
    game_dir = tmp_path / "game"
    game_dir.mkdir()

    inst = dosbox_e2e(conf_dir=game_dir)
    assert_denied(inst.client.drive_swap_raw("{not valid json"), "malformed_body")

    # Server should still be responsive
    r2 = inst.client.status()
    assert r2.status_code == 200


# -----------------------------------------------------------------------
# Drive mount: mount a host directory as a drive letter
# -----------------------------------------------------------------------

def test_drive_mount_valid_directory(dosbox_e2e, tmp_path):
    """A directory under allowed_bases mounts and shows up in the drive list."""
    game_dir = tmp_path / "game"
    game_dir.mkdir()
    data_dir = tmp_path / "data"
    data_dir.mkdir()
    (data_dir / "FILE.TXT").write_text("hello")

    inst = dosbox_e2e(conf_dir=game_dir, allowed_bases=[data_dir])
    r = inst.client.drive_mount("W", str(data_dir))
    assert r.status_code == 200, f"Expected 200, got {r.status_code}: {r.text}"
    assert r.json().get("drive") == "W"

    listing = inst.client.drive_list().json()
    entry = next(d for d in listing["drives"] if d["letter"] == "W")
    assert entry["mounted"] is True
    assert entry["type"] == "local"
    assert entry["read_only"] is False
    assert Path(entry["info"]) == data_dir.resolve()

    # Listed is not yet mounted: the guest has to see the file.
    type_and_wait_for(inst.client, "dir w:", "FILE")


def test_drive_mount_readonly_and_label(dosbox_e2e, tmp_path):
    """readonly and label are honored and visible via drive_list."""
    game_dir = tmp_path / "game"
    game_dir.mkdir()
    data_dir = tmp_path / "data"
    data_dir.mkdir()

    inst = dosbox_e2e(conf_dir=game_dir, allowed_bases=[data_dir])
    r = inst.client.drive_mount("W", str(data_dir), readonly=True, label="MYDATA")
    assert r.status_code == 200

    listing = inst.client.drive_list().json()
    entry = next(d for d in listing["drives"] if d["letter"] == "W")
    assert entry["read_only"] is True


def test_drive_mount_outside_allowed_bases_rejected(dosbox_e2e, tmp_path):
    """A directory outside allowed_bases is rejected."""
    game_dir = tmp_path / "game"
    game_dir.mkdir()
    elsewhere = tmp_path / "elsewhere"
    elsewhere.mkdir()

    inst = dosbox_e2e(conf_dir=game_dir)
    r = inst.client.drive_mount("W", str(elsewhere))
    assert r.status_code == 400, f"Expected 400, got {r.status_code}: {r.text}"
    assert r.json().get("error_code") == "outside_whitelist"


def test_drive_mount_symlink_rejected(dosbox_e2e, tmp_path):
    """A symlink inside an allowed base to a directory inside it is rejected."""
    game_dir = tmp_path / "game"
    game_dir.mkdir()
    data_dir = tmp_path / "data"
    real_dir = data_dir / "real"
    real_dir.mkdir(parents=True)
    link = data_dir / "link"
    link.symlink_to(real_dir)

    inst = dosbox_e2e(conf_dir=game_dir, allowed_bases=[data_dir])
    assert_denied(inst.client.drive_mount("W", str(link)), "symlink_component")
    assert_denied(inst.client.drive_mount("W", str(link / ".")), "symlink_component")
    assert_drive_unmounted(inst.client, "W")

    # The directory behind the link is fine when named directly.
    assert inst.client.drive_mount("W", str(real_dir)).status_code == 200


def test_drive_mount_symlink_from_outside_rejected(dosbox_e2e, tmp_path):
    """A symlink outside the bases gets the outside answer, target or not."""
    game_dir = tmp_path / "game"
    game_dir.mkdir()
    data_dir = tmp_path / "data"
    data_dir.mkdir()
    link = tmp_path / "link"
    link.symlink_to(data_dir)

    inst = dosbox_e2e(conf_dir=game_dir, allowed_bases=[data_dir])
    assert_denied(inst.client.drive_mount("W", str(link)), "outside_whitelist")
    assert_drive_unmounted(inst.client, "W")


@pytest.mark.skipif(not os.path.exists("/etc"), reason="/etc not available")
def test_drive_mount_system_path_rejected(dosbox_e2e, tmp_path):
    """A system directory is refused like any other path outside the bases."""
    game_dir = tmp_path / "game"
    game_dir.mkdir()

    inst = dosbox_e2e(conf_dir=game_dir)
    assert_denied(inst.client.drive_mount("W", "/etc"), "outside_whitelist")
    assert_drive_unmounted(inst.client, "W")


def test_drive_mount_file_rejected(dosbox_e2e, tmp_path):
    """Mounting a regular file, not a directory, is rejected."""
    game_dir = tmp_path / "game"
    game_dir.mkdir()
    data_dir = tmp_path / "data"
    data_dir.mkdir()
    a_file = data_dir / "FILE.TXT"
    a_file.write_text("not a directory")

    inst = dosbox_e2e(conf_dir=game_dir, allowed_bases=[data_dir])
    r = inst.client.drive_mount("W", str(a_file))
    assert r.status_code == 400, f"Expected 400, got {r.status_code}: {r.text}"
    assert r.json().get("error_code") == "not_a_directory"


def test_drive_mount_remount_overwrites(dosbox_e2e, tmp_path):
    """Mounting over an already-mounted letter replaces it in one call."""
    game_dir = tmp_path / "game"
    game_dir.mkdir()
    data_dir = tmp_path / "data"
    data_dir.mkdir()

    inst = dosbox_e2e(conf_dir=game_dir, allowed_bases=[data_dir])
    r1 = inst.client.drive_mount("W", str(data_dir))
    assert r1.status_code == 200
    r2 = inst.client.drive_mount("W", str(data_dir), readonly=True)
    assert r2.status_code == 200

    listing = inst.client.drive_list().json()
    entry = next(d for d in listing["drives"] if d["letter"] == "W")
    assert entry["read_only"] is True


def test_drive_mount_virtual_drive_refused(dosbox_e2e, tmp_path):
    """Mounting over the internal Z: drive is refused, Z: stays."""
    game_dir = tmp_path / "game"
    game_dir.mkdir()
    data_dir = tmp_path / "data"
    data_dir.mkdir()

    inst = dosbox_e2e(conf_dir=game_dir, allowed_bases=[data_dir])
    r = inst.client.drive_mount("Z", str(data_dir))
    assert r.status_code == 409, f"Expected 409, got {r.status_code}: {r.text}"
    assert r.json().get("error_code") == "virtual_drive"

    listing = inst.client.drive_list().json()
    entry = next(d for d in listing["drives"] if d["letter"] == "Z")
    assert entry["mounted"] is True
    assert entry["type"] == "virtual"


def test_drive_mount_remount_replaces_directory(dosbox_e2e, tmp_path):
    """A remount onto another directory shows the new one in the drive list."""
    game_dir = tmp_path / "game"
    game_dir.mkdir()
    first_dir = tmp_path / "first"
    first_dir.mkdir()
    second_dir = tmp_path / "second"
    second_dir.mkdir()

    inst = dosbox_e2e(conf_dir=game_dir, allowed_bases=[first_dir, second_dir])
    assert inst.client.drive_mount("W", str(first_dir)).status_code == 200
    r = inst.client.drive_mount("W", str(second_dir))
    assert r.status_code == 200, f"Expected 200, got {r.status_code}: {r.text}"

    listing = inst.client.drive_list().json()
    entry = next(d for d in listing["drives"] if d["letter"] == "W")
    assert entry["mounted"] is True
    assert Path(entry["info"]).name == "second"


def test_drive_mount_invalid_drive_letter(dosbox_e2e, tmp_path):
    """A non-alpha drive letter is rejected at parse time."""
    game_dir = tmp_path / "game"
    game_dir.mkdir()
    data_dir = tmp_path / "data"
    data_dir.mkdir()

    inst = dosbox_e2e(conf_dir=game_dir, allowed_bases=[data_dir])
    r = inst.client.drive_mount("1", str(data_dir))
    assert_denied(r, "invalid_drive_letter")


def test_drive_mount_missing_fields(dosbox_e2e, tmp_path):
    """Missing required JSON fields returns 400."""
    game_dir = tmp_path / "game"
    game_dir.mkdir()

    inst = dosbox_e2e(conf_dir=game_dir)

    assert_denied(inst.client.drive_mount_raw('{"drive": "W"}'), "missing_field")
    assert_denied(inst.client.drive_mount_raw('{"path": "/tmp"}'), "missing_field")


def test_drive_mount_malformed_json(dosbox_e2e, tmp_path):
    """Malformed JSON body must not crash the server."""
    game_dir = tmp_path / "game"
    game_dir.mkdir()

    inst = dosbox_e2e(conf_dir=game_dir)
    assert_denied(inst.client.drive_mount_raw("{not valid json"), "malformed_body")

    # Server should still be responsive
    r2 = inst.client.status()
    assert r2.status_code == 200


def test_drive_mount_rejected_after_lock(dosbox_e2e, tmp_path):
    """Once mount_lock engages, drive_mount is refused too."""
    game_dir = tmp_path / "game"
    game_dir.mkdir()
    data_dir = tmp_path / "data"
    data_dir.mkdir()

    inst = dosbox_e2e(conf_dir=game_dir, allowed_bases=[data_dir])
    inst.client.mount_lock()

    r = inst.client.drive_mount("W", str(data_dir))
    assert r.status_code == 403
    assert r.json().get("error_code") == "mount_locked"


# -----------------------------------------------------------------------
# Paths outside the allowed roots: one answer, whatever is there
# -----------------------------------------------------------------------

def outside_paths(inside: Path, elsewhere: Path) -> list[str]:
    """Paths outside `inside`: real and missing, plain, dotted and linked.

    `elsewhere` holds a directory `secret` and an image `secret.img`.
    Three symlinks are planted in `inside`: to a directory, to a file and
    to nothing, all pointing out of it.
    """
    (inside / "link_dir").symlink_to(elsewhere)
    (inside / "link_file").symlink_to(elsewhere / "secret.img")
    (inside / "link_dangling").symlink_to(elsewhere / "no_such_target")
    return [
        str(elsewhere),
        str(elsewhere / "secret"),
        str(elsewhere / "secret.img"),
        str(elsewhere / "no_such_entry"),
        str(elsewhere / "no" / "such" / "tree"),
        str(inside / ".." / elsewhere.name),
        str(inside / ".." / elsewhere.name / "secret.img"),
        str(inside / ".." / "no_such_sibling"),
        str(inside / "link_dir"),
        str(inside / "link_dir" / "secret"),
        str(inside / "link_dir" / "secret.img"),
        str(inside / "link_dir" / "no_such_entry"),
        str(inside / "link_file"),
        str(inside / "link_dangling"),
        str(inside) + "_other",
        "/",
        "/etc",
        "/etc/passwd",
        "/no/such/path/anywhere",
        "../../../../../../../../etc/passwd",
    ]


def make_outside_tree(tmp_path: Path) -> Path:
    elsewhere = (tmp_path / "elsewhere").resolve()
    (elsewhere / "secret").mkdir(parents=True)
    write_floppy_image(elsewhere / "secret.img")
    return elsewhere


def assert_same_answer(responses: dict, status: int) -> None:
    """Every response has `status`, error_code outside_whitelist, one body."""
    bodies = {path: r.text for path, r in responses.items()}
    for path, r in responses.items():
        assert r.status_code == status, f"{path}: {r.status_code} {r.text}"
        assert r.json().get("error_code") == "outside_whitelist", f"{path}: {r.text}"
    assert len(set(bodies.values())) == 1, f"answers differ: {bodies}"


def test_mount_directories_outside_paths_are_indistinguishable(dosbox_e2e, tmp_path):
    """The directory browser tells nothing about paths outside allowed_bases."""
    game_dir = (tmp_path / "game").resolve()
    game_dir.mkdir()
    data_dir = (tmp_path / "data").resolve()
    data_dir.mkdir()
    elsewhere = make_outside_tree(tmp_path)

    inst = dosbox_e2e(conf_dir=game_dir, allowed_bases=[data_dir])
    responses = {
        path: inst.client._get("/api/v1/mount/directories", params={"path": path})
        for path in outside_paths(data_dir, elsewhere)
    }
    assert_same_answer(responses, 403)

    # Inside the base the browser still says what is wrong.
    r = inst.client._get("/api/v1/mount/directories",
                         params={"path": str(data_dir / "no_such_entry")})
    assert r.status_code == 400
    assert r.json().get("error_code") == "does_not_resolve"


def test_drive_mount_outside_paths_are_indistinguishable(dosbox_e2e, tmp_path):
    """drive/mount tells nothing about paths outside allowed_bases."""
    game_dir = (tmp_path / "game").resolve()
    game_dir.mkdir()
    data_dir = (tmp_path / "data").resolve()
    data_dir.mkdir()
    elsewhere = make_outside_tree(tmp_path)

    inst = dosbox_e2e(conf_dir=game_dir, allowed_bases=[data_dir])
    responses = {
        path: inst.client.drive_mount("W", path)
        for path in outside_paths(data_dir, elsewhere)
    }
    assert_same_answer(responses, 400)

    listing = inst.client.drive_list().json()
    entry = next(d for d in listing["drives"] if d["letter"] == "W")
    assert entry["mounted"] is False


def test_drive_swap_outside_paths_are_indistinguishable(dosbox_e2e, tmp_path):
    """drive/swap tells nothing about paths outside the image roots."""
    game_dir = (tmp_path / "game").resolve()
    game_dir.mkdir()
    elsewhere = make_outside_tree(tmp_path)

    inst = dosbox_e2e(conf_dir=game_dir)
    responses = {
        path: inst.client.drive_swap("A", path)
        for path in outside_paths(game_dir, elsewhere)
    }
    assert_same_answer(responses, 400)


# -----------------------------------------------------------------------
# Drive letter: one letter, not the first character of anything
# -----------------------------------------------------------------------

@pytest.mark.parametrize("drive", ["CDROM", "AB", "W:\\", "W::", " W", "", "1", ":"])
def test_drive_letter_must_be_a_single_letter(dosbox_e2e, tmp_path, drive):
    """"CDROM" used to mount on C: because only its first character counted."""
    game_dir = (tmp_path / "game").resolve()
    game_dir.mkdir()
    data_dir = (tmp_path / "data").resolve()
    data_dir.mkdir()
    disk = write_floppy_image(game_dir / "disk.img")

    inst = dosbox_e2e(conf_dir=game_dir, allowed_bases=[data_dir])
    # The startup autoexec mounts Y: and must be through before the
    # drive list is taken as the reference.
    inst.client.wait_shell()
    before = inst.client.drive_list().json()

    r = inst.client.drive_mount(drive, str(data_dir))
    assert r.status_code == 400, f"Expected 400, got {r.status_code}: {r.text}"
    assert r.json().get("error_code") == "invalid_drive_letter"

    r = inst.client.drive_swap(drive, str(disk))
    assert r.status_code == 400, f"Expected 400, got {r.status_code}: {r.text}"
    assert r.json().get("error_code") == "invalid_drive_letter"

    assert inst.client.drive_list().json() == before


@pytest.mark.parametrize("drive", ["w", "W:", "w:"])
def test_drive_letter_accepts_lower_case_and_a_colon(dosbox_e2e, tmp_path, drive):
    game_dir = (tmp_path / "game").resolve()
    game_dir.mkdir()
    data_dir = (tmp_path / "data").resolve()
    data_dir.mkdir()

    inst = dosbox_e2e(conf_dir=game_dir, allowed_bases=[data_dir])
    r = inst.client.drive_mount(drive, str(data_dir))
    assert r.status_code == 200, f"Expected 200, got {r.status_code}: {r.text}"
    assert r.json().get("drive") == "W"


def test_drive_mount_rejects_a_path_too_long_for_the_drive(dosbox_e2e, tmp_path):
    """A path past the drive's 511 byte buffer is refused, not cut short."""
    game_dir = (tmp_path / "game").resolve()
    game_dir.mkdir()
    data_dir = (tmp_path / "data").resolve()
    data_dir.mkdir()

    deep = data_dir
    while len(str(deep)) < 520:
        deep = deep / ("d" * 100)
    try:
        deep.mkdir(parents=True)
    except OSError:
        pytest.skip("host filesystem does not take a path this long")

    inst = dosbox_e2e(conf_dir=game_dir, allowed_bases=[data_dir])
    r = inst.client.drive_mount("W", str(deep))
    assert r.status_code == 400, f"Expected 400, got {r.status_code}: {r.text}"
    assert r.json().get("error_code") == "path_too_long"

    listing = inst.client.drive_list().json()
    entry = next(d for d in listing["drives"] if d["letter"] == "W")
    assert entry["mounted"] is False
