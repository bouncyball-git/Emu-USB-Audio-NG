// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_presets.c - presets: the whole routing + mixer setup as a file.
//
// The format, the writer and the loader, moved out of the Win32 panel on
// 2026-09-12 (docs/macos-plan.md item 3c) unchanged in what they read
// and write. The loader takes an EmuPresetUi for what only the UI can
// do: word a refusal, ask before the rack changes, WRITE THE ENDPOINT
// SLOTS (an elevated reg add on Windows, the preferences domain on the
// Mac), re-enumerate, and refresh once everything is applied. The
// folder and the file name are the caller's: the model takes a path.
//
// A preset IS a file. There is deliberately no export or import:
// copying one of those files in or out is the file manager's job.
//
// WHAT IT DOES NOT CARRY, on purpose: per-device hardware settings
// (rate, buffer, S/PDIF format, clock source) are written but never
// applied. Those belong to the DEVICE rather than to the setup, and
// loading a preset must never yank the buffer size out from under a
// DAW that is using that device.

#include "emusbk_model.h"
#include "../engine/emusbk_settings.h"
#include "../engine/emusbk_contract.h"   // EMUSBK_RATES, EMU_LATENCY_CAL_NONE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

// THE MAGIC IS THE PREFIX; THE NUMBER AFTER IT IS THE FORMAT VERSION.
//
// Split apart because they were one string, compared whole - so bumping
// the number would have made every existing preset "not an emusbk
// preset", which is the worst possible way to introduce versioning.
//
//   1  the original: bare route keys, no sections, no aggregates
//   2  quoted route keys; `<name> = value` names may contain spaces;
//      `aggregates` / `aggregate` / `aggset` / `devset`; named sections
//   3  `master N` -> `mix N`, `mastersel` -> `mixsel`; the bus settings
//      open the mixer section instead of having one of their own
//   4  `aggclock` - software or hardware. A v3 reader would drop the
//      line and silently hardware-clock every software-clocked
//      aggregate, which is exactly what the version gate is for
//   6  `sinkpair` - which PAIR of an aggregate a route lands on. A v5
//      reader drops it and sends the audio to 1/2, which is a
//      different rig, not a slightly different one
//   7  the mix and the pair move ONTO the route line, and are written
//      even at their defaults: `route "Mixer" "agg_X" Mix0 3/4`. The
//      standalone `sinkmix`/`sinkpair` lines are still read
//   8  the pair token also appears on a route OUT of an aggregate,
//      where it names the INPUT pair being read. Whichever end carries
//      `agg_` owns it, and only one end can
//   9  `aggclock <name> = hardware <hw_key>` names the master member:
//      the master is any member now, not the first. A v8 reader takes
//      `hardware` and puts the master on 1/2 - a different rig
//  10  a Mixer route into an aggregate may name SEVERAL pairs, the mirror
//      ticks: `route "Mixer" "agg_X" Mix0 1/2+3/4`. A v9 reader takes the
//      first and plays one box - a different rig
//  11  OUTPUT DELAY: `outdelay <hw_key> = <mode> <value>` per box with one,
//      and `delayroom = <imperial> <temp_c10>` once. A v10 reader drops
//      them and plays every box undelayed - a different rig
//  12  A VASIO'S OWN SETTINGS: `epset <name> = BufferMs:8,...` after its
//      `endpoint` line, for one that has any. A v11 reader drops them and
//      every endpoint offers its default buffer - a different rig
//  13  `epset` on a BRIDGE too: `epset Bridge1 = PlaybackBufferMs:20,...`,
//      its two buffers. A v12 reader applies an epset to a Vasio only, so
//      every bridge would run Auto - a different rig
//   5  routes and sinkmix drop the direction from their tokens:
//      `MixerOut`/`MixerIn` -> `Mixer`, `vin_<name>` -> `<name>`. The
//      slot says the direction. `hw_` and `agg_` stay - they are
//      identities, not directions
//
// The rule is asymmetric on purpose. An OLDER file loads - v1's
// behaviour is a subset, and every reader here accepts both forms - but
// a NEWER one is REFUSED rather than read as far as it parses. A format
// change means a line whose meaning differs, and a loader that skips
// what it does not recognise would apply the half it understood and call
// it a success. Refusing names the reason; guessing produces a rig
// nobody configured.
#define PRESET_MAGIC_W  L"emusbk-preset"
#define PRESET_VERSION  13

// One `device <hw_key> = <family>` line, as read: the key is the hash
// on the machine that wrote it, the name is what lets another machine
// find the same box.
typedef struct {
    wchar_t key[EMUSBK_ROUTE_KEY_CCH];
    wchar_t name[64];
} PresetDevRef;

typedef struct {
    wchar_t row[EMUSBK_ROUTE_KEY_CCH];
    wchar_t col[EMUSBK_ROUTE_KEY_CCH];
} PresetRoute;

// One `aggregate <name> = <members>` line, as read.
typedef struct {
    wchar_t name[80];
    wchar_t members[512];      // comma-separated hw_ keys, IN ORDER
    wchar_t settings[400];     // its `aggset` block, applied ONLY on create
    int     software_clock;    // from `aggclock`; hardware is the default
    wchar_t master[EMUSBK_ROUTE_KEY_CCH];  // `aggclock ... hardware <key>`;
                                           // empty = the first member
} PresetAggRef;

// One slot change for the platform to make (EmuPresetUi.apply_slots).
static void PresetEditAdd(EmuSlotEdit* e, int op, int slot, int kind,
                          const wchar_t* name) {
    memset(e, 0, sizeof(*e));
    e->op   = op;
    e->slot = slot;
    e->kind = kind;
    wcsncpy_s(e->name, _countof(e->name), name, _TRUNCATE);
}

// ---------------------------------------------------------------------
// Write.
// ---------------------------------------------------------------------
static void PresetPutLine(FILE* f, const wchar_t* line) {
    char buf[1024];
    const int n = EmuWideToUtf8(line, buf, sizeof(buf));
    if (n <= 0) return;
    fwrite(buf, 1, (size_t)n, f);
}

static DWORD PresetStripField(const wchar_t* member, const wchar_t* field,
                              DWORD dflt) {
    wchar_t key[240];
    swprintf(key, _countof(key), EMUSBK_REG_MIXER_W L"\\Strips\\%ls",
             member);
    DWORD v = 0;
    if (!EmuSettingsGetDword(EMU_SETTINGS_USER, key, field, &v)) return dflt;
    return v;
}

static DWORD PresetMixerField(const wchar_t* value, DWORD dflt) {
    DWORD v = 0;
    if (!EmuSettingsGetDword(EMU_SETTINGS_USER, EMUSBK_REG_MIXER_W, value, &v)) {
        return dflt;
    }
    return v;
}

static void PresetWriteStrip(const wchar_t* member, int gain, int pan,
                             int mute, int solo, int mono, int mix,
                             int mono_src) {
    wchar_t key[240];
    swprintf(key, _countof(key),
             EMUSBK_REG_MIXER_W L"\\Strips\\%ls", member);
    if (!EmuSettingsEnsureKey(EMU_SETTINGS_USER, key)) return;
    const struct { const wchar_t* n; int v; } kV[] = {
        { L"GainCentiDb", gain }, { L"Pan", pan }, { L"Mute", mute },
        { L"Solo", solo },        { L"Mono", mono }, { L"Mix", mix },
        { L"MonoSrc", mono_src },
    };
    for (int i = 0; i < (int)_countof(kV); i++) {
        EmuSettingsSetDword(EMU_SETTINGS_USER, key, kV[i].n, (DWORD)kV[i].v);
    }
}

static void PresetWriteMaster(int m, int gain, int pan, int mute, int mono,
                              int mono_src) {
    wchar_t g[40], p[40], mu[40], mo[40], ms[40];
    if (m == 0) {
        wcscpy_s(g,  _countof(g),  L"MasterGainCentiDb");
        wcscpy_s(p,  _countof(p),  L"MasterPan");
        wcscpy_s(mu, _countof(mu), L"MasterMute");
        wcscpy_s(mo, _countof(mo), L"MasterMono");
        wcscpy_s(ms, _countof(ms), L"MasterMonoSrc");
    } else {
        swprintf(g,  _countof(g),  L"MasterGainCentiDb%d", m);
        swprintf(p,  _countof(p),  L"MasterPan%d", m);
        swprintf(mu, _countof(mu), L"MasterMute%d", m);
        swprintf(mo, _countof(mo), L"MasterMono%d", m);
        swprintf(ms, _countof(ms), L"MasterMonoSrc%d", m);
    }
    MixerWriteDword(g,  (DWORD)gain);
    MixerWriteDword(p,  (DWORD)pan);
    MixerWriteDword(mu, (DWORD)mute);
    MixerWriteDword(mo, (DWORD)mono);
    MixerWriteDword(ms, (DWORD)mono_src);
}

// Every DWORD under a settings key, as `Name:value,Name:value`.
//
// Enumerated rather than listed, so a setting added later lands in new
// presets with no change here. Values are DWORDs and REG_SZ alike - the
// clock master is a string - so both are emitted, strings verbatim.
// `skip` names values to leave out, by name, AT THE POINT THEY ARE
// EMITTED. It cannot be done afterwards by re-splitting the result: a
// value may itself contain the separator - `Members` is a comma-joined
// list - so filtering the joined string drops the first token of such a
// value and leaves the rest behind as orphan fragments. Measured: an
// aggregate's settings line came out as `hw_2ad1912d,hw_1baddd2d`, the
// tail of a membership list masquerading as settings.
//
// The same fact bounds what this format can carry: a REG_SZ whose value
// contains a comma cannot round-trip through it. Nothing written here
// has one, and `Members` - the one value that does - is precisely what
// the caller skips.
// A UNIT'S LATENCY CALIBRATION IS NOT A SETTING A PRESET OWNS. It is a
// measurement of one physical box ("Calibrate latency", EmuHwLatencyFrames),
// stored in that box's key beside its settings. A preset describes a setup
// and is applied to whatever box resolves to the same slot - on another
// machine, the one connected box of that family - so carrying the values
// would hand one unit's measurement to a different box. They are never
// written into a preset, never taken from one, and survive a load's wipe.
static int PresetIsCalValue(const wchar_t* name) {
    return name && _wcsnicmp(name, L"LatencyCal", 10) == 0;
}

static int PresetSettingsBlock(int scope, const wchar_t* key,
                               const wchar_t* const* skip, int n_skip,
                               wchar_t* out, size_t cch) {
    if (!out || !cch) return 0;
    out[0] = L'\0';
    EmuSettingsKey h;
    if (!EmuSettingsOpen(scope, key, &h)) {
        return 0;
    }
    int n = 0;
    for (unsigned i = 0; ; i++) {
        wchar_t vn[128];
        int is_dword = 0; DWORD data = 0;
        if (!EmuSettingsEnumValue(&h, i, vn, _countof(vn), &is_dword, &data)) break;
        {
            int skipped_here = 0;
            for (int k = 0; k < n_skip && !skipped_here; k++) {
                if (_wcsicmp(vn, skip[k]) == 0) skipped_here = 1;
            }
            if (skipped_here) continue;
        }
        if (PresetIsCalValue(vn)) continue;
        wchar_t one[220];
        if (is_dword) {
            swprintf(one, _countof(one), L"%ls%ls:%lu", n ? L"," : L"", vn,
                     (unsigned long)data);
        } else {
            // A string (DeviceName); anything else is left behind. An
            // empty string is left behind too - nothing here writes one.
            wchar_t str[256];
            if (!EmuSettingsGetString(scope, key, vn, str, _countof(str))) continue;
            swprintf(one, _countof(one), L"%ls%ls:%ls", n ? L"," : L"", vn, str);
        }
        if (wcslen(out) + wcslen(one) + 1 >= cch) break;
        wcsncat_s(out, cch, one, _TRUNCATE);
        n++;
    }
    EmuSettingsClose(&h);
    return n > 0;
}

// EFFECTIVE settings, not merely persisted ones.
//
// A device whose settings dialog has never been opened has no
// `Devices\<id>` key at all - it runs on the driver's defaults, and it
// runs on them just as definitely as a saved device runs on its saved
// values. Emitting nothing for it made the preset lossy in exactly the
// case where the reader has least other information: a device the user
// has never touched.
//
// So the persisted block is written when it exists, and the defaults are
// filled in for the four values that decide how the device runs when
// nothing is saved. Those four are the ones with a documented fallback
// in this file - IdleDefaultRate / IdleDefaultBuffer / IdleDefaultUrbs
// and the poll mode - rather than every value the dialog can write, so
// this cannot claim a default it does not actually know.
static int PresetDeviceSettings(EmuModel* m, int d,
                                wchar_t* out, size_t cch) {
    wchar_t safe[160], key[240];
    SanitiseInstanceForKey(m->devs[d].instance_id, safe, _countof(safe));
    swprintf(key, _countof(key), EMUSBK_REG_DEVICES_FMT_W, safe);
    if (PresetSettingsBlock(EMU_SETTINGS_USER, key, NULL, 0, out, cch)) {
        return 1;
    }

    DWORD poll = 0;
    if (!ReadDeviceDword(m->devs[d].instance_id, L"UsbPollModeUs", &poll)) {
        poll = 500;
    }
    swprintf(out, cch,
             L"SampleRate:%ld,PreferredBufferFrames:%ld,UrbsInFlight:%ld,"
             L"UsbPollModeUs:%lu",
             IdleDefaultRate(m->devs[d].instance_id),
             IdleDefaultBuffer(m->devs[d].instance_id),
             IdleDefaultUrbs(m->devs[d].instance_id),
             (unsigned long)poll);
    return 1;
}

