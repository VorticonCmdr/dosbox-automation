#!/usr/bin/env python3

# SPDX-FileCopyrightText: 2026 The DOSBox Staging Team
# SPDX-License-Identifier: GPL-2.0-or-later

# pylint: disable=invalid-name
# pylint: disable=missing-docstring
# pylint: disable=too-few-public-methods


"""
Set the dosbox-automation version across all relevant files.

The version is <upstream base>-vc<release number>, e.g. 0.84-vc1. The
upstream base keeps its patch level in CMakeLists.txt and vcpkg.json
(0.84.0) and drops a zero patch level everywhere it is shown (0.84-vc1),
the same way the top-level CMakeLists.txt builds DOSBOX_VERSION.

  Next release on the same base: ./scripts/tools/set-version.py 0.84.0 --vc 2
  New upstream base:             ./scripts/tools/set-version.py 0.85.0 --vc 1
  Check version sync:            ./scripts/tools/set-version.py --check

<h>FILES UPDATED BY THIS SCRIPT
----------------------------</>
  - <f>CMakeLists.txt</>
      <c>VERSION</> in project() and suffix in <c>DOSBOX_VERSION</>

  - <f>vcpkg.json</>
      "version" field (the upstream base only, X.Y.Z)

  - <f>.github/workflows/release-notes-preview.yml</>
      <c>PRE_RELEASE_TAG</> environment variable (skipped when the
      workflow does not exist)

  - <f>.github/ISSUE_TEMPLATE/bug_report.yml</>
  - <f>.github/ISSUE_TEMPLATE/feature_request.yml</>
  - <f>.github/ISSUE_TEMPLATE/question.yml</>
      Version placeholder in example text

<h>FILES NOT UPDATED (require manual intervention)
-----------------------------------------------</>
  - <f>extras/linux/org.dosbox_automation.dosbox_automation.metainfo.xml</>
      Requires release date. Use --release-date flag to add a release
      entry for the version as it is shown (0.84-vc1). --check compares
      the newest entry.

  - <f>resources/webserver/openapi.json</> (<c>info.version</>)
      Hand-maintained with the rest of the spec; --check compares it.

  - Copyright years in various files
      Updated annually, not per-release.
"""

import argparse
import json
import os
import re
import sys
from datetime import date
from pathlib import Path


class Colors:
    """ANSI color codes (only used when output is a TTY)"""
    RESET = "\033[0m"
    BOLD = "\033[1m"
    GREEN = "\033[32m"
    YELLOW = "\033[33m"
    CYAN = "\033[36m"
    BRIGHT_WHITE = "\033[97m"

    @classmethod
    def enabled(cls):
        """Check if colors should be enabled."""
        # Respect NO_COLOR environment variable
        if os.environ.get("NO_COLOR"):
            return False
        # Enable if stdout is a TTY
        return sys.stdout.isatty()


def colorize(text, *codes):
    """Apply color codes to text if colors are enabled."""
    if Colors.enabled():
        return "".join(codes) + text + Colors.RESET
    return text


def filepath(path):
    """Format a filepath with highlighting."""
    return colorize(str(path), Colors.BOLD, Colors.CYAN)


def const(name):
    """Format a constant name with highlighting."""
    return colorize(name, Colors.BOLD, Colors.BRIGHT_WHITE)


def colorize_help_text(text):
    """Process color tags: <f> files, <c> constants, <h> headers."""
    if Colors.enabled():
        text = re.sub(r'<f>([^<]+)</>', lambda m: filepath(m.group(1)), text)
        text = re.sub(r'<c>([^<]+)</>', lambda m: const(m.group(1)), text)
        text = re.sub(r'<h>(.*?)</>',
                      lambda m: colorize(m.group(1), Colors.YELLOW), text, flags=re.DOTALL)
        return text

    return re.sub(r'<[fch]>([^<]+)</>', r'\1', text)


# Repository root (script is in scripts/tools/)
REPO_ROOT = Path(__file__).parent.parent.parent

