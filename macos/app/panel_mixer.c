// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// panel_mixer.c - the Mac panel's mixer, recorder and presets; see panel_mixer.h.
//
// The mixer is the Windows panel's (windows/panel/emusbk_panel_mixer.c) minus
// its drawing: the same block, the same read-and-clear of the peaks, the same
// dim, and the same persistence under the same keys - so a mix set up on one
// platform's store means the same thing on the other's, and the hub (which
// seeds the block from the store) brings it back after a restart.

#include "panel_mixer.h"
#include "panel_internal.h"

#include <dirent.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../../engine/emusbk_contract.h"
#include "../../engine/emusbk_settings.h"
#include "../../hub/emusbk_hub.h"
#include "../../hub/emusbk_strips.h"
#include "../../model/emusbk_mixer_view.h"

// =====================================================================
// The strips block
// =====================================================================

static EmuShm            g_map;
static EmusbkStripBlock* g_blk;
static EmuShm            g_old;          // the mapping before the last re-open
static unsigned          g_last_check;

// Mapped, and the segment the hub has NOW: hubd restarted makes a new one
// under the same name (the creator unlinks its own on close), and a mapping
// of the old one shows a mixer nobody runs - the strips frozen as the old
// hubd left them, every meter dark while the mix plays. Telling the two
// apart by inode does not work: macOS reports st_ino 0 for every shared
// memory object (measured 2026-12-01), so "the same one" was always true
// and the panel read the first hubd's block for good. So the block is
// opened again by name every 2 s, as a reader of any hubd segment has to
// (hub: HubPumpRenewRemade). The mapping it replaces is let go one check
// later, so a pointer taken just before the swap is never left dangling.
// Looked at every call while unmapped.
static EmusbkStripBlock* Block(void) {
    const unsigned now = (unsigned)(EmuTickMs() & 0xFFFFFFFFu);
    char name[96];
    size_t i;
    EmuShm h;
    EmusbkStripBlock* b;
    if (g_blk && now - g_last_check < 2000u) return g_blk;
    g_last_check = now;
    EmuShmClose(&g_old);                                  // the one replaced 2 s ago
    memset(&g_old, 0, sizeof(g_old));
    for (i = 0; i + 1 < sizeof(name) && EMUSBK_STRIPS_MAP_NAME[i]; i++) name[i] = (char)EMUSBK_STRIPS_MAP_NAME[i];
    name[i] = 0;
    memset(&h, 0, sizeof(h));
    if (!EmuShmOpen(&h, name, 1)) {
        if (g_blk) { g_old = g_map; memset(&g_map, 0, sizeof(g_map)); g_blk = NULL; }
        return NULL;
    }
    b = (EmusbkStripBlock*)EmuShmMap(&h, sizeof(EmusbkStripBlock), 1);
    if (!b) { EmuShmClose(&h); return g_blk; }            // keep what we had
    if (g_blk) g_old = g_map;
    g_map = h;
    g_blk = b;
    return g_blk;
}

static int ClampMix(LONG v, int allow_all);

int PanelMixReady(void) { return Block() != NULL; }

int PanelStripMixFor(const wchar_t* name) {
    EmusbkStripBlock* b = Block();
    int i;
    if (!b || !name) return -1;
    for (i = 0; i < EMUSBK_STRIPS_MAX; i++) {
        wchar_t w[EMUSBK_STRIP_NAME_CCH + 1];
        if (!b->strip[i].in_use) continue;
        memcpy(w, (const void*)b->strip[i].name, sizeof(b->strip[i].name));
        w[EMUSBK_STRIP_NAME_CCH] = 0;
        if (wcscmp(w, name) == 0) return ClampMix(b->strip[i].mix, 1);
    }
    return -1;
}

static int ClampMix(LONG v, int allow_all) {
    const int hi = allow_all ? EMUSBK_MIX_ALL : EMUSBK_MIX_COUNT - 1;
    return v < 0 ? 0 : v > hi ? hi : (int)v;
}

