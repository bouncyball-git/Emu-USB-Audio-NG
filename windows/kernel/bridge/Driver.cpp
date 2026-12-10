/*++

Copyright (c) Microsoft Corporation.  All rights reserved.

Module Name:

    Driver.cpp

Abstract:

    This file contains the driver entry points and callbacks.

Environment:

    Kernel-mode Driver Framework

--*/

#include "public.h"
#include "cpp_utils.h"
#include "Bridge.h"

#ifndef __INTELLISENSE__
#include "driver.tmh"
#endif

_Use_decl_annotations_
void AudioCodecDriverUnload(
    _In_ WDFDRIVER Driver
)
{
    PAGED_CODE();

    if (!Driver)
    {
        ASSERT(FALSE);
        return;
    }

    //
    // The control device is never deleted by the framework on its own;
    // the driver cannot unload while it exists.
    //
    BridgeControlDelete();

    WPP_CLEANUP(WdfDriverWdmGetDriverObject(Driver));

    if (g_RegistryPath.Buffer != nullptr)
    {
        ExFreePool(g_RegistryPath.Buffer);
        RtlZeroMemory(&g_RegistryPath, sizeof(g_RegistryPath));
    }

    return;
}

//
// WHICH STEP OF DriverEntry FAILED, AND WITH WHAT STATUS (2026-10-15).
//
// A failed DriverEntry reaches the rest of the system only as
// STATUS_FAILED_DRIVER_ENTRY - Device Manager's problem code 37, Kernel-PnP
// event 219 - and the step and its real status are lost. On a machine with
// no kernel debugger attached (a user's, a test notebook) there is no other
// way to see them: measured on Windows 10 22H2, code 37 and nothing else.
// So they are left in the driver's own service key, readable by anyone:
//
//   LoadFailStep    1 registry path copy    3 AcxDriverInitialize
//                   2 WdfDriverCreate       4 instance table
//                   5 the ACX bound to lacks a function this driver calls
//   LoadFailStatus  that step's NTSTATUS
//
// And on EVERY load, what the ACX stub bound to (DriverEntry, before its
// first ACX call):
//   AcxHigherThanFramework  1 = built for a newer ACX than this Windows has
//   AcxFunctionCount        functions that ACX really provides (only
//                           meaningful when the above is 1)
//
// A load that succeeds removes both. Best effort and silent: a breadcrumb
// that cannot be written must not change what DriverEntry returns.
//
INIT_CODE_SEG
static VOID
BridgeRecordLoad(
    _In_ PUNICODE_STRING RegistryPath,
    _In_ ULONG           Step,
    _In_ NTSTATUS        Status
)
{
    OBJECT_ATTRIBUTES   oa;
    HANDLE              key = NULL;
    UNICODE_STRING      stepName;
    UNICODE_STRING      statusName;

    PAGED_CODE();

    RtlInitUnicodeString(&stepName,   L"LoadFailStep");
    RtlInitUnicodeString(&statusName, L"LoadFailStatus");
    InitializeObjectAttributes(&oa, RegistryPath,
                               OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE,
                               NULL, NULL);
    if (!NT_SUCCESS(ZwOpenKey(&key, KEY_SET_VALUE, &oa)))
    {
        return;
    }
    if (Step == 0)
    {
        (VOID)ZwDeleteValueKey(key, &stepName);
        (VOID)ZwDeleteValueKey(key, &statusName);
    }
    else
    {
        ULONG code = (ULONG)Status;
        (VOID)ZwSetValueKey(key, &stepName,   0, REG_DWORD, &Step, sizeof(Step));
        (VOID)ZwSetValueKey(key, &statusName, 0, REG_DWORD, &code, sizeof(code));
    }
    ZwClose(key);
}

