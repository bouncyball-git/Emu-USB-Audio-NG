// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// rates.c - see rates.h.

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "rates.h"

#include <pipewire/extensions/metadata.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RATES_MAX 32

typedef struct {
    struct pw_loop*     loop;
    struct pw_registry* registry;
    struct spa_hook     registry_hook;
    struct spa_hook     core_hook;
    struct pw_metadata* meta;
    struct spa_hook     meta_hook;
    int                 sync_seq;
    int                 done;            // the roundtrip we are waiting for
    int                 rates[RATES_MAX];
    int                 n_rates;
} RatesCtx;

// "[ 44100, 48000 ]" -> the numbers. Anything that is not a digit run is
// a separator: the value is JSON as PipeWire writes it, and a parser
// that only needs the numbers has no business knowing more than that.
static void ParseRates(const char* v, RatesCtx* c) {
    c->n_rates = 0;
    if (!v) return;
    while (*v && c->n_rates < RATES_MAX) {
        if (*v >= '0' && *v <= '9') {
            c->rates[c->n_rates++] = (int)strtol(v, (char**)&v, 10);
        } else {
            v++;
        }
    }
}

static int MetaProperty(void* data, uint32_t subject, const char* key,
                        const char* type, const char* value) {
    RatesCtx* c = (RatesCtx*)data;
    (void)subject; (void)type;
    if (key && strcmp(key, "clock.allowed-rates") == 0) {
        ParseRates(value, c);
    }
    return 0;
}

static const struct pw_metadata_events kMetaEvents = {
    PW_VERSION_METADATA_EVENTS,
    .property = MetaProperty,
};

static void RegistryGlobal(void* data, uint32_t id, uint32_t permissions,
                           const char* type, uint32_t version,
                           const struct spa_dict* props) {
    RatesCtx* c = (RatesCtx*)data;
    const char* name;
    (void)permissions; (void)version;
    if (c->meta || !type || strcmp(type, PW_TYPE_INTERFACE_Metadata) != 0) return;
    name = props ? spa_dict_lookup(props, PW_KEY_METADATA_NAME) : NULL;
    if (!name || strcmp(name, "settings") != 0) return;
    c->meta = (struct pw_metadata*)pw_registry_bind(c->registry, id, type,
                                                    PW_VERSION_METADATA, 0);
    if (c->meta) pw_metadata_add_listener(c->meta, &c->meta_hook, &kMetaEvents, c);
}

static const struct pw_registry_events kRegistryEvents = {
    PW_VERSION_REGISTRY_EVENTS,
    .global = RegistryGlobal,
};

static void CoreDone(void* data, uint32_t id, int seq) {
    RatesCtx* c = (RatesCtx*)data;
    if (id == PW_ID_CORE && seq == c->sync_seq) c->done = 1;
}

static const struct pw_core_events kCoreEvents = {
    PW_VERSION_CORE_EVENTS,
    .done = CoreDone,
};

// One roundtrip, bounded. The loop is ours to iterate here: this runs at
// startup, before any stream exists, so nothing else is waiting on it.
static void Roundtrip(RatesCtx* c, struct pw_core* core, int budget_ms) {
    int spent = 0;
    c->done = 0;
    c->sync_seq = pw_core_sync(core, PW_ID_CORE, 0);
    while (!c->done && spent < budget_ms) {
        pw_loop_iterate(c->loop, 20);
        spent += 20;
    }
}

int HubdRatesEnsure(struct pw_core* core, struct pw_loop* loop,
                    const int* want, int n_want, char* note, size_t note_cb) {
    RatesCtx c;
    char buf[256];
    int added = 0, i, j, pos = 0, ok;

    if (note && note_cb) note[0] = 0;
    if (!core || !loop || !want || n_want <= 0) return 0;

    memset(&c, 0, sizeof(c));
    c.loop = loop;
    pw_core_add_listener(core, &c.core_hook, &kCoreEvents, &c);
    c.registry = pw_core_get_registry(core, PW_VERSION_REGISTRY, 0);
    if (!c.registry) {
        spa_hook_remove(&c.core_hook);
        if (note) snprintf(note, note_cb, "no registry");
        return 0;
    }
    pw_registry_add_listener(c.registry, &c.registry_hook, &kRegistryEvents, &c);

    // First trip: the registry's globals, which is where the metadata is
    // found and bound. Second: the properties of what we just bound.
    Roundtrip(&c, core, 300);
    if (c.meta) Roundtrip(&c, core, 300);

    ok = 0;
    if (!c.meta) {
        if (note) snprintf(note, note_cb,
                           "no 'settings' metadata - install "
                           "70-emusbk-rates.conf if a box runs at another rate");
    } else {
        // Union, never replace: the list is the user's, and another
        // device may be the reason a rate is in it.
        for (i = 0; i < n_want; i++) {
            int have = 0;
            for (j = 0; j < c.n_rates; j++) if (c.rates[j] == want[i]) { have = 1; break; }
            if (!have && c.n_rates < RATES_MAX) { c.rates[c.n_rates++] = want[i]; added++; }
        }
        if (!added) {
            ok = 1;
            if (note) snprintf(note, note_cb, "already allowed");
        } else {
            pos = snprintf(buf, sizeof(buf), "[");
            for (j = 0; j < c.n_rates && pos > 0 && pos < (int)sizeof(buf); j++) {
                pos += snprintf(buf + pos, sizeof(buf) - (size_t)pos, "%s %d",
                                j ? "," : "", c.rates[j]);
            }
            if (pos > 0 && pos < (int)sizeof(buf) - 2) {
                snprintf(buf + pos, sizeof(buf) - (size_t)pos, " ]");
                ok = pw_metadata_set_property(c.meta, 0, "clock.allowed-rates",
                                              "Spa:String:JSON", buf) >= 0;
                if (note) snprintf(note, note_cb, "%s %s",
                                   ok ? "added ->" : "REFUSED ->", buf);
            } else if (note) {
                snprintf(note, note_cb, "the rate list is too long to extend");
            }
        }
        spa_hook_remove(&c.meta_hook);
        pw_proxy_destroy((struct pw_proxy*)c.meta);
    }

    spa_hook_remove(&c.registry_hook);
    pw_proxy_destroy((struct pw_proxy*)c.registry);
    spa_hook_remove(&c.core_hook);
    return ok;
}
