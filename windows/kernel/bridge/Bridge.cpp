// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

/*++

Module Name:

    Bridge.cpp

Abstract:

    Control device, instance table and the pended-request data path.
    See Bridge.h / emubridge_ioctl.h.

    IRQL discipline: everything the stream timer calls (BridgeRenderPacket,
    BridgeCapturePacket) runs at DISPATCH_LEVEL and touches only
    non-paged data and WDF DDIs legal at DISPATCH - queue retrieve, memory
    buffer access, request completion. Nothing in this file maps, pages,
    waits or allocates on that path.

Environment:

    Kernel mode

--*/

#include "private.h"
#include "public.h"
#include <devpkey.h>
#include "Bridge.h"

#ifndef __INTELLISENSE__
#include "Bridge.tmh"
#endif

//
// Driver globals. Non-paged by default; that is required - the stream
// timer indexes g_Instances at DISPATCH_LEVEL.
//
static WDFDEVICE        g_ControlDevice = NULL;
static BRIDGE_INSTANCE  g_Instances[EMUBRIDGE_MAX_INSTANCES];
static LONG             g_InstanceCount = 0;

//
// Serialises BridgeInstanceRegister against BridgeInstanceUnregister -
// PnP does not promise that AddDevice for one node and removal of
// another cannot overlap, and the control device is created by the
// first and deleted by the last. A WAIT lock, not a fast mutex: the
// delete removes a symbolic link, which is PASSIVE-only.
//
static WDFWAITLOCK      g_TableLock = NULL;

//
// OPEN HANDLES ON THE CONTROL DEVICE, and why its lifetime follows them.
//
// The last node's removal used to delete the control device whatever was
// open on it. With an agent's handle open - the hub's agents hold one for
// as long as their bridge exists - the device object then lingers, and so
// does its NAME (\Device\EmusbkBridge stays in the namespace while any
// handle is open). The next node's BridgeControlCreate collided with it,
// BridgeInstanceRegister failed and the node sat at problem code 31 for
// good: a restart, a disable/enable or a rename of the ONLY bridge killed
// it while the hub ran (measured 2026-10-15 on a one-bridge machine; with
// two bridges the count never reaches zero, so it never showed).
//
// So the last node deletes the control device only when no handle is
// open, and a node that comes back finds it still there. When the last
// handle closes with no node left, BridgeEvtFileClose has it deleted then,
// from a work item (BridgeControlReapWork) - never from inside one of the
// device's own callbacks - so the driver still unloads once nothing uses
// it. Both decisions read the two counts with interlocked operations and
// the reaper re-checks them under the table lock, so whichever of "last
// node gone" and "last handle gone" comes second does the delete.
//
static LONG             g_OpenHandles = 0;

//
// Access: SYSTEM all, Administrators all, Everyone read+write, restricted
// read. World RW is what lets the panel - an ordinary user process - be
// the agent. Audio reaching the bridge is thereby readable by any local
// user, which is the same exposure a WASAPI loopback capture has.
//
DECLARE_CONST_UNICODE_STRING(g_ControlSddl,
    L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GRGW;;;WD)(A;;GR;;;RC)");

EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL BridgeEvtIoDeviceControl;
EVT_WDF_DEVICE_FILE_CREATE          BridgeEvtDeviceFileCreate;
EVT_WDF_FILE_CLOSE                  BridgeEvtFileClose;
EVT_WDF_FILE_CLEANUP                BridgeEvtFileCleanup;
IO_WORKITEM_ROUTINE                 BridgeControlReapWork;

static VOID BridgeSetJackState(_In_ PBRIDGE_INSTANCE Instance, _In_ ULONG Connected, _In_opt_ WDFFILEOBJECT Owner);

//
// ---------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------
//

//
// Resolve an agent-supplied index to a live instance and HOLD it.
//
// The pointer is into a static table, so it is always valid memory; what
// the rundown protects is the instance's contents - queue handles that
// die with the control device, jack handles that die with the circuits.
// A successful lookup guarantees BridgeInstanceUnregister has not passed
// its rundown wait and cannot until BridgeRelease. A free slot sits in
// the run-down state, so an unclaimed index fails here too. Every caller
// releases on every exit; the dispatcher does it in one place at the end.
//
// Acquire is legal at any IRQL, release at <= DISPATCH_LEVEL.
//
static
PBRIDGE_INSTANCE
BridgeLookup(
    _In_ ULONG Index
)
{
    if (Index >= EMUBRIDGE_MAX_INSTANCES)
    {
        return NULL;
    }
    if (!ExAcquireRundownProtection(&g_Instances[Index].Rundown))
    {
        return NULL;
    }
    return &g_Instances[Index];
}

static
VOID
BridgeRelease(
    _In_ PBRIDGE_INSTANCE Instance
)
{
    ExReleaseRundownProtection(&Instance->Rundown);
}

//
// Snapshot the state under the lock. Callable at any IRQL <= DISPATCH.
//
static
VOID
BridgeSnapshot(
    _In_  PBRIDGE_INSTANCE Instance,
    _Out_ EmuBridgeState*  State
)
{
    KIRQL irql;

    RtlZeroMemory(State, sizeof(*State));
    State->struct_size = sizeof(*State);
    State->instance    = Instance->Index;

    KeAcquireSpinLock(&Instance->Lock, &irql);
    State->seq                  = Instance->Seq;
    State->render_running       = Instance->Render.Running;
    State->render_rate          = Instance->Render.Rate;
    State->render_period_bytes  = Instance->Render.PeriodBytes;
    State->capture_running      = Instance->Capture.Running;
    State->capture_rate         = Instance->Capture.Rate;
    State->capture_period_bytes = Instance->Capture.PeriodBytes;
    State->jack_connected       = Instance->JackConnected;
    State->render_periods       = (unsigned long)Instance->Render.Packets;
    State->render_starved       = (unsigned long)Instance->Render.Starved;
    State->capture_periods      = (unsigned long)Instance->Capture.Packets;
    State->capture_starved      = (unsigned long)Instance->Capture.Starved;
    KeReleaseSpinLock(&Instance->Lock, irql);
}