static LONG TakePeak(volatile LONG* p) { return InterlockedExchange(p, EMUSBK_PEAK_SILENT); }

int PanelMixStrips(PanelStrip* out, int cap) {
    EmusbkStripBlock* b = Block();
    int i, n = 0;
    if (!b) return 0;
    for (i = 0; i < EMUSBK_STRIPS_MAX && n < cap; i++) {
        EmusbkStrip* s = &b->strip[i];
        PanelStrip* o = &out[n];
        wchar_t w[EMUSBK_STRIP_NAME_CCH + 1];
        if (!s->in_use) continue;
        memcpy(w, (const void*)s->name, sizeof(s->name));
        w[EMUSBK_STRIP_NAME_CCH] = 0;
        memset(o, 0, sizeof(*o));
        o->index     = i;
        EmuWideToUtf8(w, o->name, sizeof(o->name));
        o->gain_cdb  = s->gain_cdb;
        o->pan       = s->pan;
        o->mute      = s->mute;
        o->solo      = s->solo;
        o->mix       = ClampMix(s->mix, 1);
        o->mono      = s->mono;
        o->mono_src  = s->mono_src;
        o->streaming = s->streaming;
        o->peak_l    = TakePeak(&s->peak_l);
        o->peak_r    = TakePeak(&s->peak_r);
        // Read AND clear, as the Windows strips do (MixerMeterTick): the hub
        // latches a clip until the panel takes it, and the panel holds the
        // band 2.5 s from the last one. Only read, the latch stayed set and
        // every 50 ms tick restarted the hold - lit for ever.
        o->clip_l    = InterlockedExchange(&s->clip_l, 0) != 0;
        o->clip_r    = InterlockedExchange(&s->clip_r, 0) != 0;
        n++;
    }
    return n;
}

int PanelMixSelected(void) {
    EmusbkStripBlock* b = Block();
    return b ? ClampMix(b->master_sel, 0) : 0;
}

int PanelMixMaster(PanelMaster* o) {
    EmusbkStripBlock* b = Block();
    EmusbkMasterMix* m;
    if (!b || !o) return 0;
    memset(o, 0, sizeof(*o));
    o->mix = ClampMix(b->master_sel, 0);
    m = &b->master[o->mix];
    o->gain_cdb = m->gain_cdb;
    o->pan      = m->pan;
    o->mute     = m->mute;
    o->dim      = m->dim;
    o->mono     = m->mono;
    o->mono_src = m->mono_src;
    o->peak_l   = TakePeak(&m->peak_l);
    o->peak_r   = TakePeak(&m->peak_r);
    o->clip_l   = InterlockedExchange(&m->clip_l, 0) != 0;   // read and clear (as above)
    o->clip_r   = InterlockedExchange(&m->clip_r, 0) != 0;
    return 1;
}

// ---- persistence: the Windows panel's keys ------------------------------------

// Mix 1 keeps the unsuffixed names the single master always used; the hub
// reads the same scheme back (HubMixValueName).
static void MixValueName(wchar_t* out, size_t cch, const wchar_t* base, int mix) {
    if (mix <= 0) wcsncpy_s(out, cch, base, _TRUNCATE);
    else          swprintf(out, cch, L"%ls%d", base, mix);
}

