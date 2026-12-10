/*++

Copyright (c) Microsoft Corporation.  All rights reserved.

    THIS CODE AND INFORMATION IS PROVIDED "AS IS" WITHOUT WARRANTY OF ANY
    KIND, EITHER EXPRESSED OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE
    IMPLIED WARRANTIES OF MERCHANTABILITY AND/OR FITNESS FOR A PARTICULAR
    PURPOSE.

Module Name:

    Public.h

Abstract:

    Contains structure definitions and function prototypes for the driver
    that are public. 

Environment:

    Kernel mode

--*/

/* make prototypes usable from C++ */
#ifdef __cplusplus
extern "C" {
#endif

#include <initguid.h>
#include <ntddk.h>
#include <ntstrsafe.h>
#include <ntintsafe.h>
#include "Trace.h"

#include <wdf.h>
#include <acx.h>

#define PAGED_CODE_SEG __declspec(code_seg("PAGE"))
#define INIT_CODE_SEG __declspec(code_seg("INIT"))

// Number of msec for idle timeout.
#define IDLE_POWER_TIMEOUT 5000

extern RECORDER_LOG g_AudioDspLog;
extern RECORDER_LOG g_AudioDspMcLog;

//
// Define CODEC device context.
//
struct _BRIDGE_INSTANCE;

typedef struct _CODEC_DEVICE_CONTEXT {
    ACXCIRCUIT      Render;
    ACXCIRCUIT      Capture;
    WDF_TRI_STATE   ExcludeD3Cold;
    struct _BRIDGE_INSTANCE* Bridge;    // this device's slot in the bridge instance table
} CODEC_DEVICE_CONTEXT, * PCODEC_DEVICE_CONTEXT;

//
// Codec driver prototypes.
//
EVT_WDF_DRIVER_DEVICE_ADD           Codec_EvtBusDeviceAdd;
DRIVER_INITIALIZE                   DriverEntry;
EVT_WDF_DRIVER_UNLOAD               AudioCodecDriverUnload;

//
// Codec device callbacks.
//
EVT_WDF_DEVICE_PREPARE_HARDWARE     Codec_EvtDevicePrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE     Codec_EvtDeviceReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY             Codec_EvtDeviceD0Entry;
EVT_WDF_DEVICE_D0_EXIT              Codec_EvtDeviceD0Exit;
EVT_WDF_DEVICE_CONTEXT_CLEANUP      Codec_EvtDeviceContextCleanup;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(CODEC_DEVICE_CONTEXT, GetCodecDeviceContext)

//
// Driver prototypes.
//
DRIVER_INITIALIZE DriverEntry;


/* make internal prototypes usable from C++ */
#ifdef __cplusplus
}
#endif

// Used to store the registry settings path for the driver:
extern UNICODE_STRING g_RegistryPath;

// Driver tag name:
extern ULONG DeviceDriverTag;

// The idle timeout in msec for power policy structure:
extern ULONG IdleTimeoutMsec;


__drv_requiresIRQL(PASSIVE_LEVEL)
PAGED_CODE_SEG
NTSTATUS
CopyRegistrySettingsPath(
    _In_ PUNICODE_STRING RegistryPath
);

PAGED_CODE_SEG
NTSTATUS
Codec_SetPowerPolicy(
    _In_ WDFDEVICE      Device
);

PAGED_CODE_SEG
NTSTATUS
CodecR_AddStaticRender(
    _In_ WDFDEVICE              Device,
    _In_ const GUID *           ComponentGuid,
    _In_ const UNICODE_STRING * CircuitName
);

PAGED_CODE_SEG
NTSTATUS
CodecC_AddStaticCapture(
    _In_ WDFDEVICE              Device,
    _In_ const GUID *           ComponentGuid,
    _In_ const GUID  *          MicCustomName,
    _In_ const UNICODE_STRING * CircuitName
);