# Files to update
CMAKE_FILE = REPO_ROOT / "CMakeLists.txt"
VCPKG_FILE = REPO_ROOT / "vcpkg.json"
OPENAPI_FILE = REPO_ROOT / "resources/webserver/openapi.json"
RELEASE_NOTES_WORKFLOW = REPO_ROOT / ".github/workflows/release-notes-preview.yml"
ISSUE_TEMPLATES = [
    REPO_ROOT / ".github/ISSUE_TEMPLATE/bug_report.yml",
    REPO_ROOT / ".github/ISSUE_TEMPLATE/feature_request.yml",
    REPO_ROOT / ".github/ISSUE_TEMPLATE/question.yml",
]
METAINFO_FILE = (
    REPO_ROOT / "extras/linux/org.dosbox_automation.dosbox_automation.metainfo.xml"
)

# A version as it is shown: 0.84-vc1, or 0.84.1-vc1 on a patch base.
VERSION_PATTERN = r'\d+\.\d+(?:\.\d+)?(?:-\w+)?'


def custom_error(message):
    sys.stderr.write(f'error: {message}\n')
    sys.exit(2)

def parse_args():
    """Parse command line arguments."""

    parser = argparse.ArgumentParser(
        description=colorize_help_text(__doc__),
        formatter_class=argparse.RawDescriptionHelpFormatter
    )
    parser.add_argument(
        "version",
        nargs="?",
        help="Base version number (e.g., 0.83.0)"
    )
    parser.add_argument(
        "--vc",
        type=int,
        metavar="N",
        help="Release number, the N in -vcN (default: keep the current one)"
    )
    parser.add_argument(
        "--release-date",
        metavar="YYYY-MM-DD",
        help="Add release entry to metainfo.xml with this date"
    )
    parser.add_argument(
        "--check",
        action="store_true",
        help="Check if all version strings are in sync (no changes made)"
    )
    parser.add_argument(
        "--dry-run",
        action="store_true",
        help="Show what would be changed without modifying files"
    )

    parser.error = custom_error

    args = parser.parse_args()

    if not args.check and not args.version:
        parser.error("version is required unless using --check")

    if args.version and not re.match(r"^\d+\.\d+\.\d+$", args.version):
        parser.error(f"Invalid version format: {args.version} (use X.Y.Z, e.g., 0.83.0)")
    if args.vc is not None and args.vc < 1:
        parser.error("release number must be positive")
    if args.release_date:
        try:
            date.fromisoformat(args.release_date)
        except ValueError:
            parser.error(f"Invalid date format: {args.release_date} (use YYYY-MM-DD)")

    return args


def display_base(base_version):
    """The upstream base as it is shown: without a zero patch level.

    Mirrors the string(REPLACE) on DOSBOX_VERSION in the top-level
    CMakeLists.txt and scripts/ci/get-version.sh. Keep the three in step.
    """
    return base_version.removesuffix(".0")


def build_version_string(base_version, suffix):
    """Build the version string the build reports, e.g. 0.84-vc1."""
    return f"{display_base(base_version)}{suffix}"


def read_file(path):
    """Read file contents."""
    return path.read_text(encoding="utf-8")


def write_file(path, content, dry_run=False):
    """Write file contents (unless dry_run)."""
    if dry_run:
        label = colorize("[dry-run]", Colors.YELLOW)
        print(f"  {label} Would update {filepath(path)}")
    else:
        path.write_text(content, encoding="utf-8")
        label = colorize("Updated", Colors.GREEN)
        print(f"  {label} {filepath(path)}")


def update_cmake(base_version, suffix, dry_run=False):
    """Update CMakeLists.txt VERSION and DOSBOX_VERSION suffix."""
    content = read_file(CMAKE_FILE)

    # Update VERSION in project()
    new_content = re.sub(
        r'(project\(dosbox-automation[^)]*VERSION\s+)\d+\.\d+\.\d+',
        rf'\g<1>{base_version}',
        content
    )

    # Update DOSBOX_VERSION suffix
    if suffix:
        new_content = re.sub(
            r'set\(DOSBOX_VERSION\s+\$\{PROJECT_VERSION\}[^)]*\)',
            f'set(DOSBOX_VERSION ${{PROJECT_VERSION}}{suffix})',
            new_content
        )
    else:
        # No suffix - just use PROJECT_VERSION
        new_content = re.sub(
            r'set\(DOSBOX_VERSION\s+\$\{PROJECT_VERSION\}[^)]*\)',
            'set(DOSBOX_VERSION ${PROJECT_VERSION})',
            new_content
        )

    if new_content != content:
        write_file(CMAKE_FILE, new_content, dry_run)
        return True
    return False


