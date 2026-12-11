// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// netsend.c - a test client for the Netplay (the Vaux plan).
//
// Plays the Vaux's part with no hub behind it: connects, lists the
// Player's endpoints, runs the jumbo probe, opens a stream each way and
// sends a tone (or a ramp) as RTP while it receives the Player's input,
// printing both directions' status once a second.
//
//   netsend HOST[:PORT] --list
//   netsend HOST[:PORT] [--endpoint N] [--capture N] [--no-output] [--wav FILE]
//                       [--rate HZ] [--l16] [--seconds S] [--ppm X]
//                       [--latency MS] [--ramp] [--level DB] [--no-jumbo]
//
// --endpoint   the OUTPUT the list printed as [N] (default: the Player's default)
// --capture    the INPUT [N] to receive (protocol 2): its audio comes back over
//              the same UDP socket, the tool saying "here" once a second
// --no-output  receive only
// --wav        write what --capture received to FILE (L24 -> 24-bit, L16 -> 16)
// --ppm        run the sender's clock X ppm fast (negative: slow), so the
//              Player's servo has a known drift to find. Its reported ppm
//              should settle near -X plus the two machines' own offset.
// --ramp       a 20 Hz sawtooth at 0.9 full scale instead of a quiet sine,
//              the shape a tear shows up in.
// --level      the signal's peak in dBFS (sine -12, ramp -0.9 by default);
//              -60 for a test on speakers someone may be sitting at.
// --no-jumbo   skip the probe and use standard frames.
// --proto      the protocol version to offer (default the newest): 1 checks
//              that an older client still gets only shared outputs.
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <windows.h>
#include <mmsystem.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../../net/emusbk_netctl.h"
#include "../../../net/emusbk_rtp.h"

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

static EmuNetU8 g_buf[EMUNET_CTL_MAX_PAYLOAD];

static void Usage(void) {
    fprintf(stderr,
        "usage: netsend HOST[:PORT] --list\n"
        "       netsend HOST[:PORT] [--endpoint N] [--capture N] [--no-output] [--wav FILE]\n"
        "                           [--rate HZ] [--l16] [--seconds S] [--ppm X]\n"
        "                           [--latency MS] [--ramp] [--level DB] [--no-jumbo]\n"
        "                           [--proto 1|2]\n");
}

// Wait for one record of `want`, skipping others (an ERROR is printed and
// fails). 1 = got it into g_buf, 0 = timeout or failure.
static int Expect(EmuSock s, int want, unsigned timeout_ms, int* len) {
    DWORD t0 = GetTickCount();
    for (;;) {
        int type = 0;
        int r = EmuNetCtlRecv(s, 100, &type, g_buf, (int)sizeof(g_buf), len);
        if (r < 0) { printf("the Netplay closed the session\n"); return 0; }
        if (r == 1) {
            if (type == want) return 1;
            if (type == EMUNET_MSG_ERROR) {
                EmuNetR rd;
                EmuNetError e;
                EmuNetRInit(&rd, g_buf, *len);
                EmuNetDecError(&rd, &e);
                printf("Netplay error %u: %s\n", e.code, e.message);
                return 0;
            }
        }
        if (GetTickCount() - t0 > timeout_ms) { printf("no answer from the Netplay\n"); return 0; }
    }
}

static const char* ApiName(unsigned api) {
    switch (api) {
    case EMUNET_API_WASAPI:    return "Windows audio";
    case EMUNET_API_ASIO:      return "ASIO";
    case EMUNET_API_WAVEOUT:   return "waveOut";
    case EMUNET_API_PIPEWIRE:  return "PipeWire";
    case EMUNET_API_COREAUDIO: return "Core Audio";
    case EMUNET_API_VAUX:      return "listening Vaux";
    default:                   return "?";
    }
}

static const char* ModeName(unsigned mode) {
    switch (mode) {
    case EMUNET_MODE_SHARED:    return "shared";
    case EMUNET_MODE_EXCLUSIVE: return "exclusive";
    case EMUNET_MODE_DRIVER:    return "driver";
    default:                    return "?";
    }
}

