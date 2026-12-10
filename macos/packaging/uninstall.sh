#!/bin/sh
# Copyright (C) 2026 bouncyball
# Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
# SPDX-License-Identifier: GPL-3.0-or-later

# uninstall.sh - remove E-MU USB, or one part of it, and nothing else
# (docs/macos-plan.md, step 6 and item 9).
#
#   sudo "/Library/Application Support/emusbk/uninstall.sh"            everything
#   sudo "/Library/Application Support/emusbk/uninstall.sh" core       Routing (its MIDI driver too)
#   sudo "/Library/Application Support/emusbk/uninstall.sh" netplay    the Netplay
#
# Installed with the package whatever was chosen; macos/uninstall.sh in the
# source tree runs this one. The Mac's Installer only adds: a part unticked
# on a reinstall stays until this script removes it (Windows' setup removes
# it itself). The MIDI driver is Routing's: it comes and goes with it. The
# users' settings (~/Library/Application Support/emusbk/ and
# .../emusbk Netplay/) are left alone: reinstalling finds them. Removing
# Routing restarts Core Audio so the devices go (audio pauses for a moment).
set -u
[ "$(id -u)" -eq 0 ] || { echo "uninstall.sh: run it with sudo" >&2; exit 1; }
part=${1:-all}
case "$part" in
    all|core|netplay) ;;
    *) echo "usage: uninstall.sh [core|netplay]   (none: everything)" >&2; exit 2 ;;
esac
support="/Library/Application Support/emusbk"
netplay="/Applications/emusbk Netplay.app"

# The users running a program (by its executable's name), and the one at the
# console - each GUI session an agent or an app of ours may be in.
users_of() {
    for u in $(ps -axo user= -o comm= | awk -v n="$1" '$NF ~ ("/" n "$") || $NF == n {print $1}' | sort -u) \
             $(stat -f%Su /dev/console 2>/dev/null); do
        [ "$u" = root ] || [ "$u" = loginwindow ] || echo "$u"
    done | sort -u
}

if [ "$part" = all ] || [ "$part" = core ]; then
    echo "== Routing: stopping the daemon and the app"
    launchctl bootout system/com.emusbk.hubd 2>/dev/null || echo "   (daemon not loaded)"
    for u in $(users_of emusbk-panel); do
        launchctl bootout "gui/$(id -u "$u" 2>/dev/null)/com.emusbk.panel" 2>/dev/null || true
    done
    pkill -x emusbk-panel 2>/dev/null || true
    echo "== Routing: removing the files"
    rm -f /Library/LaunchDaemons/com.emusbk.hubd.plist /Library/LaunchAgents/com.emusbk.panel.plist
    rm -rf "/Applications/E-MU USB.app" /Library/Audio/Plug-Ins/HAL/emusbk.driver
    rm -f "$support/emusbk-hubd" "$support/com.emusbk.hubd.plist.template"
    pkgutil --forget com.emusbk.pkg >/dev/null 2>&1 || true
fi

if [ "$part" = all ] || [ "$part" = core ]; then
    echo "== Routing: removing the MIDI driver"
    rm -rf "/Library/Audio/MIDI Drivers/emusbk.plugin"
    killall MIDIServer 2>/dev/null || true             # it lets go of the driver it loaded
    pkgutil --forget com.emusbk.midi.pkg >/dev/null 2>&1 || true
fi

if [ "$part" = all ] || [ "$part" = netplay ]; then
    echo "== the Netplay: quitting it"
    app="$netplay/Contents/MacOS/emusbk-netplayd"
    for u in $(users_of emusbk-netplayd); do
        uid=$(id -u "$u" 2>/dev/null) || continue
        if [ -x "$app" ]; then
            launchctl asuser "$uid" sudo -u "$u" "$app" --quit 2>/dev/null || true
            # Start at login only where it starts THIS copy.
            launchctl asuser "$uid" sudo -u "$u" "$app" --autostart off 2>/dev/null || true
        fi
    done
    pkill -x emusbk-netplayd 2>/dev/null || true
    echo "== the Netplay: removing the files"
    fw=/usr/libexec/ApplicationFirewall/socketfilterfw
    if [ -x "$fw" ]; then "$fw" --remove "$netplay" >/dev/null 2>&1 || true; fi
    rm -rf "$netplay" "/Library/Application Support/emusbk Netplay"   # the latter: the retired separate package's
    pkgutil --forget com.emusbk.netplay.pkg >/dev/null 2>&1 || true
fi

if [ "$part" = all ]; then
    rm -rf "$support"                                  # this script too - it has been read
    pkgutil --forget com.emusbk.common.pkg >/dev/null 2>&1 || true
fi

if [ "$part" = all ] || [ "$part" = core ]; then
    echo "== restarting coreaudiod (audio pauses for a moment)"
    old=$(pgrep -x coreaudiod || true)
    killall coreaudiod 2>/dev/null || true
    i=0
    while [ $i -lt 50 ]; do
        new=$(pgrep -x coreaudiod || true)
        [ -n "$new" ] && [ "$new" != "$old" ] && break
        sleep 0.2; i=$((i + 1))
    done
    echo "   coreaudiod ${old:-none} -> ${new:-none}"
fi

case "$part" in
    all)     echo "uninstalled. Your settings are kept in ~/Library/Application Support/emusbk/ and .../emusbk Netplay/." ;;
    core)    echo "Routing uninstalled. Your settings are kept in ~/Library/Application Support/emusbk/." ;;
    netplay) echo "the Netplay uninstalled. Its settings are kept in ~/Library/Application Support/emusbk Netplay/." ;;
esac