//
// EVERY ACX FUNCTION THIS DRIVER CALLS - and only those.
//
// On an ACX older than the headers (Windows 10's has 210 of the 221
// functions of the 1.1 table, measured 2026-10-15) a call past the end of
// its table jumps through an empty slot: a bugcheck. DriverEntry checks each
// of these is there before anything calls into ACX (BridgeAcxCallsPresent).
// kernel/bridge/build.ps1 FAILS THE BUILD if the source calls an ACX
// function missing from this list, so a new call cannot slip past it.
//
#define BRIDGE_ACX_CALLS(X) \
    X(AcxCircuitInitAllocate) \
    X(AcxCircuitInitFree) \
    X(AcxCircuitInitSetComponentId) \
    X(AcxCircuitInitAssignName) \
    X(AcxCircuitInitSetCircuitType) \
    X(AcxCircuitInitSetAcxCircuitPnpPowerCallbacks) \
    X(AcxCircuitInitAssignAcxCreateStreamCallback) \
    X(AcxCircuitCreate) \
    X(AcxCircuitAddPins) \
    X(AcxDataFormatCreate) \
    X(AcxDataFormatGetBlockAlign) \
    X(AcxDataFormatGetSampleRate) \
    X(AcxDataFormatGetAverageBytesPerSec) \
    X(AcxDataFormatListAddDataFormat) \
    X(AcxDeviceInitInitialize) \
    X(AcxDeviceInitialize) \
    X(AcxDeviceAddCircuit) \
    X(AcxDeviceRemoveCircuit) \
    X(AcxDeviceGetCurrentDxExitLatency) \
    X(AcxDriverInitialize) \
    X(AcxPinCreate) \
    X(AcxPinAddJacks) \
    X(AcxPinGetRawDataFormatList) \
    X(AcxPinGetType) \
    X(AcxJackCreate) \
    X(AcxJackChangeStateNotification) \
    X(AcxStreamInitAssignAcxStreamCallbacks) \
    X(AcxStreamInitAssignAcxRtStreamCallbacks) \
    X(AcxStreamInitSetAcxRtStreamSupportsNotifications) \
    X(AcxRtStreamCreate) \
    X(AcxRtStreamNotifyPacketComplete)

#define BRIDGE_ACX_PRESENT(Fn) && ACX_IS_FUNCTION_AVAILABLE(Fn)

INIT_CODE_SEG
static BOOLEAN
BridgeAcxCallsPresent(VOID)
{
    PAGED_CODE();
    return TRUE BRIDGE_ACX_CALLS(BRIDGE_ACX_PRESENT);
}

INIT_CODE_SEG
static VOID
BridgeSetDword(
    _In_ PUNICODE_STRING RegistryPath,
    _In_ PCWSTR          Name,
    _In_ ULONG           Value
)
{
    OBJECT_ATTRIBUTES   oa;
    HANDLE              key = NULL;
    UNICODE_STRING      name;

    PAGED_CODE();

    RtlInitUnicodeString(&name, Name);
    InitializeObjectAttributes(&oa, RegistryPath,
                               OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE,
                               NULL, NULL);
    if (!NT_SUCCESS(ZwOpenKey(&key, KEY_SET_VALUE, &oa)))
    {
        return;
    }
    (VOID)ZwSetValueKey(key, &name, 0, REG_DWORD, &Value, sizeof(Value));
    ZwClose(key);
}