static void CommitMaster(EmusbkStripBlock* b) {
    const int mx = ClampMix(b->master_sel, 0);
    const EmusbkMasterMix* m = &b->master[mx];
    wchar_t vn[64];
    if (!EmuSettingsEnsureKey(EMU_SETTINGS_USER, EMUSBK_REG_MIXER_W)) return;
    // While dimmed, the level the fader RETURNS to: a dim saved would bring
    // the mix back 20 dB down after a restart with nothing saying why.
    MixValueName(vn, 64, L"MasterGainCentiDb", mx);
    EmuSettingsSetDword(EMU_SETTINGS_USER, EMUSBK_REG_MIXER_W, vn, (DWORD)(m->dim ? m->dim_prev_cdb : m->gain_cdb));
    MixValueName(vn, 64, L"MasterPan", mx);
    EmuSettingsSetDword(EMU_SETTINGS_USER, EMUSBK_REG_MIXER_W, vn, (DWORD)m->pan);
    MixValueName(vn, 64, L"MasterMute", mx);
    EmuSettingsSetDword(EMU_SETTINGS_USER, EMUSBK_REG_MIXER_W, vn, (DWORD)m->mute);
    MixValueName(vn, 64, L"MasterMono", mx);
    EmuSettingsSetDword(EMU_SETTINGS_USER, EMUSBK_REG_MIXER_W, vn, (DWORD)m->mono);
    MixValueName(vn, 64, L"MasterMonoSrc", mx);
    EmuSettingsSetDword(EMU_SETTINGS_USER, EMUSBK_REG_MIXER_W, vn, (DWORD)m->mono_src);
    EmuSettingsSetDword(EMU_SETTINGS_USER, EMUSBK_REG_MIXER_W, L"MasterSel", (DWORD)mx);
    // Dim is not persisted: a momentary monitoring action, not a setting.
}

static void CommitStrip(const EmusbkStrip* s) {
    wchar_t name[EMUSBK_STRIP_NAME_CCH + 1], key[240];
    memcpy(name, (const void*)s->name, sizeof(s->name));
    name[EMUSBK_STRIP_NAME_CCH] = 0;
    if (!name[0]) return;
    swprintf(key, 240, EMUSBK_REG_MIXER_W L"\\Strips\\%ls", name);
#define SAVE(field, v) EmuSettingsSetDword(EMU_SETTINGS_USER, key, field, (DWORD)(v))
    SAVE(L"GainCentiDb", s->gain_cdb);
    SAVE(L"Pan",         s->pan);
    SAVE(L"Mute",        s->mute);
    SAVE(L"Solo",        s->solo);
    SAVE(L"Mix",         s->mix);
    SAVE(L"Mono",        s->mono);
    SAVE(L"MonoSrc",     s->mono_src);
#undef SAVE
}

static LONG Clamp(int v, int lo, int hi) { return (LONG)(v < lo ? lo : v > hi ? hi : v); }

void PanelMixSelect(int mix) {
    EmusbkStripBlock* b = Block();
    if (!b) return;
    InterlockedExchange(&b->master_sel, Clamp(mix, 0, EMUSBK_MIX_COUNT - 1));
    CommitMaster(b);
}

