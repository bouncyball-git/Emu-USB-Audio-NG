// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// ring.h - a single-producer single-consumer byte ring, lock-free.
//
// One per direction per box: the graph's process callback (PipeWire's
// data thread) on one end, the engine's packet callback (the USB thread)
// on the other. C11 atomics with acquire/release on the two indices are
// the whole synchronisation. Capacity is a power of two; the ring holds
// capacity - 1 bytes at most.

#ifndef EMUSBK_HUBD_RING_H
#define EMUSBK_HUBD_RING_H

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

typedef struct Ring {
    unsigned char*   buf;
    size_t           cap;      // power of two
    _Atomic size_t   head;     // write index (producer)
    _Atomic size_t   tail;     // read index (consumer)
} Ring;

static inline int RingInit(Ring* r, size_t min_bytes) {
    size_t cap = 1024;
    while (cap < min_bytes + 1) cap <<= 1;
    r->buf = (unsigned char*)calloc(cap, 1);
    r->cap = cap;
    atomic_store(&r->head, 0);
    atomic_store(&r->tail, 0);
    return r->buf != NULL;
}

static inline void RingFree(Ring* r) { free(r->buf); r->buf = NULL; r->cap = 0; }

static inline size_t RingUsed(const Ring* r) {
    return (atomic_load_explicit(&r->head, memory_order_acquire) -
            atomic_load_explicit(&r->tail, memory_order_acquire)) & (r->cap - 1);
}
static inline size_t RingFree_(const Ring* r) { return r->cap - 1 - RingUsed(r); }

// Producer: bytes written (all, or as many as fit).
static inline size_t RingWrite(Ring* r, const unsigned char* src, size_t n) {
    const size_t head = atomic_load_explicit(&r->head, memory_order_relaxed);
    const size_t room = RingFree_(r);
    size_t first;
    if (n > room) n = room;
    first = r->cap - (head & (r->cap - 1));
    if (first > n) first = n;
    memcpy(r->buf + (head & (r->cap - 1)), src, first);
    if (n > first) memcpy(r->buf, src + first, n - first);
    atomic_store_explicit(&r->head, head + n, memory_order_release);
    return n;
}

// Consumer: bytes read (all, or as many as there are).
static inline size_t RingRead(Ring* r, unsigned char* dst, size_t n) {
    const size_t tail = atomic_load_explicit(&r->tail, memory_order_relaxed);
    const size_t avail = RingUsed(r);
    size_t first;
    if (n > avail) n = avail;
    first = r->cap - (tail & (r->cap - 1));
    if (first > n) first = n;
    memcpy(dst, r->buf + (tail & (r->cap - 1)), first);
    if (n > first) memcpy(dst + first, r->buf, n - first);
    atomic_store_explicit(&r->tail, tail + n, memory_order_release);
    return n;
}

// Producer: n bytes of silence.
static inline size_t RingWriteZero(Ring* r, size_t n) {
    const size_t head = atomic_load_explicit(&r->head, memory_order_relaxed);
    const size_t room = RingFree_(r);
    size_t first;
    if (n > room) n = room;
    first = r->cap - (head & (r->cap - 1));
    if (first > n) first = n;
    memset(r->buf + (head & (r->cap - 1)), 0, first);
    if (n > first) memset(r->buf, 0, n - first);
    atomic_store_explicit(&r->head, head + n, memory_order_release);
    return n;
}

#endif
