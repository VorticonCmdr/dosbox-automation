"""Locate the dosbox binary the integration tests and helper scripts run."""

import os
import sys
from pathlib import Path

BUILD_DIR = Path(__file__).resolve().parents[2] / "build"

# Used when no preset build is found; also what the docs give as the default.
FALLBACK = BUILD_DIR / "debug-linux" / "dosbox"

# Where the CMakePresets.json presets put the binary, debug builds first.
# The Xcode and Visual Studio generators add a per-configuration directory.
PRESET_BINARIES = {
    "darwin": [
        "debug-macos/Debug/dosbox",
        "release-macos/Release/dosbox",
        "release-macos-arm64/Release/dosbox",
        "release-macos-x86_64/Release/dosbox",
    ],
    "win32": [
        "debug-windows-vs2022/Debug/dosbox.exe",
        "debug-windows/Debug/dosbox.exe",
        "release-windows-vs2022/Release/dosbox.exe",
        "release-windows/Release/dosbox.exe",
    ],
    "linux": [
        "debug-linux/dosbox",
        "release-linux/dosbox",
    ],
}

# The generic Ninja presets work on every platform.
GENERIC_BINARIES = ["debug/dosbox", "release/dosbox"]


def candidate_paths(platform=sys.platform, build_dir=BUILD_DIR):
    """Binary locations to try for a platform, most likely first."""
    suffix = ".exe" if platform == "win32" else ""
    names = [
        *PRESET_BINARIES.get(platform, PRESET_BINARIES["linux"]),
        *(name + suffix for name in GENERIC_BINARIES),
    ]
    return [build_dir / name for name in names]


def default_dosbox_bin():
    """Return DOSBOX_BIN if set, else the first preset build that exists."""
    from_env = os.environ.get("DOSBOX_BIN")
    if from_env:
        return from_env
    for path in candidate_paths():
        if path.is_file():
            return str(path)
    return str(FALLBACK)