void PanelMixSet(int index, int field, int v, int persist) {
    EmusbkStripBlock* b = Block();
    if (!b) return;
    if (index < 0) {
        EmusbkMasterMix* m = &b->master[ClampMix(b->master_sel, 0)];
        switch (field) {
        case PANEL_F_GAIN:
            // Moving the fader ends a dim: the level is the user's again.
            InterlockedExchange(&m->dim, 0);
            InterlockedExchange(&m->gain_cdb, Clamp(v, EMUSBK_STRIP_GAIN_MIN, EMUSBK_STRIP_GAIN_MAX));
            break;
        case PANEL_F_PAN:      InterlockedExchange(&m->pan, Clamp(v, EMUSBK_STRIP_PAN_MIN, EMUSBK_STRIP_PAN_MAX)); break;
        case PANEL_F_MUTE:     InterlockedExchange(&m->mute, v ? 1 : 0); break;
        case PANEL_F_MONO:     InterlockedExchange(&m->mono, v ? 1 : 0); break;
        case PANEL_F_MONO_SRC: InterlockedExchange(&m->mono_src, Clamp(v, 0, 2)); break;
        case PANEL_F_DIM:
            // Dim MOVES THE FADER to the dim level and remembers where it was
            // (the Windows panel's MixerToggleDim).
            if (v && !m->dim) {
                InterlockedExchange(&m->dim_prev_cdb, m->gain_cdb);
                InterlockedExchange(&m->gain_cdb, EMUSBK_MASTER_DIM_CDB);
                InterlockedExchange(&m->dim, 1);
            } else if (!v && m->dim) {
                InterlockedExchange(&m->gain_cdb, m->dim_prev_cdb);
                InterlockedExchange(&m->dim, 0);
            }
            break;
        default: return;
        }
        if (persist) CommitMaster(b);
        return;
    }
    if (index >= EMUSBK_STRIPS_MAX || !b->strip[index].in_use) return;
    {
        EmusbkStrip* s = &b->strip[index];
        switch (field) {
        case PANEL_F_GAIN:     InterlockedExchange(&s->gain_cdb, Clamp(v, EMUSBK_STRIP_GAIN_MIN, EMUSBK_STRIP_GAIN_MAX)); break;
        case PANEL_F_PAN:      InterlockedExchange(&s->pan, Clamp(v, EMUSBK_STRIP_PAN_MIN, EMUSBK_STRIP_PAN_MAX)); break;
        case PANEL_F_MUTE:     InterlockedExchange(&s->mute, v ? 1 : 0); break;
        case PANEL_F_SOLO:     InterlockedExchange(&s->solo, v ? 1 : 0); break;
        case PANEL_F_MIX:      InterlockedExchange(&s->mix, Clamp(v, 0, EMUSBK_MIX_ALL)); break;
        case PANEL_F_MONO:     InterlockedExchange(&s->mono, v ? 1 : 0); break;
        case PANEL_F_MONO_SRC: InterlockedExchange(&s->mono_src, Clamp(v, 0, 2)); break;
        default: return;
        }
        if (persist) CommitStrip(s);
    }
}

void PanelMixClearClips(void) {
    EmusbkStripBlock* b = Block();
    int i;
    if (!b) return;
    for (i = 0; i < EMUSBK_STRIPS_MAX; i++) {
        InterlockedExchange(&b->strip[i].clip_l, 0);
        InterlockedExchange(&b->strip[i].clip_r, 0);
    }
    for (i = 0; i < EMUSBK_MIX_COUNT; i++) {
        InterlockedExchange(&b->master[i].clip_l, 0);
        InterlockedExchange(&b->master[i].clip_r, 0);
    }
}

// ---- the shared look and feel ---------------------------------------------------

void PanelMeterStep(PanelMeter* m, int peak_cdb) {
    EmuMeterState s;
    if (!m) return;
    s.display_db = m->display_db; s.hold_db = m->hold_db; s.hold_ticks = m->hold_ticks;
    EmuMeterStep(&s, EmuPeakToDb(peak_cdb));
    m->display_db = s.display_db; m->hold_db = s.hold_db; m->hold_ticks = s.hold_ticks;
}

double   PanelMeterFrac(double db)   { return EmuMeterFrac(db); }
double   PanelFaderPos(int cdb)      { return EmuFaderPosFromDb((long)cdb); }
int      PanelFaderCdb(double pos)   { return (int)EmuFaderDbFromPos(pos); }
unsigned PanelMixColor(int mix)      { return EmuMixColorRgb(mix); }

void PanelPanLabel(int pan, char* out, int cap) {
    wchar_t w[16];
    EmuPanLabelW((long)pan, w, 16);
    EmuWideToUtf8(w, out, (size_t)cap);
}

static int MixerDword(const wchar_t* v, int dflt) {
    DWORD d = 0;
    return EmuSettingsGetDword(EMU_SETTINGS_USER, EMUSBK_REG_MIXER_W, v, &d) ? (int)d : dflt;
}

