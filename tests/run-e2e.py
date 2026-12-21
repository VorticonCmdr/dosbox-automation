#!/usr/bin/env python3
# This file is part of the dosbox-automation Project.
# License: GPL-2.0-or-later. Contact: dosbox-automation-project@trinity2k.net
#

"""dosbox-automation end-to-end test runner.

Run integration and E2E tests against a live headless DOSBox instance.

Usage:
    python3 tests/run-e2e.py                  # run all available tests
    python3 tests/run-e2e.py --category api   # API contract tests only
    python3 tests/run-e2e.py --category lua   # Lua endpoint + function tests
    python3 tests/run-e2e.py --category e2e   # E2E installer tests only
    python3 tests/run-e2e.py -c api -c mount  # several categories in one run
    python3 tests/run-e2e.py --exclude e2e    # everything but one category
    python3 tests/run-e2e.py --test doom-shareware  # single E2E test by slug
    python3 tests/run-e2e.py --list           # list available tests and status
    python3 tests/run-e2e.py --list-games     # list game manifests and disk availability

Environment:
    DOSBOX_BIN    Path to dosbox binary (default: this platform's preset build under build/,
                  else build/debug-linux/dosbox)

Categories are listed by --help and --list.
"""

import argparse
import subprocess
import sys
from pathlib import Path

try:
    import tomllib
except ImportError:
    try:
        import tomli as tomllib
    except ImportError:
        tomllib = None

TESTS_DIR = Path(__file__).resolve().parent / "integration"
DISKS_DIR = Path(__file__).resolve().parent / "files" / "disks"

# Category name -> (description, test files). The help text, --list and
# the test selection all read this table.
CATEGORIES = {
    "api": ("API contract tests", ["test_api_contract.py"]),
    "lua": (
        "Lua REST endpoint and function tests",
        ["test_lua_api.py", "test_lua_functions.py"],
    ),
    "capture": ("ZMBV capture endpoint tests", ["test_capture_api.py"]),
    "mount": (
        "Mount policy / drive-swap path validation",
        ["test_mount_policy.py"],
    ),
    "traversal": (
        "Static-asset and drive-swap path traversal contract",
        ["test_traversal_contract.py"],
    ),
    "token": (
        "Token file provisioning and permissions",
        ["test_token_provisioning.py"],
    ),
    "auth": (
        "Bearer token enforcement on the API routes",
        ["test_webserver_require_auth.py"],
    ),
    "openapi": (
        "openapi.json and doc-asset pre-auth exposure",
        ["test_openapi_docs.py"],
    ),
    "screen": (
        "Text-mode screen reading, route and per-machine",
        ["test_screen_text_route.py", "test_screen_text_machines.py"],
    ),
    "graphics": ("Graphics mode switching", ["test_graphics_modes.py"]),
    "debug": (
        "Headless debugger: pause/continue/step and debug/call",
        ["test_debug_run.py", "test_debug_call.py"],
    ),
    "dos": (
        "DOS read and seek journal",
        ["test_dos_io_trace.py"],
    ),
    "helpers": (
        "Lua install-script generator unit tests, no live engine needed",
        ["test_e2e_helpers.py"],
    ),
    "e2e": (
        "Manifest-driven installer automation",
        ["test_e2e_installs.py"],
    ),
}


def category_help():
    width = max(len(name) for name in CATEGORIES)
    lines = ["Categories:"]
    for name, (description, files) in CATEGORIES.items():
        lines.append(f"    {name:{width}s}  {description} ({', '.join(files)})")
    lines.append(f"    {'all':{width}s}  Everything (default)")
    return "\n".join(lines)


def existing_files(files):
    return [f for f in files if (TESTS_DIR / f).exists()]


def select_categories(wanted, excluded):
    """Category names to run, in table order: wanted (or all) minus excluded."""
    if not wanted or "all" in wanted:
        wanted = list(CATEGORIES)
    return [
        name for name in CATEGORIES
        if name in wanted and name not in excluded
    ]


