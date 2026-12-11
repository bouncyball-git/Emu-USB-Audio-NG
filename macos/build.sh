#!/bin/sh
# Copyright (C) 2026 bouncyball
# Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
# SPDX-License-Identifier: GPL-3.0-or-later

# build.sh - build the Mac suite: windows/build.ps1's counterpart, over the
# Makefile (which stays the one description of the build).
#
#   ./build.sh                  build what is not built yet (make): universal
#   ./build.sh --rebuild        delete build/ first, then build everything
#   ./build.sh --pkg            build, then the installer:
#                               build/EmuUsbAudioNG-Setup-<suite>.pkg, named
#                               as the Windows setup (packaging/build-pkg.sh)
#   ./build.sh --rebuild --pkg  THE RELEASE BUILD: everything compiled from
#                               the tree as it is, then packaged
#   ./build.sh --test           build, then the tests (make test)
#   ./build.sh --native         this Mac's architecture only, for a quicker
#                               build here; never packaged
#   ./build.sh --clean          delete build/ and stop
#
# Then:  sudo ./install.sh      a development install of this build tree
#   or:  open build/EmuUsbAudioNG-Setup-<suite>.pkg
#
# A plain build rebuilds only what make sees changed, and make does not see
# a change of architectures (--native, or make ARCHS=...): that is why a
# release is --rebuild --pkg, and why --pkg refuses binaries that are not
# universal. Signing for distribution: packaging/build-pkg.sh's header.
set -eu

here=$(cd "$(dirname "$0")" && pwd)
cd "$here"

usage() {
    sed -n '/^# build.sh/,/^set -eu/p' "$0" | sed -e '/^set -eu/d' -e 's/^# \{0,1\}//'
}

rebuild=0; pkg=0; test=0; native=0; clean=0
for a in "$@"; do
    case "$a" in
        --rebuild) rebuild=1 ;;
        --pkg)     pkg=1 ;;
        --test)    test=1 ;;
        --native)  native=1 ;;
        --clean)   clean=1 ;;
        -h|--help) usage; exit 0 ;;
        *) echo "build.sh: unknown option '$a'" >&2; usage >&2; exit 2 ;;
    esac
done

# Refused before anything is built, not after a long build.
if [ $clean -eq 1 ] && [ $((rebuild + pkg + test + native)) -ne 0 ]; then
    echo "build.sh: --clean deletes build/ and stops; it takes no other option" >&2
    exit 2
fi
if [ $native -eq 1 ] && [ $pkg -eq 1 ]; then
    echo "build.sh: --pkg packages the universal build; it cannot be combined with --native" >&2
    exit 2
fi
command -v make >/dev/null 2>&1 || {
    echo "build.sh: make is missing - install Apple's Command Line Tools (xcode-select --install)" >&2
    exit 1
}

if [ $clean -eq 1 ]; then
    echo "== cleaning: build/"
    make clean
    echo "== clean complete"
    exit 0
fi

if [ $rebuild -eq 1 ]; then
    echo "== --rebuild: deleting build/ first"
    make clean
fi

if [ $native -eq 1 ]; then
    arch=$(uname -m)
    echo "== building for $arch only"
    make ARCHS="-arch $arch"
else
    echo "== building (universal: arm64 + x86_64)"
    make
fi

if [ $test -eq 1 ]; then
    echo "== testing"
    make test
fi

if [ $pkg -eq 1 ]; then
    # The C products follow ARCHS (the panel and the Netplay are always built
    # for both and joined): a --native build left in build/ is not rebuilt
    # by make, and would be packaged as it is.
    for f in build/emusbk-hubd build/emusbk.driver/Contents/MacOS/emusbk \
             build/emusbk.plugin/Contents/MacOS/emusbk_midi; do
        archs=$(lipo -archs "$f" 2>/dev/null || true)
        case " $archs " in
            *" arm64 "*) ;;
            *) echo "build.sh: $f is not universal ($archs) - run ./build.sh --rebuild --pkg" >&2; exit 1 ;;
        esac
        case " $archs " in
            *" x86_64 "*) ;;
            *) echo "build.sh: $f is not universal ($archs) - run ./build.sh --rebuild --pkg" >&2; exit 1 ;;
        esac
    done
    echo "== packaging"
    make pkg
fi

echo "== done"
[ $pkg -eq 1 ] && ls -1 build/EmuUsbAudioNG-Setup-*.pkg 2>/dev/null || true
echo "next: sudo ./install.sh   (a development install)"