int  PanelCushion(int input)                 { return MixerDword(input ? L"InCushionFrames" : L"OutCushionFrames", 0); }
void PanelSetCushion(int input, int frames) {
    EmuModel* m = PanelModel();
    MixerWriteDword(input ? L"InCushionFrames" : L"OutCushionFrames", (DWORD)(frames < 0 ? 0 : frames));
    if (m->hub_api.nudge) m->hub_api.nudge();
}
int  PanelShowMixOnly(void)                  { return MixerDword(L"ShowMixOnly", 0) != 0; }
void PanelSetShowMixOnly(int on)             { MixerWriteDword(L"ShowMixOnly", on ? 1 : 0); }
int  PanelBusRateFollowed(void) {
    wchar_t from[80];
    return MixerRateFollowed(PanelModel(), from, 80) != 0;
}

// =====================================================================
// The recorder
// =====================================================================

int PanelRecGet(PanelRec* o) {
    EmuModel* m = PanelModel();
    EmusbkHubRecStatus st;
    if (!o) return 0;
    memset(o, 0, sizeof(*o));
    memset(&st, 0, sizeof(st));
    st.struct_size = sizeof(st);
    if (!m->hub_api.rec_status || m->hub_api.rec_status(&st) != 0) return 0;
    o->state      = st.state;
    o->format     = st.format;
    o->rate       = st.rate;
    o->next_index = st.next_index;
    o->frames     = (long long)st.frames;
    o->dropped    = (long long)st.dropped;
    EmuWideToUtf8(st.path, o->path, sizeof(o->path));
    return 1;
}

int PanelRecArm(const char* base_path, int format) {
    EmuModel* m = PanelModel();
    wchar_t w[1024];
    if (!m->hub_api.rec_arm) return -1;
    EmuUtf8ToWide(base_path ? base_path : "", w, 1024);
    return m->hub_api.rec_arm(w, format ? EMUSBK_HUB_REC_FLOAT32 : EMUSBK_HUB_REC_PCM24);
}

int  PanelRecStart(void)        { EmuModel* m = PanelModel(); return m->hub_api.rec_start ? m->hub_api.rec_start() : -1; }
void PanelRecPause(int paused)  { EmuModel* m = PanelModel(); if (m->hub_api.rec_pause) m->hub_api.rec_pause(paused); }
void PanelRecStop(void)         { EmuModel* m = PanelModel(); if (m->hub_api.rec_stop) m->hub_api.rec_stop(); }
void PanelRecUnarm(void)        { EmuModel* m = PanelModel(); if (m->hub_api.rec_unarm) m->hub_api.rec_unarm(); }

// =====================================================================
// Presets
// =====================================================================

#define PRESET_EXT ".emuset"

void PanelPresetFolder(char* out, int cap) {
    const char* home = getenv("HOME");
    const struct passwd* pw = (home && home[0]) ? NULL : getpwuid(getuid());
    char base[900];
    snprintf(base, sizeof(base), "%s/Library/Application Support/emusbk", pw ? pw->pw_dir : home);
    mkdir(base, 0755);
    snprintf(out, (size_t)cap, "%s/Presets", base);
    mkdir(out, 0755);
}

// A preset's NAME is what the user typed; its FILE is that without what a
// path cannot hold (the Windows panel's PresetSanitise, for the Mac's one
// forbidden character and its leading dot).
static int PresetPath(const char* name, char* out, size_t cap) {
    char dir[1024], safe[160];
    size_t i, o = 0;
    for (i = 0; name && name[i] && o + 1 < sizeof(safe); i++) {
        const unsigned char c = (unsigned char)name[i];
        if (c < 32 || c == '/' || c == ':') continue;
        safe[o++] = (char)c;
    }
    while (o > 0 && (safe[o - 1] == ' ' || safe[o - 1] == '.')) o--;
    safe[o] = 0;
    if (!safe[0] || safe[0] == '.') return 0;
    PanelPresetFolder(dir, sizeof(dir));
    snprintf(out, cap, "%s/%s%s", dir, safe, PRESET_EXT);
    return 1;
}