INIT_CODE_SEG
NTSTATUS
DriverEntry(
    _In_ PDRIVER_OBJECT  DriverObject,
    _In_ PUNICODE_STRING RegistryPath
)
/*++

Routine Description:
    DriverEntry initializes the driver and is the first routine called by the
    system after the driver is loaded. DriverEntry specifies the other entry
    points in the function driver, such as EvtDevice and DriverUnload.

Parameters Description:

    DriverObject - represents the instance of the function driver that is loaded
    into memory. DriverEntry must initialize members of DriverObject before it
    returns to the caller. DriverObject is allocated by the system before the
    driver is loaded, and it is released by the system after the system unloads
    the function driver from memory.

    RegistryPath - represents the driver specific path in the Registry.
    The function driver can use the path to store driver related data between
    reboots. The path does not store hardware instance specific data.

Return Value:

    STATUS_SUCCESS if successful,
    STATUS_UNSUCCESSFUL otherwise.

--*/
{
    WDF_DRIVER_CONFIG           wdfCfg;
    ACX_DRIVER_CONFIG           acxCfg;
    WDFDRIVER                   driver;
    NTSTATUS                    status = STATUS_SUCCESS;
    WDF_OBJECT_ATTRIBUTES       attributes;

    PAGED_CODE();
    WPP_INIT_TRACING(DriverObject, RegistryPath);

    auto exit = scope_exit([&status, &DriverObject]() {
        if (!NT_SUCCESS(status))
        {
            WPP_CLEANUP(DriverObject);

            if (g_RegistryPath.Buffer != nullptr)
            {
                ExFreePool(g_RegistryPath.Buffer);
                RtlZeroMemory(&g_RegistryPath, sizeof(g_RegistryPath));
            }
        }
        });

    // Plain checks that ASSIGN `status`, not the RETURN_NTSTATUS_IF_FAILED
    // macro: that macro returns its own local, so the scope_exit above,
    // which keys on `status`, never saw a failure and never cleaned up -
    // WPP and the registry-path copy leaked on every failed load
    // (audit A9).
    // THE ACX THIS DRIVER WAS BOUND TO, before anything calls into it.
    //
    // ACX_MINIMUM_VERSION_REQUIRED=0 (vcxproj) lets the loader bind to an
    // ACX older than the 1.1 headers - Windows 10's. The stub then reports
    // whether that happened and how many functions that ACX really has.
    // Every ACX call jumps through that table, so a call past its end is a
    // jump through an empty slot: a bugcheck, and on a machine with
    // bus-powered boxes a power cut to them. Refuse to load instead unless
    // EVERY function this driver calls is there (BRIDGE_ACX_CALLS). A
    // whole-table demand was tried first and refused Windows 10, whose
    // ACX has 210 of the 221 - while the highest this driver calls is
    // index 170 (AcxRtStreamNotifyPacketComplete). The count is recorded
    // either way.
    BridgeSetDword(RegistryPath, L"AcxHigherThanFramework",
                   AcxClientVersionHigherThanFramework ? 1u : 0u);
    BridgeSetDword(RegistryPath, L"AcxFunctionCount", AcxFunctionCount);
    if (!BridgeAcxCallsPresent())
    {
        status = STATUS_NOT_SUPPORTED;
        BridgeRecordLoad(RegistryPath, 5, status);
        return status;
    }

    status = CopyRegistrySettingsPath(RegistryPath);
    if (!NT_SUCCESS(status))
    {
        BridgeRecordLoad(RegistryPath, 1, status);
        return status;
    }

    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);

    WDF_DRIVER_CONFIG_INIT(&wdfCfg, Codec_EvtBusDeviceAdd);
    wdfCfg.EvtDriverUnload = AudioCodecDriverUnload;

    //
    // Create a framework driver object to represent our driver.
    //
    status = WdfDriverCreate(DriverObject, RegistryPath, &attributes, &wdfCfg, &driver);
    if (!NT_SUCCESS(status))
    {
        BridgeRecordLoad(RegistryPath, 2, status);
        return status;
    }

    //
    // Initializing the ACX driver configuration struct which contains size and flags
    // elements. 
    //
    ACX_DRIVER_CONFIG_INIT(&acxCfg);

    // 
    // The driver calls this DDI in its DriverEntry callback after creating the WDF driver
    // object. ACX uses this call to apply any post driver settings.
    //
    status = AcxDriverInitialize(driver, &acxCfg);
    if (!NT_SUCCESS(status))
    {
        BridgeRecordLoad(RegistryPath, 3, status);
        return status;
    }

    //
    // The instance table. The control device the agent talks to
    // (\\.\EmusbkBridge) is created with the first device node and
    // deleted with the last - see Bridge.h for why not here.
    //
    status = BridgeTableInit(driver);
    if (!NT_SUCCESS(status))
    {
        BridgeRecordLoad(RegistryPath, 4, status);
        return status;
    }

    BridgeRecordLoad(RegistryPath, 0, STATUS_SUCCESS);   // loaded: clear any old record
    return status;
}
