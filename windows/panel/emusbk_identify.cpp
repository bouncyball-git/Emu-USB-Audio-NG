// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_identify.cpp — Identify: a box says its own name.
//
// "Identify" on the panel's device menu, for telling apart two boxes that
// look alike. The box speaks its full name and its number - "Eh-mu
// oh-four-oh-four U.S.B. 2" (the number every list and every DAW uses for it,
// engine/emusbk_devname.h) - out of its outputs 1/2, in an English voice.
//
// Runs in the hub service's process, on a worker thread of its own (the
// panel runs no hub audio; only the latency measurement streams there, as
// an ASIO host):
//
//   1. Windows' own speech synthesis (SAPI) renders the name into memory,
//      mono at 48 kHz, normalised to -10.5 dBFS peak - with an English
//      voice when one is installed, the machine's default otherwise. No
//      file is involved.
//   2. If the hub is already playing to the box - the mixer's only sink,
//      one of several, or an aggregate's member - the voice is mixed into
//      that stream (HubClipPost, hub/emusbk_hub_dest.cpp). Whatever is
//      playing keeps playing; the voice goes over it.
//   3. Otherwise the box is opened through the engine, the way the hub
//      opens a destination - its rate, its poll and URB depth, its channel
//      mode - the voice played and the box closed. It used to be opened
//      through the DLL's ASIO driver class, as a DAW does; the service
//      does not link that class (docs/hub-move-plan.md, step 2). A box
//      another program holds refuses the open, and the caller is told so
//      rather than the program interrupted.
//
// The export returns once the voice is playing (or has been refused); the
// playing finishes on the worker.

#include "../../hub/emusbk_hub_internal.h"  // HubClip*, the hub's open rules, its claim
#include "emusbk_hubd_ipc.h"                // EMUSBK_IDENTIFY_*
#include "../../engine/emusbk_engine.h"
#include "../../engine/emusbk_engine_settings.h"   // the box's poll and URB depth
#include "../../engine/emusbk_sink_layout.h"       // its channel mode
#include "../../engine/emusbk_devname.h"    // what the box is called
#include "../../engine/emusbk_box_hold.h"   // rule A, and a box being flashed
#include "../../hub/emusbk_aggregate_cfg.h" // a member opens with its aggregate's settings

#include <sapi.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