static int CmpStr(const void* a, const void* b) { return strcasecmp(*(char* const*)a, *(char* const*)b); }

int PanelPresetList(char* out, int cap) {
    char dir[1024], *names[256];
    int n = 0, i, len = 0;
    DIR* d;
    struct dirent* e;
    if (cap <= 0) return 0;
    out[0] = 0;
    PanelPresetFolder(dir, sizeof(dir));
    if (!(d = opendir(dir))) return 0;
    while ((e = readdir(d)) && n < 256) {
        const size_t l = strlen(e->d_name), x = strlen(PRESET_EXT);
        if (l <= x || strcmp(e->d_name + l - x, PRESET_EXT) != 0 || e->d_name[0] == '.') continue;
        names[n] = strndup(e->d_name, l - x);
        if (names[n]) n++;
    }
    closedir(d);
    qsort(names, (size_t)n, sizeof(names[0]), CmpStr);
    for (i = 0; i < n; i++) {
        len += snprintf(out + len, (size_t)(cap > len ? cap - len : 0), "%s%s", i ? "\n" : "", names[i]);
        free(names[i]);
        if (len >= cap) { out[cap - 1] = 0; break; }
    }
    return n;
}

int PanelPresetSave(const char* name) {
    char path[1200];
    wchar_t wn[160], wp[1200];
    if (!PresetPath(name, path, sizeof(path))) return 0;
    EmuUtf8ToWide(name, wn, 160);
    EmuUtf8ToWide(path, wp, 1200);
    return PresetSaveFile(PanelModel(), wn, wp) != 0;
}

// The loader's questions and reports, to the app (UTF-8 in, a click back).
static int  (*g_confirm)(const char*, int);
static void (*g_notify)(const char*, int);

static void UiNotify(void* ctx, const wchar_t* text, int warning) {
    char t[2048];
    (void)ctx;
    EmuWideToUtf8(text ? text : L"", t, sizeof(t));
    if (g_notify) g_notify(t, warning);
}

static int UiConfirm(void* ctx, const wchar_t* text, int destructive) {
    char t[2048];
    (void)ctx;
    EmuWideToUtf8(text ? text : L"", t, sizeof(t));
    return g_confirm ? g_confirm(t, destructive) : 0;
}

// The loader resolves routes against the model after this, so the model it
// was given must be fresh (model/emusbk_model.h, EmuPresetUi).
static void UiRackChanged(void* ctx, int endpoints, int devices) {
    EmuModel* m = PanelModel();
    (void)ctx;
    if (endpoints || devices) VirtualsEnumerate(m);
    if (devices) DevicesEnumerate(m);
    RoutingLoadAll(m);
}

static void UiApplied(void* ctx) {
    EmuModel* m = PanelModel();
    (void)ctx;
    if (m->hub_api.nudge) m->hub_api.nudge();
}

int PanelPresetLoad(const char* name, int (*confirm)(const char*, int), void (*notify)(const char*, int)) {
    char path[1200];
    wchar_t wn[160], wp[1200];
    EmuPresetUi ui;
    int ok;
    if (!PresetPath(name, path, sizeof(path))) return 0;
    EmuUtf8ToWide(name, wn, 160);
    EmuUtf8ToWide(path, wp, 1200);
    memset(&ui, 0, sizeof(ui));
    ui.notify       = UiNotify;
    ui.confirm      = UiConfirm;
    ui.apply_slots  = PresetApplySlotsDirect;      // the Mac writes its slot store directly
    ui.rack_changed = UiRackChanged;
    ui.applied      = UiApplied;
    g_confirm = confirm;
    g_notify  = notify;
    ok = PresetLoadFile(PanelModel(), wn, wp, &ui) != 0;
    g_confirm = NULL;
    g_notify  = NULL;
    return ok;
}

int PanelPresetDelete(const char* name) {
    char path[1200];
    if (!PresetPath(name, path, sizeof(path))) return 0;
    return unlink(path) == 0;
}