static const char* FmtName(unsigned f) {
    switch (f) {
    case EMUNET_FMT_S16:    return "s16";
    case EMUNET_FMT_S24:    return "s24";
    case EMUNET_FMT_S24_32: return "s24/32";
    case EMUNET_FMT_S32:    return "s32";
    case EMUNET_FMT_F32:    return "f32";
    default:                return "?";
    }
}

static const char* StateName(unsigned st) {
    switch (st) {
    case EMUNET_ST_IDLE:      return "idle";
    case EMUNET_ST_BUFFERING: return "buffering";
    case EMUNET_ST_PLAYING:   return "playing";
    case EMUNET_ST_UNHEARD:   return "received, nothing listens there";
    default:                  return "?";
    }
}

// The jumbo probe: one datagram at the jumbo size with don't-fragment
// set, three tries, answered over TCP. Returns the audio bytes per
// packet to use.
static unsigned Probe(EmuSock ctl, EmuSock udp, EmuNetU32 ip, EmuNetU16 port, EmuNetU32 token) {
    static EmuNetU8 pkt[EMUNET_UDP_MAX];
    int tries;
    memset(pkt, 0, sizeof(pkt));
    for (tries = 0; tries < 3; tries++) {
        EmuNetU32 id = 0x7000u + (EmuNetU32)tries;
        int n, len = 0;
        EmuRtpWriteHeader(pkt, EMUNET_PT_PROBE, 0, 0, 0, token);
        pkt[12] = (EmuNetU8)(id >> 24); pkt[13] = (EmuNetU8)(id >> 16);
        pkt[14] = (EmuNetU8)(id >> 8);  pkt[15] = (EmuNetU8)id;
        n = EmuUdpSendTo(udp, ip, port, pkt, (int)sizeof(pkt));
        if (n != (int)sizeof(pkt)) {
            printf("probe: a %d-byte datagram cannot leave this machine (local MTU) - standard frames\n",
                   (int)sizeof(pkt));
            return EMUNET_AUDIO_MAX_STD;
        }
        if (Expect(ctl, EMUNET_MSG_PROBE_ACK, 300, &len)) {
            EmuNetR rd;
            EmuNetU32 got_id;
            unsigned bytes;
            EmuNetRInit(&rd, g_buf, len);
            got_id = EmuNetGetU32(&rd);
            bytes  = EmuNetGetU16(&rd);
            if (got_id == id && bytes == sizeof(pkt)) {
                printf("probe: %u-byte datagram arrived - jumbo frames\n", bytes);
                return EMUNET_AUDIO_MAX_JUMBO;
            }
        }
    }
    printf("probe: no answer to a %d-byte datagram - standard frames\n", (int)sizeof(pkt));
    return EMUNET_AUDIO_MAX_STD;
}

// One OPEN and its answer. 1 = open.
static int OpenStream(EmuSock ctl, unsigned dir, const char* id, unsigned rate, unsigned bytes,
                      unsigned fpp, unsigned latency_ms) {
    EmuNetOpen op;
    EmuNetOpenAck oa;
    EmuNetU8 out[512];
    EmuNetW w;
    EmuNetR rd;
    int len = 0;
    memset(&op, 0, sizeof(op));
    if (id) EmuNetStrCopy(op.id, (int)sizeof(op.id), id);
    op.rate              = rate;
    op.channels          = 2;
    op.bytes_per_sample  = bytes;
    op.frames_per_packet = fpp;
    op.latency_ms        = latency_ms;
    op.direction         = dir;
    EmuNetWInit(&w, out, (int)sizeof(out));
    EmuNetEncOpen(&w, &op);
    EmuNetCtlSend(ctl, EMUNET_MSG_OPEN, &w);
    if (!Expect(ctl, EMUNET_MSG_OPEN_ACK, 5000, &len)) return 0;
    EmuNetRInit(&rd, g_buf, len);
    EmuNetDecOpenAck(&rd, &oa);
    if (oa.result != EMUNET_OK) {
        printf("%s open refused (%u): %s\n", dir == EMUNET_DIR_IN ? "input" : "output",
               oa.result, oa.message);
        return 0;
    }
    printf("%s open: %u Hz L%u, %u frames/packet, device %lu Hz %s %s, latency %lu frames (%.1f ms)\n",
           dir == EMUNET_DIR_IN ? "input " : "output", rate, bytes * 8u, fpp,
           (unsigned long)oa.device_rate, ModeName(oa.mode), FmtName(oa.device_format),
           (unsigned long)oa.latency_frames, (double)oa.latency_frames * 1000.0 / rate);
    return 1;
}