// The same for an aggregate, and it is never empty.
//
// An aggregate ALWAYS has a settings key - `Members` and `Master` live
// in it - so the block below always finds something. Those two are
// filtered out on purpose: the `aggregate` line is their authoritative
// home, and a second copy here would be a second source of truth for the
// clock master, which the first-member invariant exists to prevent.
//
// What is left is the settings half - rate, buffer, force, URB depth,
// poll - and when the endpoint's own dialog has never been opened there
// is no settings half, so the defaults are filled in exactly as they are
// for a device.
static int PresetAggSettings(const wchar_t* name, wchar_t* out, size_t cch) {
    static const wchar_t* const kTopology[] = { L"Members", L"Master" };
    wchar_t key[256];
    swprintf(key, _countof(key), AGG_KEY_FMT, name);
    if (PresetSettingsBlock(EMU_SETTINGS_USER, key, kTopology,
                            (int)_countof(kTopology), out, cch)) {
        return 1;
    }

    // Never opened: state what it will actually run at rather than
    // omitting the line, for the same reason a device does.
    swprintf(out, cch,
             L"SampleRate:48000,PreferredBufferFrames:%d,UrbsInFlight:8,"
             L"UsbPollModeUs:500", EMUSBK_DEFAULT_BUFFER_FRAMES);
    return 1;
}

// A section header, for the person reading the file.
//
// Written as a COMMENT, and blank-line separated. The parser has always
// skipped `#` lines, and wcstok collapses runs of newlines, so both are
// invisible to it - which is the point. The file gains structure without
// the loader gaining a MODE it can be in: every line still says what it
// is on its own, so a hand-edited file that loses a header still loads,
// and a line pasted into the wrong section still means what it says.
static void PresetPutSection(FILE* f, const wchar_t* title) {
    wchar_t hdr[80];
    swprintf(hdr, _countof(hdr), L"\r\n# ---- %ls ----\r\n", title);
    PresetPutLine(f, hdr);
}

// ---------------------------------------------------------------------
// Routing keys <-> the words the FILE uses.
//
// A `route` line is `<source> <destination>`, so POSITION already states
// the direction - exactly as the matrix does, where rows are sources and
// columns destinations. `MixerOut`/`MixerIn` and the `vin_` prefix were
// re-stating the slot they sit in:
//
//     route "MixerOut" "vin_Vasio1"   ->   route "Mixer" "Vasio1"
//
// `hw_<hash>` and `agg_<name>` STAY, because neither is a direction
// marker. The hash pins WHICH box - two 0404s render the same header,
// which is the ambiguity it exists to prevent - and `agg_` keeps an
// aggregate from reading as a device family name in the same slot.
//
// Both spellings are accepted on the way in; only the short one is
// written.
// ---------------------------------------------------------------------

static void PresetRowToken(const wchar_t* key, wchar_t* out, size_t cch) {
    if (_wcsicmp(key, L"MixerOut") == 0) {
        wcsncpy_s(out, cch, L"Mixer", _TRUNCATE);
        return;
    }
    wcsncpy_s(out, cch, key, _TRUNCATE);
}

static void PresetColToken(const wchar_t* key, wchar_t* out, size_t cch) {
    if (_wcsicmp(key, L"MixerIn") == 0) {
        wcsncpy_s(out, cch, L"Mixer", _TRUNCATE);
        return;
    }
    if (wcsncmp(key, L"vin_", 4) == 0) {
        wcsncpy_s(out, cch, key + 4, _TRUNCATE);
        return;
    }
    wcsncpy_s(out, cch, key, _TRUNCATE);
}

static void PresetRowKey(const wchar_t* tok, wchar_t* out, size_t cch) {
    if (_wcsicmp(tok, L"Mixer") == 0 || _wcsicmp(tok, L"MixerOut") == 0) {
        wcsncpy_s(out, cch, L"MixerOut", _TRUNCATE);
        return;
    }
    wcsncpy_s(out, cch, tok, _TRUNCATE);
}

static void PresetColKey(const wchar_t* tok, wchar_t* out, size_t cch) {
    if (_wcsicmp(tok, L"Mixer") == 0 || _wcsicmp(tok, L"MixerIn") == 0) {
        wcsncpy_s(out, cch, L"MixerIn", _TRUNCATE);
        return;
    }
    // Anything already carrying a namespace is a key, not a token: the
    // `vin_` form is what v1-v4 wrote, and hw_/agg_ are unchanged.
    if (wcsncmp(tok, L"vin_", 4) == 0 ||
        wcsncmp(tok, L"hw_",  3) == 0 ||
        wcsncmp(tok, L"agg_", 4) == 0) {
        wcsncpy_s(out, cch, tok, _TRUNCATE);
        return;
    }
    // A stage-3 Vaux column (`net_<name>`) is the Vaux's input
    // column now, as a Vasio's (docs/vaux-plan.md); a virtual may not
    // be named net_... (VirtualNameCheck), so the token is never a name.
    if (wcsncmp(tok, EMUSBK_NET_COL_PREFIX_W, 4) == 0 && tok[4]) {
        swprintf(out, cch, L"vin_%ls", tok + 4);
        return;
    }
    swprintf(out, cch, L"vin_%ls", tok);
}

// Write the whole setup to `path`, under `name`. 1 on success.
int PresetSaveFile(EmuModel* m, const wchar_t* name, const wchar_t* path) {
    FILE* f = EmuFileOpenW(path, L"wb");
    if (!f) return 0;

    wchar_t line[1024];
    swprintf(line, _countof(line), L"%ls v%d\r\n", PRESET_MAGIC_W,
             PRESET_VERSION);
    PresetPutLine(f, line);
    swprintf(line, _countof(line), L"name = %ls\r\n", name);
    PresetPutLine(f, line);

    // ---- devices ----------------------------------------------------
    //
    // The hw_ key is a hash of the device's instance id, so it does NOT
    // travel between machines. Recording the family name beside it is
    // what lets a preset be carried to another PC and still find the
    // right box - see PresetResolveDevKey.
    PresetPutSection(f, L"devices");

    // EVERY device, not only the routable ones. An aggregate's members
    // have left the matrix, so the column walk this used to be could not
    // see them - and their keys are exactly the ones the `aggregate`
    // lines below are made of, so without them a preset carried to
    // another machine has member hashes it cannot resolve.
    const int nv = m->n_virtuals;
    for (int d = 0; d < m->n_devs && d < EMU_MODEL_MAX_DEVS; d++) {
        wchar_t key[EMUSBK_ROUTE_KEY_CCH], disp[64] = L"";
        DevHwKey(m, d, key, _countof(key));
        if (!key[0]) continue;
        EmuAsciiToWide(m->devs[d].family_name, disp, _countof(disp));
        swprintf(line, _countof(line), L"device %ls = %ls\r\n", key, disp);
        PresetPutLine(f, line);
    }

    // ---- device settings --------------------------------------------
    //
    // WRITTEN BUT NEVER APPLIED. A preset is a complete record of a rig,
    // so leaving these out makes it a lossy one - but rate, buffer,
    // force, clock source and S/PDIF format belong to the DEVICE rather
    // than to the setup, and a load must never pull a DAW's buffer out
    // from under it. So they are here to be read, diffed and restored by
    // hand, and the loader passes over them.
    for (int d = 0; d < m->n_devs && d < EMU_MODEL_MAX_DEVS; d++) {
        wchar_t hk[EMUSBK_ROUTE_KEY_CCH], vals[400];
        DevHwKey(m, d, hk, _countof(hk));
        if (!hk[0]) continue;
        if (!PresetDeviceSettings(m, d, vals, _countof(vals))) continue;
        swprintf(line, _countof(line), L"devset %ls = %ls\r\n", hk, vals);
        PresetPutLine(f, line);
    }
    // ---- output delays (v11) ----------------------------------------
    // APPLIED on load, unlike devset: a delay is the setup's (where the
    // speakers stand), not the device's. The box's own setting is written;
    // the applied figure is recomputed from it, so the room's temperature
    // goes first.
    swprintf(line, _countof(line), L"delayroom = %d %d\r\n",
             OutDelayImperial(), OutDelayTempC10());
    PresetPutLine(f, line);
    for (int d = 0; d < m->n_devs && d < EMU_MODEL_MAX_DEVS; d++) {
        wchar_t hk[EMUSBK_ROUTE_KEY_CCH];
        DevHwKey(m, d, hk, _countof(hk));
        int md = 0;
        unsigned long v = 0;
        if (!hk[0] || !OutDelayGet(hk, &md, &v, NULL)) continue;
        swprintf(line, _countof(line), L"outdelay %ls = %d %lu\r\n", hk, md, v);
        PresetPutLine(f, line);
    }
    // ---- aggregates -------------------------------------------------
    PresetPutSection(f, L"aggregates");

    // THE COUNT IS WRITTEN EVEN WHEN IT IS ZERO, and that line is what
    // makes a load able to DISSOLVE one. Without it, "this setup had no
    // aggregates" and "this file predates aggregates" are the same file,
    // and acting on the first would destroy an aggregate because an old
    // preset never mentioned it.
    swprintf(line, _countof(line), L"aggregates = %d\r\n",
             m->n_aggregates);
    PresetPutLine(f, line);

    // Members order is channel order; the clock is the `aggclock` line
    // below, which names its member since the two were unbound.
    for (int a = 0; a < m->n_aggregates; a++) {
        wchar_t mem[512], vals[400];
        if (!AggregateMembersGet(m->aggregates[a].name, mem, _countof(mem))) {
            continue;
        }
        swprintf(line, _countof(line), L"aggregate %ls = %ls\r\n",
                 m->aggregates[a].name, mem);
        PresetPutLine(f, line);

        // THE CLOCK, WHICH THE MEMBER LIST DOES NOT CARRY:
        // `software`, or `hardware <hw_key>` naming the master member.
        //
        // The member is named since v9: the master is any member, not
        // the first (owner, 2026-10-19). Its key is a `device` key like
        // the member list's, so it resolves on another machine the same
        // way. A bare `hardware` (v4..v8, or a record with no Master)
        // means the first member.
        {
            wchar_t master[64];
            AggregateMasterGet(m->aggregates[a].name, master,
                               _countof(master));
            if (_wcsicmp(master, L"software") == 0) {
                swprintf(line, _countof(line), L"aggclock %ls = software\r\n",
                         m->aggregates[a].name);
            } else if (master[0]) {
                swprintf(line, _countof(line), L"aggclock %ls = hardware %ls\r\n",
                         m->aggregates[a].name, master);
            } else {
                swprintf(line, _countof(line), L"aggclock %ls = hardware\r\n",
                         m->aggregates[a].name);
            }
            PresetPutLine(f, line);
        }
        // ITS SETTINGS, ON THE NEXT LINE. One block per endpoint, below
        // the devices its members are drawn from, so the file reads in
        // the order the rig is built - the two lines that describe one
        // aggregate are never separated by another aggregate's.
        //
        // Nothing depends on this order: the loader buffers `aggset` and
        // matches it by name after the parse, precisely so a layout
        // change stays a layout change.
        if (PresetAggSettings(m->aggregates[a].name, vals, _countof(vals))) {
            swprintf(line, _countof(line), L"aggset %ls = %ls\r\n",
                     m->aggregates[a].name, vals);
            PresetPutLine(f, line);
        }
    }

    // ---- endpoints --------------------------------------------------
    PresetPutSection(f, L"endpoints");
    for (int i = 0; i < nv; i++) {
        // A VAUX is not in a preset (its Player is another machine's,
        // and it takes no slot): the loader would make a Vasio of it. Its
        // routes are, by name, and apply where it exists.
        if (m->virtuals[i].kind == EMU_SLOT_VAUX) continue;
        // `vasio`, not `virtual`, so the two kinds are named the same
        // WAY. A bridge's token was already its stem - the word
        // EndpointDefaultName builds its default names from - while a
        // virtual's was its internal kind, so one line named what the
        // user sees and the other named what the enum says.
        //
        // Nothing parses this line: it is a record of what the rig had,
        // and load resolves endpoints by name from the live slots. Hence
        // no format bump - a version marks a line whose MEANING changed,
        // and spending one on a word the loader never reads would make
        // the number mean less.
        swprintf(line, _countof(line), L"endpoint %ls = %ls\r\n",
                 m->virtuals[i].name,
                 m->virtuals[i].kind == EMU_SLOT_BRIDGE ? L"bridge"
                                                         : L"vasio");
        PresetPutLine(f, line);
        // ITS OWN SETTINGS (v12; a bridge's v13), on the next line - every value its key
        // holds, as a box's `devset` is, so a setting added later rides
        // along without a carry list. None for an endpoint nobody set: its
        // key does not exist (EndpointSettingsSet removes it at defaults).
        {
            wchar_t key[200], vals[400];
            swprintf(key, _countof(key), EMUSBK_REG_ENDPOINTS_FMT_W, m->virtuals[i].name);
            if (PresetSettingsBlock(EMU_SETTINGS_USER, key, NULL, 0, vals, _countof(vals))) {
                swprintf(line, _countof(line), L"epset %ls = %ls\r\n",
                         m->virtuals[i].name, vals);
                PresetPutLine(f, line);
            }
        }
    }

    // ---- routes -----------------------------------------------------
    PresetPutSection(f, L"router");
    const int n_rows = MatrixRowCount(m);
    const int n_cols = MatrixColCount(m);
    for (int r = 0; r < n_rows; r++) {
        for (int c = 0; c < n_cols; c++) {
            if (!m->routing[r][c]) continue;
            wchar_t rk[EMUSBK_ROUTE_KEY_CCH], ck[EMUSBK_ROUTE_KEY_CCH];
            RoutingRowKey(m, r, rk, _countof(rk));
            RoutingColKey(m, c, ck, _countof(ck));
            if (!rk[0] || !ck[0]) continue;
            // ALWAYS QUOTED. A `route` line carries two positional
            // tokens and nothing between them, so one with a space in it
            // - which every aggregate token made from a device name has
            // - is unparseable bare. The reader accepts both forms, so
            // every preset written before this still loads.
            //
            // THE MIX AND THE PAIR RIDE HERE, not on lines of their own.
            //
            // They were written as `sinkmix`/`sinkpair` and only when
            // non-default - so a rig at defaults recorded nothing, and a
            // reader could not tell `Mix0` from "not saved". Worse, the
            // one place anybody looks for what a connection does is the
            // connection.
            //
            // Both are per-COLUMN and a column has exactly one source,
            // so this is not a second source of truth - it is the same
            // fact written where it reads.
            wchar_t rt[EMUSBK_ROUTE_KEY_CCH], ct[EMUSBK_ROUTE_KEY_CCH];
            PresetRowToken(rk, rt, _countof(rt));
            PresetColToken(ck, ct, _countof(ct));
            // ` Mix0 1/2+3/4+5/6+7/8` at most: 21 characters.
            wchar_t extra[32];
            extra[0] = L'\0';
            if (r == 0) {
                // The mix is a MIXER OUT property: it is what leaves the
                // bus through this cell, and no other row has one.
                swprintf(extra, _countof(extra), L" Mix%d",
                         RoutingSinkMixGet(m, c));
            }
            // THE PAIR BELONGS TO WHICHEVER END IS THE AGGREGATE, and
            // a line can only have one - aggregate x aggregate is a
            // forbidden cell - so the token is never ambiguous: it reads
            // as the destination's pair when the destination is the
            // aggregate, and the source's when the source is.
            if (MatrixColIsAggregate(m, c)) {
                // Every pair the mixer's mirror ticks name, `1/2+3/4`; a
                // direct route plays one, the sink pair (the lowest).
                const unsigned mask = (r == 0) ? RoutingSinkPairMaskGet(m, c)
                                               : (1u << RoutingSinkPairGet(m, c));
                const wchar_t* sep = L" ";
                for (int pr = 0; pr < 31; pr++) {
                    if (!(mask & (1u << pr))) continue;
                    swprintf(extra + wcslen(extra),
                             _countof(extra) - wcslen(extra), L"%ls%d/%d",
                             sep, pr * 2 + 1, pr * 2 + 2);
                    sep = L"+";
                }
            } else if (MatrixColIsAggregate(m, r)) {
                const int pr = RoutingSrcPairGet(m, r);
                swprintf(extra + wcslen(extra),
                         _countof(extra) - wcslen(extra), L" %d/%d",
                         pr * 2 + 1, pr * 2 + 2);
            }
            swprintf(line, _countof(line), L"route \"%ls\" \"%ls\"%ls\r\n",
                     rt, ct, extra);
            PresetPutLine(f, line);
        }
    }

    // `sinkmix` and `sinkpair` are no longer WRITTEN - they ride on
    // the route lines above. Still read, so every preset up to v6 loads
    // unchanged.

    // ---- mixer ------------------------------------------------------
    PresetPutSection(f, L"mixer");

    // THE BUS FIRST. It had a section of its own, which put the three
    // settings describing the mixer's own clock and cushions three
    // sections away from the strips and masters riding on them. The bus
    // IS the mixer; splitting them made the file's structure disagree
    // with the panel's.
    //
    // Order is not load-bearing - each of these applies itself where it
    // is read, and nothing parsed later depends on them.
    swprintf(line, _countof(line), L"bus.rate = %lu\r\n",
             (unsigned long)MixerRateGet());
    PresetPutLine(f, line);
    swprintf(line, _countof(line), L"bus.cushion.in = %lu\r\n",
             (unsigned long)CushionGet(L"InCushionFrames"));
    PresetPutLine(f, line);
    swprintf(line, _countof(line), L"bus.cushion.out = %lu\r\n",
             (unsigned long)CushionGet(L"OutCushionFrames"));
    PresetPutLine(f, line);

    // ---- channel strips ---------------------------------------------
    //
    // Enumerated from the registry rather than from the live member
    // list: a member that is switched off right now still belongs to
    // the setup, and its fader should come back with it.
    {
        EmuSettingsKey h;
        if (EmuSettingsOpen(EMU_SETTINGS_USER, EMUSBK_REG_MIXER_W L"\\Strips", &h)) {
            for (unsigned i = 0; ; i++) {
                wchar_t sub[128];
                if (!EmuSettingsEnumSubkey(&h, i, sub, _countof(sub))) {
                    break;
                }
                // The seventh field, MonoSrc, is read as optional so a
                // file from before it existed still loads.
                swprintf(line, _countof(line),
                         L"strip %ls = %ld,%ld,%lu,%lu,%lu,%lu,%lu\r\n", sub,
                         (long)(int)PresetStripField(sub, L"GainCentiDb", 0),
                         (long)(int)PresetStripField(sub, L"Pan", 0),
                         (unsigned long)PresetStripField(sub, L"Mute", 0),
                         (unsigned long)PresetStripField(sub, L"Solo", 0),
                         (unsigned long)PresetStripField(sub, L"Mono", 0),
                         (unsigned long)PresetStripField(sub, L"Mix", 0),
                         (unsigned long)PresetStripField(sub, L"MonoSrc", 0));
                PresetPutLine(f, line);
            }
            EmuSettingsClose(&h);
        }
    }

    // ---- masters ----------------------------------------------------
    //
    // Mix0 uses the UNSUFFIXED value names the single master always had,
    // so an existing installation keeps its settings; Mix1..3 take the
    // suffix that matches their label.
    for (int mx = 0; mx < EMUSBK_MIX_COUNT; mx++) {
        wchar_t g[32], p[32], mu[32], mo[32], ms[32];
        if (mx == 0) {
            wcscpy_s(g,  _countof(g),  L"MasterGainCentiDb");
            wcscpy_s(p,  _countof(p),  L"MasterPan");
            wcscpy_s(mu, _countof(mu), L"MasterMute");
            wcscpy_s(mo, _countof(mo), L"MasterMono");
            wcscpy_s(ms, _countof(ms), L"MasterMonoSrc");
        } else {
            swprintf(g,  _countof(g),  L"MasterGainCentiDb%d", mx);
            swprintf(p,  _countof(p),  L"MasterPan%d", mx);
            swprintf(mu, _countof(mu), L"MasterMute%d", mx);
            swprintf(mo, _countof(mo), L"MasterMono%d", mx);
            swprintf(ms, _countof(ms), L"MasterMonoSrc%d", mx);
        }
        // `mix N`, not `master N`.
        //
        // The REGISTRY names are unchanged and will stay that way -
        // `MasterGainCentiDb` and friends, unsuffixed for mix 0 so an
        // existing installation comes back where it was left. This is
        // the FILE's vocabulary, and in the file the four values are
        // simply what mix N sounds like.
        swprintf(line, _countof(line), // The fifth field, the master's mono SOURCE, is read as optional
        // so a file written before it existed still loads.
        L"mix %d = %ld,%ld,%lu,%lu,%lu\r\n", mx,
                 (long)(int)PresetMixerField(g, 0),
                 (long)(int)PresetMixerField(p, 0),
                 (unsigned long)PresetMixerField(mu, 0),
                 (unsigned long)PresetMixerField(mo, 0),
                 (unsigned long)PresetMixerField(ms, 0));
        PresetPutLine(f, line);
    }
    swprintf(line, _countof(line), L"mixsel = %lu\r\n",
             (unsigned long)PresetMixerField(L"MasterSel", 0));
    PresetPutLine(f, line);

    fclose(f);
    return 1;
}