def update_vcpkg_json(full_version, dry_run=False):
    """Update vcpkg.json version field."""
    content = read_file(VCPKG_FILE)

    new_content = re.sub(
        r'^(\s*"version"\s*:\s*")[^"]*(")',
        rf'\g<1>{full_version}\2',
        content,
        count=1,
        flags=re.MULTILINE
    )

    if new_content != content:
        write_file(VCPKG_FILE, new_content, dry_run)
        return True
    return False


def update_release_notes_workflow(full_version, dry_run=False):
    """Update PRE_RELEASE_TAG in release-notes-preview.yml, if there is one."""
    if not RELEASE_NOTES_WORKFLOW.exists():
        return False

    content = read_file(RELEASE_NOTES_WORKFLOW)

    new_content = re.sub(
        r'(PRE_RELEASE_TAG:\s*)\S+',
        rf'\g<1>{full_version}',
        content
    )

    if new_content != content:
        write_file(RELEASE_NOTES_WORKFLOW, new_content, dry_run)
        return True
    return False


def update_issue_templates(full_version, dry_run=False):
    """Update version placeholder in issue templates."""
    updated = False

    for template_path in ISSUE_TEMPLATES:
        if not template_path.exists():
            label = colorize("Warning:", Colors.YELLOW)
            print(f"  {label} {filepath(template_path)} not found")
            continue

        content = read_file(template_path)

        # Match pattern like: E.g., 0.84-vc1, git version
        new_content = re.sub(
            r'(placeholder:\s*["\']E\.g\.,\s*)' + VERSION_PATTERN,
            rf'\g<1>{full_version}',
            content
        )

        if new_content != content:
            write_file(template_path, new_content, dry_run)
            updated = True

    return updated


def add_metainfo_release(full_version, release_date, dry_run=False):
    """Add a release entry for the displayed version to metainfo.xml."""
    if not METAINFO_FILE.exists():
        label = colorize("Warning:", Colors.YELLOW)
        print(f"  {label} {filepath(METAINFO_FILE)} not found")
        return False

    content = read_file(METAINFO_FILE)

    # Check if this version already exists
    if f'<release version="{full_version}"' in content:
        label = colorize("Warning:", Colors.YELLOW)
        print(f"  {label} Release {full_version} already exists in metainfo.xml")
        return False

    # Find the <releases> section and add new entry at the top
    new_entry = f'\t<release version="{full_version}" date="{release_date}"/>'

    new_content = re.sub(
        r'(<releases>\s*\n)',
        rf'\g<1>{new_entry}\n',
        content,
        count=1
    )

    if new_content != content:
        write_file(METAINFO_FILE, new_content, dry_run)
        return True
    return False


def extract_version_from_cmake():
    """Extract current version from CMakeLists.txt."""
    content = read_file(CMAKE_FILE)

    # Extract base version
    match = re.search(r'project\(dosbox-automation[^)]*VERSION\s+(\d+\.\d+\.\d+)', content)
    base_version = match.group(1) if match else None

    # Extract suffix
    match = re.search(r'set\(DOSBOX_VERSION\s+\$\{PROJECT_VERSION\}([^)]*)\)', content)
    suffix = match.group(1).strip() if match else ""

    return base_version, suffix


def extract_version_from_vcpkg():
    """Extract current version from vcpkg.json."""
    content = read_file(VCPKG_FILE)
    match = re.search(r'^\s*"version"\s*:\s*"([^"]*)"', content, re.MULTILINE)
    return match.group(1) if match else ""


def extract_version_from_workflow():
    """Extract current version from release-notes-preview.yml.

    None when the workflow does not exist: it is optional.
    """
    if not RELEASE_NOTES_WORKFLOW.exists():
        return None
    content = read_file(RELEASE_NOTES_WORKFLOW)
    match = re.search(r'PRE_RELEASE_TAG:\s*(\S+)', content)
    return match.group(1) if match else ""


def extract_version_from_openapi():
    """Extract info.version from the API spec, None when there is no spec."""
    if not OPENAPI_FILE.exists():
        return None
    try:
        spec = json.loads(read_file(OPENAPI_FILE))
    except json.JSONDecodeError:
        return ""
    return str(spec.get("info", {}).get("version", ""))


