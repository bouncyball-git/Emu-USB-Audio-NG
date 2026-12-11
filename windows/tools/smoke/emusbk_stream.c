// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_stream.c
//
// CLI test app for the emusbk streaming engine. Generates a sine tone for
// playback or counts received bytes for recording. All the iso/URB plumbing
// lives in emusbk_engine; this file is just argument parsing + a per-packet
// audio callback.
//
// Build: windows/tools/smoke/build.ps1, or linux/meson.build (stream_test).
// Run:   emusbk_stream.exe --help
//
// Portable C over the engine: the OS comes through emusbk_os.h (which
// emusbk_engine.h brings), so the same file is the Linux and Mac
// streaming test.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "../../../engine/emusbk_engine.h"

// =====================================================================
// Sine generator (user state passed to engine callback)
// =====================================================================

typedef struct {
    double  phase;          // running phase, preserved across callback calls
    double  freq_hz;        // tone frequency
    double  amp_pct;        // 0..1 of full scale
    UINT    rate_hz;        // device sample rate
    UINT    bytes_per_frame;// channels * 3
    UINT    channels;
    int     silence;        // 1 = fill zeros instead of sine
} SineCtx;

static int SineCallback(void* user, unsigned char* buf, unsigned long bytes, unsigned int frames) {
    SineCtx* s = (SineCtx*)user;
    if (s->silence) {
        memset(buf, 0, bytes);
        return 0;
    }
    const double dPhase = 2.0 * 3.14159265358979 * s->freq_hz / (double)s->rate_hz;
    for (UINT i = 0; i < frames; i++) {
        double v = sin(s->phase) * s->amp_pct;
        INT32 v24 = (INT32)(v * 8388607.0);
        UCHAR* fp = buf + (ULONG)i * s->bytes_per_frame;
        for (UINT c = 0; c < s->channels; c++) {
            fp[c*3 + 0] = (UCHAR)(v24      & 0xFF);
            fp[c*3 + 1] = (UCHAR)((v24>>8) & 0xFF);
            fp[c*3 + 2] = (UCHAR)((v24>>16)& 0xFF);
        }
        s->phase += dPhase;
        if (s->phase > 2.0 * 3.14159265358979) s->phase -= 2.0 * 3.14159265358979;
    }
    return 0;
}

// Recording callback: count frames, optionally append received audio to a
// WAV file so the user can open the capture in a DAW.
typedef struct {
    unsigned long long total_frames;
    int                printed_first;
    UINT               bytes_per_frame;
    UINT               channels;
    UINT               rate_hz;
    FILE*              wav_fp;          // NULL = no file output
    long long          wav_data_bytes;  // running count of audio bytes written
} RecordCtx;

// Write a WAV "RIFF/WAVE/fmt"+"data" header for 24-bit packed little-endian
// PCM. data_bytes can be 0 at file open time — we patch the size fields
// when the recording finishes.
static void WavWriteHeader(FILE* fp, UINT rate_hz, UINT channels, long long data_bytes) {
    UINT block_align = channels * 3;        // packed 24-bit
    UINT byte_rate   = rate_hz * block_align;
    long long riff_size = 36 + data_bytes;  // total file size minus 8

    fseek(fp, 0, SEEK_SET);
    fwrite("RIFF", 1, 4, fp);
    UINT u32 = (UINT)riff_size; fwrite(&u32, 4, 1, fp);
    fwrite("WAVE", 1, 4, fp);
    fwrite("fmt ", 1, 4, fp);
    u32 = 16;            fwrite(&u32, 4, 1, fp);   // fmt chunk size
    USHORT u16;
    u16 = 1;             fwrite(&u16, 2, 1, fp);   // PCM = 1
    u16 = (USHORT)channels; fwrite(&u16, 2, 1, fp);
    fwrite(&rate_hz, 4, 1, fp);
    fwrite(&byte_rate, 4, 1, fp);
    u16 = (USHORT)block_align; fwrite(&u16, 2, 1, fp);
    u16 = 24;            fwrite(&u16, 2, 1, fp);   // bits per sample
    fwrite("data", 1, 4, fp);
    u32 = (UINT)data_bytes; fwrite(&u32, 4, 1, fp);
}