//
// Complete one request with a state snapshot.
//
static
VOID
BridgeCompleteWithState(
    _In_ WDFREQUEST       Request,
    _In_ PBRIDGE_INSTANCE Instance
)
{
    NTSTATUS       status;
    PVOID          out = NULL;
    size_t         outLen = 0;
    EmuBridgeState snap;

    // HONOUR THE APPEND-ONLY CONTRACT. EmuBridgeState grows only at the
    // end, and the header promises that a consumer built against the
    // shorter, pre-append layout still reads every field it knows. This
    // used to retrieve the buffer at the FULL current size, refusing any
    // such consumer outright (audit A13). Retrieve at the base size - up
    // to the first appended field - fill a full snapshot locally, and
    // hand back as much of it as the caller's buffer can hold. A current
    // caller gets everything; an older one gets the base and a
    // struct_size that tells it more exists.
    const size_t baseSize = FIELD_OFFSET(EmuBridgeState, render_periods);

    status = WdfRequestRetrieveOutputBuffer(Request, baseSize, &out, &outLen);
    if (!NT_SUCCESS(status))
    {
        WdfRequestComplete(Request, status);
        return;
    }

    BridgeSnapshot(Instance, &snap);
    if (outLen > sizeof(snap))
    {
        outLen = sizeof(snap);
    }
    RtlCopyMemory(out, &snap, outLen);
    WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, outLen);
}

//
// Drain a manual queue, completing everything with `Status`.
//
static
VOID
BridgeDrainQueue(
    _In_ WDFQUEUE Queue,
    _In_ NTSTATUS Status
)
{
    WDFREQUEST request;

    if (Queue == NULL)
    {
        return;
    }
    while (NT_SUCCESS(WdfIoQueueRetrieveNextRequest(Queue, &request)))
    {
        WdfRequestComplete(request, Status);
    }
}

static
PAGED_CODE_SEG
NTSTATUS
BridgeCreateManualQueue(
    _In_  WDFDEVICE Device,
    _Out_ WDFQUEUE* Queue
)
{
    WDF_IO_QUEUE_CONFIG cfg;

    PAGED_CODE();

    WDF_IO_QUEUE_CONFIG_INIT(&cfg, WdfIoQueueDispatchManual);
    cfg.PowerManaged = WdfFalse;
    return WdfIoQueueCreate(Device, &cfg, WDF_NO_OBJECT_ATTRIBUTES, Queue);
}

//
// ---------------------------------------------------------------------
// Control device
// ---------------------------------------------------------------------
//

_Use_decl_annotations_
PAGED_CODE_SEG
NTSTATUS
BridgeControlCreate(
    WDFDRIVER Driver
)
{
    NTSTATUS                status;
    PWDFDEVICE_INIT         init = NULL;
    WDFDEVICE               device = NULL;
    WDF_IO_QUEUE_CONFIG     qcfg;
    WDFQUEUE                queue;
    ULONG                   i;

    DECLARE_CONST_UNICODE_STRING(ntName,  EMUBRIDGE_NT_DEVICE_NAME);
    DECLARE_CONST_UNICODE_STRING(dosName, EMUBRIDGE_DOS_DEVICE_NAME);

    PAGED_CODE();

    if (g_ControlDevice != NULL)
    {
        return STATUS_SUCCESS;
    }

    init = WdfControlDeviceInitAllocate(Driver, &g_ControlSddl);
    if (init == NULL)
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    WdfDeviceInitSetExclusive(init, FALSE);

    //
    // Per-handle cleanup: the jack is plugged by an agent HANDLE and
    // unplugged when that handle goes away - an orderly stop, a kill or
    // a crash all look the same to the driver. Without this a panel that
    // died left its endpoints "plugged in" with nothing behind them.
    //
    {
        WDF_FILEOBJECT_CONFIG fcfg;
        WDF_FILEOBJECT_CONFIG_INIT(&fcfg, BridgeEvtDeviceFileCreate, BridgeEvtFileClose, BridgeEvtFileCleanup);
        WdfDeviceInitSetFileObjectConfig(init, &fcfg, WDF_NO_OBJECT_ATTRIBUTES);
    }

    status = WdfDeviceInitAssignName(init, &ntName);
    if (!NT_SUCCESS(status))
    {
        WdfDeviceInitFree(init);
        return status;
    }

    status = WdfDeviceCreate(&init, WDF_NO_OBJECT_ATTRIBUTES, &device);
    if (!NT_SUCCESS(status))
    {
        WdfDeviceInitFree(init);
        return status;
    }

    status = WdfDeviceCreateSymbolicLink(device, &dosName);
    if (!NT_SUCCESS(status))
    {
        goto fail;
    }

    //
    // Default queue: parallel, every IOCTL arrives here and is either
    // answered or forwarded to one of the per-instance manual queues.
    //
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qcfg, WdfIoQueueDispatchParallel);
    qcfg.EvtIoDeviceControl = BridgeEvtIoDeviceControl;
    qcfg.PowerManaged = WdfFalse;
    status = WdfIoQueueCreate(device, &qcfg, WDF_NO_OBJECT_ATTRIBUTES, &queue);
    if (!NT_SUCCESS(status))
    {
        goto fail;
    }

    //
    // Per-instance manual queues live on the CONTROL device: a request
    // can only be forwarded to a queue on the same device it arrived at.
    //
    for (i = 0; i < EMUBRIDGE_MAX_INSTANCES; ++i)
    {
        status = BridgeCreateManualQueue(device, &g_Instances[i].Render.Queue);
        if (!NT_SUCCESS(status)) goto fail;
        status = BridgeCreateManualQueue(device, &g_Instances[i].Capture.Queue);
        if (!NT_SUCCESS(status)) goto fail;
        status = BridgeCreateManualQueue(device, &g_Instances[i].WaitQueue);
        if (!NT_SUCCESS(status)) goto fail;
    }

    WdfControlFinishInitializing(device);
    g_ControlDevice = device;
    return STATUS_SUCCESS;

