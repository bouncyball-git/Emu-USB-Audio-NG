// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// vaudio.h - a virtual endpoint ("Vaudio1"...) as a PipeWire node.
//
// The Linux twin of the ASIO virtual endpoint: a sink node any app can
// play to, whose audio lands in the same shared-state ring the Windows
// virtual publishes, so the hub sees a member exactly as it always has -
// the ring, its owner claim, its commit sequence, and the "endpoint open"
// event the hub reads as liveness. Nothing in the hub knows the
// difference.
//
// Where the audio goes is the matrix's business, as on Windows: the row
// `<name>` ticked at `MixerIn` makes it a mixer member and the hub does
// the rest; ticked at one `hw_<key>` it is the direct route - the
// virtual's own engine on that box, its sink node driving on it, the
// box yielding the direction as it does to the hub. The input side is
// the source node: whatever the matrix routes into `vin_<name>`.

#ifndef EMUSBK_HUBD_VAUDIO_H
#define EMUSBK_HUBD_VAUDIO_H

#include <pipewire/pipewire.h>
#include <pthread.h>
#include "../../engine/emusbk_os.h"
#include "../../engine/emusbk_contract.h"
#include "../../engine/emusbk_engine.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct Vaudio {
    wchar_t                 name[80];
    int                     slot;
    int                     rate_hz;
    int                     quantum;
    EmuShm                  shm;
    EmuVirtualSharedState*  view;
    EmuEvent                open_evt;       // "the endpoint is open" for the hub
    struct pw_stream*       sink;
    struct spa_hook         sink_hook;
    struct pw_proxy*        sink_clock;     // its timer (VaudioClockNew) while it does not drive itself
    volatile int            streaming;
    int                     claimed;        // the block says "started" (either node streams)
    unsigned                cycles;
    unsigned long long      frames;
    int                     alive;          // still in the slot table at the last scan

    // ---- the input side (vaudio_in.cpp): the source node reads the ring
    //      the matrix routes into vin_<name>
    struct pw_stream*       source;
    struct spa_hook         source_hook;
    struct pw_proxy*        source_clock;   // its timer
    volatile int            source_streaming;
    pthread_mutex_t         src_m;          // the attached ring, swapped by the tick
    EmuShm                  src_shm;
    const EmuVirtualSharedState* src_view;
    wchar_t                 src_name[80];
    unsigned long           src_rpos;
    int                     src_starved;
    int                     src_primed;
    unsigned                in_cycles;
    unsigned                in_silence;     // cycles that delivered silence
    unsigned                in_starves;

    // ---- the direct route (vaudio.c): the virtual's own engine on ONE
    //      box, the sink node driving on it - the Windows virtual's direct
    //      route. The box yields through the same handover the hub uses.
    struct pw_core*         core;
    wchar_t                 direct_key[32]; // hw_<key> the row is ticked at, or empty
    EmusbkDeviceInfo        direct_dev;
    EmusbkEngine*           direct_eng;
    EmuThread               direct_th;
    volatile int            direct_ended;   // its EngineRun returned (audit 2 LX2); reset at each start
    // Its thread outlived its join (audit 2 LX1): DirectPacketCb still
    // reads direct_ring and the sink, so the engine is leaked, nothing of
    // this slot is freed, and VaudioUp refuses it until the daemon restarts.
    int                     direct_stuck;
    struct Ring*            direct_ring;    // S32 stereo from the sink to the engine (vaudio.c)
    int                     direct_channels;
    int                     direct_bpf;     // the engine's bytes per frame
    unsigned                direct_since;   // frames consumed since the last cycle
    unsigned                direct_cycles;
    unsigned                direct_underruns;
    unsigned                direct_overruns;
    int                     sink_driving;   // the sink node was created as a driver
} Vaudio;

// The host's: the box a hw_ key names, if present.
const EmusbkDeviceInfo* HubdDeviceByKey(const wchar_t* hw_key);

int  VaudioUp(Vaudio* v, struct pw_core* core, const wchar_t* name, int slot, int rate_hz, int quantum);
void VaudioDown(Vaudio* v);
int  VaudioInUp(Vaudio* v, struct pw_core* core);
void VaudioInDown(Vaudio* v);
void VaudioInTick(Vaudio* v);
void VaudioTick(Vaudio* v);            // the direct route, re-resolved every second
void VaudioUpdateClaim(Vaudio* v);
struct pw_proxy* VaudioClockNew(struct pw_core* core, const char* node_name, const char* group);
void VaudioClockFree(struct pw_proxy** clock);

#ifdef __cplusplus
}
#endif

#endif