static int RecordCallback(void* user, unsigned char* buf, unsigned long bytes, unsigned int frames) {
    RecordCtx* r = (RecordCtx*)user;
    r->total_frames += frames;
    if (!r->printed_first && bytes >= 12) {
        printf("first IN packet: %u bytes / %u frames; first 12 B:", (unsigned)bytes, frames);
        for (int b = 0; b < 12; b++) printf(" %02X", buf[b]);
        printf("\n");
        r->printed_first = 1;
    }
    if (r->wav_fp) {
        // Packet bytes are already device-native packed 24-bit LE with
        // channels interleaved — exactly the WAV PCM 24-bit layout.
        ULONG to_write = (ULONG)frames * r->bytes_per_frame;
        if (to_write > bytes) to_write = bytes;
        // A WAV's sizes are 32-bit: past 4 GB its header would lie, so
        // the file stops there (the counts and the stream go on).
        if (r->wav_data_bytes + (long long)to_write > 0xFFFFFFFFLL - 36)
            to_write = 0;
        size_t wrote = to_write ? fwrite(buf, 1, to_write, r->wav_fp) : 0;
        r->wav_data_bytes += (long long)wrote;
    }
    return 0;
}

// =====================================================================
// CLI parsing
// =====================================================================

static void PrintUsage(const char* exe) {
    fprintf(stderr,
        "Usage: %s [options]\n"
        "\n"
        "  --seconds=N       Test duration in seconds (default 3)\n"
        "  --alt=N           Audio streaming alt setting (default 1)\n"
        "                      iface 1 stereo 1ms:    1=44.1k  3=48k    5=88.2k  7=96k\n"
        "                      iface 1 stereo 0.5ms:  2=44.1k  4=48k    6=88.2k  8=96k\n"
        "                                             9=176.4k 10=192k\n"
        "                      iface 1 4-channel 1ms: 11=44.1k 13=48k\n"
        "                      iface 1 4-channel 0.5ms: 12=44.1k 14=48k 15=88.2k 16=96k\n"
        "                      iface 2 record (--record): 1-10 stereo (mirrors iface 1 stereo)\n"
        "                                                 11-16 4-channel (mirrors iface 1 4-ch;\n"
        "                                                 0404 S/PDIF in on channels 3-4)\n"
        "  --record          Record from EP 0x82 IN on iface 2 instead of playback\n"
        "  --output=PATH     (record mode) Append captured audio to a 24-bit WAV file\n"
        "  --pkt-offset=N    Bytes to skip at start of each IN packet before audio\n"
        "                      (default auto: 4 for HS-3 IN, 0 otherwise; 0204 quirk)\n"
        "  --instance=SUB    Open a SPECIFIC emusbk-bound device. SUB is matched\n"
        "                      case-insensitively as a substring against the joined\n"
        "                      string '<PID>:<FAMILY>:<INSTANCE>'. So:\n"
        "                        --instance=3F04        matches by PID (0404)\n"
        "                        --instance=Tracker     matches by family name\n"
        "                        --instance=9dcb64      matches by port path chunk\n"
        "                      Default: open the first device Windows returns.\n"
        "  --rate-id=N       EMU rate-set ID to send before streaming (default -1 = skip)\n"
        "                      0=44.1k 1=48k 2=88.2k 3=96k 4=176.4k 5=192k\n"
        "  --tone=HZ         Sine tone frequency in Hz (default 1000)\n"
        "  --amp=PCT         Amplitude as fraction of full scale, 0..1 (default 0.25)\n"
        "  --packets=N       Iso packets per URB (default: 1 for HS-4, 2 for HS-3)\n"
        "  --silence         Fill iso packets with zeros instead of sine (diagnostic)\n"
        "  --no-sync         Disable feedback-driven synced_next_packet_size\n"
        "  --uniform-urb     Compute packet size once per URB, not per packet (diagnostic)\n"
        "  -h, --help        Show this help\n"
        "\n"
        "Examples (playback, iface 1):\n"
        "  %s --alt=7 --rate-id=3                  # 96 kHz stereo, ALSA-style HS-4\n"
        "  %s --alt=8 --rate-id=3                  # 96 kHz stereo, Creative-style HS-3\n"
        "  %s --alt=10 --rate-id=5                 # 192 kHz stereo (HS-3 only)\n"
        "  %s --alt=11 --rate-id=0                 # 44.1 kHz 4-channel HS-4\n"
        "  %s --alt=16 --rate-id=3                 # 96 kHz 4-channel HS-3\n"
        "\n"
        "Examples (record, iface 2):\n"
        "  %s --record --alt=1 --rate-id=0         # 44.1 kHz stereo capture, HS-4\n"
        "  %s --record --alt=8 --rate-id=3         # 96 kHz stereo capture, HS-3\n"
        "  %s --record --alt=4 --rate-id=1 --seconds=30 --output=cap.wav  # 30s 48k WAV\n"
        "  %s --record --alt=13 --rate-id=1        # 48 kHz 4-channel capture\n"
        "                                          #   (0404 S/PDIF in arrives on ch 3-4)\n"
        "\n"
        "Multi-device selection:\n"
        "  %s --instance=3F04 --alt=7 --rate-id=3  # 96 kHz on the 0404 specifically\n"
        "  %s --instance=3F0A --alt=1 --rate-id=0  # 44.1 kHz on the Tracker Pre\n"
        "\n"
        "Diagnostics:\n"
        "  %s --alt=1 --silence --seconds=10       # 10s silence to validate iso path\n",
        exe, exe, exe, exe, exe, exe, exe, exe, exe, exe, exe, exe, exe);
}