fail:
    WdfObjectDelete(device);
    return status;
}

PAGED_CODE_SEG
VOID
BridgeControlDelete()
{
    ULONG i;

    PAGED_CODE();

    if (g_ControlDevice != NULL)
    {
        //
        // Called with g_TableLock held from the last unregister, after
        // every slot's rundown has drained, so nobody can be looking at
        // these handles; or from the unload backstop, when every device
        // is already gone. Delete first, then forget: the queues are
        // children of the control device and go with it, and clearing
        // the handles afterwards is what a later BridgeControlCreate
        // needs to start clean.
        //
        WdfObjectDelete(g_ControlDevice);
        g_ControlDevice = NULL;
        for (i = 0; i < EMUBRIDGE_MAX_INSTANCES; ++i)
        {
            g_Instances[i].Render.Queue  = NULL;
            g_Instances[i].Capture.Queue = NULL;
            g_Instances[i].WaitQueue     = NULL;
        }
    }
}

_Use_decl_annotations_
NTSTATUS
BridgeTableInit(
    WDFDRIVER Driver
)
{
    ULONG                   i;
    NTSTATUS                status;
    WDF_OBJECT_ATTRIBUTES   attributes;

    RtlZeroMemory(g_Instances, sizeof(g_Instances));
    for (i = 0; i < EMUBRIDGE_MAX_INSTANCES; ++i)
    {
        KeInitializeSpinLock(&g_Instances[i].Lock);
        g_Instances[i].Index = i;

        //
        // A free slot is in the RUN-DOWN state: BridgeLookup fails on it
        // until BridgeInstanceRegister re-initialises the ref, which is
        // also the state ExReInitializeRundownProtection requires.
        //
        ExInitializeRundownProtection(&g_Instances[i].Rundown);
        ExRundownCompleted(&g_Instances[i].Rundown);
        ExInitializeRundownProtection(&g_Instances[i].JackRundown);
        ExRundownCompleted(&g_Instances[i].JackRundown);
    }
    g_InstanceCount = 0;

    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = Driver;
    status = WdfWaitLockCreate(&attributes, &g_TableLock);
    if (!NT_SUCCESS(status))
    {
        g_TableLock = NULL;
    }
    return status;
}

//
// ---------------------------------------------------------------------
// Instances
// ---------------------------------------------------------------------
//

_Use_decl_annotations_
PAGED_CODE_SEG
PBRIDGE_INSTANCE
BridgeInstanceRegister(
    WDFDEVICE Device
)
{
    ULONG               i;
    PBRIDGE_INSTANCE    inst = NULL;

    PAGED_CODE();

    if (g_TableLock == NULL)
    {
        return NULL;
    }
    WdfWaitLockAcquire(g_TableLock, NULL);

    //
    // First instance brings the control device with it.
    //
    if (!NT_SUCCESS(BridgeControlCreate(WdfGetDriver())))
    {
        WdfWaitLockRelease(g_TableLock);
        return NULL;
    }

    for (i = 0; i < EMUBRIDGE_MAX_INSTANCES; ++i)
    {
        if (InterlockedCompareExchange(&g_Instances[i].InUse, 1, 0) == 0)
        {
            inst = &g_Instances[i];
            break;
        }
    }
    if (inst == NULL)
    {
        WdfWaitLockRelease(g_TableLock);
        return NULL;
    }
    InterlockedIncrement(&g_InstanceCount);

    //
    // Every field the previous occupant could have left behind. Name in
    // particular: it is only overwritten when the node HAS the property,
    // so a devcon-created node used to inherit the last bridge's name and
    // the agent bound to the wrong endpoint (audit A7). ClockPpm likewise
    // carried the last trim into a fresh stream.
    //
    inst->Device = Device;
    inst->Seq = 0;
    inst->JackConnected = 0;
    RtlZeroMemory(inst->InstanceId, sizeof(inst->InstanceId));
    RtlZeroMemory(inst->Name, sizeof(inst->Name));
    inst->Render.Running = inst->Render.Rate = inst->Render.PeriodBytes = 0;
    inst->Render.Packets = inst->Render.Starved = 0;
    InterlockedExchange(&inst->Render.ClockPpm, 0);
    inst->Capture.Running = inst->Capture.Rate = inst->Capture.PeriodBytes = 0;
    inst->Capture.Packets = inst->Capture.Starved = 0;
    InterlockedExchange(&inst->Capture.ClockPpm, 0);

    //
    // The PnP instance ID is how the agent will tell instances apart
    // once there are several (phase 5). Best effort: an empty string is
    // reported as such rather than failing AddDevice.
    //
    {
        WDF_DEVICE_PROPERTY_DATA    prop;
        WDFMEMORY                   mem = NULL;
        DEVPROPTYPE                 type = DEVPROP_TYPE_EMPTY;
        NTSTATUS                    status;

        WDF_DEVICE_PROPERTY_DATA_INIT(&prop, &DEVPKEY_Device_InstanceId);
        prop.Lcid = LOCALE_NEUTRAL;
        prop.Flags = PLUGPLAY_PROPERTY_PERSISTENT;

        status = WdfDeviceAllocAndQueryPropertyEx(Device, &prop, PagedPool, WDF_NO_OBJECT_ATTRIBUTES, &mem, &type);
        if (NT_SUCCESS(status) && type == DEVPROP_TYPE_STRING)
        {
            size_t  len = 0;
            PVOID   buf = WdfMemoryGetBuffer(mem, &len);
            if (buf != NULL && len >= sizeof(WCHAR))
            {
                size_t cb = min(len, sizeof(inst->InstanceId) - sizeof(WCHAR));
                RtlCopyMemory(inst->InstanceId, buf, cb);
                inst->InstanceId[cb / sizeof(WCHAR)] = L'\0';
            }
        }
        if (mem != NULL)
        {
            WdfObjectDelete(mem);
        }
    }

    //
    // The bridge NAME, set on the node by emusbk_bridgedev.exe. Absent
    // on a node created by devcon (dev installs); the agent then falls
    // back to binding by ordinal.
    //
    {
        static const DEVPROPKEY nameKey = { EMUBRIDGE_DEVPKEY_NAME_GUID, EMUBRIDGE_DEVPKEY_NAME_PID };
        WDF_DEVICE_PROPERTY_DATA    prop;
        WDFMEMORY                   mem = NULL;
        DEVPROPTYPE                 type = DEVPROP_TYPE_EMPTY;
        NTSTATUS                    status;

        WDF_DEVICE_PROPERTY_DATA_INIT(&prop, &nameKey);
        prop.Lcid = LOCALE_NEUTRAL;
        prop.Flags = PLUGPLAY_PROPERTY_PERSISTENT;

        status = WdfDeviceAllocAndQueryPropertyEx(Device, &prop, PagedPool, WDF_NO_OBJECT_ATTRIBUTES, &mem, &type);
        if (NT_SUCCESS(status) && type == DEVPROP_TYPE_STRING)
        {
            size_t  len = 0;
            PVOID   buf = WdfMemoryGetBuffer(mem, &len);
            if (buf != NULL && len >= sizeof(WCHAR))
            {
                size_t cb = min(len, sizeof(inst->Name) - sizeof(WCHAR));
                RtlCopyMemory(inst->Name, buf, cb);
                inst->Name[cb / sizeof(WCHAR)] = L'\0';
            }
        }
        if (mem != NULL)
        {
            WdfObjectDelete(mem);
        }
    }

    inst->RenderJack = NULL;
    inst->CaptureJack = NULL;
    inst->JackOwner = NULL;

    //
    // Publish LAST: from here a BridgeLookup can succeed, so every field
    // above has to be in place. Both refs are in the run-down state
    // (table init, or the previous unregister's wait), as re-initialise
    // requires.
    //
    ExReInitializeRundownProtection(&inst->JackRundown);
    ExReInitializeRundownProtection(&inst->Rundown);

    WdfWaitLockRelease(g_TableLock);
    return inst;
}