// ---- the received input -----------------------------------------------------

typedef struct {
    EmuRtpSeq   seq;
    unsigned    bytes;
    unsigned long long frames;
    double      peak;                 // 0..1 of full scale
    LARGE_INTEGER t_last;             // the latest packet's arrival
    // The rate is measured from a reference taken once the stream has run
    // a second: the first device buffer arrives as one burst, and counting
    // from it reads the rate high for a long while.
    LARGE_INTEGER t_ref;
    unsigned long long f_ref;
    FILE*       wav;
    unsigned long long wav_frames;
} NsIn;

static void WavHeader(FILE* f, unsigned rate, unsigned bits, unsigned long long frames) {
    const unsigned block = 2u * bits / 8u;
    const unsigned long data = (unsigned long)(frames * block);
    unsigned char h[44];
    #define LE32(o, v) do { h[o] = (unsigned char)(v); h[o+1] = (unsigned char)((v) >> 8); \
                            h[o+2] = (unsigned char)((v) >> 16); h[o+3] = (unsigned char)((v) >> 24); } while (0)
    #define LE16(o, v) do { h[o] = (unsigned char)(v); h[o+1] = (unsigned char)((v) >> 8); } while (0)
    memcpy(h, "RIFF", 4); LE32(4, 36 + data); memcpy(h + 8, "WAVEfmt ", 8);
    LE32(16, 16); LE16(20, 1); LE16(22, 2); LE32(24, rate); LE32(28, rate * block);
    LE16(32, block); LE16(34, bits); memcpy(h + 36, "data", 4); LE32(40, data);
    #undef LE32
    #undef LE16
    fseek(f, 0, SEEK_SET);
    fwrite(h, 1, sizeof(h), f);
    fseek(f, 0, SEEK_END);
}

static void OnInput(NsIn* in, const EmuRtpPacket* p) {
    static EmuNetI32 pcm[EMUNET_AUDIO_MAX_JUMBO];
    const unsigned fb = 2u * in->bytes;
    unsigned frames, i;
    EmuNetU32 fill = 0;
    if (p->payload_bytes <= 0 || (unsigned)p->payload_bytes % fb != 0) return;
    frames = (unsigned)p->payload_bytes / fb;
    if (EmuRtpSeqCheck(&in->seq, p->seq, p->ts, (int)frames, &fill) < 0) return;
    QueryPerformanceCounter(&in->t_last);
    in->frames += frames;
    EmuRtpUnpack(p->payload, (int)(frames * 2u), (int)in->bytes, pcm);
    for (i = 0; i < frames * 2u; i++) {
        double v = fabs((double)pcm[i] / 2147483648.0);
        if (v > in->peak) in->peak = v;
    }
    if (in->wav) {
        // Lost packets as silence of their length, so the file keeps time.
        static const unsigned char zero[8] = { 0 };
        unsigned long long z;
        for (z = 0; z < fill; z++) fwrite(zero, 1, fb, in->wav);
        for (i = 0; i < frames * 2u; i++) {
            const EmuNetI32 s = pcm[i];
            unsigned char b[3];
            if (in->bytes == 3) {
                b[0] = (unsigned char)(s >> 8); b[1] = (unsigned char)(s >> 16); b[2] = (unsigned char)(s >> 24);
                fwrite(b, 1, 3, in->wav);
            } else {
                b[0] = (unsigned char)(s >> 16); b[1] = (unsigned char)(s >> 24);
                fwrite(b, 1, 2, in->wav);
            }
        }
        in->wav_frames += fill + frames;
    }
}