// Bare-flag matcher: returns 1 if arg matches "--key" exactly (no value).
static int ParseFlag(const char* arg, const char* key) {
    return strcmp(arg, key) == 0;
}

// Value-flag matcher: accepts BOTH "--key=value" and "--key value" forms.
// On the latter, consumes argv[*i + 1] and advances *i. Returns 1 on success.
static int ParseVal(const char* arg, const char* key,
                    int* i, int argc, char** argv,
                    const char** out_value) {
    size_t klen = strlen(key);
    if (strncmp(arg, key, klen) != 0) return 0;
    if (arg[klen] == '=') { *out_value = arg + klen + 1; return 1; }
    if (arg[klen] == '\0') {
        if (*i + 1 >= argc) {
            fprintf(stderr, "%s requires a value\n", key);
            return 0;
        }
        *out_value = argv[++(*i)];
        return 1;
    }
    return 0;
}

// =====================================================================
// main
// =====================================================================

int main(int argc, char** argv) {
    int     seconds     = 3;
    int     alt         = 1;
    int     rate_id     = -1;
    int     iface       = 1;
    int     packets_per_urb = 0;
    int     silence     = 0;
    int     no_sync     = 0;
    int     uniform_urb = 0;
    int     pkt_offset_adj = -1;   // -1 = engine auto (4 for HS-3 IN, 0 otherwise)
    double  tone_hz     = 1000.0;
    double  amp_pct     = 0.25;
    const char* output  = NULL;            // --output=path.wav (record mode only)
    const char* instance_filter = NULL;    // --instance=<sub>: pick specific device
    const char* exe = (argc > 0) ? argv[0] : "emusbk_stream.exe";

    for (int i = 1; i < argc; i++) {
        const char* a = argv[i];
        const char* v = NULL;

        if (strcmp(a, "-h") == 0 || strcmp(a, "--help") == 0 || strcmp(a, "/?") == 0) {
            PrintUsage(exe); return 0;
        }
        // Value flags (accept both --key=v and --key v)
        if (ParseVal(a, "--seconds",    &i, argc, argv, &v)) { seconds = atoi(v); continue; }
        if (ParseVal(a, "--alt",        &i, argc, argv, &v)) { alt = atoi(v); continue; }
        if (ParseVal(a, "--rate-id",    &i, argc, argv, &v)) { rate_id = atoi(v); continue; }
        if (ParseVal(a, "--tone",       &i, argc, argv, &v)) { tone_hz = atof(v); continue; }
        if (ParseVal(a, "--amp",        &i, argc, argv, &v)) { amp_pct = atof(v); continue; }
        if (ParseVal(a, "--packets",    &i, argc, argv, &v)) { packets_per_urb = atoi(v); continue; }
        if (ParseVal(a, "--output",     &i, argc, argv, &v)) { output = v; continue; }
        if (ParseVal(a, "--pkt-offset", &i, argc, argv, &v)) { pkt_offset_adj = atoi(v); continue; }
        if (ParseVal(a, "--instance",   &i, argc, argv, &v)) { instance_filter = v; continue; }
        // Boolean flags
        if (ParseFlag(a, "--silence"))     { silence = 1; continue; }
        if (ParseFlag(a, "--no-sync"))     { no_sync = 1; continue; }
        if (ParseFlag(a, "--uniform-urb")) { uniform_urb = 1; continue; }
        if (ParseFlag(a, "--record"))      { iface = 2; continue; }

        fprintf(stderr, "Unknown or malformed argument: %s\n\n", a);
        PrintUsage(exe);
        return 2;
    }

    if (seconds <= 0)  { fprintf(stderr, "--seconds must be > 0\n"); return 2; }
    if (tone_hz <= 0)  { fprintf(stderr, "--tone must be > 0\n"); return 2; }
    if (amp_pct <= 0 || amp_pct > 1) { fprintf(stderr, "--amp must be in (0..1]\n"); return 2; }

    // Build engine config + open. The engine validates iface/alt and sets up
    // SetAlt + rate-set + URB pool internally.
    EmusbkEngineCfg cfg = {0};
    cfg.iface           = (unsigned char)iface;
    cfg.alt             = (unsigned char)alt;
    cfg.rate_id         = rate_id;
    cfg.packets_per_urb = packets_per_urb;
    cfg.no_sync         = no_sync;
    cfg.uniform_urb     = uniform_urb;
    cfg.pkt_offset_adj  = pkt_offset_adj;

    SineCtx   sine = {0};
    RecordCtx rec  = {0};
    EmusbkPacketCb cb = NULL;
    void*          cb_user = NULL;

    if (iface == 2) {
        // Recording — pass a counting callback.
        cb_user = &rec;
        cb = RecordCallback;
    } else {
        // Playback — sine generator.
        sine.freq_hz = tone_hz;
        sine.amp_pct = amp_pct;
        sine.silence = silence;
        cb_user = &sine;
        cb = SineCallback;
    }

    // Pick which physical device to open.
    //   --instance=<sub> => enumerate, case-insensitively substring-match
    //                       against instance_id, open that one's interface_path
    //   (no --instance)  => legacy EngineOpen() — first device Windows lists
    EmusbkEngine* eng = NULL;
    if (instance_filter) {
        // ASCII -> wide for wcsstr() match against instance_id
        wchar_t wfilter[128];
        size_t fl = strlen(instance_filter);
        if (fl >= _countof(wfilter)) fl = _countof(wfilter) - 1;
        for (size_t i = 0; i < fl; i++) {
            char c = instance_filter[i];
            if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
            wfilter[i] = (wchar_t)(unsigned char)c;
        }
        wfilter[fl] = L'\0';

        EmusbkDeviceInfo devs[16];
        int n = (int)_countof(devs);
        if (EngineEnumerateDevices(devs, &n) != 0) {
            fprintf(stderr, "EngineEnumerateDevices failed\n");
            return 1;
        }
        if (n == 0) {
            fprintf(stderr, "no emusbk-bound devices found\n");
            return 1;
        }

        int chosen = -1;
        for (int i = 0; i < n; i++) {
            // Build a single uppercase haystack from "<PID>:<family>:<instance>"
            // so the user can match by any of the three. Family name is char,
            // promote to wide on the fly.
            wchar_t hay[256];
            int hp = 0;
            hp += swprintf(hay + hp, _countof(hay) - hp, L"%04X:", devs[i].pid);
            for (size_t k = 0; devs[i].family_name[k] && hp < (int)_countof(hay) - 1; k++) {
                wchar_t c = (wchar_t)(unsigned char)devs[i].family_name[k];
                if (c >= L'a' && c <= L'z') c = (wchar_t)(c - L'a' + L'A');
                hay[hp++] = c;
            }
            if (hp < (int)_countof(hay) - 1) hay[hp++] = L':';
            for (size_t k = 0; devs[i].instance_id[k] && hp < (int)_countof(hay) - 1; k++) {
                wchar_t c = devs[i].instance_id[k];
                if (c >= L'a' && c <= L'z') c = (wchar_t)(c - L'a' + L'A');
                hay[hp++] = c;
            }
            hay[hp] = L'\0';
            if (wcsstr(hay, wfilter)) { chosen = i; break; }
        }

        if (chosen < 0) {
            fprintf(stderr, "no emusbk device matching --instance=%s\n", instance_filter);
            fprintf(stderr, "found %d device(s):\n", n);
            for (int i = 0; i < n; i++) {
                fprintf(stderr, "  [%d] pid=%04X family=%s instance=%ls\n",
                        i, devs[i].pid, devs[i].family_name, devs[i].instance_id);
            }
            return 1;
        }
        fprintf(stderr, "[%d/%d] opening pid=%04X family=%s instance=%ls\n",
                chosen + 1, n, devs[chosen].pid, devs[chosen].family_name,
                devs[chosen].instance_id);
        eng = EngineOpenByPath(&cfg, devs[chosen].interface_path, cb, cb_user);
    } else {
        eng = EngineOpen(&cfg, cb, cb_user);
    }
    if (!eng) {
        fprintf(stderr, "Engine open failed (see error above)\n");
        return 1;
    }

    EmusbkEngineInfo info;
    EngineGetInfo(eng, &info);

    // Wire the rate/channels back into the sine context (now that the engine
    // has resolved them from the alt cfg).
    sine.rate_hz         = info.rate_hz;
    sine.channels        = info.channels;
    sine.bytes_per_frame = info.bytes_per_frame;
    rec.bytes_per_frame  = info.bytes_per_frame;
    rec.channels         = info.channels;
    rec.rate_hz          = info.rate_hz;

    // If --output=path was given in record mode, open the WAV file and
    // pre-write a header (with size=0 — patched at end of capture).
    if (info.is_in && output) {
        if (fopen_s(&rec.wav_fp, output, "wb") != 0 || !rec.wav_fp) {
            fprintf(stderr, "could not open WAV output '%s'\n", output);
            EngineClose(eng);
            return 1;
        }
        WavWriteHeader(rec.wav_fp, info.rate_hz, info.channels, 0);
        printf("recording to: %s (24-bit %uch %u Hz)\n", output, info.channels, info.rate_hz);
    } else if (!info.is_in && output) {
        fprintf(stderr, "warning: --output ignored in playback mode\n");
    }

    printf("emusbk_stream: iface=%d alt=%d rate=%u Hz channels=%u packets/URB=%d%s\n",
           info.iface, info.alt, info.rate_hz, info.channels, info.packets_per_urb,
           silence ? " [SILENCE]" : "");
    printf("  pps=%u rem=%u packsize=[%u,%u] max_urb_bytes=%u\n",
           info.pps, info.sample_rem, info.packsize_lo, info.packsize_hi,
           info.max_urb_bytes);
    if (!info.is_in && !silence) {
        printf("  tone: %.1f Hz, amplitude %.3f of full scale\n", tone_hz, amp_pct);
    }

    int rc = EngineRun(eng, (double)seconds);

    EmusbkEngineStats st;
    EngineGetStats(eng, &st);

    printf("\n--- Stream summary ---\n");
    printf("elapsed       : %.3f s\n", st.elapsed_s);
    printf("total URBs    : %u\n", st.data_urbs_completed);
    printf("URBs/sec      : %.1f\n", st.data_urbs_completed / st.elapsed_s);
    printf("bytes total   : %llu\n", st.data_bytes_total);
    printf("bytes/sec     : %.0f (expect ~%.0f for %uch 24-bit %u Hz)\n",
           (double)st.data_bytes_total / st.elapsed_s,
           (double)info.rate_hz * info.bytes_per_frame,
           info.channels, info.rate_hz);
    printf("errors        : %u (+%u before the first clean URB: start transient)\n",
           st.data_urbs_errored, st.data_urbs_start_errored);
    if (!info.is_in) {
        printf("FB URBs done  : %u (errors=%u)\n", st.fb_urbs_completed, st.fb_urbs_errored);
        printf("FB samples    : seen=%u invalid=%u last_raw=0x%08X\n",
               st.fb_packets_seen, st.fb_packets_invalid, st.fb_last_raw);
        printf("freq state    : freqn=%u freqm=%u (delta=%+d) freqshift=%d\n",
               st.freqn, st.freqm,
               (int)st.freqm - (int)st.freqn, st.freqshift);
    } else {
        printf("frames recv'd : %llu\n", rec.total_frames);
        printf("IN hdr words  : zero=%u (startup form) bad=%u resynced=%u\n",
               st.in_hdr_zero, st.in_hdr_bad, st.in_hdr_resync);
        if (rec.wav_fp) {
            // Patch the header with the final data size and close.
            WavWriteHeader(rec.wav_fp, rec.rate_hz, rec.channels, rec.wav_data_bytes);
            fclose(rec.wav_fp);
            rec.wav_fp = NULL;
            printf("WAV bytes     : %lld\n", rec.wav_data_bytes);
        }
    }

    EngineClose(eng);
    return rc > 0 ? 1 : 0;
}