//
// Jack presence: "plugged in" while the agent says so. Defaults to
// unplugged, so a bridge whose panel is not running shows "Not plugged
// in" in Sound Settings and applications stop choosing it.
//

// ---------------------------------------------------------------------
// Locked accessors — NON-PAGED, deliberately.
//
// A spinlock raises IRQL to DISPATCH_LEVEL, and pageable code must not
// run at DISPATCH: if the page is not resident the fault bugchecks with
// IRQL_NOT_LESS_OR_EQUAL. Their callers are PAGED_CODE_SEG and took this
// lock inline, so the few instructions inside each critical section were
// executing out of a pageable section. PREfast C28150 flagged
// BridgeStreamState; the same pattern was in five functions.
//
// Only the critical sections live here. The callers stay paged, keep
// their PAGED_CODE() assertions, and are unchanged apart from the call.
// ---------------------------------------------------------------------

NONPAGED_CODE_SEG
static ULONG BridgeLockedGetJack(_In_ PBRIDGE_INSTANCE Instance)
{
    KIRQL irql;
    ULONG connected;
    KeAcquireSpinLock(&Instance->Lock, &irql);
    connected = Instance->JackConnected;
    KeReleaseSpinLock(&Instance->Lock, irql);
    return connected;
}

// Both jack handles, atomically with respect to attach/detach/cleanup.
NONPAGED_CODE_SEG
static VOID BridgeLockedGetJackHandles(_In_ PBRIDGE_INSTANCE Instance,
                                       _Out_ ACXJACK* Render,
                                       _Out_ ACXJACK* Capture)
{
    KIRQL irql;
    KeAcquireSpinLock(&Instance->Lock, &irql);
    *Render  = Instance->RenderJack;
    *Capture = Instance->CaptureJack;
    KeReleaseSpinLock(&Instance->Lock, irql);
}

NONPAGED_CODE_SEG
static VOID BridgeLockedSetJackHandle(_In_ PBRIDGE_INSTANCE Instance,
                                      _In_ BOOLEAN IsCapture,
                                      _In_opt_ ACXJACK Jack)
{
    KIRQL irql;
    KeAcquireSpinLock(&Instance->Lock, &irql);
    if (IsCapture) Instance->CaptureJack = Jack;
    else           Instance->RenderJack  = Jack;
    KeReleaseSpinLock(&Instance->Lock, irql);
}

// Clear whichever handle still names this jack. Compare-and-clear, so a
// jack that was already replaced or detached is left alone.
NONPAGED_CODE_SEG
static VOID BridgeLockedClearJack(_In_ PBRIDGE_INSTANCE Instance, _In_ ACXJACK Jack)
{
    KIRQL irql;
    KeAcquireSpinLock(&Instance->Lock, &irql);
    if (Instance->RenderJack  == Jack) Instance->RenderJack  = NULL;
    if (Instance->CaptureJack == Jack) Instance->CaptureJack = NULL;
    KeReleaseSpinLock(&Instance->Lock, irql);
}