def extract_version_from_metainfo():
    """Extract the newest release entry from metainfo.xml.

    New entries go to the top of <releases>, so the first one is the
    newest. None when the file does not exist.
    """
    if not METAINFO_FILE.exists():
        return None
    match = re.search(r'<release\s+version="([^"]*)"', read_file(METAINFO_FILE))
    return match.group(1) if match else ""


def extract_versions_from_issue_templates():
    """Extract the placeholder version of every issue template that has one."""
    versions = {}
    for template_path in ISSUE_TEMPLATES:
        if not template_path.exists():
            continue
        match = re.search(
            r'placeholder:\s*["\']E\.g\.,\s*(' + VERSION_PATTERN + ')',
            read_file(template_path)
        )
        if match:
            versions[template_path.name] = match.group(1)
    return versions


def check_versions():
    """Check if all versions are in sync."""
    base_version, suffix = extract_version_from_cmake()
    if not base_version:
        custom_error(f"no project version found in {CMAKE_FILE}")
    cmake_full = build_version_string(base_version, suffix)

    # (label, version found, version expected). vcpkg.json holds the
    # upstream base alone: its "version" field does not take our suffix.
    found = [
        ("CMakeLists.txt", cmake_full, cmake_full),
        ("vcpkg.json", extract_version_from_vcpkg(), base_version),
    ]

    openapi_version = extract_version_from_openapi()
    if openapi_version is not None:
        found.append(("openapi.json", openapi_version, cmake_full))

    workflow_version = extract_version_from_workflow()
    if workflow_version is not None:
        found.append(("release-notes-preview.yml", workflow_version, cmake_full))

    for name, version in extract_versions_from_issue_templates().items():
        found.append((f"ISSUE_TEMPLATE/{name}", version, cmake_full))

    metainfo_version = extract_version_from_metainfo()
    if metainfo_version is not None:
        found.append(("metainfo.xml (newest release)", metainfo_version, cmake_full))

    width = max(len(label) for label, _version, _expected in found) + 1
    print("Current versions:")

    in_sync = True
    for label, version, expected in found:
        note = ""
        if version != expected:
            in_sync = False
            note = f"  (expected {expected})"
        padding = " " * (width - len(label))
        print(f"  {filepath(label)}:{padding}{version or 'NOT FOUND'}{note}")

    if not suffix.startswith("-vc"):
        in_sync = False
        print(f"\nDOSBOX_VERSION suffix '{suffix}' is not of the form -vc<N>")

    if in_sync:
        msg = colorize("All versions are in sync.", Colors.GREEN)
        print(f"\n{msg}")
        return True

    msg = colorize("WARNING: Versions are out of sync!", Colors.YELLOW, Colors.BOLD)
    print(f"\n{msg}")
    return False


def main():
    args = parse_args()

    if args.check:
        sys.exit(0 if check_versions() else 1)

    base_version = args.version
    if args.vc is not None:
        suffix = f"-vc{args.vc}"
    else:
        _current_base, suffix = extract_version_from_cmake()
        if not re.fullmatch(r"-vc\d+", suffix):
            custom_error(
                f"no -vc<N> suffix to keep in {CMAKE_FILE} (found '{suffix}'); "
                "pass --vc"
            )
    full_version = build_version_string(base_version, suffix)

    print(f"Setting version to: {const(full_version)}")
    if args.dry_run:
        print("(dry-run mode - no files will be modified)")
    print()

    # Update all files
    update_cmake(base_version, suffix, args.dry_run)
    update_vcpkg_json(base_version, args.dry_run)
    update_release_notes_workflow(full_version, args.dry_run)
    update_issue_templates(full_version, args.dry_run)

    # Optionally add metainfo release entry
    if args.release_date:
        print()
        add_metainfo_release(full_version, args.release_date, args.dry_run)

    print()
    header = colorize("Files not updated", Colors.YELLOW, Colors.BOLD)
    print(f"{header} (require manual intervention):")

    if RELEASE_NOTES_WORKFLOW.exists():
        print(f"  - {const('RELEASE_START_TIME')} in "
              f"{filepath(RELEASE_NOTES_WORKFLOW.relative_to(REPO_ROOT))}")

    print(f"  - {const('info.version')} in "
          f"{filepath('resources/webserver/openapi.json')}")

    if not args.release_date:
        print(f"  - {filepath(METAINFO_FILE.relative_to(REPO_ROOT))} "
              f"(use --release-date for actual releases)")


if __name__ == "__main__":
    main()