// ---------------------------------------------------------------------
// Read + apply.
//
// Routes are applied through MatrixApplyClick - the SAME entry point a
// mouse click uses - and never by writing Routing keys. The registry is
// not the API: writing it directly bypasses the single-source-per-column
// rule and can produce two sources on one destination, a state the UI
// cannot create and which then reads as a routing bug. Going through the
// click path also means a preset can never express an illegal routing,
// and anything rejected is reported rather than silently landing.
// ---------------------------------------------------------------------

#define PRESET_MAX_ROUTES 256
#define PRESET_EMU_MODEL_MAX_DEVS   16

// Split "verb rest" — returns the verb, leaves `rest` pointing past it.
static const wchar_t* PresetVerb(const wchar_t* line, wchar_t* verb,
                                 size_t cch) {
    size_t i = 0;
    while (line[i] == L' ' || line[i] == L'\t') i++;
    size_t o = 0;
    // QUOTED, so a name with a space survives.
    //
    // Every hardware family name has one ("0204 USB", "Tracker Pre"),
    // and so does every aggregate key that carries one. Splitting on
    // whitespace meant `strip 0204 USB = ...` parsed the name as "0204"
    // and WROTE a strip by that name on load - which the next save then
    // enumerated, so a preset grew a phantom entry per member and the
    // real strip never round-tripped. `route agg_X Y MixerIn` was broken
    // the same way, silently, in a line with two positional keys.
    //
    // Bare tokens still parse, so every preset written before this reads
    // exactly as it did.
    if (line[i] == L'"') {
        i++;
        while (line[i] && line[i] != L'"' && o + 1 < cch) verb[o++] = line[i++];
        if (line[i] == L'"') i++;
    } else {
        while (line[i] && line[i] != L' ' && line[i] != L'\t' && o + 1 < cch) {
            verb[o++] = line[i++];
        }
    }
    verb[o] = L'\0';
    while (line[i] == L' ' || line[i] == L'\t') i++;
    return line + i;
}

// A `<name> = <value>` pair, where the NAME may contain spaces.
//
// The name is everything before the first '=', trimmed and unquoted;
// the value is what follows. Written this way rather than "read a token,
// then look for '='" because it also REPAIRS the old unquoted files -
// `strip 0204 USB = 0,0,...` yields "0204 USB" here, where the token
// reader alone would still stop at the space.
//
// Returns NULL when the line carries no '='.
static const wchar_t* PresetNamedValue(const wchar_t* rest, wchar_t* name,
                                       size_t cch) {
    if (!name || !cch || !rest) return NULL;
    name[0] = L'\0';
    const wchar_t* eq = wcschr(rest, L'=');
    if (!eq) return NULL;
    size_t n = (size_t)(eq - rest);
    while (n > 0 && (rest[n - 1] == L' ' || rest[n - 1] == L'\t')) n--;
    size_t from = 0;
    if (n >= 2 && rest[0] == L'"' && rest[n - 1] == L'"') { from = 1; n--; }
    size_t o = 0;
    for (size_t i = from; i < n && o + 1 < cch; i++) name[o++] = rest[i];
    name[o] = L'\0';
    eq++;
    while (*eq == L' ' || *eq == L'\t') eq++;
    return eq;
}

// Value after '=' , trimmed. NULL when the line has none.
static const wchar_t* PresetValue(const wchar_t* s) {
    const wchar_t* eq = wcschr(s, L'=');
    if (!eq) return NULL;
    eq++;
    while (*eq == L' ' || *eq == L'\t') eq++;
    return eq;
}

// A routing key from the preset, resolved against the CURRENT panel.
//
// A hw_ key is a hash of the device's instance id, so a preset carried
// from another machine will not match one. The `device` lines carry the
// family name beside each key for exactly that case: if the hash is
// unknown, fall back to the one connected device with that name. If two
// of a model are present the name is ambiguous and we refuse rather than
// guess - binding a route to the wrong box silently is worse than
// reporting it.
// A PRESET IS THE WHOLE SETUP, AGGREGATES INCLUDED.
//
// Every bound here used to stop at 1 + n_virtuals + n_devs_routable,
// which is where the aggregate block BEGINS - so a route to or from an
// aggregate was not saved, not cleared, and not restored. The clear pass
// is what makes a load a REPLACEMENT rather than a merge, so the visible
// result was worse than a missing route: loading a preset left the old
// aggregate routing running underneath the new setup.
//
// MatrixRowCount / MatrixColCount are the counts that include them, and
// are what every other matrix walk uses.
static int PresetFindCol(EmuModel* m, const wchar_t* key,
                         const PresetDevRef* devs, int n_devs_ref) {
    const int nv = m->n_virtuals;
    const int n_cols = MatrixColCount(m);
    for (int c = 0; c < n_cols; c++) {
        wchar_t k[EMUSBK_ROUTE_KEY_CCH];
        RoutingColKey(m, c, k, _countof(k));
        if (k[0] && _wcsicmp(k, key) == 0) return c;
    }
    if (wcsncmp(key, L"hw_", 3) != 0) return -1;

    const wchar_t* want = NULL;
    for (int i = 0; i < n_devs_ref; i++) {
        if (_wcsicmp(devs[i].key, key) == 0) { want = devs[i].name; break; }
    }
    if (!want || !want[0]) return -1;

    // The hw_ fallback - "the one connected device of that family" -
    // stays inside the DEVICE block. An aggregate is named by the user
    // and could be called "0404 USB"; matching one here would resolve a
    // hardware key to an endpoint that is not that device.
    //
    // By the MODEL name the `device` line records (family_name, "0404
    // USB"), as PresetResolveDevKey does - not by the header text, which
    // is the box's name ("0404 (2)") or what the panel renamed it to and
    // never equals it.
    int hit = -1, n_hit = 0;
    for (int c = 1 + nv; c < MatrixAggColFirst(m); c++) {
        const int d = c - 1 - nv;
        if (d < 0 || d >= m->n_devs_routable) continue;
        wchar_t fam[48] = L"";
        EmuAsciiToWide(m->devs[d].family_name, fam, _countof(fam));
        if (_wcsicmp(fam, want) == 0) { hit = c; n_hit++; }
    }
    return (n_hit == 1) ? hit : -1;
}