NONPAGED_CODE_SEG
static VOID BridgeLockedShutdown(_In_ PBRIDGE_INSTANCE Instance)
{
    KIRQL irql;
    KeAcquireSpinLock(&Instance->Lock, &irql);
    Instance->Render.Running  = 0;
    Instance->Capture.Running = 0;
    Instance->JackConnected   = 0;
    Instance->JackOwner       = NULL;
    Instance->Seq++;
    KeReleaseSpinLock(&Instance->Lock, irql);
}

NONPAGED_CODE_SEG
static VOID BridgeLockedSetStream(_In_ PBRIDGE_DIR Dir,
                                  _In_ PBRIDGE_INSTANCE Instance,
                                  _In_ ULONG Running,
                                  _In_ ULONG Rate,
                                  _In_ ULONG PeriodBytes)
{
    KIRQL irql;
    KeAcquireSpinLock(&Instance->Lock, &irql);
    Dir->Running     = Running;
    Dir->Rate        = Rate;
    Dir->PeriodBytes = PeriodBytes;
    Instance->Seq++;
    KeReleaseSpinLock(&Instance->Lock, irql);
}

// Returns the PREVIOUS connected state, so the caller can tell whether
// it changed without reading the field again outside the lock.
NONPAGED_CODE_SEG
static ULONG BridgeLockedSetJack(_In_ PBRIDGE_INSTANCE Instance,
                                 _In_ ULONG Connected,
                                 _In_opt_ WDFFILEOBJECT Owner)
{
    KIRQL irql;
    ULONG was;
    KeAcquireSpinLock(&Instance->Lock, &irql);
    was = Instance->JackConnected;
    Instance->JackConnected = Connected ? 1 : 0;
    Instance->JackOwner     = Connected ? Owner : NULL;
    Instance->Seq++;
    KeReleaseSpinLock(&Instance->Lock, irql);
    return was;
}

NONPAGED_CODE_SEG
static ULONG BridgeLockedGetSeq(_In_ PBRIDGE_INSTANCE Instance)
{
    KIRQL irql;
    ULONG seq;
    KeAcquireSpinLock(&Instance->Lock, &irql);
    seq = Instance->Seq;
    KeReleaseSpinLock(&Instance->Lock, irql);
    return seq;
}

