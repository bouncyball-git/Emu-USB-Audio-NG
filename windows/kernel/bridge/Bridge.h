// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

/*++

Module Name:

    Bridge.h

Abstract:

    The bridge half of emusbk_bridge.sys: the control device the agent
    talks to, the instance table, and the pended-request queues that
    carry audio between the stream engines and the agent.
    See emubridge_ioctl.h for the contract and the reasoning.

Environment:

    Kernel mode

--*/

#pragma once

#include "emubridge_ioctl.h"

//
// One direction of one instance.
//
typedef struct _BRIDGE_DIR {
    WDFQUEUE            Queue;          // pended READ_RENDER or WRITE_CAPTURE
    ULONG               Running;
    ULONG               Rate;
    ULONG               PeriodBytes;
    ULONGLONG           Packets;        // periods the clock has moved
    ULONGLONG           Starved;        // periods with no request pended
    volatile LONG       ClockPpm;       // IOCTL_EMUBRIDGE_SET_CLOCK, read by the stream timer
} BRIDGE_DIR, *PBRIDGE_DIR;

//
// One audio device node. Lives in non-paged driver globals (the stream
// timer touches it at DISPATCH_LEVEL); a slot is claimed in AddDevice
// and released in the device's context cleanup.
//
// Lifetime is in docs/bridge-instance-lifetime.md. In one paragraph:
// the slot's MEMORY is static and always valid; its CONTENTS (queue and
// jack handles) are not. The dispatcher holds `Rundown` from BridgeLookup
// to BridgeRelease, and unregister waits for it before touching anything.
// The jack notification holds `JackRundown`, and ReleaseHardware waits
// for that before ACX deletes the jacks.
//
typedef struct _BRIDGE_INSTANCE {
    LONG                InUse;          // slot claimed (allocation only; liveness is Rundown)
    ULONG               Index;
    EX_RUNDOWN_REF      Rundown;        // held by the dispatcher across an instance use
    EX_RUNDOWN_REF      JackRundown;    // held across AcxJackChangeStateNotification
    WDFDEVICE           Device;
    WCHAR               InstanceId[EMUBRIDGE_INSTANCE_ID_CCH];
    WCHAR               Name[EMUBRIDGE_NAME_CCH];   // from the device property; the agent binds by this
    ACXJACK             RenderJack;     // set by the circuits; presence follows JackConnected
    ACXJACK             CaptureJack;
    KSPIN_LOCK          Lock;           // guards Seq and the state fields
    ULONG               Seq;
    ULONG               JackConnected;
    WDFFILEOBJECT       JackOwner;      // the agent handle that plugged the jack; its close unplugs
    BRIDGE_DIR          Render;
    BRIDGE_DIR          Capture;
    WDFQUEUE            WaitQueue;      // pended WAIT_STATE
} BRIDGE_INSTANCE, *PBRIDGE_INSTANCE;

//
// Jack context: the presence callback needs its instance.
//
typedef struct _BRIDGE_JACK_CONTEXT {
    PBRIDGE_INSTANCE    Instance;
} BRIDGE_JACK_CONTEXT, *PBRIDGE_JACK_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(BRIDGE_JACK_CONTEXT, GetBridgeJackContext)

EVT_ACX_JACK_RETRIEVE_PRESENCE_STATE BridgeEvtJackRetrievePresence;

//
// Jack handles. The circuits attach a jack after creating it (under the
// instance lock, so a concurrent notification sees either NULL or a
// live jack) and set BridgeEvtJackCleanup on the jack's attributes, so
// the handle is forgotten the moment the object goes. ReleaseHardware
// calls BridgeInstanceDetachJacks BEFORE removing the circuits: it waits
// out any notification in flight, then clears both handles.
//
VOID
BridgeInstanceAttachJack(
    _In_ PBRIDGE_INSTANCE Instance,
    _In_ ACXJACK          Jack,
    _In_ BOOLEAN          IsCapture
);

PAGED_CODE_SEG
VOID
BridgeInstanceDetachJacks(
    _In_ PBRIDGE_INSTANCE Instance
);

EVT_WDF_OBJECT_CONTEXT_CLEANUP BridgeEvtJackCleanup;

//
// The stream clock trim for one direction, in ppm. Read by the stream
// timer at DISPATCH_LEVEL, so it is an interlocked read of a LONG and
// nothing more - no lock, no pointer to an object whose lifetime the
// caller would have to reason about.
//
LONG
BridgeGetClockPpm(
    _In_opt_ PBRIDGE_INSTANCE Instance,
    _In_     BOOLEAN          IsCapture
    );

//
// Driver lifetime.
//
// The instance table is initialised once in DriverEntry. The CONTROL
// DEVICE is created with the FIRST instance and deleted with the LAST:
// a control device is never deleted by the framework on its own, and a
// driver with a live device object never unloads. Creating it in
// DriverEntry pinned the image in memory across package updates, so
// every node created after a rebuild bound to the OLD code still loaded
// (builds 10-12 never ran). BridgeControlDelete is also called from the
// unload callback as a backstop. "Deleted with the last" waits for the
// last open HANDLE too, or the next node cannot create it again (see
// g_OpenHandles in Bridge.cpp).
//
// BridgeTableInit also creates the table lock (parented to the driver)
// that serialises register and unregister, and puts every slot's rundown
// refs in the run-down state so a lookup of an unclaimed index fails.
//
NTSTATUS
BridgeTableInit(
    _In_ WDFDRIVER Driver
);

PAGED_CODE_SEG
NTSTATUS
BridgeControlCreate(
    _In_ WDFDRIVER Driver
);

PAGED_CODE_SEG
VOID
BridgeControlDelete();

//
// Device lifetime.
//
PAGED_CODE_SEG
PBRIDGE_INSTANCE
BridgeInstanceRegister(
    _In_ WDFDEVICE Device
);

VOID
BridgeInstanceUnregister(
    _In_ PBRIDGE_INSTANCE Instance
);

//
// Stream lifetime, PASSIVE_LEVEL. Called by the stream engines on
// Run / Pause / ReleaseHardware; completes pended WAIT_STATE requests.
//
PAGED_CODE_SEG
VOID
BridgeStreamState(
    _In_ PBRIDGE_INSTANCE Instance,
    _In_ BOOLEAN          IsCapture,
    _In_ ULONG            Running,
    _In_ ULONG            Rate,
    _In_ ULONG            PeriodBytes
);

//
// The per-period data path, DISPATCH_LEVEL, from the stream timer.
//
// Render: hand the packet Windows just finished writing to one pended
// READ_RENDER. With nothing pended the period is dropped (counted).
//
__drv_maxIRQL(DISPATCH_LEVEL)
VOID
BridgeRenderPacket(
    _In_ PBRIDGE_INSTANCE            Instance,
    _In_reads_bytes_(Bytes) PVOID    Packet,
    _In_ ULONG                       Bytes
);

//
// Capture: fill the packet Windows is about to read from one pended
// WRITE_CAPTURE, zero-padded; silence when nothing is pended.
//
__drv_maxIRQL(DISPATCH_LEVEL)
VOID
BridgeCapturePacket(
    _In_ PBRIDGE_INSTANCE            Instance,
    _Out_writes_bytes_(Bytes) PVOID  Packet,
    _In_ ULONG                       Bytes
);