static int PresetFindRow(EmuModel* m, const wchar_t* key,
                         const PresetDevRef* devs, int n_devs_ref) {
    const int n_rows = MatrixRowCount(m);
    for (int r = 0; r < n_rows; r++) {
        wchar_t k[EMUSBK_ROUTE_KEY_CCH];
        RoutingRowKey(m, r, k, _countof(k));
        if (k[0] && _wcsicmp(k, key) == 0) return r;
    }
    if (wcsncmp(key, L"hw_", 3) != 0) return -1;
    const wchar_t* want = NULL;
    for (int i = 0; i < n_devs_ref; i++) {
        if (_wcsicmp(devs[i].key, key) == 0) { want = devs[i].name; break; }
    }
    if (!want || !want[0]) return -1;
    // By the model name, as PresetFindCol.
    int hit = -1, n_hit = 0;
    for (int r = 1 + m->n_virtuals; r < MatrixAggColFirst(m); r++) {
        const int d = r - 1 - m->n_virtuals;
        if (d < 0 || d >= m->n_devs_routable) continue;
        wchar_t fam[48] = L"";
        EmuAsciiToWide(m->devs[d].family_name, fam, _countof(fam));
        if (_wcsicmp(fam, want) == 0) { hit = r; n_hit++; }
    }
    return (n_hit == 1) ? hit : -1;
}

#define PRESET_MAX_AGGS 8
#define PRESET_MAX_STRIPS 64

// A device key from a preset, resolved against THIS machine.
//
// Same rule the routing keys use - exact hash, else the one connected
// device of that family, else refuse - but searched over every device
// rather than over matrix columns, because an aggregate's members have
// left the matrix and have no column to be found in.
static int PresetResolveDevKey(EmuModel* m, const wchar_t* key,
                               const PresetDevRef* devs, int n_devs_ref,
                               wchar_t* out, size_t cch) {
    if (!out || !cch) return 0;
    out[0] = L'\0';
    if (!m || !key || wcsncmp(key, L"hw_", 3) != 0) return 0;

    for (int d = 0; d < m->n_devs && d < EMU_MODEL_MAX_DEVS; d++) {
        wchar_t hk[40];
        DevHwKey(m, d, hk, _countof(hk));
        if (_wcsicmp(hk, key) == 0) {
            wcsncpy_s(out, cch, hk, _TRUNCATE);
            return 1;
        }
    }
    const wchar_t* want = NULL;
    for (int i = 0; i < n_devs_ref; i++) {
        if (_wcsicmp(devs[i].key, key) == 0) { want = devs[i].name; break; }
    }
    if (!want || !want[0]) return 0;

    int hit = -1, n_hit = 0;
    for (int d = 0; d < m->n_devs && d < EMU_MODEL_MAX_DEVS; d++) {
        wchar_t fam[48] = L"";
        EmuAsciiToWide(m->devs[d].family_name, fam, _countof(fam));
        if (_wcsicmp(fam, want) == 0) { hit = d; n_hit++; }
    }
    // Two of a model is ambiguous, and guessing wrong silently gangs the
    // wrong box into an aggregate - worse than reporting it.
    if (n_hit != 1) return 0;
    DevHwKey(m, hit, out, cch);
    return 1;
}

// Is this name safe to interpolate into an ELEVATED command line?
//
// A PRESET IS A FILE THE USER CAN EDIT, and an aggregate name read from
// one reaches `cmd.exe /c reg add ... /d "<name>"` running as
// administrator. A quote or an ampersand there breaks out of the quoting
// and runs whatever follows with those rights.
//
// The same character set ValidateVirtualName rejects, minus its dialogs:
// a bad line in a file is reported with the other skipped items, not by
// interrupting the load with a message box per line.
static int PresetNameIsSafe(const wchar_t* n) {
    if (!n || !n[0]) return 0;
    const size_t len = wcslen(n);
    if (len > 64) return 0;
    for (size_t i = 0; i < len; i++) {
        const wchar_t c = n[i];
        if (c == L'\\' || c == L'/' || c < 0x20 ||
            c == L'"'  || c == L'&' || c == L'|' || c == L'^' ||
            c == L'<'  || c == L'>' || c == L'%' || c == L'!') {
            return 0;
        }
    }
    if (_wcsicmp(n, L"MixerOut") == 0 || _wcsicmp(n, L"MixerIn") == 0 ||
        _wcsnicmp(n, L"hw_", 3) == 0  || _wcsnicmp(n, L"agg_", 4) == 0 ||
        EmuNameLooksLikeAsioEntry(n)) {
        return 0;
    }
    return 1;
}

// Write a saved settings block into one registry key.
//
// `Name:value` pairs, comma separated; everything is a DWORD except
// DeviceName. Members and Master are filtered out on the way in - the
// `aggregate` and `aggclock` lines own those - and refused again below,
// so a hand-edited file cannot smuggle a stale topology through the
// settings door.
static void PresetApplySettingsBlock(const wchar_t* key,
                                     const wchar_t* block) {
    if (!key || !key[0] || !block || !block[0]) return;
    if (!EmuSettingsEnsureKey(EMU_SETTINGS_USER, key)) {
        return;
    }
    wchar_t tmp[400];
    wcsncpy_s(tmp, _countof(tmp), block, _TRUNCATE);
    wchar_t* c = NULL;
    for (wchar_t* t = wcstok_s(tmp, L",", &c); t;
         t = wcstok_s(NULL, L",", &c)) {
        wchar_t* colon = wcschr(t, L':');
        if (!colon) continue;
        *colon = L'\0';
        const wchar_t* v = colon + 1;
        // Never let a stale copy of the topology in through this door.
        if (_wcsicmp(t, L"Members") == 0 || _wcsicmp(t, L"Master") == 0) {
            continue;
        }
        // Nor another unit's latency calibration (PresetIsCalValue).
        if (PresetIsCalValue(t)) continue;
        if (_wcsicmp(t, L"DeviceName") == 0) {
            EmuSettingsSetString(EMU_SETTINGS_USER, key, t, v);
            continue;
        }
        EmuSettingsSetDword(EMU_SETTINGS_USER, key, t, (DWORD)_wtoi(v));
    }
}

// An aggregate's member list from a preset, resolved against THIS
// machine and joined back into a `Members` value.
//
// ALL OR NOTHING: an aggregate with one member missing is not a partial
// aggregate, it is the wrong one - the order IS the channel order, so a
// gap renumbers everything after it.
static int PresetAggResolve(EmuModel* m, const PresetAggRef* a,
                            const PresetDevRef* devs, int n_devs_ref,
                            wchar_t* out, size_t cch) {
    if (!out || !cch || !a) return 0;
    wchar_t tmp[512];
    wcsncpy_s(tmp, _countof(tmp), a->members, _TRUNCATE);
    out[0] = L'\0';
    wchar_t* mctx = NULL;
    for (wchar_t* t = wcstok_s(tmp, L",", &mctx); t;
         t = wcstok_s(NULL, L",", &mctx)) {
        wchar_t rk[40];
        if (!PresetResolveDevKey(m, t, devs, n_devs_ref, rk, _countof(rk))) {
            out[0] = L'\0';
            return 0;
        }
        if (out[0]) wcsncat_s(out, cch, L",", _TRUNCATE);
        wcsncat_s(out, cch, rk, _TRUNCATE);
    }
    return out[0] ? 1 : 0;
}

// The `Master` value an aggregate should end up with: "software", the
// named master's key resolved on this machine, or - for a bare
// `hardware`, or a key that is not one of the resolved members - the
// first member, which is what such a file meant when it was written.
static void PresetAggWantMaster(EmuModel* m, const PresetAggRef* a,
                                const wchar_t* resolved_members,
                                const PresetDevRef* devs, int n_devs_ref,
                                wchar_t* out, size_t cch) {
    if (!out || !cch) return;
    out[0] = L'\0';
    if (!a || !resolved_members) return;
    // Hardware sync is for 0404s alone (owner, 2026-10-20): a preset that
    // says hardware for any other members gets the software clock, as a
    // panel edit would.
    if (a->software_clock || !AggregateAll0404(m, resolved_members)) {
        wcsncpy_s(out, cch, L"software", _TRUNCATE);
        return;
    }
    wchar_t rk[40];
    if (a->master[0] &&
        PresetResolveDevKey(m, a->master, devs, n_devs_ref, rk, _countof(rk)) &&
        AggregateListHas(resolved_members, rk)) {
        wcsncpy_s(out, cch, rk, _TRUNCATE);
        return;
    }
    const wchar_t* e = wcschr(resolved_members, L',');
    const size_t len = e ? (size_t)(e - resolved_members)
                         : wcslen(resolved_members);
    if (len > 0 && len < cch) {
        wmemcpy(out, resolved_members, len);
        out[len] = L'\0';
    }
}

// Does the stored Master already say `want`? An empty stored value
// means the first member of `cur_members`.
static int PresetAggMasterIs(const wchar_t* cur_master,
                             const wchar_t* cur_members, const wchar_t* want) {
    if (!want || !want[0]) return 1;
    if (cur_master && cur_master[0]) return _wcsicmp(cur_master, want) == 0;
    if (!cur_members) return 0;
    const wchar_t* e = wcschr(cur_members, L',');
    const size_t len = e ? (size_t)(e - cur_members) : wcslen(cur_members);
    return len == wcslen(want) && _wcsnicmp(cur_members, want, len) == 0;
}

// A free slot for a new endpoint of `kind`, avoiding ones already
// claimed EARLIER IN THIS BATCH.
//
// FirstEmptyVirtualSlot reads the registry, which does not change until
// the elevated command runs - so without the claimed list two creations
// in one load would both pick the same slot and the second would
// overwrite the first.
static int PresetClaimSlot(int kind, const int* claimed, int n_claimed) {
    int lo = 0, hi = EMU_MODEL_MAX_SLOTS;
    SlotRangeForKind(kind, &lo, &hi);
    for (int pass = 0; pass < 2; pass++) {
        const int a = pass ? 0 : lo;
        const int b = pass ? EMU_MODEL_MAX_SLOTS : hi;
        for (int i = a; i < b && i < EMU_MODEL_MAX_SLOTS; i++) {
            if (!VirtualSlotIsEmpty(i)) continue;
            int taken = 0;
            for (int c = 0; c < n_claimed && !taken; c++) taken = (claimed[c] == i);
            if (!taken) return i;
        }
    }
    return -1;
}

// Which slot holds the aggregate called `name`, or -1.
static int PresetAggSlot(EmuModel* m, const wchar_t* name) {
    if (!m) return -1;
    for (int a = 0; a < m->n_aggregates; a++) {
        if (_wcsicmp(m->aggregates[a].name, name) == 0) {
            return m->aggregates[a].slot_idx;
        }
    }
    return -1;
}

