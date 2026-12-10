// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_bridge_agent.h — system-audio BRIDGE agents, hosted by the hub
// service (emusbk_hubd.exe).
//
// A bridge is a Windows audio endpoint that appears in the routing matrix
// like a virtual: it gets a slot, a name, a ring, a row and a column. See
// kernel/bridge/README.md for the whole design.
//
// The agent is the USER-MODE half. It owns a ring in the existing virtual
// format (engine/emusbk_contract.h) and moves audio between that ring and
// Windows, so the hub, the mixer and the matrix need no special case: to
// them a bridge is another endpoint publishing into a named ring.
//
// The audio comes from and goes to emusbk_bridge.sys through its control
// device (kernel/bridge/emubridge_ioctl.h): Windows applications play
// into the endpoint and the driver hands each period to the agent, which
// publishes it into the ring; applications record from the endpoint and
// the agent feeds the driver from whatever source the matrix has routed
// into the bridge.
//
// Hosted by the panel until 2026-09-17; moved into the service with the
// hub (docs/windows-hubd-plan.md, step 5), because the owner's rule is that
// no audio runs in the panel. The panel keeps what is not audio - the
// Windows session probes - and reads what the agents report from
// emusbk_bridge_status.h.

#ifndef EMUSBK_BRIDGE_AGENT_H
#define EMUSBK_BRIDGE_AGENT_H

#include <windows.h>

#ifdef __cplusplus
extern "C" {
#endif

// Period of the agent tick: BridgeAgentsSync, and with it every timing in
// the direct Bridge -> hardware path - both clock servos update once per
// tick, and their constants are tuned to 0.75 s updates.
//
// There is nothing audio about the number. It arrived on 2026-05-04 with
// the first standalone panel, whose only job was to redraw a list of
// devices often enough to notice a hotplug - 750 ms is a list refresh
// rate. The agent sync, the hardware open/close and both clock servos
// were hung off the same timer later, so the direct route's close
// latency is a GUI redraw interval by inheritance, not by design, and the
// service keeps it exactly so the servos keep their tuning. Anything
// derived from it must be written in MILLISECONDS, never in ticks: the
// settle below was once written as "8 ticks (~2 s)" against a 250 ms tick
// that had since become 750 ms, so it actually ran for 6 s - which is
// exactly where the audible dropout landed.
#define BRIDGE_AGENT_TICK_MS   750

// Reconcile the running agents with the bridge slots that exist.
//
// Idempotent and cheap: called on every agent tick, it starts an agent for
// any bridge slot that has none and stops the ones whose slot has gone or
// been renamed. Names are the identity, exactly as they are everywhere
// else in this system.
//
// `names` is every ACTIVE bridge name, in the model's order (bridges A-Z);
// `n` how many. A name's position is the ordinal an unnamed driver node is
// bound by.
void BridgeAgentsSync(const wchar_t* const* names, int n);

// A stream that starts reopens its direct route at once, not at the next
// tick. The thread that calls BridgeAgentsSync gets the event BEFORE its
// first sync, waits on it beside its tick, and calls BridgeAgentsWake when
// it is set: the route checks alone, never the clock servos, which stay on
// the tick they are tuned to. Auto-reset; NULL if it could not be created.
HANDLE BridgeAgentsWakeEvent(void);
void BridgeAgentsWake(void);

// Stop every agent and release its ring. Called when the service stops,
// which is what ties a bridge's lifetime to the service's.
void BridgeAgentsStopAll(void);

// Publish every agent's readouts into the bridge status block
// (emusbk_bridge_status.h). Called after each BridgeAgentsSync. The first
// call creates the block.
void BridgeAgentsPublish(void);

// Withdraw the block and release it. Called after BridgeAgentsStopAll.
void BridgeAgentsPublishClose(void);

#ifdef __cplusplus
}
#endif

#endif // EMUSBK_BRIDGE_AGENT_H
