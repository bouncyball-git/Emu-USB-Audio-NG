// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_netctl.h — the Vaux's control channel (TCP): record I/O and
// the encoders and decoders of every message, so the Player and the
// sender read one definition of each layout (emusbk_net_proto.h has the
// field lists). Plain C.
#ifndef EMUSBK_NETCTL_H
#define EMUSBK_NETCTL_H

#include "emusbk_net_proto.h"
#include "emusbk_netsys.h"

#ifdef __cplusplus
extern "C" {
#endif

// String fields, as UTF-8 with a terminator. Longer strings on the wire
// are cut at a character boundary.
#define EMUNET_ID_MAX    256
#define EMUNET_NAME_MAX  128

// ---- payload writer / reader -------------------------------------------
// The writer never writes past `cap`; a field that does not fit sets
// `overflow`, and EmuNetCtlSend refuses an overflowed payload. The
// reader returns 0 / "" past the end (a field an older peer did not send).
typedef struct {
    EmuNetU8* p;
    int       cap;
    int       len;
    int       overflow;
} EmuNetW;

typedef struct {
    const EmuNetU8* p;
    int             len;
    int             pos;
} EmuNetR;

void      EmuNetWInit(EmuNetW* w, EmuNetU8* buf, int cap);
void      EmuNetPutU8(EmuNetW* w, unsigned v);
void      EmuNetPutU16(EmuNetW* w, unsigned v);
void      EmuNetPutU32(EmuNetW* w, EmuNetU32 v);
void      EmuNetPutI32(EmuNetW* w, EmuNetI32 v);
void      EmuNetPutStr(EmuNetW* w, const char* utf8);

void      EmuNetRInit(EmuNetR* r, const EmuNetU8* buf, int len);
unsigned  EmuNetGetU8(EmuNetR* r);
unsigned  EmuNetGetU16(EmuNetR* r);
EmuNetU32 EmuNetGetU32(EmuNetR* r);
EmuNetI32 EmuNetGetI32(EmuNetR* r);
void      EmuNetGetStr(EmuNetR* r, char* out, int cap);

// ---- records -----------------------------------------------------------
// Send one record (`payload` NULL = empty). Not thread-safe per socket: a
// caller that sends from two threads holds its own lock. 0 = sent.
int EmuNetCtlSend(EmuSock s, int type, const EmuNetW* payload);

// Receive one record into `buf` (cap at least EMUNET_CTL_MAX_PAYLOAD).
// Waits up to `timeout_ms` for it to begin. 1 = a record (`*type`,
// `*len` set), 0 = nothing arrived, -1 = the session is over: closed,
// failed, or its framing lost (bad magic, oversized length).
int EmuNetCtlRecv(EmuSock s, unsigned timeout_ms, int* type,
                  EmuNetU8* buf, int cap, int* len);

// ---- messages ----------------------------------------------------------
typedef struct {
    unsigned version;
    char     name[EMUNET_NAME_MAX];
} EmuNetHello;

typedef struct {
    unsigned  version;
    char      name[EMUNET_NAME_MAX];
    char      os[EMUNET_NAME_MAX];
    EmuNetU32 token;
} EmuNetHelloAck;

typedef struct {
    char      id[EMUNET_ID_MAX];
    char      name[EMUNET_NAME_MAX];
    unsigned  api;                  // EMUNET_API_*
    unsigned  flags;                // EMUNET_EPF_*
    EmuNetU32 rate;
    unsigned  channels;
    // v2 (a v1 entry reads as an OUT, SHARED endpoint taking any rate -
    // what every v1 Player offered).
    unsigned  direction;            // EMUNET_DIR_*
    unsigned  mode;                 // EMUNET_MODE_*
    unsigned  formats;              // EMUNET_FMT_* mask
    unsigned  n_rates;              // 0 with EMUNET_EPF_ANY_RATE
    EmuNetU32 rates[EMUNET_MAX_RATES];
} EmuNetEndpoint;

typedef struct {
    char      id[EMUNET_ID_MAX];    // "" = the default endpoint
    EmuNetU32 rate;
    unsigned  channels;
    unsigned  bytes_per_sample;     // 3 = L24, 2 = L16
    unsigned  frames_per_packet;
    unsigned  latency_ms;           // 0 = the Player's default
    unsigned  direction;            // v2: EMUNET_DIR_* (0 reads as OUT)
    unsigned  flags;                // EMUNET_OPEN_* (absent reads as 0)
} EmuNetOpen;

typedef struct {
    unsigned  result;               // EMUNET_OK / EMUNET_E_*
    char      message[EMUNET_NAME_MAX];
    EmuNetU32 device_rate;
    EmuNetU32 latency_frames;
    unsigned  direction;            // v2
    unsigned  mode;                 // v2: EMUNET_MODE_*
    unsigned  device_format;        // v2: one EMUNET_FMT_*
    unsigned  flags;                // the EMUNET_OPEN_* honoured (absent reads as 0)
} EmuNetOpenAck;

typedef struct {
    unsigned  state;                // EMUNET_ST_* (the OUT stream)
    EmuNetU32 packets;
    EmuNetU32 lost;
    EmuNetU32 late;
    EmuNetU32 underruns;
    EmuNetU32 overruns;
    EmuNetU32 backlog_frames;
    EmuNetI32 servo_ppm;
    EmuNetU32 latency_frames;
    // v2: the IN stream
    unsigned  in_state;             // EMUNET_ST_*
    EmuNetU32 in_packets;
    EmuNetU32 in_glitches;
    EmuNetU32 in_frames;
} EmuNetStatus;

typedef struct {
    unsigned code;                  // EMUNET_E_*
    char     message[EMUNET_NAME_MAX];
} EmuNetError;

void EmuNetEncHello(EmuNetW* w, const EmuNetHello* m);
void EmuNetDecHello(EmuNetR* r, EmuNetHello* m);
void EmuNetEncHelloAck(EmuNetW* w, const EmuNetHelloAck* m);
void EmuNetDecHelloAck(EmuNetR* r, EmuNetHelloAck* m);
// LIST = a u16 count, then the endpoints, each written / read at the
// SESSION's version (HELLO_ACK's): at 2 each carries its own length.
void EmuNetEncEndpoint(EmuNetW* w, unsigned version, const EmuNetEndpoint* m);
void EmuNetDecEndpoint(EmuNetR* r, unsigned version, EmuNetEndpoint* m);
// The session's version from the two peers' (0 = none in common).
unsigned EmuNetSessionVersion(unsigned peer_version);
void EmuNetEncOpen(EmuNetW* w, const EmuNetOpen* m);
void EmuNetDecOpen(EmuNetR* r, EmuNetOpen* m);
void EmuNetEncOpenAck(EmuNetW* w, const EmuNetOpenAck* m);
void EmuNetDecOpenAck(EmuNetR* r, EmuNetOpenAck* m);
void EmuNetEncStatus(EmuNetW* w, const EmuNetStatus* m);
void EmuNetDecStatus(EmuNetR* r, EmuNetStatus* m);
void EmuNetEncError(EmuNetW* w, const EmuNetError* m);
void EmuNetDecError(EmuNetR* r, EmuNetError* m);

// Copy a string into a fixed field, cut at a UTF-8 character boundary.
void EmuNetStrCopy(char* dst, int cap, const char* src);

#ifdef __cplusplus
}
#endif
#endif /* EMUSBK_NETCTL_H */