_Use_decl_annotations_
NTSTATUS
BridgeEvtJackRetrievePresence(
    ACXJACK     Jack,
    PBOOLEAN    IsConnected
)
{
    PBRIDGE_JACK_CONTEXT ctx = GetBridgeJackContext(Jack);
    ULONG connected = 0;

    if (ctx != NULL && ctx->Instance != NULL)
    {
        connected = BridgeLockedGetJack(ctx->Instance);
    }
    *IsConnected = connected ? TRUE : FALSE;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
VOID
BridgeInstanceUnregister(
    PBRIDGE_INSTANCE Instance
)
{

    if (Instance == NULL || g_TableLock == NULL)
    {
        return;
    }

    WdfWaitLockAcquire(g_TableLock, NULL);

    //
    // Run the dispatcher down FIRST. After this returns no lookup can
    // succeed and nobody is inside an IOCTL holding this instance, so
    // everything below happens with no reader. Requests that were
    // forwarded into the queues before the wait are drained here;
    // nothing can be forwarded after it. The jack ref is waited too:
    // ReleaseHardware normally did that already (idempotent), but a
    // node whose PrepareHardware failed never got there, and the next
    // register's re-initialise needs the ref in the run-down state.
    //
    ExWaitForRundownProtectionRelease(&Instance->Rundown);
    ExWaitForRundownProtectionRelease(&Instance->JackRundown);

    InterlockedExchange(&Instance->InUse, 0);

    BridgeLockedShutdown(Instance);

    BridgeDrainQueue(Instance->Render.Queue,  STATUS_DEVICE_REMOVED);
    BridgeDrainQueue(Instance->Capture.Queue, STATUS_DEVICE_REMOVED);
    BridgeDrainQueue(Instance->WaitQueue,     STATUS_DEVICE_REMOVED);

    Instance->RenderJack  = NULL;
    Instance->CaptureJack = NULL;
    Instance->Device      = NULL;

    //
    // Last instance takes the control device with it, so the driver can
    // unload and the next node binds to the package on disk, not to the
    // image in memory. Device cleanup runs at PASSIVE_LEVEL. NOT while a
    // handle is open: the name would outlive the delete and refuse the
    // next node (g_OpenHandles). The last handle's close deletes it then.
    //
    if (InterlockedDecrement(&g_InstanceCount) == 0 &&
        InterlockedCompareExchange(&g_OpenHandles, 0, 0) == 0)
    {
        BridgeControlDelete();
    }

    WdfWaitLockRelease(g_TableLock);
}

//
// ---------------------------------------------------------------------
// Stream state
// ---------------------------------------------------------------------
//

//
// NOT paged: the stream timer reads this at DISPATCH_LEVEL.
//
_Use_decl_annotations_
LONG
BridgeGetClockPpm(
    PBRIDGE_INSTANCE Instance,
    BOOLEAN          IsCapture
)
{
    PBRIDGE_DIR dir;

    if (Instance == NULL)
    {
        return 0;
    }
    dir = IsCapture ? &Instance->Capture : &Instance->Render;
    return InterlockedCompareExchange(&dir->ClockPpm, 0, 0);
}

_Use_decl_annotations_
PAGED_CODE_SEG
VOID
BridgeStreamState(
    PBRIDGE_INSTANCE Instance,
    BOOLEAN          IsCapture,
    ULONG            Running,
    ULONG            Rate,
    ULONG            PeriodBytes
)
{
    PBRIDGE_DIR dir;
    WDFREQUEST  request;

    PAGED_CODE();

    if (Instance == NULL)
    {
        return;
    }

    dir = IsCapture ? &Instance->Capture : &Instance->Render;

    BridgeLockedSetStream(dir, Instance, Running, Rate, PeriodBytes);

    //
    // Wake every waiter with the new state.
    //
    while (NT_SUCCESS(WdfIoQueueRetrieveNextRequest(Instance->WaitQueue, &request)))
    {
        BridgeCompleteWithState(request, Instance);
    }

    //
    // A stream that stopped releases the agent's pended audio requests
    // with zero bytes, so a waiting agent is never stuck on a dead
    // stream. It learns why from WAIT_STATE.
    //
    if (!Running)
    {
        while (NT_SUCCESS(WdfIoQueueRetrieveNextRequest(dir->Queue, &request)))
        {
            WdfRequestCompleteWithInformation(request, STATUS_SUCCESS, 0);
        }
    }
}

//
// ---------------------------------------------------------------------
// Data path (DISPATCH_LEVEL)
// ---------------------------------------------------------------------
//

_Use_decl_annotations_
VOID
BridgeRenderPacket(
    PBRIDGE_INSTANCE Instance,
    PVOID            Packet,
    ULONG            Bytes
)
{
    WDFREQUEST  request;
    WDFMEMORY   mem;
    PVOID       dst;
    size_t      cb = 0;
    NTSTATUS    status;

    if (Instance == NULL)
    {
        return;
    }

    Instance->Render.Packets++;

    if (!NT_SUCCESS(WdfIoQueueRetrieveNextRequest(Instance->Render.Queue, &request)))
    {
        Instance->Render.Starved++;
        return;
    }

    status = WdfRequestRetrieveOutputMemory(request, &mem);
    if (!NT_SUCCESS(status))
    {
        WdfRequestComplete(request, status);
        return;
    }

    dst = WdfMemoryGetBuffer(mem, &cb);
    if (dst == NULL)
    {
        WdfRequestComplete(request, STATUS_INVALID_USER_BUFFER);
        return;
    }

    if (cb > Bytes)
    {
        cb = Bytes;
    }
    RtlCopyMemory(dst, Packet, cb);
    WdfRequestCompleteWithInformation(request, STATUS_SUCCESS, cb);
}

_Use_decl_annotations_
VOID
BridgeCapturePacket(
    PBRIDGE_INSTANCE Instance,
    PVOID            Packet,
    ULONG            Bytes
)
{
    WDFREQUEST  request;
    WDFMEMORY   mem;
    PVOID       src;
    size_t      cb = 0;
    NTSTATUS    status;

    if (Instance == NULL)
    {
        RtlZeroMemory(Packet, Bytes);
        return;
    }

    Instance->Capture.Packets++;

    if (!NT_SUCCESS(WdfIoQueueRetrieveNextRequest(Instance->Capture.Queue, &request)))
    {
        Instance->Capture.Starved++;
        RtlZeroMemory(Packet, Bytes);
        return;
    }

    //
    // METHOD_IN_DIRECT: the caller's data buffer is the MDL-described
    // "output" buffer, which the driver READS.
    //
    status = WdfRequestRetrieveOutputMemory(request, &mem);
    if (!NT_SUCCESS(status))
    {
        RtlZeroMemory(Packet, Bytes);
        WdfRequestComplete(request, status);
        return;
    }

    src = WdfMemoryGetBuffer(mem, &cb);
    if (src == NULL)
    {
        RtlZeroMemory(Packet, Bytes);
        WdfRequestComplete(request, STATUS_INVALID_USER_BUFFER);
        return;
    }

    if (cb > Bytes)
    {
        cb = Bytes;
    }
    RtlCopyMemory(Packet, src, cb);
    if (cb < Bytes)
    {
        RtlZeroMemory((PUCHAR)Packet + cb, Bytes - cb);
    }
    WdfRequestCompleteWithInformation(request, STATUS_SUCCESS, cb);
}

//
// Set jack presence and tell ACX if it changed. `Owner` is the handle
// that plugged it (NULL when unplugging).
//
static
VOID
BridgeSetJackState(
    _In_ PBRIDGE_INSTANCE Instance,
    _In_ ULONG            Connected,
    _In_opt_ WDFFILEOBJECT Owner
)
{
    ULONG   was;
    ULONG   now;
    ACXJACK render  = NULL;
    ACXJACK capture = NULL;

    was = BridgeLockedSetJack(Instance, Connected ? 1u : 0u, Owner);
    now = Connected ? 1u : 0u;

    if (was == now)
    {
        return;
    }

    //
    // The ACX notification has no IRQL annotation and is treated as
    // PASSIVE-only, so it cannot be made under the spin lock. Hold the
    // jack rundown across it instead: BridgeInstanceDetachJacks waits
    // this out before the circuits - and with them the jacks - go. A
    // failed acquire means the jacks are already on their way out; the
    // state was still recorded above, which is all a departing node
    // needs.
    //
    if (!ExAcquireRundownProtection(&Instance->JackRundown))
    {
        return;
    }
    BridgeLockedGetJackHandles(Instance, &render, &capture);
    if (render  != NULL) AcxJackChangeStateNotification(render);
    if (capture != NULL) AcxJackChangeStateNotification(capture);
    ExReleaseRundownProtection(&Instance->JackRundown);
}

_Use_decl_annotations_
VOID
BridgeInstanceAttachJack(
    PBRIDGE_INSTANCE Instance,
    ACXJACK          Jack,
    BOOLEAN          IsCapture
)
{
    BridgeLockedSetJackHandle(Instance, IsCapture, Jack);
}

_Use_decl_annotations_
PAGED_CODE_SEG
VOID
BridgeInstanceDetachJacks(
    PBRIDGE_INSTANCE Instance
)
{
    PAGED_CODE();

    //
    // From Codec_EvtDeviceReleaseHardware, BEFORE AcxDeviceRemoveCircuit:
    // PAGED and PASSIVE, and guaranteed by WDF to precede the jacks'
    // deletion. After the wait no notification is in flight and none
    // can start; then the handles go. Idempotent, so unregister can
    // call it again for a node that never reached ReleaseHardware.
    //
    ExWaitForRundownProtectionRelease(&Instance->JackRundown);
    BridgeLockedSetJackHandle(Instance, FALSE, NULL);
    BridgeLockedSetJackHandle(Instance, TRUE,  NULL);
}

//
// EvtCleanupCallback on each ACXJACK. Belt to the braces above: if a
// jack ever goes without ReleaseHardware having detached it, the
// handle is forgotten here rather than left dangling. No wait - WDF
// may run a cleanup callback at DISPATCH_LEVEL - just the compare-and-
// clear under the spin lock.
//
_Use_decl_annotations_
VOID
BridgeEvtJackCleanup(
    WDFOBJECT Object
)
{
    PBRIDGE_JACK_CONTEXT ctx = GetBridgeJackContext((ACXJACK)Object);

    if (ctx != NULL && ctx->Instance != NULL)
    {
        BridgeLockedClearJack(ctx->Instance, (ACXJACK)Object);
    }
}

//
// A control-device handle is opened: counted (g_OpenHandles), nothing else.
//
_Use_decl_annotations_
VOID
BridgeEvtDeviceFileCreate(
    WDFDEVICE     Device,
    WDFREQUEST    Request,
    WDFFILEOBJECT FileObject
)
{
    UNREFERENCED_PARAMETER(Device);
    UNREFERENCED_PARAMETER(FileObject);

    InterlockedIncrement(&g_OpenHandles);
    WdfRequestComplete(Request, STATUS_SUCCESS);
}

//
// The last reference to a handle is gone. If it was the last handle and no
// node is left, the control device can go now - from a work item, which
// holds a reference on the device object until it has run, so the driver
// cannot unload under it. An allocation failure leaves the device until
// the next node's removal or a reboot: what every build before this one
// did with an open handle, and nothing worse.
//
_Use_decl_annotations_
VOID
BridgeEvtFileClose(
    WDFFILEOBJECT FileObject
)
{
    PIO_WORKITEM item;

    if (InterlockedDecrement(&g_OpenHandles) != 0 ||
        InterlockedCompareExchange(&g_InstanceCount, 0, 0) != 0)
    {
        return;
    }
    item = IoAllocateWorkItem(WdfDeviceWdmGetDeviceObject(WdfFileObjectGetDevice(FileObject)));
    if (item == NULL)
    {
        return;
    }
    IoQueueWorkItem(item, BridgeControlReapWork, DelayedWorkQueue, item);
}

//
// Delete the control device if, NOW and under the table lock, there is
// still no node and no handle. A node registered or a handle opened since
// the close keeps it; a delete already done leaves nothing to do.
//
_Use_decl_annotations_
PAGED_CODE_SEG
VOID
BridgeControlReapWork(
    PDEVICE_OBJECT DeviceObject,
    PVOID          Context
)
{
    UNREFERENCED_PARAMETER(DeviceObject);

    PAGED_CODE();

    if (g_TableLock != NULL)
    {
        WdfWaitLockAcquire(g_TableLock, NULL);
        if (InterlockedCompareExchange(&g_InstanceCount, 0, 0) == 0 &&
            InterlockedCompareExchange(&g_OpenHandles, 0, 0) == 0)
        {
            BridgeControlDelete();
        }
        WdfWaitLockRelease(g_TableLock);
    }
    if (Context != NULL)                   // always the item (BridgeEvtFileClose)
    {
        IoFreeWorkItem((PIO_WORKITEM)Context);
    }
}

//
// A control-device handle is going away. Any jack it plugged is
// unplugged, and its pended requests are cancelled by WDF on its own.
//
_Use_decl_annotations_
VOID
BridgeEvtFileCleanup(
    WDFFILEOBJECT FileObject
)
{
    ULONG i;

    for (i = 0; i < EMUBRIDGE_MAX_INSTANCES; ++i)
    {
        PBRIDGE_INSTANCE inst = BridgeLookup(i);
        if (inst == NULL)
        {
            continue;
        }
        if (inst->JackOwner == FileObject)
        {
            BridgeSetJackState(inst, 0, NULL);
        }
        BridgeRelease(inst);
    }
}

//
// ---------------------------------------------------------------------
// IOCTL dispatch (PASSIVE_LEVEL, control device default queue)
// ---------------------------------------------------------------------
//

_Use_decl_annotations_
VOID
BridgeEvtIoDeviceControl(
    WDFQUEUE   Queue,
    WDFREQUEST Request,
    size_t     OutputBufferLength,
    size_t     InputBufferLength,
    ULONG      IoControlCode
)
{
    NTSTATUS            status;
    PBRIDGE_INSTANCE    inst = NULL;

    UNREFERENCED_PARAMETER(Queue);
    UNREFERENCED_PARAMETER(OutputBufferLength);
    UNREFERENCED_PARAMETER(InputBufferLength);

    //
    // `inst` is a HELD instance (BridgeLookup) or NULL. Every exit from
    // the switch releases it: the `break` paths through the single
    // release below, the pended paths explicitly before their return.
    // ENUM holds each slot only for the copy and leaves `inst` NULL.
    //
    switch (IoControlCode)
    {
    case IOCTL_EMUBRIDGE_ENUM:
    {
        EmuBridgeEnum*  out = NULL;
        ULONG           i;

        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(EmuBridgeEnum), (PVOID*)&out, NULL);
        if (!NT_SUCCESS(status))
        {
            break;
        }
        RtlZeroMemory(out, sizeof(*out));
        out->struct_size = sizeof(*out);
        for (i = 0; i < EMUBRIDGE_MAX_INSTANCES; ++i)
        {
            EmuBridgeInfo*   info = &out->inst[i];
            PBRIDGE_INSTANCE slot;

            info->struct_size = sizeof(*info);
            info->instance = i;
            slot = BridgeLookup(i);
            if (slot != NULL)
            {
                info->present = 1;
                RtlCopyMemory(info->instance_id, slot->InstanceId, sizeof(info->instance_id));
                RtlCopyMemory(info->name, slot->Name, sizeof(info->name));
                out->count++;
                BridgeRelease(slot);
            }
        }
        WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, sizeof(*out));
        return;
    }

    case IOCTL_EMUBRIDGE_READ_RENDER:
    case IOCTL_EMUBRIDGE_WRITE_CAPTURE:
    {
        EmuBridgeSelect* sel = NULL;

        status = WdfRequestRetrieveInputBuffer(Request, sizeof(EmuBridgeSelect), (PVOID*)&sel, NULL);
        if (!NT_SUCCESS(status))
        {
            break;
        }
        inst = BridgeLookup(sel->instance);
        if (inst == NULL)
        {
            status = STATUS_NO_SUCH_DEVICE;
            break;
        }
        status = WdfRequestForwardToIoQueue(Request,
            (IoControlCode == IOCTL_EMUBRIDGE_READ_RENDER) ? inst->Render.Queue : inst->Capture.Queue);
        if (!NT_SUCCESS(status))
        {
            break;
        }
        BridgeRelease(inst);
        return;     // pended
    }

    case IOCTL_EMUBRIDGE_WAIT_STATE:
    {
        EmuBridgeWait*  in = NULL;
        ULONG           seq;

        status = WdfRequestRetrieveInputBuffer(Request, sizeof(EmuBridgeWait), (PVOID*)&in, NULL);
        if (!NT_SUCCESS(status))
        {
            break;
        }
        inst = BridgeLookup(in->instance);
        if (inst == NULL)
        {
            status = STATUS_NO_SUCH_DEVICE;
            break;
        }

        seq = BridgeLockedGetSeq(inst);

        if (seq != in->seq_seen)
        {
            BridgeCompleteWithState(Request, inst);
            BridgeRelease(inst);
            return;
        }

        status = WdfRequestForwardToIoQueue(Request, inst->WaitQueue);
        if (!NT_SUCCESS(status))
        {
            break;
        }

        //
        // Close the window between the Seq read above and the forward.
        // A transition in that gap bumped Seq and drained WaitQueue while
        // this request was not yet in it, so nothing would ever complete
        // it: the agent hangs until the NEXT transition, which for an
        // idle endpoint is never. Re-read Seq now that the request is
        // parked; if it moved, drain the queue ourselves exactly as the
        // notifiers do. A transition landing after the forward drains us
        // itself, and the second drain here finds an empty queue.
        //
        if (BridgeLockedGetSeq(inst) != seq)
        {
            WDFREQUEST waiter;
            while (NT_SUCCESS(WdfIoQueueRetrieveNextRequest(inst->WaitQueue, &waiter)))
            {
                BridgeCompleteWithState(waiter, inst);
            }
        }
        BridgeRelease(inst);
        return;     // pended (or just completed above)
    }

    case IOCTL_EMUBRIDGE_SET_JACK:
    {
        EmuBridgeJack*  in = NULL;

        status = WdfRequestRetrieveInputBuffer(Request, sizeof(EmuBridgeJack), (PVOID*)&in, NULL);
        if (!NT_SUCCESS(status))
        {
            break;
        }
        inst = BridgeLookup(in->instance);
        if (inst == NULL)
        {
            status = STATUS_NO_SUCH_DEVICE;
            break;
        }

        //
        // ACX re-queries presence through BridgeEvtJackRetrievePresence
        // and the endpoint builder flips the endpoint between active and
        // "Not plugged in". The plugging handle is remembered so its
        // close unplugs (BridgeEvtFileCleanup).
        //
        BridgeSetJackState(inst, in->connected, WdfRequestGetFileObject(Request));
        status = STATUS_SUCCESS;
        break;
    }

    case IOCTL_EMUBRIDGE_SET_CLOCK:
    {
        EmuBridgeClock* in = NULL;
        PBRIDGE_DIR     dir;
        LONG            ppm;

        status = WdfRequestRetrieveInputBuffer(Request, sizeof(EmuBridgeClock), (PVOID*)&in, NULL);
        if (!NT_SUCCESS(status))
        {
            break;
        }
        inst = BridgeLookup(in->instance);
        if (inst == NULL)
        {
            status = STATUS_NO_SUCH_DEVICE;
            break;
        }

        //
        // Clamp HERE, not in the caller. A trim past a few hundred ppm
        // is a runaway servo rather than a clock difference, and this
        // is the last place that can refuse to pitch-shift the audio.
        //
        ppm = in->ppm;
        if (ppm >  EMUBRIDGE_CLOCK_PPM_MAX) ppm =  EMUBRIDGE_CLOCK_PPM_MAX;
        if (ppm < -EMUBRIDGE_CLOCK_PPM_MAX) ppm = -EMUBRIDGE_CLOCK_PPM_MAX;

        dir = in->is_capture ? &inst->Capture : &inst->Render;
        InterlockedExchange(&dir->ClockPpm, ppm);
        status = STATUS_SUCCESS;
        break;
    }

    default:
        status = STATUS_INVALID_DEVICE_REQUEST;
        break;
    }

    if (inst != NULL)
    {
        BridgeRelease(inst);
    }
    WdfRequestComplete(Request, status);
}
