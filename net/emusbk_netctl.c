// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_netctl.c — see emusbk_netctl.h.
#include "emusbk_netctl.h"

#include <string.h>

// ---- strings -------------------------------------------------------------

// The longest prefix of `s` (at most `max` bytes) that ends on a UTF-8
// character boundary.
static int Utf8Cut(const char* s, int n, int max) {
    if (n <= max) return n;
    n = max;
    // Step back over continuation bytes (10xxxxxx) to a lead byte, and
    // drop that lead byte too: its character no longer fits.
    while (n > 0 && (((unsigned char)s[n]) & 0xC0) == 0x80) n--;
    return n;
}

void EmuNetStrCopy(char* dst, int cap, const char* src) {
    int n;
    if (!dst || cap <= 0) return;
    if (!src) { dst[0] = '\0'; return; }
    n = Utf8Cut(src, (int)strlen(src), cap - 1);
    memcpy(dst, src, (size_t)n);
    dst[n] = '\0';
}

// ---- writer ----------------------------------------------------------------

void EmuNetWInit(EmuNetW* w, EmuNetU8* buf, int cap) {
    w->p = buf;
    w->cap = cap;
    w->len = 0;
    w->overflow = 0;
}

static int Room(EmuNetW* w, int n) {
    if (w->overflow || w->len + n > w->cap) { w->overflow = 1; return 0; }
    return 1;
}

void EmuNetPutU8(EmuNetW* w, unsigned v) {
    if (!Room(w, 1)) return;
    w->p[w->len++] = (EmuNetU8)v;
}

void EmuNetPutU16(EmuNetW* w, unsigned v) {
    if (!Room(w, 2)) return;
    w->p[w->len++] = (EmuNetU8)(v >> 8);
    w->p[w->len++] = (EmuNetU8)v;
}

void EmuNetPutU32(EmuNetW* w, EmuNetU32 v) {
    if (!Room(w, 4)) return;
    w->p[w->len++] = (EmuNetU8)(v >> 24);
    w->p[w->len++] = (EmuNetU8)(v >> 16);
    w->p[w->len++] = (EmuNetU8)(v >> 8);
    w->p[w->len++] = (EmuNetU8)v;
}

void EmuNetPutI32(EmuNetW* w, EmuNetI32 v) {
    EmuNetPutU32(w, (EmuNetU32)v);
}

void EmuNetPutStr(EmuNetW* w, const char* utf8) {
    const char* s = utf8 ? utf8 : "";
    int n = Utf8Cut(s, (int)strlen(s), 0xFFFF);
    if (!Room(w, 2 + n)) return;
    EmuNetPutU16(w, (unsigned)n);
    memcpy(w->p + w->len, s, (size_t)n);
    w->len += n;
}

// ---- reader ----------------------------------------------------------------

void EmuNetRInit(EmuNetR* r, const EmuNetU8* buf, int len) {
    r->p = buf;
    r->len = len;
    r->pos = 0;
}

static int Have(EmuNetR* r, int n) {
    if (r->pos + n > r->len) { r->pos = r->len; return 0; }
    return 1;
}

unsigned EmuNetGetU8(EmuNetR* r) {
    if (!Have(r, 1)) return 0;
    return r->p[r->pos++];
}

unsigned EmuNetGetU16(EmuNetR* r) {
    unsigned v;
    if (!Have(r, 2)) return 0;
    v = ((unsigned)r->p[r->pos] << 8) | r->p[r->pos + 1];
    r->pos += 2;
    return v;
}

EmuNetU32 EmuNetGetU32(EmuNetR* r) {
    EmuNetU32 v;
    if (!Have(r, 4)) return 0;
    v = ((EmuNetU32)r->p[r->pos] << 24) | ((EmuNetU32)r->p[r->pos + 1] << 16) |
        ((EmuNetU32)r->p[r->pos + 2] << 8) | (EmuNetU32)r->p[r->pos + 3];
    r->pos += 4;
    return v;
}