// Every datagram waiting, for up to `wait_ms` for the first.
static void DrainUdp(EmuSock udp, EmuNetU32 player_ip, EmuNetU32 token, NsIn* in, unsigned wait_ms) {
    static EmuNetU8 pkt[EMUNET_UDP_MAX + 64];
    for (;;) {
        EmuNetU32 ip = 0;
        EmuNetU16 port = 0;
        EmuRtpPacket p;
        int n = EmuUdpRecvFrom(udp, pkt, (int)sizeof(pkt), wait_ms, &ip, &port);
        wait_ms = 0;
        if (n <= 0) return;
        if (ip != player_ip || EmuRtpParse(pkt, n, &p) != 0 || p.ssrc != token) continue;
        if (p.pt == EMUNET_PT_L24 || p.pt == EMUNET_PT_L16) OnInput(in, &p);
    }
}

static void SendHere(EmuSock udp, EmuNetU32 ip, EmuNetU16 port, EmuNetU32 token) {
    EmuNetU8 pkt[EMUNET_RTP_HDR_BYTES];
    EmuRtpWriteHeader(pkt, EMUNET_PT_HERE, 0, 0, 0, token);
    EmuUdpSendTo(udp, ip, port, pkt, (int)sizeof(pkt));
}

int main(int argc, char** argv) {
    char host[256];
    char* colon;
    const char* wav_path = NULL;
    EmuNetU16 port = EMUNET_DEFAULT_PORT;
    EmuNetU32 ip;
    EmuSock ctl, udp;
    int list_only = 0, endpoint = -1, capture = -1, no_output = 0, l16 = 0, ramp = 0, jumbo = 1;
    int i, len = 0;
    unsigned rate = 48000, seconds = 30, latency_ms = 0, version = 1, proto = EMUNET_PROTO_VERSION;
    double ppm = 0.0, level_db = 0.0, gain = 0.25;
    int level_set = 0;
    EmuNetHelloAck ack;
    static EmuNetEndpoint eps[64];
    int neps = 0;
    NsIn in;

    memset(&in, 0, sizeof(in));
    if (argc < 2) { Usage(); return 2; }
    EmuNetStrCopy(host, (int)sizeof(host), argv[1]);
    colon = strchr(host, ':');
    if (colon) { *colon = '\0'; port = (EmuNetU16)atoi(colon + 1); }
    for (i = 2; i < argc; i++) {
        if      (!strcmp(argv[i], "--list"))                     list_only = 1;
        else if (!strcmp(argv[i], "--endpoint") && i + 1 < argc) endpoint = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--capture") && i + 1 < argc)  capture = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--no-output"))                no_output = 1;
        else if (!strcmp(argv[i], "--wav") && i + 1 < argc)      wav_path = argv[++i];
        else if (!strcmp(argv[i], "--rate") && i + 1 < argc)     rate = (unsigned)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--l16"))                      l16 = 1;
        else if (!strcmp(argv[i], "--seconds") && i + 1 < argc)  seconds = (unsigned)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--ppm") && i + 1 < argc)      ppm = atof(argv[++i]);
        else if (!strcmp(argv[i], "--latency") && i + 1 < argc)  latency_ms = (unsigned)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--ramp"))                     ramp = 1;
        else if (!strcmp(argv[i], "--level") && i + 1 < argc)    { level_db = atof(argv[++i]); level_set = 1; }
        else if (!strcmp(argv[i], "--no-jumbo"))                 jumbo = 0;
        else if (!strcmp(argv[i], "--proto") && i + 1 < argc)    proto = (unsigned)atoi(argv[++i]);
        else { Usage(); return 2; }
    }
    if (no_output && capture < 0) { printf("--no-output needs --capture\n"); return 2; }
    // The sine at -12 dBFS, the ramp at 0.9 of full scale, unless told.
    if (!level_set) level_db = ramp ? 20.0 * log10(0.9) : -12.0;
    gain = pow(10.0, level_db / 20.0);
    if (gain > 1.0) gain = 1.0;

    // Both divide the pacing and the signal: 0 (or a clock at -100 %)
    // would be a division by zero, and the samples NaN.
    if (rate < 8000 || rate > 768000) { printf("--rate must be 8000..768000\n"); return 2; }
    if (ppm <= -100000.0 || ppm >= 100000.0) { printf("--ppm must be within +-100000\n"); return 2; }

    if (EmuNetInit() != 0 || EmuNetResolve(host, &ip) != 0) {
        printf("cannot resolve %s\n", host);
        return 1;
    }
    ctl = EmuTcpConnect(ip, port, 3000);
    if (ctl == EMUNET_BAD_SOCK) { printf("no Netplay at %s:%u\n", host, (unsigned)port); return 1; }

    // ---- hello -----------------------------------------------------------
    {
        EmuNetU8 out[256];
        EmuNetW w;
        EmuNetHello h;
        EmuNetR rd;
        h.version = proto;
        EmuNetStrCopy(h.name, (int)sizeof(h.name), "netsend");
        EmuNetWInit(&w, out, (int)sizeof(out));
        EmuNetEncHello(&w, &h);
        EmuNetCtlSend(ctl, EMUNET_MSG_HELLO, &w);
        if (!Expect(ctl, EMUNET_MSG_HELLO_ACK, 3000, &len)) return 1;
        EmuNetRInit(&rd, g_buf, len);
        EmuNetDecHelloAck(&rd, &ack);
        // The Player answers with the session's version; a Player that
        // answered higher than asked is taken at our word.
        version = EmuNetSessionVersion(ack.version < proto ? ack.version : proto);
        printf("Netplay \"%s\" on %s, protocol %u\n", ack.name, ack.os, ack.version);
        if (!version) { printf("no protocol version in common\n"); return 1; }
        if (capture >= 0 && version < 2) { printf("the Netplay has no inputs (protocol 1)\n"); return 1; }
    }

    // ---- list ------------------------------------------------------------
    {
        EmuNetR rd;
        int n;
        EmuNetCtlSend(ctl, EMUNET_MSG_LIST_REQ, NULL);
        if (!Expect(ctl, EMUNET_MSG_LIST, 5000, &len)) return 1;
        EmuNetRInit(&rd, g_buf, len);
        n = (int)EmuNetGetU16(&rd);
        for (i = 0; i < n && neps < 64; i++) EmuNetDecEndpoint(&rd, version, &eps[neps++]);
        for (i = 0; i < neps; i++) {
            const EmuNetEndpoint* e = &eps[i];
            unsigned k;
            printf("  [%d] %-3s %-9s %s%s  (%s, %lu Hz, %u ch)\n", i,
                   e->direction == EMUNET_DIR_IN ? "in" : "out", ModeName(e->mode), e->name,
                   (e->flags & EMUNET_EPF_DEFAULT) ? "  *default*" : "",
                   ApiName(e->api), (unsigned long)e->rate, e->channels);
            if (list_only) {
                if (e->flags & EMUNET_EPF_ANY_RATE) {
                    printf("      rates: any (converted)\n");
                } else {
                    printf("      rates:");
                    for (k = 0; k < e->n_rates; k++) printf(" %lu", (unsigned long)e->rates[k]);
                    printf("\n      formats:");
                    for (k = 0; k < 5; k++) if (e->formats & (1u << k)) printf(" %s", FmtName(1u << k));
                    printf("\n");
                }
                // The id is what a Vaux stores (Vaux\<name>\Endpoint).
                printf("      id %s\n", e->id);
            }
        }
    }
    if (list_only) {
        EmuNetCtlSend(ctl, EMUNET_MSG_CLOSE, NULL);
        EmuSockClose(ctl);
        return 0;
    }
    if (endpoint >= neps || (endpoint >= 0 && eps[endpoint].direction != EMUNET_DIR_OUT)) {
        printf("[%d] is not an output\n", endpoint);
        return 1;
    }
    if (capture >= neps || (capture >= 0 && eps[capture].direction != EMUNET_DIR_IN)) {
        printf("[%d] is not an input\n", capture);
        return 1;
    }

    udp = EmuUdpBind(0);
    if (udp == EMUNET_BAD_SOCK) { printf("no UDP socket\n"); return 1; }
    // Every audio datagram goes out with don't-fragment too: a stream
    // that outgrew the path fails visibly instead of being split.
    EmuUdpSetDontFragment(udp, 1);

    {
        unsigned audio_max = jumbo ? Probe(ctl, udp, ip, port, ack.token) : EMUNET_AUDIO_MAX_STD;
        unsigned bytes = l16 ? 2u : 3u;
        unsigned fpp = (unsigned)EmuRtpFramesPerPacket(rate, 2, bytes, audio_max);
        static EmuNetU8 pkt[EMUNET_UDP_MAX];
        static EmuNetI32 pcm[4096 * 2];
        LARGE_INTEGER qf, t0, now;
        HANDLE timer;
        double eff_rate = (double)rate * (1.0 + ppm * 1e-6);
        double phase = 0.0;
        unsigned long long sent_frames = 0, total = (unsigned long long)rate * seconds;
        EmuNetU16 seq = (EmuNetU16)GetTickCount();
        EmuNetU32 ts  = GetTickCount() * 7u;
        DWORD last_status = GetTickCount();
        int first = 1, run = 1;

        if (!no_output &&
            !OpenStream(ctl, EMUNET_DIR_OUT, endpoint >= 0 ? eps[endpoint].id : NULL, rate, bytes,
                        fpp, latency_ms))
            return 1;
        if (capture >= 0) {
            if (!OpenStream(ctl, EMUNET_DIR_IN, eps[capture].id, rate, bytes, fpp, 0)) return 1;
            EmuRtpSeqReset(&in.seq);
            in.bytes = bytes;
            if (wav_path) {
                if (fopen_s(&in.wav, wav_path, "wb") != 0) in.wav = NULL;
                if (!in.wav) { printf("cannot write %s\n", wav_path); return 1; }
                WavHeader(in.wav, rate, bytes * 8u, 0);
            }
            SendHere(udp, ip, port, ack.token);
        }
        if (ppm != 0.0) printf("sender clock offset: %+.1f ppm\n", ppm);

        // Pace on the IDEAL time of each packet: a late wake sends what is
        // due at once and the next deadline stays on the grid.
        timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                       TIMER_ALL_ACCESS);
        if (!timer) { timeBeginPeriod(1); }
        QueryPerformanceFrequency(&qf);
        QueryPerformanceCounter(&t0);

        while (run) {
            double now_s;
            QueryPerformanceCounter(&now);
            now_s = (double)(now.QuadPart - t0.QuadPart) / (double)qf.QuadPart;
            if (now_s >= (double)seconds) break;

            if (!no_output && sent_frames < total && now_s >= (double)sent_frames / eff_rate) {
                // One packet.
                unsigned f;
                int n;
                for (f = 0; f < fpp; f++) {
                    double s;
                    if (ramp) {
                        s = (phase * 2.0 - 1.0) * gain;
                        phase += 20.0 / rate;
                        if (phase >= 1.0) phase -= 1.0;
                    } else {
                        s = sin(phase) * gain;
                        phase += 6.283185307179586 * 440.0 / rate;
                        if (phase > 6.283185307179586) phase -= 6.283185307179586;
                    }
                    pcm[f * 2] = pcm[f * 2 + 1] = (EmuNetI32)(s * 2147483647.0);
                }
                n = EmuRtpWriteHeader(pkt, l16 ? EMUNET_PT_L16 : EMUNET_PT_L24, first, seq, ts, ack.token);
                EmuRtpPack(pcm, (int)(fpp * 2u), (int)bytes, pkt + n);
                n += (int)(fpp * 2u * bytes);
                if (EmuUdpSendTo(udp, ip, port, pkt, n) != n) {
                    printf("send failed (%d bytes)\n", n);
                    break;
                }
                first = 0;
                seq++;
                ts += fpp;
                sent_frames += fpp;
                continue;                                     // the next one may be due too
            }

            // The input, if any, while waiting for the next packet's time.
            if (capture >= 0) {
                DrainUdp(udp, ip, ack.token, &in, no_output ? 5u : 0u);
            } else if (!no_output) {
                double wait_s = (double)sent_frames / eff_rate - now_s;
                if (timer && wait_s > 0.0) {
                    LARGE_INTEGER dl;
                    dl.QuadPart = -(LONGLONG)(wait_s * 1e7);
                    if (dl.QuadPart < 0 && SetWaitableTimer(timer, &dl, 0, NULL, NULL, FALSE))
                        WaitForSingleObject(timer, 100);
                } else if (wait_s > 0.0015) {
                    Sleep(1);
                }
            }

            // Status once a second; it is also the keep-alive, and HERE's.
            if (GetTickCount() - last_status >= 1000) {
                last_status = GetTickCount();
                EmuNetCtlSend(ctl, EMUNET_MSG_STATUS_REQ, NULL);
                if (capture >= 0) SendHere(udp, ip, port, ack.token);
            }
            {
                int type = 0, r = EmuNetCtlRecv(ctl, 0, &type, g_buf, (int)sizeof(g_buf), &len);
                EmuNetR rd;
                if (r < 0) { printf("the Netplay closed the session\n"); break; }
                if (r == 1 && type == EMUNET_MSG_STATUS) {
                    EmuNetStatus st;
                    EmuNetRInit(&rd, g_buf, len);
                    EmuNetDecStatus(&rd, &st);
                    if (!no_output) {
                        printf("%5.0fs  out %-9s pkts %lu  lost %lu  late %lu  under %lu  over %lu  backlog %lu  servo %+ld ppm\n",
                               now_s, StateName(st.state),
                               (unsigned long)st.packets, (unsigned long)st.lost,
                               (unsigned long)st.late, (unsigned long)st.underruns,
                               (unsigned long)st.overruns, (unsigned long)st.backlog_frames,
                               (long)st.servo_ppm);
                    }
                    if (capture >= 0) {
                        double span = 0.0;
                        if (in.f_ref == 0 && in.frames > 0) {
                            in.t_ref = in.t_last;
                            in.f_ref = in.frames;
                        } else if (in.f_ref) {
                            span = (double)(in.t_last.QuadPart - in.t_ref.QuadPart) / (double)qf.QuadPart;
                        }
                        printf("%5.0fs  in  %-9s sent %lu  got %lu  lost %lu  late %lu  glitches %lu  "
                               "%.1f Hz  peak %.1f dBFS\n",
                               now_s, StateName(st.in_state), (unsigned long)st.in_packets,
                               (unsigned long)in.seq.received, (unsigned long)in.seq.lost,
                               (unsigned long)in.seq.late, (unsigned long)st.in_glitches,
                               span > 0.5 ? (double)(in.frames - in.f_ref) / span : 0.0,
                               in.peak > 0.0 ? 20.0 * log10(in.peak) : -999.0);
                    }
                } else if (r == 1 && type == EMUNET_MSG_ERROR) {
                    EmuNetError e;
                    EmuNetRInit(&rd, g_buf, len);
                    EmuNetDecError(&rd, &e);
                    printf("Netplay error %u: %s\n", e.code, e.message);
                }
            }
        }
        if (timer) CloseHandle(timer); else timeEndPeriod(1);
        if (in.wav) {
            WavHeader(in.wav, rate, bytes * 8u, in.wav_frames);
            fclose(in.wav);
            printf("wrote %llu frames to %s\n", in.wav_frames, wav_path);
        }
    }

    EmuNetCtlSend(ctl, EMUNET_MSG_CLOSE, NULL);
    EmuSockClose(udp);
    EmuSockClose(ctl);
    EmuNetShutdown();
    return 0;
}