// Load the preset at `path` (named `name` in the prompts) into the
// store and the model, through `ui` for the prompts, the slot writes and
// the re-enumeration. 1 when it loaded, 0 when it was refused, cancelled
// or unreadable.
int PresetLoadFile(EmuModel* m, const wchar_t* name, const wchar_t* path,
                   const EmuPresetUi* ui) {
    FILE* f = EmuFileOpenW(path, L"rb");
    if (!f) return 0;
    long sz = -1;
    if (fseek(f, 0, SEEK_END) == 0) sz = ftell(f);
    if (sz < 0 || sz > (1L << 20) || fseek(f, 0, SEEK_SET) != 0) { fclose(f); return 0; }
    char* raw = (char*)malloc((size_t)sz + 1);
    if (!raw) { fclose(f); return 0; }
    const size_t got = fread(raw, 1, (size_t)sz, f);   // short: an unreadable file is a shorter preset
    raw[got] = 0;
    fclose(f);

    // One code point never takes more wchar_t than it took bytes.
    const size_t wc = got + 1;
    wchar_t* text = (wchar_t*)malloc(wc * sizeof(wchar_t));
    if (!text) { free(raw); return 0; }
    EmuUtf8ToWide(raw, text, wc);
    free(raw);

    PresetDevRef devs[PRESET_EMU_MODEL_MAX_DEVS];
    int n_devref = 0;
    PresetRoute routes[PRESET_MAX_ROUTES];
    int n_routes = 0;
    PresetAggRef aggs[PRESET_MAX_AGGS];
    int n_aggref = 0;
    PresetAggRef aggset[PRESET_MAX_AGGS];
    int n_aggset = 0;
    PresetAggRef aggclk[PRESET_MAX_AGGS];
    int n_aggclk = 0;
    // Everything the file says, held until the whole shape of the load
    // is known. NOTHING below the parse touches the registry: the rack
    // diff is computed first, the user is told what it will do, and only
    // then does anything change - so Cancel really means nothing
    // happened.
    int have_bus = 0, bus_rate = 0, bus_cin = 0, bus_cout = 0;
    struct { wchar_t name[128]; int g, p, mu, so, mo, mx, ms; }
        strips[PRESET_MAX_STRIPS];
    int n_strips = 0;
    struct { int g, p, mu, mo, ms; } mixes[EMUSBK_MIX_COUNT] = {0};   // read only where have_mix[m] (C6001)
    int have_mix[EMUSBK_MIX_COUNT];
    int mixsel = -1;
    struct { wchar_t key[EMUSBK_ROUTE_KEY_CCH]; wchar_t vals[400]; }
        devsets[EMU_MODEL_MAX_DEVS];
    int n_devsets = 0;
    // v11: each box's output delay, and the room (units, temperature).
    struct { wchar_t key[EMUSBK_ROUTE_KEY_CCH]; int mode; unsigned long value; }
        outdelays[EMU_MODEL_MAX_DEVS];
    int n_outdelays = 0;
    int have_room = 0, room_imperial = 0, room_temp = EMU_DELAY_TEMP_DEFAULT;
    struct { wchar_t name[80]; int kind; } eps[EMU_MODEL_MAX_SLOTS];
    int n_eps = 0;
    // v12: a Vasio's own settings (`epset`), applied once the endpoints are.
    struct { wchar_t name[80]; wchar_t vals[400]; } epsets[EMU_MODEL_MAX_SLOTS];
    int n_epsets = 0;
    memset(have_mix, 0, sizeof(have_mix));

    int file_ver = 1;       // format version from the magic line
    int agg_section = 0;    // the file states its aggregates, even as none
    wchar_t note[300];      // what the load did to the TOPOLOGY
    note[0] = L'\0';
    struct { wchar_t key[EMUSBK_ROUTE_KEY_CCH]; int mix; }
        sinkmix[PRESET_MAX_ROUTES];
    // `mix` is the pair (the first named); `mask` every pair named (v10's
    // `1/2+3/4`, the mixer's mirror ticks), 0 from a standalone line.
    struct { wchar_t key[EMUSBK_ROUTE_KEY_CCH]; int mix; int src; unsigned mask; }
        sinkpair[PRESET_MAX_ROUTES];
    int n_sinkmix = 0, n_sinkpair = 0;
    int skipped = 0;
    wchar_t missing[512];
    missing[0] = L'\0';

    // ---- parse ------------------------------------------------------
    wchar_t* ctx = NULL;
    int first = 1;
    for (wchar_t* ln = wcstok_s(text, L"\r\n", &ctx); ln;
         ln = wcstok_s(NULL, L"\r\n", &ctx)) {
        if (first) {
            first = 0;
            if (wcsncmp(ln, PRESET_MAGIC_W, wcslen(PRESET_MAGIC_W)) != 0) {
                free(text);
                if (ui && ui->notify) {
                    ui->notify(ui->ctx, L"That file is not an emusbk preset.", 1);
                }
                return 0;
            }
            // `v3` and a bare `3` both parse. The bare number is what
            // v1 and v2 wrote, and a reader that understood only the new
            // spelling would take every existing preset as version 0 -
            // loading it as v1 silently rather than saying so.
            //
            // A missing number reads as 1: the first format did not
            // guarantee one, and treating its absence as an error would
            // reject files this panel itself wrote.
            {
                const wchar_t* pv = ln + wcslen(PRESET_MAGIC_W);
                while (*pv == L' ' || *pv == L'\t') pv++;
                if (*pv == L'v' || *pv == L'V') pv++;
                file_ver = _wtoi(pv);
            }
            if (file_ver <= 0) file_ver = 1;
            if (file_ver > PRESET_VERSION) {
                wchar_t msg[400];
                swprintf(msg, _countof(msg),
                         L"This preset is version %d and this panel "
                         L"understands version %d.\r\n\r\n"
                         L"It was written by a newer build. Loading it "
                         L"part-way would apply the half that parsed and "
                         L"leave the rest out, so it is refused instead.",
                         file_ver, PRESET_VERSION);
                free(text);
                if (ui && ui->notify) ui->notify(ui->ctx, msg, 1);
                return 0;
            }
            continue;
        }
        if (!ln[0] || ln[0] == L'#') continue;

        wchar_t verb[24];
        const wchar_t* rest = PresetVerb(ln, verb, _countof(verb));

        if (_wcsicmp(verb, L"route") == 0) {
            if (n_routes < PRESET_MAX_ROUTES) {
                // BOTH keys through the reader.
                //
                // The column used to be the raw REMAINDER of the line,
                // which worked only while no key could contain a space -
                // and stopped working the moment the writer started
                // quoting them, because the quotes then travelled INTO
                // the key. Every route in a newly written preset failed
                // to resolve its destination, and the report showed
                // exactly that asymmetry: an unquoted row beside a
                // quoted column.
                wchar_t rk[EMUSBK_ROUTE_KEY_CCH];
                wchar_t ck[EMUSBK_ROUTE_KEY_CCH];
                const wchar_t* after = PresetVerb(rest, rk, _countof(rk));
                const wchar_t* tail  = PresetVerb(after, ck, _countof(ck));
                // Trailing tokens, both optional and in either order:
                // `Mix<n>` and `<a>/<b>`. Buffered against the COLUMN
                // exactly as the standalone lines were, so everything
                // downstream is untouched - only where the fact lives in
                // the file has moved.
                for (int t = 0; t < 2 && tail && *tail; t++) {
                    wchar_t tok[24];
                    tail = PresetVerb(tail, tok, _countof(tok));
                    if (!tok[0]) break;
                    if (_wcsnicmp(tok, L"Mix", 3) == 0) {
                        if (n_sinkmix < PRESET_MAX_ROUTES) {
                            PresetColKey(ck, sinkmix[n_sinkmix].key,
                                         _countof(sinkmix[0].key));
                            sinkmix[n_sinkmix].mix = _wtoi(tok + 3);
                            n_sinkmix++;
                        }
                    } else if (wcschr(tok, L'/')) {
                        // `3/4` is pair 1: a pair's first channel is
                        // 2n+1, and this inverts that.
                        //
                        // Which SIDE it belongs to is read off the keys,
                        // not off a separate verb: whichever end carries
                        // `agg_` owns the pair, and only one end can.
                        const int ch1 = _wtoi(tok);
                        wchar_t rkk[EMUSBK_ROUTE_KEY_CCH];
                        wchar_t ckk[EMUSBK_ROUTE_KEY_CCH];
                        PresetRowKey(rk, rkk, _countof(rkk));
                        PresetColKey(ck, ckk, _countof(ckk));
                        const int on_src = (wcsncmp(rkk, L"agg_", 4) == 0);
                        // v10: `1/2+3/4` - every pair the mixer mirrors to,
                        // one bit each. A source reads one pair: the first.
                        unsigned mask = 0;
                        for (const wchar_t* q = tok; q && *q; ) {
                            const int c1 = _wtoi(q);
                            if (c1 >= 1 && c1 < 62) mask |= 1u << ((c1 - 1) / 2);
                            q = on_src ? NULL : wcschr(q, L'+');
                            if (q) q++;
                        }
                        if (ch1 >= 1 && n_sinkpair < PRESET_MAX_ROUTES) {
                            wcsncpy_s(sinkpair[n_sinkpair].key,
                                      _countof(sinkpair[0].key),
                                      on_src ? rkk : ckk, _TRUNCATE);
                            sinkpair[n_sinkpair].mix  = (ch1 - 1) / 2;
                            sinkpair[n_sinkpair].src  = on_src;
                            sinkpair[n_sinkpair].mask = mask;
                            n_sinkpair++;
                        }
                    }
                }
                // Normalised HERE, so everything downstream - the
                // resolvers, the report, the want[] matrix - deals in
                // routing keys and knows nothing about the file's
                // vocabulary.
                PresetRowKey(rk, routes[n_routes].row,
                             _countof(routes[n_routes].row));
                PresetColKey(ck, routes[n_routes].col,
                             _countof(routes[n_routes].col));
                n_routes++;
            }
        } else if (_wcsicmp(verb, L"device") == 0) {
            if (n_devref < PRESET_EMU_MODEL_MAX_DEVS) {
                wchar_t k[EMUSBK_ROUTE_KEY_CCH];
                const wchar_t* v = PresetNamedValue(rest, k, _countof(k));
                wcsncpy_s(devs[n_devref].key, _countof(devs[n_devref].key),
                          k, _TRUNCATE);
                wcsncpy_s(devs[n_devref].name, _countof(devs[n_devref].name),
                          v ? v : L"", _TRUNCATE);
                n_devref++;
            }
        } else if (_wcsicmp(verb, L"devset") == 0) {
            if (n_devsets < EMU_MODEL_MAX_DEVS) {
                const wchar_t* v = PresetNamedValue(
                    rest, devsets[n_devsets].key, _countof(devsets[0].key));
                if (devsets[n_devsets].key[0] && v) {
                    wcsncpy_s(devsets[n_devsets].vals,
                              _countof(devsets[0].vals), v, _TRUNCATE);
                    n_devsets++;
                }
            }
            continue;
        } else if (_wcsicmp(verb, L"outdelay") == 0) {
            if (n_outdelays < EMU_MODEL_MAX_DEVS) {
                const wchar_t* v = PresetNamedValue(
                    rest, outdelays[n_outdelays].key, _countof(outdelays[0].key));
                if (outdelays[n_outdelays].key[0] && v) {
                    wchar_t* e = NULL;
                    outdelays[n_outdelays].mode  = (int)wcstol(v, &e, 10);
                    outdelays[n_outdelays].value = e ? wcstoul(e, NULL, 10) : 0;
                    n_outdelays++;
                }
            }
            continue;
        } else if (_wcsicmp(verb, L"delayroom") == 0) {
            const wchar_t* v = PresetValue(rest);
            if (v) {
                wchar_t* e = NULL;
                room_imperial = (int)wcstol(v, &e, 10) ? 1 : 0;
                room_temp     = e ? (int)wcstol(e, NULL, 10) : EMU_DELAY_TEMP_DEFAULT;
                have_room     = 1;
            }
            continue;
        } else if (_wcsicmp(verb, L"endpoint") == 0) {
            // No longer a comment. The rack is part of the setup, and a
            // route naming an endpoint that does not exist is refused -
            // so a preset that cannot bring its endpoints with it can
            // only ever be half-applied.
            if (n_eps < EMU_MODEL_MAX_SLOTS) {
                const wchar_t* v = PresetNamedValue(
                    rest, eps[n_eps].name, _countof(eps[0].name));
                // ONE NAME, ONE ENDPOINT (audit 2 P2; the M2 rule for a
                // file). Endpoints and aggregates share the namespace, and
                // a hand-edited preset repeating a name made two slots with
                // it. The first line keeps it; a later one is skipped and
                // reported.
                int dup = 0;
                for (int k = 0; k < n_eps && !dup; k++) {
                    dup = _wcsicmp(eps[k].name, eps[n_eps].name) == 0;
                }
                for (int k = 0; k < n_aggref && !dup; k++) {
                    dup = _wcsicmp(aggs[k].name, eps[n_eps].name) == 0;
                }
                if (eps[n_eps].name[0] && v && dup) {
                    skipped++;
                    if (wcslen(missing) < 400) {
                        wchar_t one[140];
                        swprintf(one, _countof(one),
                                 L"\r\n    a second endpoint or aggregate named %ls",
                                 eps[n_eps].name);
                        wcsncat_s(missing, _countof(missing), one, _TRUNCATE);
                    }
                } else if (eps[n_eps].name[0] && v) {
                    eps[n_eps].kind = (_wcsnicmp(v, L"bridge", 6) == 0)
                                      ? EMU_SLOT_BRIDGE : EMU_SLOT_VIRTUAL;
                    n_eps++;
                }
            }
            continue;
        } else if (_wcsicmp(verb, L"aggclock") == 0) {
            // Buffered like `aggset`, and for the same reason: written
            // after its `aggregate` line today, but nothing here should
            // depend on that.
            if (n_aggclk < PRESET_MAX_AGGS) {
                const wchar_t* v = PresetNamedValue(
                    rest, aggclk[n_aggclk].name, _countof(aggclk[0].name));
                if (aggclk[n_aggclk].name[0] && v) {
                    aggclk[n_aggclk].software_clock =
                        (_wcsnicmp(v, L"software", 8) == 0);
                    // `hardware <hw_key>` (v9): the master member's key,
                    // up to the next blank. Bare `hardware` leaves it
                    // empty, which means the first member.
                    aggclk[n_aggclk].master[0] = L'\0';
                    if (_wcsnicmp(v, L"hardware", 8) == 0) {
                        const wchar_t* k = v + 8;
                        while (*k == L' ' || *k == L'\t') k++;
                        size_t len = 0;
                        while (k[len] && k[len] != L' ' && k[len] != L'\t' &&
                               k[len] != L'\r' && k[len] != L'\n') {
                            len++;
                        }
                        if (len > 0 && len < _countof(aggclk[0].master)) {
                            wmemcpy(aggclk[n_aggclk].master, k, len);
                            aggclk[n_aggclk].master[len] = L'\0';
                        }
                    }
                    n_aggclk++;
                }
            }
            continue;
        } else if (_wcsicmp(verb, L"epset") == 0) {
            // BUFFERED, as `aggset` is: matched by name to the endpoints
            // this machine has once the load has reconciled them.
            if (n_epsets < EMU_MODEL_MAX_SLOTS) {
                const wchar_t* v = PresetNamedValue(
                    rest, epsets[n_epsets].name, _countof(epsets[0].name));
                if (epsets[n_epsets].name[0] && v) {
                    wcsncpy_s(epsets[n_epsets].vals, _countof(epsets[0].vals), v, _TRUNCATE);
                    n_epsets++;
                }
            }
            continue;
        } else if (_wcsicmp(verb, L"aggset") == 0) {
            // KEPT, and applied only if this load CREATES the aggregate.
            //
            // The device rule - never touch settings - protects a DAW
            // from having its buffer pulled out from under it. An
            // aggregate this load is about to create has no DAW and no
            // settings: its key is made fresh, so writing the preset's
            // values into it cannot disturb anybody, and NOT writing
            // them silently resets the endpoint to defaults every time a
            // preset recreates it. The line is stored beside the
            // membership it belongs to; the create path decides.
            //
            // BUFFERED, because `aggset` is written BEFORE the
            // `aggregate` lines and would otherwise be matched against
            // an empty list. Order-independent by construction rather
            // than by the writer's current layout, which is one edit
            // away from changing.
            if (n_aggset < PRESET_MAX_AGGS) {
                const wchar_t* v = PresetNamedValue(
                    rest, aggset[n_aggset].name,
                    _countof(aggset[0].name));
                if (aggset[n_aggset].name[0] && v) {
                    wcsncpy_s(aggset[n_aggset].settings,
                              _countof(aggset[0].settings), v, _TRUNCATE);
                    n_aggset++;
                }
            }
            continue;
        } else if (_wcsicmp(verb, L"aggregates") == 0) {
            const wchar_t* v = PresetValue(rest);
            if (v) agg_section = 1;
        } else if (_wcsicmp(verb, L"aggregate") == 0) {
            if (n_aggref < PRESET_MAX_AGGS) {
                wchar_t nm[80];
                const wchar_t* v = PresetNamedValue(rest, nm, _countof(nm));
                // ONE NAME, ONE ENDPOINT (audit 2 P2), as for `endpoint`.
                int dup = 0;
                for (int k = 0; k < n_eps && !dup; k++) dup = _wcsicmp(eps[k].name, nm) == 0;
                for (int k = 0; k < n_aggref && !dup; k++) dup = _wcsicmp(aggs[k].name, nm) == 0;
                if (nm[0] && v && v[0] && dup) {
                    skipped++;
                    if (wcslen(missing) < 400) {
                        wchar_t one[140];
                        swprintf(one, _countof(one),
                                 L"\r\n    a second endpoint or aggregate named %ls", nm);
                        wcsncat_s(missing, _countof(missing), one, _TRUNCATE);
                    }
                } else if (nm[0] && v && v[0]) {
                    // Zeroed: settings, software_clock and master are
                    // filled only by lines a file may not have.
                    memset(&aggs[n_aggref], 0, sizeof(aggs[0]));
                    wcsncpy_s(aggs[n_aggref].name,
                              _countof(aggs[n_aggref].name), nm, _TRUNCATE);
                    wcsncpy_s(aggs[n_aggref].members,
                              _countof(aggs[n_aggref].members), v, _TRUNCATE);
                    n_aggref++;
                }
            }
        } else if (_wcsicmp(verb, L"bus.rate") == 0) {
            const wchar_t* v = PresetValue(rest);
            if (v) { bus_rate = _wtoi(v); have_bus = 1; }
        } else if (_wcsicmp(verb, L"bus.cushion.in") == 0) {
            const wchar_t* v = PresetValue(rest);
            if (v) { bus_cin = _wtoi(v); have_bus = 1; }
        } else if (_wcsicmp(verb, L"bus.cushion.out") == 0) {
            const wchar_t* v = PresetValue(rest);
            if (v) { bus_cout = _wtoi(v); have_bus = 1; }
        } else if (_wcsicmp(verb, L"sinkmix") == 0) {
            // BUFFERED, not applied here. It resolves a COLUMN, and an
            // aggregate has no column until the reconcile below has run -
            // so applied inline it silently dropped every aggregate
            // sink's mix.
            if (n_sinkmix < PRESET_MAX_ROUTES) {
                wchar_t k[EMUSBK_ROUTE_KEY_CCH];
                const wchar_t* v = PresetNamedValue(rest, k, _countof(k));
                if (k[0] && v) {
                    PresetColKey(k, sinkmix[n_sinkmix].key,
                                 _countof(sinkmix[0].key));
                    sinkmix[n_sinkmix].mix = _wtoi(v);
                    n_sinkmix++;
                }
            }
        } else if (_wcsicmp(verb, L"sinkpair") == 0) {
            // Buffered with the mixes, and for the same reason: it
            // resolves a COLUMN, and an aggregate has none until the
            // reconcile has run.
            if (n_sinkpair < PRESET_MAX_ROUTES) {
                wchar_t k[EMUSBK_ROUTE_KEY_CCH];
                const wchar_t* v = PresetNamedValue(rest, k, _countof(k));
                if (k[0] && v) {
                    PresetColKey(k, sinkpair[n_sinkpair].key,
                                 _countof(sinkpair[0].key));
                    sinkpair[n_sinkpair].mix = _wtoi(v);
                    // v6 had no source side, so the standalone verb is
                    // always a sink.
                    sinkpair[n_sinkpair].src  = 0;
                    sinkpair[n_sinkpair].mask = 0;   // one pair, before mirroring
                    n_sinkpair++;
                }
            }
        } else if (_wcsicmp(verb, L"strip") == 0) {
            if (n_strips < PRESET_MAX_STRIPS) {
                const wchar_t* v = PresetNamedValue(
                    rest, strips[n_strips].name, _countof(strips[0].name));
                // Six fields from a file written before MonoSrc existed,
                // seven since; the seventh defaults to Fold.
                strips[n_strips].ms = 0;
                if (v && strips[n_strips].name[0] &&
                    swscanf_s(v, L"%d,%d,%d,%d,%d,%d,%d",
                              &strips[n_strips].g,  &strips[n_strips].p,
                              &strips[n_strips].mu, &strips[n_strips].so,
                              &strips[n_strips].mo, &strips[n_strips].mx,
                              &strips[n_strips].ms)
                        >= 6) {
                    if (strips[n_strips].ms < 0 || strips[n_strips].ms > 2) strips[n_strips].ms = 0;
                    n_strips++;
                }
            }
        } else if (_wcsicmp(verb, L"mix") == 0 ||
                   _wcsicmp(verb, L"master") == 0) {
            // `master` is v1/v2's spelling of the same line. Read, never
            // written: a format that refuses a file from the future has
            // no excuse for refusing one from the past.
            wchar_t idx[8];
            const wchar_t* v = PresetNamedValue(rest, idx, _countof(idx));
            const int mx = _wtoi(idx);
            if (v && mx >= 0 && mx < EMUSBK_MIX_COUNT &&
                swscanf_s(v, L"%d,%d,%d,%d,%d", &mixes[mx].g, &mixes[mx].p,
                          &mixes[mx].mu, &mixes[mx].mo,
                      &mixes[mx].ms) >= 4) {
                have_mix[mx] = 1;
            }
        } else if (_wcsicmp(verb, L"mixsel") == 0 ||
                   _wcsicmp(verb, L"mastersel") == 0) {
            const wchar_t* v = PresetValue(rest);
            if (v) mixsel = _wtoi(v);
        }
    }

    // Settings meet their membership. Both are keyed by name, and
    // neither line's position in the file matters.
    for (int i = 0; i < n_aggset; i++) {
        for (int j = 0; j < n_aggref; j++) {
            if (_wcsicmp(aggs[j].name, aggset[i].name) != 0) continue;
            wcsncpy_s(aggs[j].settings, _countof(aggs[0].settings),
                      aggset[i].settings, _TRUNCATE);
            break;
        }
    }
    for (int i = 0; i < n_aggclk; i++) {
        for (int j = 0; j < n_aggref; j++) {
            if (_wcsicmp(aggs[j].name, aggclk[i].name) != 0) continue;
            aggs[j].software_clock = aggclk[i].software_clock;
            wcsncpy_s(aggs[j].master, _countof(aggs[0].master),
                      aggclk[i].master, _TRUNCATE);
            break;
        }
    }

    // =================================================================
    // THE RACK DIFF, and the sentence that describes it.
    //
    // Endpoints and aggregates are COMPARED, never rebuilt: an endpoint
    // that already matches is left completely alone. That is not an
    // optimisation - deleting and recreating a bridge deletes a Windows
    // device node, and recreating an aggregate pulls an ASIO endpoint
    // out from under any DAW holding it. Switching between two presets
    // that share a rack must cost nothing at all, including the UAC
    // prompt.
    //
    // Matched on NAME AND KIND, so the only same-name churn is a real
    // kind change - `Bridge1` present as a bridge where the preset says
    // vasio.
    //
    // Routes, mixer settings and device settings are NOT diffed: they
    // are wiped and rewritten, because a diff there would make the
    // result depend on what was already present, which is the whole
    // reason a load resets.
    // =================================================================
    int ep_add[EMU_MODEL_MAX_SLOTS], n_ep_add = 0;
    int ep_del[EMU_MODEL_MAX_SLOTS], n_ep_del = 0;   // indices into m->virtuals
    // Bridges the preset names that cannot be made here: the bridge driver
    // is not installed (EmuBridgeAvailable). Skipped and SAID, never
    // created half-way - a slot with no node is a row that routes nowhere.
    int ep_skip[EMU_MODEL_MAX_SLOTS], n_ep_skip = 0;  // indices into eps
    const int bridge_ok = EmuBridgeAvailable();
    int ag_add[PRESET_MAX_AGGS], n_ag_add = 0;
    int ag_del[EMU_MODEL_MAX_SLOTS], n_ag_del = 0;   // indices into m->aggregates
    int ag_upd[PRESET_MAX_AGGS], n_ag_upd = 0;  // membership or clock differs

    // Endpoints the preset wants that are not here, and vice versa.
    if (n_eps > 0 || file_ver >= 5) {
        for (int i = 0; i < n_eps; i++) {
            if (eps[i].kind == EMU_SLOT_BRIDGE && !bridge_ok) {
                if (n_ep_skip < EMU_MODEL_MAX_SLOTS) ep_skip[n_ep_skip++] = i;
                continue;
            }
            int found = 0;
            for (int v = 0; v < m->n_virtuals && !found; v++) {
                if (_wcsicmp(m->virtuals[v].name, eps[i].name) != 0) continue;
                found = (m->virtuals[v].kind == eps[i].kind) ? 1 : 2;
                // A VAUX holds the name: a preset never removes one
                // (it does not carry them), so this endpoint is not made,
                // and the load says why.
                if (m->virtuals[v].kind == EMU_SLOT_VAUX) found = 3;
            }
            if (found == 1) continue;              // already right
            if (found == 3) {
                skipped++;
                if (wcslen(missing) < 380) {
                    wchar_t one[140];
                    swprintf(one, _countof(one),
                             L"\r\n    endpoint %ls  (a Vaux has that name)",
                             eps[i].name);
                    wcsncat_s(missing, _countof(missing), one, _TRUNCATE);
                }
                continue;
            }
            if (found == 2) {
                // Same name, wrong kind: it has to go before it can be
                // remade, and both halves belong to this one batch.
                for (int v = 0; v < m->n_virtuals; v++) {
                    if (_wcsicmp(m->virtuals[v].name, eps[i].name) == 0) {
                        ep_del[n_ep_del++] = v;
                        break;
                    }
                }
            }
            if (n_ep_add < EMU_MODEL_MAX_SLOTS) ep_add[n_ep_add++] = i;
        }
        for (int v = 0; v < m->n_virtuals; v++) {
            // A Vaux is no slot and no preset's: never deleted here.
            if (m->virtuals[v].kind == EMU_SLOT_VAUX) continue;
            int wanted = 0;
            for (int i = 0; i < n_eps && !wanted; i++) {
                wanted = (_wcsicmp(m->virtuals[v].name, eps[i].name) == 0 &&
                          m->virtuals[v].kind == eps[i].kind);
            }
            if (wanted) continue;
            int already = 0;
            for (int d = 0; d < n_ep_del && !already; d++) {
                already = (ep_del[d] == v);
            }
            if (!already && n_ep_del < EMU_MODEL_MAX_SLOTS) ep_del[n_ep_del++] = v;
        }
    }

    // Aggregates: create, update (membership or clock) or dissolve.
    for (int i = 0; i < n_aggref; i++) {
        if (PresetAggSlot(m, aggs[i].name) < 0) { ag_add[n_ag_add++] = i; continue; }
        wchar_t cur[512], cur_master[64];
        AggregateMembersGet(aggs[i].name, cur, _countof(cur));
        AggregateMasterGet(aggs[i].name, cur_master, _countof(cur_master));
        wchar_t want_mem[512], want_master[64];
        if (!PresetAggResolve(m, &aggs[i], devs, n_devref,
                              want_mem, _countof(want_mem))) {
            continue;                    // reported later, when it is applied
        }
        PresetAggWantMaster(m, &aggs[i], want_mem, devs, n_devref,
                            want_master, _countof(want_master));
        if (_wcsicmp(cur, want_mem) != 0 ||
            !PresetAggMasterIs(cur_master, cur, want_master)) {
            ag_upd[n_ag_upd++] = i;
        }
    }
    if (agg_section) {
        for (int a = 0; a < m->n_aggregates; a++) {
            int wanted = 0;
            for (int i = 0; i < n_aggref && !wanted; i++) {
                wanted = (_wcsicmp(aggs[i].name, m->aggregates[a].name) == 0);
            }
            if (!wanted && n_ag_del < EMU_MODEL_MAX_SLOTS) ag_del[n_ag_del++] = a;
        }
    }

    // TELL THE USER, and only when there is something to tell. A load
    // that leaves the rack alone must be as quiet as it is cheap - a
    // dialog on every load is a dialog nobody reads.
    const int rack_changes = n_ep_add + n_ep_del + n_ag_add + n_ag_del +
                             n_ag_upd + n_ep_skip;
    if (rack_changes > 0) {
        wchar_t q[1400], list[900];
        list[0] = L'\0';
        for (int i = 0; i < n_ep_add; i++) {
            wchar_t one[120];
            swprintf(one, _countof(one), L"\r\n    create %ls  (%ls)",
                     eps[ep_add[i]].name,
                     eps[ep_add[i]].kind == EMU_SLOT_BRIDGE ? L"bridge"
                                                            : L"vasio");
            if (wcslen(list) + wcslen(one) < 800) {
                wcsncat_s(list, _countof(list), one, _TRUNCATE);
            }
        }
        for (int i = 0; i < n_ep_del; i++) {
            wchar_t one[120];
            swprintf(one, _countof(one), L"\r\n    delete %ls  (%ls)",
                     m->virtuals[ep_del[i]].name,
                     m->virtuals[ep_del[i]].kind == EMU_SLOT_BRIDGE
                         ? L"bridge" : L"vasio");
            if (wcslen(list) + wcslen(one) < 800) {
                wcsncat_s(list, _countof(list), one, _TRUNCATE);
            }
        }
        for (int i = 0; i < n_ep_skip; i++) {
            wchar_t one[160];
            swprintf(one, _countof(one),
                     L"\r\n    skip %ls  (bridge: the bridge driver is not "
                     L"installed)",
                     eps[ep_skip[i]].name);
            if (wcslen(list) + wcslen(one) < 800) {
                wcsncat_s(list, _countof(list), one, _TRUNCATE);
            }
        }
        for (int i = 0; i < n_ag_add; i++) {
            wchar_t one[120];
            swprintf(one, _countof(one), L"\r\n    create %ls  (aggregate)",
                     aggs[ag_add[i]].name);
            if (wcslen(list) + wcslen(one) < 800) {
                wcsncat_s(list, _countof(list), one, _TRUNCATE);
            }
        }
        for (int i = 0; i < n_ag_upd; i++) {
            wchar_t one[140];
            swprintf(one, _countof(one),
                     L"\r\n    update %ls  (aggregate members or clock)",
                     aggs[ag_upd[i]].name);
            if (wcslen(list) + wcslen(one) < 800) {
                wcsncat_s(list, _countof(list), one, _TRUNCATE);
            }
        }
        for (int i = 0; i < n_ag_del; i++) {
            wchar_t one[130];
            swprintf(one, _countof(one),
                     L"\r\n    delete %ls  (aggregate; its devices are freed)",
                     m->aggregates[ag_del[i]].name);
            if (wcslen(list) + wcslen(one) < 800) {
                wcsncat_s(list, _countof(list), one, _TRUNCATE);
            }
        }
        const int destructive = (n_ep_del > 0 || n_ag_del > 0);
        // Only SLOT changes need elevation. An aggregate whose
        // membership or clock moved is HKCU alone, so promising a prompt
        // that never appears would teach people to ignore the sentence
        // when it does matter.
        const int needs_uac = (n_ep_add + n_ep_del + n_ag_add + n_ag_del) > 0;
        swprintf(q, _countof(q),
                 L"Loading \"%ls\" changes the endpoints on this "
                 L"machine:\r\n%ls\r\n\r\n%ls"
                 L"Routing, mixer settings and device settings are "
                 L"replaced either way.\r\n\r\nContinue?",
                 name, list,
                 needs_uac
                     ? L"This needs administrator rights, once.\r\n\r\n"
                     : L"");
        // Default No only when something is DELETED. A purely additive
        // load has nothing to lose by proceeding, and making the safe
        // answer the awkward one teaches people to click past it.
        if (!ui || !ui->confirm || !ui->confirm(ui->ctx, q, destructive)) {
            free(text);
            return 0;               // nothing has been touched yet
        }
    }

    // ---- reset: routes, mixer, device settings ----------------------
    //
    // AFTER the question, so Cancel above really means nothing happened,
    // and before anything is written, so the result says one thing: the
    // rig is what this file says.
    {
        // The contents, not the key: the watcher thread holds a handle
        // on `Routing` itself.
        EmuSettingsClearKey(EMU_SETTINGS_USER, EMUSBK_REG_ROUTING_W);
        memset(m->routing, 0, sizeof(m->routing));
        EmuSettingsDeleteKey(EMU_SETTINGS_USER, EMUSBK_REG_MIXER_W L"\\Strips");
        EmuSettingsDeleteKey(EMU_SETTINGS_USER, ROUTING_SINKMIX_KEY);
        EmuSettingsDeleteKey(EMU_SETTINGS_USER, ROUTING_SINKPAIR_KEY);
        EmuSettingsDeleteKey(EMU_SETTINGS_USER, EMUSBK_REG_SINKPAIRS_W);
        EmuSettingsDeleteKey(EMU_SETTINGS_USER, ROUTING_SRCPAIR_KEY);
        OutDelayClearAll(m);   // where the speakers stand is the setup's
        // Every Vasio's and bridge's own settings (v12, v13): an endpoint
        // the file sets nothing for goes back to its default buffer.
        EmuSettingsDeleteKey(EMU_SETTINGS_USER, EMUSBK_REG_ENDPOINTS_W);
        // Per-device settings too, now that the file carries them. A
        // device present here but absent from the preset therefore goes
        // back to defaults - which is what "the rig is what this file
        // says" means, and is worth knowing before loading an old preset
        // on a machine that has since gained a box.
        for (int d = 0; d < m->n_devs && d < EMU_MODEL_MAX_DEVS; d++) {
            wchar_t safe[160], key[240];
            SanitiseInstanceForKey(m->devs[d].instance_id, safe,
                                   _countof(safe));
            swprintf(key, _countof(key), EMUSBK_REG_DEVICES_FMT_W,
                     safe);
            // The unit's calibration is not the preset's to wipe
            // (PresetIsCalValue): kept across the delete.
            const wchar_t* inst = m->devs[d].instance_id;
            long cal[EMUSBK_RATE_COUNT][2];
            for (int r = 0; r < EMUSBK_RATE_COUNT; r++) {
                for (int p = 0; p < 2; p++) {
                    cal[r][p] = IdleLatencyCal(inst, EMUSBK_RATES[r], p);
                }
            }
            EmuSettingsDeleteKey(EMU_SETTINGS_USER, key);
            for (int r = 0; r < EMUSBK_RATE_COUNT; r++) {
                for (int p = 0; p < 2; p++) {
                    if (cal[r][p] != EMU_LATENCY_CAL_NONE) {
                        LatencyCalSave(inst, EMUSBK_RATES[r], p, cal[r][p]);
                    }
                }
            }
        }
    }

    // ---- aggregates FIRST: the topology the routes refer to ----------
    //
    // Before the route diff below, because an `agg_<name>` row or column
    // does not exist until the aggregate does - PresetFindRow/Col would
    // simply not find it and every aggregate route in the preset would
    // be reported missing.
    //
    // Membership is rewritten in HKCU, which needs no elevation.
    // CREATING one does: it writes the HKLM slot and re-registers, so
    // every aggregate this preset needs and this machine lacks is
    // batched into ONE elevated command. A prompt per aggregate would be
    // intolerable and a half-applied batch is worse than none.
    //
    // `|| agg_section` MATTERS AS MUCH AS the rest of this block. The
    // dissolve pass lives inside it, and gating the whole thing on "the
    // preset names at least one aggregate" meant the case that needs
    // dissolving most - a preset saved with NONE - never reached it. The
    // aggregate survived, its members stayed absorbed, and every route
    // in the file that named one of them was reported as missing
    // hardware.
    if (rack_changes > 0) {
        EmuSlotEdit edits[EMU_PRESET_MAX_EDITS];
        int n_edits = 0;
        int n_create = 0, changed = 0;
        wchar_t dissolved[240], created[240];
        dissolved[0] = created[0] = L'\0';
        int claimed[EMU_MODEL_MAX_SLOTS], n_claimed = 0;

        // ---- endpoint DELETES first ------------------------------------
        //
        // Before every add, so a slot this batch frees can be taken by a
        // creation in the same batch - and because a kind change is a
        // delete and an add of one name, which cannot run the other way
        // round.
        for (int i = 0; i < n_ep_del; i++) {
            const int v = ep_del[i];
            if (n_edits >= EMU_PRESET_MAX_EDITS) break;
            PresetEditAdd(&edits[n_edits++], EMU_SLOT_EDIT_DELETE,
                          m->virtuals[v].slot_idx, m->virtuals[v].kind,
                          m->virtuals[v].name);
            VirtualPurgeRouting(m->virtuals[v].name);
            if (wcslen(dissolved) < 200) {
                if (dissolved[0]) {
                    wcsncat_s(dissolved, _countof(dissolved), L", ", _TRUNCATE);
                }
                wcsncat_s(dissolved, _countof(dissolved),
                          m->virtuals[v].name, _TRUNCATE);
            }
            n_create++;          // the batch needs its regsvr32
            changed = 1;
        }

        // ---- endpoint ADDS ---------------------------------------------
        for (int i = 0; i < n_ep_add; i++) {
            const int e = ep_add[i];
            if (!PresetNameIsSafe(eps[e].name)) {
                skipped++;
                if (wcslen(missing) < 380) {
                    wcsncat_s(missing, _countof(missing),
                              L"\r\n    an endpoint with an unusable name",
                              _TRUNCATE);
                }
                continue;
            }
            const int slot = PresetClaimSlot(eps[e].kind, claimed, n_claimed);
            if (slot < 0) {
                skipped++;
                if (wcslen(missing) < 360) {
                    wchar_t one[140];
                    swprintf(one, _countof(one),
                             L"\r\n    endpoint %ls (no free slot)",
                             eps[e].name);
                    wcsncat_s(missing, _countof(missing), one, _TRUNCATE);
                }
                continue;
            }
            if (n_edits >= EMU_PRESET_MAX_EDITS) break;
            claimed[n_claimed++] = slot;
            PresetEditAdd(&edits[n_edits++], EMU_SLOT_EDIT_CREATE,
                          slot, eps[e].kind, eps[e].name);
            if (wcslen(created) < 200) {
                if (created[0]) {
                    wcsncat_s(created, _countof(created), L", ", _TRUNCATE);
                }
                wcsncat_s(created, _countof(created), eps[e].name, _TRUNCATE);
            }
            n_create++;
            changed = 1;
        }

        for (int i = 0; i < n_aggref; i++) {
            if (!PresetNameIsSafe(aggs[i].name)) {
                skipped++;
                if (wcslen(missing) < 400) {
                    wcsncat_s(missing, _countof(missing),
                              L"\r\n    an aggregate with an unusable name",
                              _TRUNCATE);
                }
                continue;
            }
            // Resolve every member before touching anything: an
            // aggregate with one member missing is not a partial
            // aggregate, it is the wrong aggregate - the order IS the
            // channel order, so a gap renumbers everything after it.
            wchar_t tmp[512], resolved[512];
            wcsncpy_s(tmp, _countof(tmp), aggs[i].members, _TRUNCATE);
            resolved[0] = L'\0';
            int ok = 1;
            wchar_t* mctx = NULL;
            for (wchar_t* t = wcstok_s(tmp, L",", &mctx); t;
                 t = wcstok_s(NULL, L",", &mctx)) {
                wchar_t rk[40];
                if (!PresetResolveDevKey(m, t, devs, n_devref,
                                         rk, _countof(rk))) { ok = 0; break; }
                if (resolved[0]) {
                    wcsncat_s(resolved, _countof(resolved), L",", _TRUNCATE);
                }
                wcsncat_s(resolved, _countof(resolved), rk, _TRUNCATE);
            }
            if (!ok || !resolved[0]) {
                skipped++;
                if (wcslen(missing) < 400) {
                    wchar_t one[160];
                    swprintf(one, _countof(one),
                             L"\r\n    aggregate %ls (a member is not on this "
                             L"machine)", aggs[i].name);
                    wcsncat_s(missing, _countof(missing), one, _TRUNCATE);
                }
                continue;
            }

            wchar_t cur[512], cur_master[64];
            AggregateMembersGet(aggs[i].name, cur, _countof(cur));
            AggregateMasterGet(aggs[i].name, cur_master, _countof(cur_master));
            wchar_t want_master[64];
            PresetAggWantMaster(m, &aggs[i], resolved, devs, n_devref,
                                want_master, _countof(want_master));
            const int slot = PresetAggSlot(m, aggs[i].name);
            // The CLOCK counts as "already right" too - mode and master
            // member. It is HKCU only - no elevation, no channel
            // renumbering - so there is no reason for a load to leave it
            // disagreeing with the file just because the membership
            // happens to match.
            if (slot >= 0 && _wcsicmp(cur, resolved) == 0 &&
                PresetAggMasterIs(cur_master, cur, want_master)) {
                continue;
            }

            // The members' own routing goes with them, both directions
            // plus their SinkMix. The matrix stops drawing those cells
            // but the hub reads the REGISTRY, so a route left behind
            // keeps a second owner pointed at hardware the aggregate now
            // holds whole.
            {
                wchar_t t2[512];
                wcsncpy_s(t2, _countof(t2), resolved, _TRUNCATE);
                wchar_t* c2 = NULL;
                for (wchar_t* t = wcstok_s(t2, L",", &c2); t;
                     t = wcstok_s(NULL, L",", &c2)) {
                    DevicePurgeRouting(t);
                }
            }
            AggregateMembersSet(m, aggs[i].name, resolved, want_master);
            changed = 1;
            if (slot >= 0) continue;                 // endpoint already exists

            const int free_slot = PresetClaimSlot(EMU_SLOT_VIRTUAL,
                                                 claimed, n_claimed);
            if (free_slot < 0) {
                AggregateForget(aggs[i].name);       // no endpoint; no record
                skipped++;
                if (wcslen(missing) < 400) {
                    wchar_t one[160];
                    swprintf(one, _countof(one),
                             L"\r\n    aggregate %ls (no free endpoint slot)",
                             aggs[i].name);
                    wcsncat_s(missing, _countof(missing), one, _TRUNCATE);
                }
                continue;
            }
            if (n_edits < EMU_PRESET_MAX_EDITS) {
                PresetEditAdd(&edits[n_edits++], EMU_SLOT_EDIT_CREATE,
                              free_slot, EMU_SLOT_AGGREGATE, aggs[i].name);
                n_create++;
                if (wcslen(created) < 200) {
                    if (created[0]) {
                        wcsncat_s(created, _countof(created), L", ", _TRUNCATE);
                    }
                    wcsncat_s(created, _countof(created), aggs[i].name,
                              _TRUNCATE);
                }
                // Claim the slot in this pass's view so the NEXT
                // aggregate does not pick the same one - the registry
                // does not change until the batch runs, and
                // FirstEmptyVirtualSlot reads the registry.
                if (n_claimed < EMU_MODEL_MAX_SLOTS) claimed[n_claimed++] = free_slot;
                if (m->n_aggregates < EMU_MODEL_MAX_SLOTS) {
                    VirtualEntry* a = &m->aggregates[m->n_aggregates++];
                    a->slot_idx = free_slot;
                    a->kind     = EMU_SLOT_AGGREGATE;
                    wcsncpy_s(a->name, _countof(a->name),
                              aggs[i].name, _TRUNCATE);
                }
            }
        }

        // ---- and the ones this preset does not have ------------------
        //
        // Dissolved, not offered. A load is "the rig is what this file
        // says", so an aggregate the file does not name has no more
        // standing than a route it does not name - and asking about one
        // while silently clearing the other is the inconsistency that
        // made loads hard to predict.
        //
        // The UAC prompt is the confirmation, and it is the same single
        // prompt the creations use. What was dissolved is named in the
        // completion report, so a load never changes the topology
        // without saying so.
        //
        // Gated on `agg_section`: a file written before that line
        // existed cannot distinguish "this setup had none" from "this
        // format did not know about them", and acting on the second
        // would destroy an aggregate an old preset merely failed to
        // mention.
        if (agg_section) {
            for (int a = m->n_aggregates - 1; a >= 0; a--) {
                int in_preset = 0;
                for (int i2 = 0; i2 < n_aggref && !in_preset; i2++) {
                    if (_wcsicmp(aggs[i2].name, m->aggregates[a].name) == 0) {
                        in_preset = 1;
                    }
                }
                if (in_preset) continue;
                if (n_edits >= EMU_PRESET_MAX_EDITS) continue;
                PresetEditAdd(&edits[n_edits++], EMU_SLOT_EDIT_DELETE,
                              m->aggregates[a].slot_idx, EMU_SLOT_AGGREGATE,
                              m->aggregates[a].name);
                // Its routes go with it, both axes plus its strip. The
                // hub reads the REGISTRY, so a route left behind keeps
                // driving devices that are about to belong to nobody.
                // (The routing tree was wiped at the top of the load;
                // this is the aggregate's own record and its fader.)
                AggregateRoutingRename(m->aggregates[a].name, NULL);
                AggregateForget(m->aggregates[a].name);
                if (wcslen(dissolved) < 200) {
                    if (dissolved[0]) {
                        wcsncat_s(dissolved, _countof(dissolved), L", ",
                                  _TRUNCATE);
                    }
                    wcsncat_s(dissolved, _countof(dissolved),
                              m->aggregates[a].name, _TRUNCATE);
                }
                n_create++;      // the batch needs its regsvr32
                changed = 1;
            }
        }

        if (n_create > 0) {
            if (ui && ui->apply_slots &&
                ui->apply_slots(ui->ctx, edits, n_edits)) {
                if (created[0]) {
                    swprintf(note, _countof(note),
                             L"Aggregate created: %ls", created);
                }
                if (dissolved[0]) {
                    swprintf(note + wcslen(note),
                             _countof(note) - wcslen(note),
                             L"%lsAggregate dissolved: %ls",
                             note[0] ? L"\r\n" : L"", dissolved);
                }
            } else {
                // Refused at the prompt, or the command failed (audit 2
                // EP2: apply_slots now says so instead of reporting any
                // launch as done). The HKCU records were written above and
                // are inert without a slot; leaving them means a second
                // attempt costs one prompt rather than losing the
                // membership the user just asked for.
                skipped += n_create;
                if (wcslen(missing) < 340) {
                    wcsncat_s(missing, _countof(missing),
                              L"\r\n    the aggregate endpoints were not "
                              L"changed (refused, or the change failed)", _TRUNCATE);
                }
            }
        }
        // The endpoint list changed, and with it maybe the device list:
        // membership repartitions devs[] and reshapes the matrix, so the
        // route diff below must run against the NEW layout. The UI
        // re-enumerates (and reloads the routing) here.
        if (ui && ui->rack_changed) {
            ui->rack_changed(ui->ctx, n_create > 0, changed);
        }
    }

    // ---- routes: build the wanted matrix, then diff ------------------
    // Sized by the model's own bound, the one m->routing has: the loops
    // below run to MatrixColCount, Vauxes included (in the endpoint block).
    static unsigned char want[EMU_MODEL_MATRIX_N][EMU_MODEL_MATRIX_N];
    memset(want, 0, sizeof(want));
    for (int i = 0; i < n_routes; i++) {
        const int r = PresetFindRow(m, routes[i].row, devs, n_devref);
        const int c = PresetFindCol(m, routes[i].col, devs, n_devref);
        if (r < 0 || c < 0) {
            skipped++;
            if (wcslen(missing) < 380) {
                // NAME THE REASON when we know it. "the endpoint or
                // device is missing on this machine" is simply untrue
                // for the commonest case - the device is present, it is
                // inside an aggregate, so it has no row or column of its
                // own. Sending someone to look for absent hardware is
                // worse than saying nothing.
                wchar_t why[80];
                why[0] = L'\0';
                for (int e = 0; e < 2; e++) {
                    const wchar_t* k = e ? routes[i].col : routes[i].row;
                    wchar_t own[80];
                    if (wcsncmp(k, L"hw_", 3) != 0) continue;
                    if (!AggregateOwnerOf(m, k, own, _countof(own))) continue;
                    swprintf(why, _countof(why), L"  (in %ls)", own);
                    break;
                }
                wchar_t one[200];
                swprintf(one, _countof(one), L"\r\n    %ls \x2192 %ls%ls",
                         routes[i].row, routes[i].col, why);
                wcsncat_s(missing, _countof(missing), one, _TRUNCATE);
            }
            continue;
        }
        want[r][c] = 1;
    }

    // CLEAR FIRST, then set. A cell that would close a cycle against the
    // OLD routing is rejected by MatrixApplyClick, so setting before
    // clearing could drop a route the preset legitimately contains.
    const int n_rows = MatrixRowCount(m);
    const int n_cols = MatrixColCount(m);
    for (int r = 0; r < n_rows; r++) {
        for (int c = 0; c < n_cols; c++) {
            if (m->routing[r][c] && !want[r][c]) MatrixApplyClick(m, r, c);
        }
    }
    for (int r = 0; r < n_rows; r++) {
        for (int c = 0; c < n_cols; c++) {
            if (want[r][c] && !m->routing[r][c]) MatrixApplyClick(m, r, c);
        }
    }
    // Anything the click path refused - a cycle, a forbidden cell - is
    // reported. Silently leaving it off is how a preset comes back
    // subtly different from the one that was saved.
    for (int r = 0; r < n_rows; r++) {
        for (int c = 0; c < n_cols; c++) {
            if (want[r][c] && !m->routing[r][c]) skipped++;
        }
    }

    // Now that every column exists, including the aggregates'.
    for (int i = 0; i < n_sinkmix; i++) {
        const int col = PresetFindCol(m, sinkmix[i].key, devs, n_devref);
        if (col > 0) RoutingSinkMixSet(m, col, sinkmix[i].mix);
    }
    for (int i = 0; i < n_sinkpair; i++) {
        if (sinkpair[i].src) {
            const int r = PresetFindRow(m, sinkpair[i].key, devs, n_devref);
            if (r > 0) RoutingSrcPairSet(m, r, sinkpair[i].mix);
        } else {
            const int c = PresetFindCol(m, sinkpair[i].key, devs, n_devref);
            // Several pairs named = the mixer's mirror ticks (v10).
            const unsigned mk = sinkpair[i].mask;
            if (c > 0 && mk && (mk & (mk - 1u))) RoutingSinkPairMaskSet(m, c, mk);
            else if (c > 0) RoutingSinkPairSet(m, c, sinkpair[i].mix);
        }
    }

    // ---- settings: written, not diffed ------------------------------
    //
    // The reset above cleared all of these, so what lands here is
    // exactly what the file says and nothing else. Deliberately AFTER
    // the rack reconcile: an aggregate's key does not exist until it
    // does, and a device that has just left one needs its own key back.
    if (have_bus) {
        if (bus_rate > 0) MixerRateSet((DWORD)bus_rate);
        MixerWriteDword(L"InCushionFrames",  (DWORD)bus_cin);
        MixerWriteDword(L"OutCushionFrames", (DWORD)bus_cout);
    }
    for (int i = 0; i < n_strips; i++) {
        PresetWriteStrip(strips[i].name, strips[i].g, strips[i].p,
                         strips[i].mu, strips[i].so, strips[i].mo,
                         strips[i].mx, strips[i].ms);
    }
    for (int mx = 0; mx < EMUSBK_MIX_COUNT; mx++) {
        if (!have_mix[mx]) continue;
        if (mixes[mx].ms < 0 || mixes[mx].ms > 2) mixes[mx].ms = 0;
        PresetWriteMaster(mx, mixes[mx].g, mixes[mx].p, mixes[mx].mu,
                          mixes[mx].mo, mixes[mx].ms);
    }
    if (mixsel >= 0) MixerWriteDword(L"MasterSel", (DWORD)mixsel);

    // PER-DEVICE SETTINGS. Resolved the same way a route's device is -
    // exact hash, else the one connected box of that family - so a
    // preset carried to another machine sets the right hardware or none.
    for (int i = 0; i < n_devsets; i++) {
        wchar_t hk[40];
        if (!PresetResolveDevKey(m, devsets[i].key, devs, n_devref,
                                 hk, _countof(hk))) continue;
        for (int d = 0; d < m->n_devs && d < EMU_MODEL_MAX_DEVS; d++) {
            wchar_t mine[40];
            DevHwKey(m, d, mine, _countof(mine));
            if (_wcsicmp(mine, hk) != 0) continue;
            wchar_t safe[160], key[240];
            SanitiseInstanceForKey(m->devs[d].instance_id, safe,
                                   _countof(safe));
            swprintf(key, _countof(key), EMUSBK_REG_DEVICES_FMT_W,
                     safe);
            PresetApplySettingsBlock(key, devsets[i].vals);
            break;
        }
    }

    // OUTPUT DELAYS (v11): the room first - the applied figures are
    // computed from its temperature - then each box, resolved as a devset.
    if (have_room) {
        OutDelaySetImperial(room_imperial);
        OutDelaySetTempC10(m, room_temp);
    }
    for (int i = 0; i < n_outdelays; i++) {
        wchar_t hk[40];
        if (!PresetResolveDevKey(m, outdelays[i].key, devs, n_devref,
                                 hk, _countof(hk))) continue;
        OutDelaySet(m, hk, outdelays[i].mode, outdelays[i].value);
    }

    // AND EACH AGGREGATE'S OWN. Not create-only any more: under
    // wipe-then-set these are settings like any others, so an aggregate
    // that survived the diff untouched still comes back with the rate
    // and buffer the file recorded.
    for (int i = 0; i < n_aggref; i++) {
        if (!aggs[i].settings[0]) continue;
        if (PresetAggSlot(m, aggs[i].name) < 0) continue;
        wchar_t key[256];
        swprintf(key, _countof(key), AGG_KEY_FMT, aggs[i].name);
        PresetApplySettingsBlock(key, aggs[i].settings);
    }

    // EACH VASIO'S OWN (v12) AND EACH BRIDGE'S (v13), for the endpoints
    // that exist now - the reconcile above has created the file's. A Vaux
    // keeps its settings elsewhere, and a name this machine lacks is not
    // invented here.
    for (int i = 0; i < n_epsets; i++) {
        for (int v = 0; v < m->n_virtuals; v++) {
            if (m->virtuals[v].kind != EMU_SLOT_VIRTUAL &&
                m->virtuals[v].kind != EMU_SLOT_BRIDGE) continue;
            if (_wcsicmp(m->virtuals[v].name, epsets[i].name) != 0) continue;
            wchar_t key[200];
            swprintf(key, _countof(key), EMUSBK_REG_ENDPOINTS_FMT_W, m->virtuals[v].name);
            PresetApplySettingsBlock(key, epsets[i].vals);
            break;
        }
    }

    free(text);
    // Everything is written: the UI refreshes what shows it. The wipe at
    // the top cleared the in-memory matrix directly, so the routing
    // watcher has nothing to notice on the cells that went away.
    if (ui && ui->applied) ui->applied(ui->ctx);

    if (skipped > 0 || note[0]) {
        wchar_t msg[1200];
        if (skipped > 0) {
            swprintf(msg, _countof(msg),
                     L"Loaded, but %d route%ls could not be applied.\r\n\r\n"
                     L"Usually the endpoint or device is missing on this "
                     L"machine.%ls%ls%ls",
                     skipped, skipped == 1 ? L"" : L"s", missing,
                     note[0] ? L"\r\n\r\n" : L"", note);
        } else {
            // Nothing failed, but the TOPOLOGY changed - a load may
            // create or dissolve an aggregate, and that must never
            // happen without a sentence saying it did.
            swprintf(msg, _countof(msg), L"Loaded.\r\n\r\n%ls", note);
        }
        if (ui && ui->notify) ui->notify(ui->ctx, msg, 0);
    }
    return 1;
}