EmuNetI32 EmuNetGetI32(EmuNetR* r) {
    return (EmuNetI32)EmuNetGetU32(r);
}

void EmuNetGetStr(EmuNetR* r, char* out, int cap) {
    int n = (int)EmuNetGetU16(r);
    int keep;
    if (cap <= 0) return;
    out[0] = '\0';
    if (n > r->len - r->pos) n = r->len - r->pos;    // a short record
    keep = Utf8Cut((const char*)r->p + r->pos, n, cap - 1);
    memcpy(out, r->p + r->pos, (size_t)keep);
    out[keep] = '\0';
    r->pos += n;
}

// ---- records ---------------------------------------------------------------

int EmuNetCtlSend(EmuSock s, int type, const EmuNetW* payload) {
    EmuNetU8 hdr[EMUNET_CTL_HDR_BYTES];
    EmuNetW h;
    int len = payload ? payload->len : 0;
    if (payload && payload->overflow) return -1;
    if (len > EMUNET_CTL_MAX_PAYLOAD) return -1;
    EmuNetWInit(&h, hdr, (int)sizeof(hdr));
    EmuNetPutU32(&h, EMUNET_CTL_MAGIC);
    EmuNetPutU16(&h, (unsigned)type);
    EmuNetPutU16(&h, 0);
    EmuNetPutU32(&h, (EmuNetU32)len);
    if (EmuSockSendAll(s, hdr, (int)sizeof(hdr)) != 0) return -1;
    if (len && EmuSockSendAll(s, payload->p, len) != 0) return -1;
    return 0;
}

int EmuNetCtlRecv(EmuSock s, unsigned timeout_ms, int* type,
                  EmuNetU8* buf, int cap, int* len) {
    EmuNetU8 hdr[EMUNET_CTL_HDR_BYTES];
    EmuNetR r;
    EmuNetU32 n;
    int got = EmuSockRecvAll(s, hdr, (int)sizeof(hdr), timeout_ms);
    if (got <= 0) return got;
    EmuNetRInit(&r, hdr, (int)sizeof(hdr));
    if (EmuNetGetU32(&r) != EMUNET_CTL_MAGIC) return -1;
    *type = (int)EmuNetGetU16(&r);
    (void)EmuNetGetU16(&r);
    n = EmuNetGetU32(&r);
    if (n > EMUNET_CTL_MAX_PAYLOAD || (int)n > cap) return -1;
    // The header has arrived, so the payload is on its way: a stall now
    // is a broken peer, and the session's own timeout is the bound.
    if (n && EmuSockRecvAll(s, buf, (int)n, EMUNET_SESSION_TIMEOUT_MS) != 1) return -1;
    *len = (int)n;
    return 1;
}

// ---- messages --------------------------------------------------------------

void EmuNetEncHello(EmuNetW* w, const EmuNetHello* m) {
    EmuNetPutU16(w, m->version);
    EmuNetPutStr(w, m->name);
}

void EmuNetDecHello(EmuNetR* r, EmuNetHello* m) {
    m->version = EmuNetGetU16(r);
    EmuNetGetStr(r, m->name, (int)sizeof(m->name));
}

void EmuNetEncHelloAck(EmuNetW* w, const EmuNetHelloAck* m) {
    EmuNetPutU16(w, m->version);
    EmuNetPutStr(w, m->name);
    EmuNetPutStr(w, m->os);
    EmuNetPutU32(w, m->token);
}

void EmuNetDecHelloAck(EmuNetR* r, EmuNetHelloAck* m) {
    m->version = EmuNetGetU16(r);
    EmuNetGetStr(r, m->name, (int)sizeof(m->name));
    EmuNetGetStr(r, m->os, (int)sizeof(m->os));
    m->token = EmuNetGetU32(r);
}

