# This file is part of the dosbox-automation Project.
# License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
#

"""Path traversal contract tests for the dosbox-automation webserver.

Exercises the httplib static file server and the drive swap endpoint
with encoded traversal sequences, absolute path injection, and
backslash variants. These tests pin behavior against httplib upgrades:
if a future version regresses on traversal protection, a test fails.

All tests run against a live headless DOSBox instance via the module-
scoped 'dosbox' fixture from conftest.py.
"""

import pytest


# -----------------------------------------------------------------------
# Static file serving: encoded traversal
# -----------------------------------------------------------------------

TRAVERSAL_PATHS = [
    ("dot-dot-slash",       "/../../../etc/passwd"),
    ("encoded-dot-dot",     "/%2e%2e/%2e%2e/%2e%2e/etc/passwd"),
    ("encoded-slash",       "/..%2f..%2f..%2f/etc/passwd"),
    ("double-encoded",      "/%252e%252e/%252e%252e/etc/passwd"),
    ("backslash",           "/..\\..\\..\\etc\\passwd"),
    ("encoded-backslash",   "/..%5c..%5c..%5cetc%5cpasswd"),
    ("null-byte",           "/%00/../etc/passwd"),
    ("long-traversal",      "/" + "../" * 20 + "etc/passwd"),
]


def host_file_markers(*paths):
    """First lines of host files a leak would carry, for those that exist."""
    markers = []
    for path in paths:
        try:
            with open(path, "rb") as f:
                line = f.readline().strip()
        except OSError:
            continue
        if line:
            markers.append(line)
    return markers


def assert_not_served(status, body, label):
    """Not found, and nothing of the host's files in the answer."""
    assert status in (400, 403, 404), (
        f"'{label}' returned {status}, expected 400/403/404. Body: {body[:200]!r}"
    )
    for marker in host_file_markers("/etc/passwd", "/etc/hosts"):
        assert marker not in body, f"'{label}' leaked a host file"
    assert b"root:" not in body, f"'{label}' leaked /etc/passwd content"


@pytest.mark.parametrize("label,path", TRAVERSAL_PATHS, ids=[t[0] for t in TRAVERSAL_PATHS])
def test_static_traversal_blocked(dosbox, label, path):
    """Traversal attempts on the static file server must not return file content."""
    status, body = dosbox.get_raw_path(path)
    assert_not_served(status, body, label)


# -----------------------------------------------------------------------
# Static file serving: absolute path injection
# -----------------------------------------------------------------------

ABSOLUTE_PATHS = [
    ("unix-absolute",  "/etc/passwd"),
    ("unix-shadow",    "/etc/shadow"),
    ("unix-hosts",     "/etc/hosts"),
    ("proc-self",      "/proc/self/environ"),
]


@pytest.mark.parametrize("label,path", ABSOLUTE_PATHS, ids=[t[0] for t in ABSOLUTE_PATHS])
def test_static_absolute_path_blocked(dosbox, label, path):
    """Absolute path requests must not serve host files outside the mount root."""
    status, body = dosbox.get_raw_path(path)
    assert_not_served(status, body, label)


# -----------------------------------------------------------------------
# Drive swap endpoint: path injection
# -----------------------------------------------------------------------

DRIVE_SWAP_PATHS = [
    ("unix-etc",         "/etc/passwd"),
    ("unix-home",        "/home"),
    ("traversal-image",  "../../../../../../etc/passwd"),
    ("unc-path",         "\\\\127.0.0.1\\c$\\windows\\system32"),
    ("windows-abs",      "C:\\Windows\\System32\\config\\SAM"),
    ("null-in-path",     "/tmp/normal.img\x00/etc/passwd"),
    ("dev-null",         "/dev/null"),
]


@pytest.mark.parametrize("label,path", DRIVE_SWAP_PATHS, ids=[t[0] for t in DRIVE_SWAP_PATHS])
def test_drive_swap_rejects_hostile_path(dosbox, label, path):
    """Drive swap must reject paths outside allowed image roots."""
    r = dosbox.drive_swap("A", path)
    assert r.status_code == 400, (
        f"Drive swap with '{label}' returned {r.status_code}, "
        f"expected 400. Body: {r.text[:200]}"
    )
    assert r.json().get("error_code") == "outside_whitelist", r.text
    drive_a = next(d for d in dosbox.drive_list().json()["drives"]
                   if d["letter"] == "A")
    assert drive_a["mounted"] is False


# -----------------------------------------------------------------------
# Drive swap endpoint: no path echo in error
# -----------------------------------------------------------------------

def test_drive_swap_error_no_path_echo(dosbox):
    """Error responses must not echo the full requested path back."""
    hostile = "/etc/shadow"
    r = dosbox.drive_swap("A", hostile)
    assert r.status_code == 400
    assert r.json().get("error_code") == "outside_whitelist", r.text
    body = r.text
    assert hostile not in body, (
        f"Drive swap error echoed the hostile path: {body[:200]}"
    )


# -----------------------------------------------------------------------
# Static file serving: directory listing suppression
# -----------------------------------------------------------------------

def test_no_directory_listing(dosbox):
    """The root serves the landing page, not a listing of the files beside it."""
    status, body = dosbox.get_raw_path("/")
    assert status == 200
    assert body.lstrip().lower().startswith(b"<!doctype html"), body[:200]
    assert b"<title>" in body

    index_status, index_body = dosbox.get_raw_path("/index.html")
    assert index_status == 200
    assert body == index_body

    # Files next to the landing page that it has no reason to name.
    for name in (b"swagger-ui-bundle.js", b"style-index.css.map", b"api_token"):
        assert name not in body, f"root page names {name!r}"


# -----------------------------------------------------------------------
# Auth bypass attempt via traversal
# -----------------------------------------------------------------------

def test_traversal_without_auth_still_blocked(dosbox):
    """Traversal on the static server without a token must not leak files."""
    for _label, path in TRAVERSAL_PATHS + ABSOLUTE_PATHS:
        status, body = dosbox.get_raw_path(path, with_token=False)
        assert status == 401, f"{path!r}: {status} {body[:200]!r}"
        for marker in host_file_markers("/etc/passwd", "/etc/hosts"):
            assert marker not in body
