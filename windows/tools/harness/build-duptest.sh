#!/bin/bash
# Copyright (C) 2026 bouncyball
# Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
# SPDX-License-Identifier: GPL-3.0-or-later

# build-duptest.sh [output] : duptest for Linux, over the usbfs transport
# (default output: /tmp/duptest, outside the repo), and crosstest beside it.
# Windows builds the same source with build.ps1.
set -e
R=$(cd "$(dirname "$0")/../../.." && pwd); OUT=${1:-/tmp/duptest}; T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
SD=(); L=()
if pkg-config --exists libsystemd; then SD=(-DEMU_HAVE_SDBUS); read -ra L <<< "$(pkg-config --libs libsystemd)"; fi
F=(-O2 -Wall -Wextra -D_GNU_SOURCE "-I$R/engine" "-I$R/linux/transport")
for s in engine/emusbk_engine.c engine/emusbk_boxctl.c engine/emusbk_os_posix.c \
         engine/emusbk_settings_file.c linux/os/emusbk_os_linux.c \
         linux/transport/emusbk_transport_usbfs.c; do
    gcc -std=gnu11 "${F[@]}" "${SD[@]}" -c "$R/$s" -o "$T/$(basename "$s" .c).o"
done
X=$(dirname "$OUT")/crosstest
g++ -std=gnu++17 "${F[@]}" "$R/windows/tools/harness/duptest.cpp" "$T"/*.o -o "$OUT" -lpthread -lrt -lm "${L[@]}"
g++ -std=gnu++17 "${F[@]}" "$R/windows/tools/harness/crosstest.cpp" "$T"/*.o -o "$X" -lpthread -lrt -lm "${L[@]}"
echo "built $OUT and $X"