namespace {

const int    kVoiceRate = 48000;
const double kVoicePeak = 0.3;       // -10.5 dBFS: heard over music, not a blast
const long   kLeadMs    = 150;       // silence before the voice on a fresh open

SRWLOCK       g_lock     = SRWLOCK_INIT;   // start / shutdown / the thread handle
HANDLE        g_thread   = NULL;
HANDLE        g_verdict_evt = NULL;        // set when g_verdict is known
volatile LONG g_verdict  = EMUSBK_IDENTIFY_FAILED;
volatile LONG g_cancel   = 0;
wchar_t       g_inst[128];

void Verdict(LONG v) {
    InterlockedExchange(&g_verdict, v);
    if (g_verdict_evt) SetEvent(g_verdict_evt);
}

// What is said: the box's FULL name, as one phrase with no pause in it -
// "Eh-mu oh-four-oh-four U.S.B. 2", "Eh-mu Tracker Pre 1" (owner's choice,
// 2026-10-17, from 48 kHz samples of this voice). Written "Eh-mu": "Emu"
// and "E-mu" are read as the bird. The model's digits are words joined by
// hyphens, a zero as "oh", the way the boxes are said aloud - spaced
// digits or a comma each cost a pause.
void SpokenText(unsigned pid, int number, wchar_t* out, size_t cch) {
    static const wchar_t* const kDigit[10] = {
        L"oh", L"one", L"two", L"three", L"four",
        L"five", L"six", L"seven", L"eight", L"nine",
    };
    const char* fam = EmuFamilyNameForPid(pid);
    if (!fam) fam = "USB audio";
    wchar_t said[96] = L"";
    for (size_t i = 0; fam[i]; i++) {
        const char c = fam[i];
        wchar_t piece[8];
        // "U.S.B.", the letters with stops: the owner's pick over "USB"
        // and "U-S-B" from the same 48 kHz samples.
        if (strncmp(fam + i, "USB", 3) == 0) {
            wcsncat_s(said, _countof(said), L"U.S.B.", _TRUNCATE);
            i += 2;
            continue;
        }
        if (c >= '0' && c <= '9') {
            // A hyphen joins a digit to the digit before it.
            const int joined = (i > 0 && fam[i - 1] >= '0' && fam[i - 1] <= '9');
            _snwprintf_s(piece, _countof(piece), _TRUNCATE, L"%s%s",
                         joined ? L"-" : L"", kDigit[c - '0']);
        } else {
            piece[0] = (wchar_t)(unsigned char)c;
            piece[1] = L'\0';
        }
        wcsncat_s(said, _countof(said), piece, _TRUNCATE);
    }
    _snwprintf_s(out, cch, _TRUNCATE, L"Eh-mu %s %d", said, number > 0 ? number : 1);
}

#ifndef SPCAT_VOICES
#define SPCAT_VOICES L"HKEY_LOCAL_MACHINE\\SOFTWARE\\Microsoft\\Speech\\Voices"
#endif

// An ENGLISH voice, whatever the machine's default is: the name is
// English, and a voice for another language reads it with that language's
// numbers. US English first, then the other English LCIDs. NULL when the
// machine has none - the default voice is used then.
ISpObjectToken* EnglishVoice() {
    static const wchar_t* const kLangs[] = {
        L"Language=409", L"Language=809", L"Language=c09", L"Language=1009",
        L"Language=1409", L"Language=1809", L"Language=4009",
    };
    ISpObjectTokenCategory* cat = NULL;
    if (FAILED(CoCreateInstance(CLSID_SpObjectTokenCategory, NULL, CLSCTX_ALL,
                                IID_ISpObjectTokenCategory, (void**)&cat))) return NULL;
    ISpObjectToken* found = NULL;
    if (SUCCEEDED(cat->SetId(SPCAT_VOICES, FALSE))) {
        for (size_t i = 0; !found && i < _countof(kLangs); i++) {
            IEnumSpObjectTokens* e = NULL;
            if (FAILED(cat->EnumTokens(kLangs[i], NULL, &e)) || !e) continue;
            ISpObjectToken* t = NULL;
            ULONG got = 0;
            if (e->Next(1, &t, &got) == S_OK && got == 1) found = t;
            e->Release();
        }
    }
    cat->Release();
    return found;
}

// The voice, mono float at kVoiceRate, normalised to kVoicePeak. 1 = done;
// *out is malloc'd.
int Synthesise(const wchar_t* text, float** out, long* n_out) {
    *out = NULL;
    *n_out = 0;
    const HRESULT hc = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    ISpVoice*  voice = NULL;
    ISpStream* sps   = NULL;
    IStream*   mem   = NULL;
    int ok = 0;
    do {
        if (FAILED(CoCreateInstance(CLSID_SpVoice, NULL, CLSCTX_ALL, IID_ISpVoice,
                                    (void**)&voice))) break;
        {
            ISpObjectToken* en = EnglishVoice();
            if (en) {
                voice->SetVoice(en);   // a failure leaves the default voice
                en->Release();
            }
        }
        if (FAILED(CreateStreamOnHGlobal(NULL, TRUE, &mem))) break;
        if (FAILED(CoCreateInstance(CLSID_SpStream, NULL, CLSCTX_ALL, IID_ISpStream,
                                    (void**)&sps))) break;
        WAVEFORMATEX wfx;
        memset(&wfx, 0, sizeof(wfx));
        wfx.wFormatTag      = WAVE_FORMAT_PCM;
        wfx.nChannels       = 1;
        wfx.nSamplesPerSec  = kVoiceRate;
        wfx.wBitsPerSample  = 16;
        wfx.nBlockAlign     = 2;
        wfx.nAvgBytesPerSec = kVoiceRate * 2;
        if (FAILED(sps->SetBaseStream(mem, SPDFID_WaveFormatEx, &wfx))) break;
        if (FAILED(voice->SetOutput(sps, TRUE))) break;
        if (FAILED(voice->Speak(text, SPF_DEFAULT, NULL))) break;

        STATSTG st;
        memset(&st, 0, sizeof(st));
        if (FAILED(mem->Stat(&st, STATFLAG_NONAME))) break;
        const long n = (long)(st.cbSize.QuadPart / 2);
        if (n <= 0) break;
        HGLOBAL hg = NULL;
        if (FAILED(GetHGlobalFromStream(mem, &hg)) || !hg) break;
        const short* s = (const short*)GlobalLock(hg);
        if (!s) break;
        int peak = 0;
        for (long i = 0; i < n; i++) {
            const int a = s[i] < 0 ? -(int)s[i] : (int)s[i];
            if (a > peak) peak = a;
        }
        float* f = (float*)malloc((size_t)n * sizeof(float));
        if (f && peak > 0) {
            const double g = kVoicePeak / (double)peak;
            for (long i = 0; i < n; i++) f[i] = (float)((double)s[i] * g);
            *out = f;
            *n_out = n;
            ok = 1;
        } else {
            free(f);
        }
        GlobalUnlock(hg);
    } while (0);
    if (voice) voice->Release();
    if (sps)   sps->Release();
    if (mem)   mem->Release();
    if (SUCCEEDED(hc)) CoUninitialize();
    return ok;
}

// ---------------------------------------------------------------------
// The box's own open, when the hub is not playing to it. One Identify runs
// at a time: the stream's state is global, handed to the engine as its
// user pointer.
// ---------------------------------------------------------------------
struct Play {
    const LONG*   pcm;              // interleaved stereo int32, lead silence included
    long          frames;
    unsigned int  ch;               // channels the stream opened with: 2 or 4
    volatile LONG pos;              // frames played; the engine's thread alone writes it
    volatile LONG stop;
};
Play g_p;

// One packet: the voice on outputs 1/2, everything else silent. Engine thread.
int PacketCb(void* user, unsigned char* buf, unsigned long bytes, unsigned int frames) {
    Play* p = (Play*)user;
    if (InterlockedCompareExchange(&p->stop, 0, 0)) return 1;
    // By the frame the stream OPENED with (HubDestPacketCb): a 4-channel
    // stream has 12-byte frames, and stereo frames written into it would
    // misalign every one of them.
    const unsigned int fb = p->ch * 3u;
    if ((unsigned long)frames * fb > bytes) frames = (unsigned int)(bytes / fb);
    memset(buf, 0, (size_t)frames * fb);
    long pos = p->pos;
    for (unsigned int f = 0; f < frames && pos < p->frames; f++, pos++) {
        EmuPack24Stereo(buf + (size_t)f * fb, (int)p->pcm[(size_t)pos * 2],
                        (int)p->pcm[(size_t)pos * 2 + 1]);
    }
    InterlockedExchange(&p->pos, pos);
    return 0;
}

EMU_THREAD_PROC(PlayWorker) {
    EngineRun((EmusbkEngine*)arg, EMUSBK_ENGINE_RUN_FOREVER);
    return 0;
}

// The rate to open at, by the ASIO driver's rule (its constructor): the
// stored setting - the source's rate when the box is on External and
// locked (HubDeviceOpenRate) - unless a session is LIVE on the box, a hub
// capture say, whose rate the box is running and must keep: one crystal
// for both directions.
int OpenRate(const EmuSharedState* blk) {
    int rate = HubDeviceOpenRate(g_inst);
    if (!HubValidRate(rate)) rate = 48000;            // the driver's default
    if (blk) {
        const LONG live = EmuReadRate(InterlockedCompareExchange((volatile LONG*)&blk->sample_rate, 0, 0));
        const int  session =
            InterlockedCompareExchange((volatile LONG*)&blk->streaming, 0, 0) ||
            InterlockedCompareExchange((volatile LONG*)&blk->buffers_created, 0, 0) ||
            InterlockedCompareExchange((volatile LONG*)&blk->owner_pid, 0, 0);
        if (session && HubValidRate((int)live)) rate = (int)live;
    }
    return rate;
}

// A PLAY WHOSE ENGINE THREAD NEVER EXITED (audit 2 A5). That thread may
// still call PacketCb, which reads through g_p - so from then on no play
// may touch g_p (it would play the next clip, and the clip would be freed
// under it), and none starts until the service restarts.
static volatile LONG g_play_stuck;

// Open the box, play the voice, close it. Sets the verdict as soon as the
// stream is running (or refused).
void PlayByOpening(const EmusbkDeviceInfo* dev, const float* voice, long n_voice) {
    if (InterlockedCompareExchange(&g_play_stuck, 0, 0)) {
        Verdict(EMUSBK_IDENTIFY_FAILED);
        return;
    }
    const unsigned int hash = EmuFnv1aHashW(g_inst);
    // RULE A (CLAUDE2.md): a host has the box's own entry open - even
    // idle, between its streams - so the box is the host's. Opening it
    // here would take it from under the host's next start().
    if (EmuBoxHeldByHostHash(hash)) {
        Verdict(EMUSBK_IDENTIFY_IN_USE);
        return;
    }
    // Nothing opens a box whose firmware is being updated - the ASIO
    // driver refused it there too.
    if (EmuBoxFwBusyHash(hash)) {
        Verdict(EMUSBK_IDENTIFY_IN_USE);
        return;
    }
    wchar_t hw_key[32];
    EmuHwKeyW(hash, hw_key, _countof(hw_key));

    // The box's device block, for its live rate and for the claim.
    EmuShm map;
    EmuSharedState* blk = NULL;
    {
        char map_name[80];
        snprintf(map_name, sizeof(map_name), EMUSBK_DEVICE_STATE_MAP_FMT_A, hash);
        if (EmuShmCreate(&map, map_name, sizeof(EmuSharedState), NULL)) {
            blk = (EmuSharedState*)EmuShmMap(&map, sizeof(EmuSharedState), 1);
            if (!blk) EmuShmClose(&map);
        }
    }
    const int rate = OpenRate(blk);

    long n_body = 0;
    LONG* body = HubClipConvert(voice, n_voice, kVoiceRate, rate, &n_body);
    LONG* pcm = NULL;
    if (body) {
        // A lead of silence: the first periods of a fresh open land
        // wherever the box's start puts them.
        const long lead = (long)((long long)rate * kLeadMs / 1000);
        pcm = (LONG*)calloc((size_t)(lead + n_body) * 2, sizeof(LONG));
        if (pcm) {
            memcpy(pcm + (size_t)lead * 2, body, (size_t)n_body * 2 * sizeof(LONG));
            memset(&g_p, 0, sizeof(g_p));
            g_p.pcm    = pcm;
            g_p.frames = lead + n_body;
        }
        free(body);
    }
    if (!pcm) {
        Verdict(EMUSBK_IDENTIFY_FAILED);
        if (blk) EmuShmClose(&map);
        return;
    }

    // Opened as the hub opens a destination (HubDestCreateIn): the box's
    // poll and URB depth - its aggregate's for a member - its channel mode,
    // and the 1 ms alt where the contract's duplex rule wants it.
    wchar_t owner[80];
    EmuEngineSettings es;
    EmuEngineSettingsFor(EmuAggregateOwnerOf(hw_key, owner, _countof(owner)) ? owner : NULL,
                         g_inst, &es);
    EmusbkEngineCfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.iface = 1;
    const int want_ch    = EmuDeviceOutChannelsStored(g_inst);
    const int prefer_1ms = EmuPlaybackPrefer1ms(dev->pid, rate, want_ch,
                                                es.poll_us == EMU_POLL_US_1,
                                                HubCaptureWantedForHwKey(hw_key));
    cfg.expect_channels = HubPickAlt(prefer_1ms, rate, want_ch, &cfg.alt, &cfg.rate_id);
    cfg.pkt_offset_adj = -1;
    cfg.urbs_in_flight = es.urbs;
    EmusbkEngine* eng = EngineOpenByPath(&cfg, dev->interface_path, PacketCb, &g_p);
    if (!eng) {
        // Another program holds its playback side.
        Verdict(EMUSBK_IDENTIFY_IN_USE);
        free(pcm);
        if (blk) EmuShmClose(&map);
        return;
    }
    {
        EmusbkEngineInfo ei;
        memset(&ei, 0, sizeof(ei));
        EngineGetInfo(eng, &ei);
        g_p.ch = (ei.channels == 4) ? 4u : 2u;      // before the first packet
    }
    // Through the hub's refcount, as its own streams claim: the service
    // holds the box while the voice plays, and the Devices tab says so.
    if (blk) HubDevClaimAdd(hash, blk, rate);

    EmuThread t;
    memset(&t, 0, sizeof(t));
    if (!EmuThreadStart(&t, PlayWorker, eng)) {
        EngineClose(eng);
        if (blk) {
            HubDevClaimRelease(hash, blk);
            EmuShmClose(&map);
        }
        free(pcm);
        Verdict(EMUSBK_IDENTIFY_FAILED);
        return;
    }
    Verdict(EMUSBK_IDENTIFY_OPENED);

    // Until it has all been played, plus the URBs in flight and a margin
    // for the last of it to leave the box. Bounded by the clip's own length.
    const ULONGLONG t0 = GetTickCount64();
    const ULONGLONG limit = (ULONGLONG)(g_p.frames * 1000LL / rate) + 3000u;
    while (InterlockedCompareExchange(&g_p.pos, 0, 0) < g_p.frames && !g_cancel &&
           EmuThreadJoin(&t, 0) == 0 && GetTickCount64() - t0 < limit) {
        Sleep(20);
    }
    if (!g_cancel) Sleep((DWORD)(es.urbs + 50));

    InterlockedExchange(&g_p.stop, 1);
    EngineRequestStop(eng);
    if (!EmuThreadJoin(&t, 3000)) {
        // Still inside EngineRun, reading g_p and the clip: leaked with the
        // engine and the claim - never freed under it, never terminated -
        // and no later play starts (g_play_stuck).
        InterlockedExchange(&g_play_stuck, 1);
        return;
    }
    EmuThreadClose(&t);
    EngineClose(eng);
    if (blk) {
        HubDevClaimRelease(hash, blk);
        EmuShmClose(&map);
    }
    free(pcm);
}

DWORD WINAPI Worker(LPVOID) {
    // The box, by identity: its model and its number.
    EmusbkDeviceInfo devs[EMUSBK_MAX_DEVICES];
    int n = (int)(sizeof(devs) / sizeof(devs[0]));
    if (EngineEnumerateDevices(devs, &n) != 0) n = 0;
    int idx = -1;
    for (int i = 0; i < n; i++) {
        if (_wcsicmp(devs[i].instance_id, g_inst) == 0) { idx = i; break; }
    }
    if (idx < 0) { Verdict(EMUSBK_IDENTIFY_FAILED); return 0; }

    wchar_t text[64];
    SpokenText(devs[idx].pid, EmuDeviceNumber(devs, n, idx), text, _countof(text));
    float* voice = NULL;
    long   n_voice = 0;
    if (!Synthesise(text, &voice, &n_voice)) {
        Verdict(EMUSBK_IDENTIFY_NO_VOICE);
        return 0;
    }

    // 2. Into the stream the hub plays to the box, if it plays one.
    wchar_t hw_key[32];
    EmuHwKeyW(EmuFnv1aHashW(g_inst), hw_key, _countof(hw_key));
    int st = HubClipPost(hw_key, voice, n_voice, kVoiceRate);
    if (st == 0) {
        const ULONGLONG t0 = GetTickCount64();
        do {
            Sleep(20);
            st = HubClipState();
        } while (st == HUB_CLIP_PENDING && !g_cancel && GetTickCount64() - t0 < 3000u);
    } else if (st == -1) {
        Verdict(EMUSBK_IDENTIFY_ALREADY);
        free(voice);
        return 0;
    } else if (st != HUB_CLIP_NOT_HELD) {
        Verdict(EMUSBK_IDENTIFY_FAILED);
        free(voice);
        return 0;
    }

    if (st == HUB_CLIP_PLAYING) {
        Verdict(EMUSBK_IDENTIFY_IN_STREAM);
        // Held until the hub has played it, so a second Identify meanwhile
        // is told "already speaking" rather than queued behind this one.
        const ULONGLONG t0 = GetTickCount64();
        const ULONGLONG limit = (ULONGLONG)(n_voice * 1000LL / kVoiceRate) + 3000u;
        while (HubClipState() == HUB_CLIP_PLAYING && !g_cancel &&
               GetTickCount64() - t0 < limit) {
            Sleep(50);
        }
    } else if (st == HUB_CLIP_NOT_HELD) {
        // 3. The hub plays nothing to it: open it ourselves.
        PlayByOpening(&devs[idx], voice, n_voice);
    } else {
        Verdict(EMUSBK_IDENTIFY_FAILED);
    }
    free(voice);
    return 0;
}

int ThreadRunning() {
    return g_thread && WaitForSingleObject(g_thread, 0) == WAIT_TIMEOUT;
}

} // namespace