def uncategorised_files():
    """Test files in the directory that no category names."""
    listed = {f for _description, files in CATEGORIES.values() for f in files}
    return sorted(
        p.name for p in TESTS_DIR.glob("test_*.py") if p.name not in listed
    )


def list_games():
    if not DISKS_DIR.exists():
        print("No game manifests found.")
        return
    if not tomllib:
        print("tomllib/tomli not available, cannot parse manifests.")
        return

    for manifest_path in sorted(DISKS_DIR.glob("*/manifest.toml")):
        slug = manifest_path.parent.name
        try:
            with open(manifest_path, "rb") as f:
                data = tomllib.load(f)
            images = data.get("discs", {}).get("images", [])
            present = all(
                (manifest_path.parent / img).exists() for img in images
            )
            status = "ready" if present else "missing disks"
            license_type = data.get("game", {}).get("license", "unknown")
            media = data.get("game", {}).get("media", "unknown")
            name = data.get("game", {}).get("name", slug)
            print(
                f"  {slug:30s} {media:12s} {license_type:12s} "
                f"[{status}]  {name}"
            )
        except Exception as e:
            print(f"  {slug:30s} [error: {e}]")


def list_tests():
    for name, (description, files) in CATEGORIES.items():
        print(f"{name}: {description}")
        for f in files:
            status = "exists" if (TESTS_DIR / f).exists() else "missing"
            print(f"  {f:40s} [{status}]")
    for f in uncategorised_files():
        print(f"in no category: {f}")


def main():
    parser = argparse.ArgumentParser(
        description=__doc__,
        epilog=category_help(),
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    parser.add_argument(
        "--category", "-c",
        action="append",
        choices=list(CATEGORIES.keys()) + ["all"],
        help="test category to run, may be given more than once (default: all)",
    )
    parser.add_argument(
        "--exclude", "-x",
        action="append",
        default=[],
        choices=list(CATEGORIES.keys()),
        help="category to leave out, may be given more than once",
    )
    parser.add_argument(
        "--test", "-t",
        help="run a single E2E test by game slug",
    )
    parser.add_argument(
        "--list", "-l", action="store_true",
        help="list available test files",
    )
    parser.add_argument(
        "--list-games", action="store_true",
        help="list game manifests and disk availability",
    )
    parser.add_argument(
        "--verbose", "-v", action="store_true",
        help="verbose pytest output",
    )

    args = parser.parse_args()

    if args.list_games:
        list_games()
        return

    if args.list:
        list_tests()
        return

    # Build the pytest command.
    cmd = [sys.executable, "-m", "pytest"]
    if args.verbose:
        cmd.append("-v")
    # -rs lists every skipped test with its reason, so a run that
    # skipped what it was meant to cover does not look like a pass.
    cmd.extend(["--tb=short", "-rs"])

    # pytest collects the whole directory when it gets no file arguments,
    # so a selection that matches no file must not reach it.
    if args.test:
        selected = existing_files(["test_e2e_installs.py"])
        wanted = "--test"
    else:
        # A run of everything that leaves a file out without saying so
        # is how a test file ends up never run. Selected runs go ahead.
        stray = uncategorised_files()
        if stray and (not args.category or "all" in args.category):
            sys.exit(
                "run-e2e: in no category, add to CATEGORIES in "
                f"{Path(__file__).name}: {', '.join(stray)}"
            )
        names = select_categories(args.category, args.exclude)
        selected = [
            f for name in names for f in existing_files(CATEGORIES[name][1])
        ]
        wanted = "categories " + ", ".join(names) if names else "no category"

    if not selected:
        sys.exit(
            f"run-e2e: no test files for {wanted} in {TESTS_DIR}; "
            "see --list for what is expected there"
        )

    cmd.extend(selected)
    if args.test:
        cmd.extend(["-k", args.test])

    result = subprocess.run(cmd, cwd=str(TESTS_DIR))
    sys.exit(result.returncode)


if __name__ == "__main__":
    main()
