#!/bin/sh
# Copyright (C) 2026 bouncyball
# Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
# SPDX-License-Identifier: GPL-3.0-or-later

# build-pkg.sh - the installer package: build/EmuUsbAudioNG-Setup-<suite>.pkg
# (docs/macos-plan.md, step 6 and item 9).
#
#   macos/packaging/build-pkg.sh          (or: make -C macos pkg)
#
# ONE package with choices, as the Windows setup's components (its
# Customize list; packaging/distribution.xml), every one ticked by default:
#   Routing    com.emusbk.pkg       (packaging/scripts)
#       /Library/Application Support/emusbk/   emusbk-hubd, its plist template
#       /Library/LaunchDaemons/com.emusbk.hubd.plist   (written by postinstall)
#       /Library/Audio/Plug-Ins/HAL/emusbk.driver
#       /Applications/E-MU USB.app
#       /Library/LaunchAgents/com.emusbk.panel.plist   the menu bar app at login
#              com.emusbk.midi.pkg  (packaging/midi-scripts), in the same choice:
#       /Library/Audio/MIDI Drivers/emusbk.plugin   (no choice of its own, owner)
#   Netplay    com.emusbk.netplay.pkg (packaging/netplay-scripts) - the
#              retired separate package's id, so it upgrades that one
#       /Applications/emusbk Netplay.app
#   (hidden)   com.emusbk.common.pkg, whatever is chosen
#       /Library/Application Support/emusbk/uninstall.sh
# The package's version is the suite's (EMUSBK_SUITE_VERSION_STR, as the
# Windows setup's); the Netplay's part has its own (the app's).
#
# SIGNING. Without settings everything is ad-hoc signed, as `make` builds it:
# it runs on the Mac it is installed on, and a package downloaded from the
# web is refused by Gatekeeper until the user allows it in System Settings
# (Privacy & Security, "Open Anyway"). For distribution set:
#   EMUSBK_SIGN_APP="Developer ID Application: <name> (<team>)"
#   EMUSBK_SIGN_PKG="Developer ID Installer: <name> (<team>)"
#   EMUSBK_NOTARY_PROFILE=<a notarytool keychain profile>   (xcrun notarytool store-credentials)
# and the binaries are signed with the hardened runtime and a timestamp, the
# package signed, submitted to Apple's notary service and stapled.
set -eu

here=$(cd "$(dirname "$0")" && pwd)
macos=$(cd "$here/.." && pwd)
build="$macos/build"
# The SUITE's number, as Windows' setup (engine/emusbk_version.h): the
# package and its parts' receipts - the panel's About reads it from there.
ver=$(sed -n 's/^#define EMUSBK_SUITE_VERSION_STR *"\(.*\)".*/\1/p' "$macos/../engine/emusbk_version.h")
[ -n "$ver" ] || { echo "build-pkg.sh: no EMUSBK_SUITE_VERSION_STR" >&2; exit 1; }

echo "== building (make hubd hal midi panel netplay)"
make -C "$macos" hubd hal midi panel netplay >/dev/null
npver=$(plutil -extract CFBundleShortVersionString raw "$build/emusbk Netplay.app/Contents/Info.plist")
[ -n "$npver" ] || { echo "build-pkg.sh: the Netplay has no CFBundleShortVersionString" >&2; exit 1; }

stage="$build/pkg"
rm -rf "$stage"
core="$stage/core"; midi="$stage/midi"; netplay="$stage/netplay"; common="$stage/common"
support="Library/Application Support/emusbk"
mkdir -p "$core/$support" "$core/Library/Audio/Plug-Ins/HAL" "$core/Applications" "$core/Library/LaunchAgents" \
         "$midi/Library/Audio/MIDI Drivers" "$netplay/Applications" "$common/$support"

echo "== staging $ver (the Netplay $npver)"
install -m 755 "$build/emusbk-hubd" "$core/$support/emusbk-hubd"
install -m 644 "$macos/hubd/com.emusbk.hubd.plist" "$core/$support/com.emusbk.hubd.plist.template"
ditto "$build/emusbk.driver" "$core/Library/Audio/Plug-Ins/HAL/emusbk.driver"
ditto "$build/emusbk-panel.app" "$core/Applications/E-MU USB.app"
install -m 644 "$here/com.emusbk.panel.plist" "$core/Library/LaunchAgents/com.emusbk.panel.plist"
ditto "$build/emusbk.plugin" "$midi/Library/Audio/MIDI Drivers/emusbk.plugin"
ditto "$build/emusbk Netplay.app" "$netplay/Applications/emusbk Netplay.app"
install -m 755 "$here/uninstall.sh" "$common/$support/uninstall.sh"
# Debug symbols stay in the build tree: `cc -g` leaves an .dSYM beside the
# binary - inside the plug-in's bundle here - and it is no part of a release.
find "$stage" -name "*.dSYM" -prune -exec rm -rf {} +
# No extended attributes: pkgbuild would carry each as an AppleDouble file
# ("._Info.plist" - com.apple.provenance, which macOS puts on every file a
# tool writes) into the bundles it installs.
xattr -cr "$stage"