// ---------------------------------------------------------------------
// Entry points, called by the hub service's command thread (emusbk_hubd.c).
// ---------------------------------------------------------------------

// Have the box with this instance id say its name. Returns once the voice
// is playing or has been refused: one of EMUSBK_IDENTIFY_*.
extern "C" int __cdecl EmusbkIdentify(const wchar_t* instance_id) {
    if (!instance_id || !instance_id[0]) return EMUSBK_IDENTIFY_BAD;
    AcquireSRWLockExclusive(&g_lock);
    if (ThreadRunning()) {
        ReleaseSRWLockExclusive(&g_lock);
        return EMUSBK_IDENTIFY_ALREADY;
    }
    if (g_thread) { CloseHandle(g_thread); g_thread = NULL; }
    if (!g_verdict_evt) g_verdict_evt = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!g_verdict_evt) {
        ReleaseSRWLockExclusive(&g_lock);
        return EMUSBK_IDENTIFY_FAILED;
    }
    ResetEvent(g_verdict_evt);
    InterlockedExchange(&g_verdict, EMUSBK_IDENTIFY_FAILED);
    InterlockedExchange(&g_cancel, 0);
    wcsncpy_s(g_inst, _countof(g_inst), instance_id, _TRUNCATE);
    g_thread = CreateThread(NULL, 0, Worker, NULL, 0, NULL);
    const HANDLE evt = g_verdict_evt;
    const int started = g_thread != NULL;
    ReleaseSRWLockExclusive(&g_lock);
    if (!started) return EMUSBK_IDENTIFY_FAILED;
    // Synthesis, the hub's next pass and an open together are well under a
    // second; the bound is for a speech engine that hangs.
    if (WaitForSingleObject(evt, 10000) != WAIT_OBJECT_0) return EMUSBK_IDENTIFY_FAILED;
    return (int)InterlockedCompareExchange(&g_verdict, 0, 0);
}

// For the service's shutdown: stop, and wait up to `ms` for the worker.
// 0 = it has ended (or never ran), 1 = it did not end in time - the handle
// is kept, never terminated.
extern "C" int __cdecl EmusbkIdentifyShutdown(unsigned int ms) {
    InterlockedExchange(&g_cancel, 1);
    AcquireSRWLockExclusive(&g_lock);
    int rc = 0;
    if (g_thread) {
        if (WaitForSingleObject(g_thread, ms) == WAIT_OBJECT_0) {
            CloseHandle(g_thread);
            g_thread = NULL;
        } else {
            rc = 1;
        }
    }
    ReleaseSRWLockExclusive(&g_lock);
    return rc;
}
