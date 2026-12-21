#!/bin/bash
# Copyright (C) 2026 bouncyball
# Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
# SPDX-License-Identifier: GPL-3.0-or-later

# crosstest-alsa.sh PLAY_CARD PLAY_RATE REC_CARD REC_RATE [starts]
#
# crosstest through ALSA instead of our engine: aplay plays the tones on one
# box, arecord records them on another, crosstest --judge judges the file.
# The cards are ids or numbers
# from `aplay -l`. hw: is used, so nothing converts rate or format.
#
# CROSSTEST names the tool (default /tmp/crosstest, from build-duptest.sh).
# Exit code: 0 all clean, 3 some not, 1 the test could not run, 2 bad arguments.
set -u
[ $# -ge 4 ] || { echo "usage: $0 PLAY_CARD PLAY_RATE REC_CARD REC_RATE [starts]"; exit 2; }
PC=$1; PR=$2; RC=$3; RR=$4; N=${5:-6}
X=${CROSSTEST:-/tmp/crosstest}
[ -x "$X" ] || { echo "no $X: run build-duptest.sh first"; exit 1; }
T=$(mktemp -d); P=
trap '[ -n "$P" ] && kill "$P" 2>/dev/null; rm -rf "$T"' EXIT
"$X" --make "$T/play.raw" --rate "$PR" --seconds 14 || exit 1
echo "ALSA: card $PC plays at $PR, card $RC records at $RR"
bad=0
for ((i = 1; i <= N; i++)); do
    aplay -q -D "hw:$PC,0" -t raw -f S24_3LE -c 2 -r "$PR" "$T/play.raw" 2> "$T/play.err" &
    P=$!
    sleep 1                              # the tone is up before the recording starts
    if ! kill -0 "$P" 2>/dev/null; then echo "aplay failed:"; cat "$T/play.err"; P=; exit 1; fi
    # 9 s: crosstest leaves out the first half second. The tone lasts 14 s.
    if ! arecord -q -D "hw:$RC,0" -t raw -f S24_3LE -c 2 -r "$RR" -d 9 "$T/rec.raw" 2> "$T/rec.err"; then
        # ALSA stops a recording with an I/O error when a box sends nothing: a bad
        # start, not the end of the test.
        printf '%2d FAILED   ' "$i"; cat "$T/rec.err"
        bad=$((bad + 1)); kill "$P" 2>/dev/null; wait "$P" 2>/dev/null; P=
        continue
    fi
    printf '%2d ' "$i"
    "$X" --judge "$T/rec.raw" --rate "$RR"; rc=$?
    [ $rc -eq 1 ] && exit 1
    [ $rc -eq 0 ] || bad=$((bad + 1))
    # An underrun or overrun is the computer's fault, not the box's.
    wait "$P"; P=
    cat "$T/play.err" "$T/rec.err"
done
echo "not clean: $bad of $N"
[ "$bad" -eq 0 ] || exit 3
