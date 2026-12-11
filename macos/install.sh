#!/bin/sh
# Copyright (C) 2026 bouncyball
# Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
# SPDX-License-Identifier: GPL-3.0-or-later

# install.sh - install the emusbk Mac driver for development (docs/macos-plan.md, step 3c).
#
#   sudo macos/install.sh          (after `cd macos && ./build.sh`, or make)
#
# What it does, in order - nothing else:
#   1. stops a previous emusbk-hubd LaunchDaemon, if one is loaded
#   2. copies build/emusbk-hubd to /Library/Application Support/emusbk/
#   3. writes /Library/LaunchDaemons/com.emusbk.hubd.plist from
#      hubd/com.emusbk.hubd.plist: runs as the user who ran sudo, registers
#      the com.emusbk.hubd Mach service, logs to /tmp/emusbk-hubd.log
#   4. copies build/emusbk.driver to /Library/Audio/Plug-Ins/HAL/, and
#      build/emusbk.plugin (the 0404's MIDI) to /Library/Audio/MIDI Drivers/
#   5. loads the LaunchDaemon
#   6. restarts coreaudiod, which loads the plug-in - ALL AUDIO ON THE MAC
#      STOPS FOR A SECOND OR TWO, and apps playing audio may need restarting -
#      and MIDIServer, which loads the MIDI driver (it starts again on demand)
#
# Undo with: sudo macos/uninstall.sh
set -eu

here=$(cd "$(dirname "$0")" && pwd)
build="$here/build"
label=com.emusbk.hubd
dest_dir="/Library/Application Support/emusbk"
plist=/Library/LaunchDaemons/$label.plist
hal_dir=/Library/Audio/Plug-Ins/HAL
bundle=emusbk.driver

[ "$(id -u)" -eq 0 ] || { echo "install.sh: run it with sudo" >&2; exit 1; }
user=${SUDO_USER:-}
[ -n "$user" ] && [ "$user" != root ] || { echo "install.sh: run it with sudo from your own account (SUDO_USER is not set)" >&2; exit 1; }
[ -x "$build/emusbk-hubd" ] || { echo "install.sh: $build/emusbk-hubd is missing - run ./build.sh (or make) first" >&2; exit 1; }
[ -d "$build/$bundle" ] || { echo "install.sh: $build/$bundle is missing - run ./build.sh (or make) first" >&2; exit 1; }
[ -d "$build/emusbk.plugin" ] || { echo "install.sh: $build/emusbk.plugin is missing - run ./build.sh (or make) first" >&2; exit 1; }
codesign --verify --strict "$build/$bundle" || { echo "install.sh: $build/$bundle does not verify" >&2; exit 1; }
if pgrep -x emusbk-hubd >/dev/null 2>&1 && ! launchctl print system/$label >/dev/null 2>&1; then
    echo "install.sh: an emusbk-hubd is running outside launchd - stop it first (it holds the boxes)" >&2
    exit 1
fi

echo "== 1. stopping a previous $label, if any"
launchctl bootout system/$label 2>/dev/null || true
# Until launchd has let go of it: bootout can return while a daemon stopping
# a box that does not answer is still at it (packaging/scripts/postinstall).
i=0
while launchctl print system/$label >/dev/null 2>&1 && [ $i -lt 125 ]; do sleep 0.2; i=$((i + 1)); done

echo "== 2. emusbk-hubd -> $dest_dir"
mkdir -p "$dest_dir"
install -o root -g wheel -m 755 "$build/emusbk-hubd" "$dest_dir/emusbk-hubd"

echo "== 3. $plist (runs as $user)"
sed -e "s|@HUBD@|$dest_dir/emusbk-hubd|" -e "s|@USER@|$user|" "$here/hubd/$label.plist" > "$plist.new"
plutil -lint "$plist.new" >/dev/null
chown root:wheel "$plist.new"
chmod 644 "$plist.new"
mv -f "$plist.new" "$plist"

echo "== 4. $bundle -> $hal_dir"
mkdir -p "$hal_dir"
rm -rf "$hal_dir/$bundle"
ditto "$build/$bundle" "$hal_dir/$bundle"
chown -R root:wheel "$hal_dir/$bundle"
codesign --verify --strict "$hal_dir/$bundle"
midi_dir="/Library/Audio/MIDI Drivers"
mkdir -p "$midi_dir"
rm -rf "$midi_dir/emusbk.plugin"
ditto "$build/emusbk.plugin" "$midi_dir/emusbk.plugin"
chown -R root:wheel "$midi_dir/emusbk.plugin"
codesign --verify --strict "$midi_dir/emusbk.plugin"

echo "== 5. loading $label"
launchctl bootstrap system "$plist"
sleep 1
launchctl print system/$label | grep -E "^\s*(state|pid) =" || true

echo "== 6. restarting coreaudiod (audio pauses for a moment)"
# Not `launchctl kickstart`: SIP refuses it for Apple's daemons (measured
# 2026-11-29: the old coreaudiod kept running and never loaded the plug-in).
# Killed, launchd starts a fresh one - which loads the HAL plug-ins.
old_ca=$(pgrep -x coreaudiod || true)
killall coreaudiod 2>/dev/null || true
i=0
while [ $i -lt 50 ]; do
    new_ca=$(pgrep -x coreaudiod || true)
    [ -n "$new_ca" ] && [ "$new_ca" != "$old_ca" ] && break
    sleep 0.2; i=$((i + 1))
done
if [ -n "${new_ca:-}" ] && [ "$new_ca" != "$old_ca" ]; then
    echo "   coreaudiod $old_ca -> $new_ca"
else
    echo "   coreaudiod did NOT restart (still ${old_ca:-none}) - run: sudo killall coreaudiod" >&2
fi

killall MIDIServer 2>/dev/null || true

echo
echo "installed. Check:"
echo "  tail -f /tmp/emusbk-hubd.log                              hubd"
echo "  /usr/bin/log stream --predicate 'subsystem == \"com.emusbk.hal\"'   the plug-in"
echo "  macos/build/ca_test --list                                what Core Audio sees"
echo "  macos/build/midi_test --list                              what CoreMIDI sees"