hubd="$core/$support/emusbk-hubd"
hal="$core/Library/Audio/Plug-Ins/HAL/emusbk.driver"
panel="$core/Applications/E-MU USB.app"
plugin="$midi/Library/Audio/MIDI Drivers/emusbk.plugin"
npapp="$netplay/Applications/emusbk Netplay.app"
if [ -n "${EMUSBK_SIGN_APP:-}" ]; then
    echo "== signing: $EMUSBK_SIGN_APP (hardened runtime)"
    for f in "$hubd" "$hal" "$plugin"; do
        codesign --force --options runtime --timestamp -s "$EMUSBK_SIGN_APP" "$f"
    done
    # The panel records Input 1 for "Calibrate latency", the Netplay one of
    # this Mac's inputs: under the hardened runtime that needs the
    # audio-input entitlement.
    codesign --force --options runtime --timestamp --entitlements "$macos/app/panel.entitlements" \
             -s "$EMUSBK_SIGN_APP" "$panel"
    codesign --force --options runtime --timestamp --entitlements "$macos/netplay/netplay.entitlements" \
             -s "$EMUSBK_SIGN_APP" "$npapp"
else
    echo "== signing: ad-hoc (local use; see the header for distribution)"
    for f in "$hubd" "$hal" "$plugin" "$panel" "$npapp"; do
        codesign --force -s - "$f" 2>/dev/null
    done
fi
for f in "$hubd" "$hal" "$plugin" "$panel" "$npapp"; do
    codesign --verify --strict "$f"
done

# component <root> <id> <version> <file> [<scripts>]: one choice's package.
# Bundles stay where the package puts them: by default Installer "relocates"
# a bundle to wherever one with the same identifier already is (a build
# tree, a copy on another disk) and installs THERE.
component() {
    pkgbuild --analyze --root "$1" "$1.components.plist" >/dev/null
    n=$(plutil -extract . raw "$1.components.plist" 2>/dev/null || echo 0)
    i=0
    while [ "$i" -lt "$n" ]; do
        plutil -replace "$i.BundleIsRelocatable" -bool NO "$1.components.plist"
        i=$((i + 1))
    done
    if [ -n "${5:-}" ]; then
        pkgbuild --root "$1" --component-plist "$1.components.plist" --scripts "$5" \
                 --identifier "$2" --version "$3" --install-location / "$stage/$4" >/dev/null
    else
        pkgbuild --root "$1" --component-plist "$1.components.plist" \
                 --identifier "$2" --version "$3" --install-location / "$stage/$4" >/dev/null
    fi
}

echo "== packaging"
component "$core"    com.emusbk.pkg         "$ver"   core.pkg    "$here/scripts"
component "$midi"    com.emusbk.midi.pkg    "$ver"   midi.pkg    "$here/midi-scripts"
component "$netplay" com.emusbk.netplay.pkg "$npver" netplay.pkg "$here/netplay-scripts"
component "$common"  com.emusbk.common.pkg  "$ver"   common.pkg
sed -e "s|@CORE_VER@|$ver|g" -e "s|@NETPLAY_VER@|$npver|g" "$here/distribution.xml" > "$stage/distribution.xml"
xmllint --noout "$stage/distribution.xml"
# The installer's picture: the project icon (the Windows wizard's, from the
# same SVG) at the bottom left of the window, under the list of steps - at
# 40% of a 164-point-wide panel, as Windows' large wizard picture has it.
# Transparent, so it sits on the light and the dark window alike; @2x.
mkdir -p "$stage/resources"
make -C "$macos" build/render-icon >/dev/null
"$build/render-icon" --svg "$macos/../windows/panel/emusbk_icon.svg" --out "$stage/resources/background.png" \
    --size 66 --width 164 --height 130 --top 40 --scale 2
# The Windows setup's name with the Mac's extension (EmuUsbAudioNG-Setup-
# <suite>.exe): one release, one name, the same suite number.
out="$build/EmuUsbAudioNG-Setup-$ver.pkg"
if [ -n "${EMUSBK_SIGN_PKG:-}" ]; then
    productbuild --distribution "$stage/distribution.xml" --package-path "$stage" --resources "$stage/resources" \
                 --sign "$EMUSBK_SIGN_PKG" "$out" >/dev/null
else
    productbuild --distribution "$stage/distribution.xml" --package-path "$stage" --resources "$stage/resources" "$out" >/dev/null
fi

if [ -n "${EMUSBK_NOTARY_PROFILE:-}" ]; then
    echo "== notarising (Apple's service; a few minutes)"
    xcrun notarytool submit "$out" --keychain-profile "$EMUSBK_NOTARY_PROFILE" --wait
    xcrun stapler staple "$out"
fi
echo "built $out"