unsigned EmuNetSessionVersion(unsigned peer_version) {
    if (peer_version < EMUNET_PROTO_MIN_VERSION) return 0;
    return peer_version < EMUNET_PROTO_VERSION ? peer_version : EMUNET_PROTO_VERSION;
}

// The entry's fields, without the v2 length.
static void EncEndpointBody(EmuNetW* w, unsigned version, const EmuNetEndpoint* m) {
    unsigned i, n;
    EmuNetPutStr(w, m->id);
    EmuNetPutStr(w, m->name);
    EmuNetPutU8(w, m->api);
    EmuNetPutU8(w, m->flags);
    EmuNetPutU32(w, m->rate);
    EmuNetPutU16(w, m->channels);
    if (version < 2) return;
    EmuNetPutU8(w, m->direction);
    EmuNetPutU8(w, m->mode);
    EmuNetPutU8(w, m->formats);
    n = m->n_rates > EMUNET_MAX_RATES ? EMUNET_MAX_RATES : m->n_rates;
    EmuNetPutU8(w, n);
    for (i = 0; i < n; i++) EmuNetPutU32(w, m->rates[i]);
}

void EmuNetEncEndpoint(EmuNetW* w, unsigned version, const EmuNetEndpoint* m) {
    int at, len;
    if (version < 2) { EncEndpointBody(w, version, m); return; }
    // v2: a u16 length first, filled in once the entry is written.
    at = w->len;
    EmuNetPutU16(w, 0);
    EncEndpointBody(w, version, m);
    if (w->overflow) return;
    len = w->len - at - 2;
    if (len > 0xFFFF) { w->overflow = 1; return; }
    w->p[at]     = (EmuNetU8)(len >> 8);
    w->p[at + 1] = (EmuNetU8)len;
}

void EmuNetDecEndpoint(EmuNetR* r, unsigned version, EmuNetEndpoint* m) {
    EmuNetR e;
    unsigned i, n;
    memset(m, 0, sizeof(*m));
    if (version >= 2) {
        // The entry's own bytes: whatever a newer Player added past what
        // this reader knows is skipped with them.
        int len = (int)EmuNetGetU16(r);
        if (len > r->len - r->pos) len = r->len - r->pos;
        EmuNetRInit(&e, r->p + r->pos, len);
        r->pos += len;
    } else {
        e = *r;
    }
    EmuNetGetStr(&e, m->id, (int)sizeof(m->id));
    EmuNetGetStr(&e, m->name, (int)sizeof(m->name));
    m->api      = EmuNetGetU8(&e);
    m->flags    = EmuNetGetU8(&e);
    m->rate     = EmuNetGetU32(&e);
    m->channels = EmuNetGetU16(&e);
    if (version < 2) {
        // What every v1 Player offered: an output, shared, any rate.
        *r = e;
        m->direction = EMUNET_DIR_OUT;
        m->mode      = EMUNET_MODE_SHARED;
        m->flags    |= EMUNET_EPF_ANY_RATE;
        return;
    }
    m->direction = EmuNetGetU8(&e);
    m->mode      = EmuNetGetU8(&e);
    m->formats   = EmuNetGetU8(&e);
    n            = EmuNetGetU8(&e);
    if (n > EMUNET_MAX_RATES) n = EMUNET_MAX_RATES;
    for (i = 0; i < n; i++) m->rates[i] = EmuNetGetU32(&e);
    m->n_rates = n;
    if (m->direction == 0) m->direction = EMUNET_DIR_OUT;
}

// The messages below only ever grow at their end: v2 fields are written
// whatever the session's version (a v1 reader ignores them) and read as 0
// from a v1 writer.

void EmuNetEncOpen(EmuNetW* w, const EmuNetOpen* m) {
    EmuNetPutStr(w, m->id);
    EmuNetPutU32(w, m->rate);
    EmuNetPutU16(w, m->channels);
    EmuNetPutU8(w, m->bytes_per_sample);
    EmuNetPutU16(w, m->frames_per_packet);
    EmuNetPutU16(w, m->latency_ms);
    EmuNetPutU8(w, m->direction);
    EmuNetPutU8(w, m->flags);
}

