#!/usr/bin/env bash

# SPDX-FileCopyrightText:  2024-2024 The DOSBox Staging Team
# SPDX-License-Identifier: GPL-2.0-or-later

usage() {
    printf "%s\n" "\
Usage: $0 TYPE

Print dosbox-automation version information.

TYPE must be one of:
  version            Current version without 'v' prefix, as the build
                     reports it (e.g., 0.84-vc1)

  hash               Minimum 5-char long Git hash of the currently checked
                     out commit; can be longer to guarantee uniqueness
                     (e.g., da3c5, c22ef8)

  version-and-hash   Version and Git hash concatenated with a dash
                     (e.g., 0.84-vc1-c22ef8)
"
}

if [ "$#" -lt 1 ]; then
    usage
    exit 0
fi

# The checkout this script lives in, so it also works when called from
# another directory.
ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd) || exit 1

VERSION=$(
    grep "project(dosbox-automation" -A 2 "$ROOT/CMakeLists.txt" \
        | grep "VERSION" | sed "s/ *VERSION *//g" | cut -d"\"" -f2
)

SUFFIX=$(
    grep "set(DOSBOX_VERSION" "$ROOT/CMakeLists.txt" | cut -d" " -f2 \
        | sed "s/\${PROJECT_VERSION}//g" | sed "s/)//g"
)

# Same rule as the top-level CMakeLists.txt applies to DOSBOX_VERSION: the
# upstream base is written without a zero patch level (0.84-vc1, not
# 0.84.0-vc1). Keep the two in step.
case $VERSION in
    *.*.0) VERSION=${VERSION%.0} ;;
esac

if [ -z "$VERSION" ]; then
    echo "$0: no project version found in $ROOT/CMakeLists.txt" >&2
    exit 1
fi

GIT_HASH=$(git -C "$ROOT" rev-parse --short=5 HEAD)

case $1 in
    version)          echo "$VERSION$SUFFIX" ;;
    hash)             echo "$GIT_HASH" ;;
    version-and-hash) echo "$VERSION$SUFFIX-$GIT_HASH" ;;
    *)                usage; exit 1 ;;
esac