void EmuNetDecOpen(EmuNetR* r, EmuNetOpen* m) {
    EmuNetGetStr(r, m->id, (int)sizeof(m->id));
    m->rate              = EmuNetGetU32(r);
    m->channels          = EmuNetGetU16(r);
    m->bytes_per_sample  = EmuNetGetU8(r);
    m->frames_per_packet = EmuNetGetU16(r);
    m->latency_ms        = EmuNetGetU16(r);
    m->direction         = EmuNetGetU8(r);
    if (m->direction == 0) m->direction = EMUNET_DIR_OUT;
    m->flags             = EmuNetGetU8(r);      // absent (an older client): 0
}

void EmuNetEncOpenAck(EmuNetW* w, const EmuNetOpenAck* m) {
    EmuNetPutU8(w, m->result);
    EmuNetPutStr(w, m->message);
    EmuNetPutU32(w, m->device_rate);
    EmuNetPutU32(w, m->latency_frames);
    EmuNetPutU8(w, m->direction);
    EmuNetPutU8(w, m->mode);
    EmuNetPutU8(w, m->device_format);
    EmuNetPutU8(w, m->flags);
}

void EmuNetDecOpenAck(EmuNetR* r, EmuNetOpenAck* m) {
    m->result = EmuNetGetU8(r);
    EmuNetGetStr(r, m->message, (int)sizeof(m->message));
    m->device_rate    = EmuNetGetU32(r);
    m->latency_frames = EmuNetGetU32(r);
    m->direction      = EmuNetGetU8(r);
    m->mode           = EmuNetGetU8(r);
    m->device_format  = EmuNetGetU8(r);
    if (m->direction == 0) m->direction = EMUNET_DIR_OUT;
    m->flags          = EmuNetGetU8(r);         // absent (an older Player): 0
}

void EmuNetEncStatus(EmuNetW* w, const EmuNetStatus* m) {
    EmuNetPutU8(w, m->state);
    EmuNetPutU32(w, m->packets);
    EmuNetPutU32(w, m->lost);
    EmuNetPutU32(w, m->late);
    EmuNetPutU32(w, m->underruns);
    EmuNetPutU32(w, m->overruns);
    EmuNetPutU32(w, m->backlog_frames);
    EmuNetPutI32(w, m->servo_ppm);
    EmuNetPutU32(w, m->latency_frames);
    EmuNetPutU8(w, m->in_state);
    EmuNetPutU32(w, m->in_packets);
    EmuNetPutU32(w, m->in_glitches);
    EmuNetPutU32(w, m->in_frames);
}

void EmuNetDecStatus(EmuNetR* r, EmuNetStatus* m) {
    m->state          = EmuNetGetU8(r);
    m->packets        = EmuNetGetU32(r);
    m->lost           = EmuNetGetU32(r);
    m->late           = EmuNetGetU32(r);
    m->underruns      = EmuNetGetU32(r);
    m->overruns       = EmuNetGetU32(r);
    m->backlog_frames = EmuNetGetU32(r);
    m->servo_ppm      = EmuNetGetI32(r);
    m->latency_frames = EmuNetGetU32(r);
    m->in_state       = EmuNetGetU8(r);
    m->in_packets     = EmuNetGetU32(r);
    m->in_glitches    = EmuNetGetU32(r);
    m->in_frames      = EmuNetGetU32(r);
}

void EmuNetEncError(EmuNetW* w, const EmuNetError* m) {
    EmuNetPutU16(w, m->code);
    EmuNetPutStr(w, m->message);
}

void EmuNetDecError(EmuNetR* r, EmuNetError* m) {
    m->code = EmuNetGetU16(r);
    EmuNetGetStr(r, m->message, (int)sizeof(m->message));
}
