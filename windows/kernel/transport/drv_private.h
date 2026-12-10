/*! \file drv_private.h
*/

#ifndef __KUSB_PRIVATE_H__
#define __KUSB_PRIVATE_H__

#pragma warning(disable:4200)  //
#pragma warning(disable:4201)  // nameless struct/union
#pragma warning(disable:4214)  // bit field types other than int

#include <initguid.h>
#include <ntddk.h>
#include <ntintsafe.h>
#include "usbdi.h"
#include "usbdlib.h"

#include "drv_api.h"

#pragma warning(default:4200)
#pragma warning(default:4201)
#pragma warning(default:4214)

#include <wdf.h>
#include <wdfusb.h>
#include <wchar.h>

/////////////////////////////////////////////////////////////////////
// Global/shared includes
#include "drv_version.h"
#include "drv_debug.h"
#include "emusbk_shared.h"
#include "emusbk_ioctl.h"
/////////////////////////////////////////////////////////////////////

#define POOL_TAG (ULONG) 'KBSU'

// declared in drv_driver.c; set the default there.
extern ULONG DebugLevel;

#undef ExAllocatePool
#define ExAllocatePool(type, size) ExAllocatePoolWithTag(type, size, POOL_TAG)

// Max pipe/power/device policies.

// These are pre-allocated to device context space.
#define LIBUSB_MAX_INTERFACE_COUNT 32
#define LIBUSB_MAX_ENDPOINT_COUNT  32


// Max allowed transfer size for the default pipe.
#define MAX_CONTROL_TRANSFER_SIZE 4096

#define CONTEXT_SECTION_START

// Declared in drv_general.c.  These are used, primarily, for log messages.
extern CONST PCHAR PipeTypeStrings[8];
extern CONST PCHAR DeviceSpeedStrings[8];
extern CONST PCHAR EndpointDirStrings[2];
extern CONST PCHAR BmRequestDirStrings[2];
extern CONST PCHAR BmRequestTypeStrings[4];
extern CONST PCHAR BmRequestRecipientStrings[4];
extern CONST PCHAR BoolStrings[2];

// Use these safe defines to access the strings above.  They will alwas return a valid
// string pointer so there is no need to check the parameters before hand.
#define GetPipeTypeString(PipeType) PipeTypeStrings[(PipeType) & 0x7]
#define GetDeviceSpeedString(UsbDeviceSpeed) DeviceSpeedStrings[(UsbDeviceSpeed) & 0x7]
#define GetEndpointDirString(EndpointAddress) EndpointDirStrings[((EndpointAddress)>>7) & 0x1]
#define GetBmRequestDirString(BmRequestDir) BmRequestDirStrings[((BmRequestDir)?1:0)]
#define GetBmRequestTypeString(BmRequestType) BmRequestTypeStrings[((BmRequestType) & 0x3)]
#define GetBmRequestRecipientString(BmRequestRecipient) BmRequestRecipientStrings[((BmRequestRecipient) & 0x3)]
#define GetBoolString(TrueOrFalse) BoolStrings[(TrueOrFalse) ? 1:0]

// All Policies (and DeviceInformation) are stored in there own array of ULONGs.  Each ULONG array

// PAGED_CODE()
//
// libusbK replaced the WDK macro with one that LOGS an IRQL violation
// instead of bugchecking on it - and then compiled the logging out
// unless PAGING_ENABLED was defined, which nothing defines, so for the
// life of this driver the macro was a no-op in every build.
//
// NOTHING HERE IS PAGED, despite the pragmas (audit 2 K4; this comment said
// otherwise). The `#pragma alloc_text(PAGE, ...)` lines in drv_device.c sit
// under the same `PAGING_ENABLED`, so every function marked PAGED_CODE() is
// in non-paged memory - the SAFE direction: code called at DISPATCH by
// mistake still runs. Defining PAGING_ENABLED would page them for real, and
// would need each one checked for IRQL first.
//
// Now: the Debug build logs, as libusbK intended; Release stays a
// no-op, as the WDK's own macro is in a free build. Driver Verifier's
// force-IRQL-checking is what actually polices paged code at DISPATCH
// in Release, and it is armed by etc/tools/verify/verify.ps1.
#ifdef PAGED_CODE
#undef PAGED_CODE
#endif
#if DBG
#define PAGED_CODE() \
	{																													\
		if (KeGetCurrentIrql() > APC_LEVEL) {																			\
			DbgPrint("ERROR:%s[%s] Pageable code called at IRQL %d\n",LOG_APPNAME,__FUNCTION__,KeGetCurrentIrql());		\
		}																												\
	}
#else
#define PAGED_CODE() NOP_FUNCTION
#endif


#pragma warning(push)
#pragma warning(disable:4201)	// nonstandard extension used : nameless struct/union
typedef union _PIPE_POLICIES
{
	volatile long values;
	struct
	{
		unsigned int IsoStartLatency : 10;
		unsigned int IsoAlwaysStartAsap: 1;
		unsigned int AutoClearStall: 1;

		unsigned int ResetPipeOnResume: 1;
		unsigned: 19;   // padding — bits freed by the removed policies
	};
} PIPE_POLICIES;
#pragma warning(pop)

// This define in only here so this section and be folded in VStudio. //
#ifdef CONTEXT_SECTION_START

//////////////////////////////////////////////////////////////////////////////
/////////////////////// START OF CONTEXT SECTION /////////////////////////////
//////////////////////////////////////////////////////////////////////////////

typedef struct _PIPE_CONTEXT
{
	volatile WDFQUEUE Queue;					// Pipe queue.
	volatile ULONG TimeoutPolicy;

	BOOLEAN IsValid;							// True only when the pipe exists and is ready.
	BOOLEAN PipePoliciesInitialized;			// True only the first time a PipeID is initialized.
	WDF_USB_PIPE_INFORMATION PipeInformation;	// WDF pipe info.
	WDFUSBPIPE Pipe;							// Pipe handle.

	PIPE_POLICIES Policies;

} PIPE_CONTEXT, *PPIPE_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(PIPE_CONTEXT,
                                   GetPipeContext)

//
// One per USB interface, held in DEVICE_CONTEXT and SHARED by all open
// handles — ClaimedByFileObject is the single-streamer gate, so reading
// this as per-handle state inverts the ownership model.
//
typedef struct _INTERFACE_CONTEXT
{
	WDFUSBINTERFACE Interface;	// Interface handle
	UCHAR InterfaceIndex;		// Interface index
	UCHAR SettingIndex;			// Alt setting selected on UsbInterface
	USB_INTERFACE_DESCRIPTOR InterfaceDescriptor;	// Interface descriptor of current alt setting
	UCHAR PipeCount;								// Number of configured pipes of current alt setting
	PPIPE_CONTEXT PipeContextByIndex[LIBUSB_MAX_ENDPOINT_COUNT];	// Pipe context maps of current intf setting
	PFILE_OBJECT ClaimedByFileObject;				// File object the owns this interface.
} INTERFACE_CONTEXT, *PINTERFACE_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(INTERFACE_CONTEXT,
                                   GetInterfaceContext)

typedef struct _DEVICE_CONTEXT
{

	USB_DEVICE_DESCRIPTOR           UsbDeviceDescriptor;
	ULONG							InstanceNumber;			// Unique number; incremented when a device is created.
	PUSB_CONFIGURATION_DESCRIPTOR   UsbConfigurationDescriptor;
	ULONG							ConfigurationDescriptorSize;
	WDFDEVICE                       WdfDevice;			// WDFDEVICE used to create the target device.
	WDFUSBDEVICE                    WdfUsbTargetDevice;	// Target device created from WdfDevice.
	USB_DEVICE_SPEED                DeviceSpeed;		// Low/Full/High
	BOOLEAN							RemoteWakeCapable;	// If the device can wake itself up.
	BOOLEAN							SelfPowered;
	UCHAR							InterfaceCount;
	PIPE_CONTEXT					PipeContextByID[LIBUSB_MAX_ENDPOINT_COUNT]; // all pipes contexts by id
	INTERFACE_CONTEXT				InterfaceContext[LIBUSB_MAX_INTERFACE_COUNT];
	USBD_VERSION_INFORMATION		UsbVersionInfo;
	volatile long					OpenedFileHandleCount;

	// Serialises pipe-object LIFETIME against pipe-object USE.
	//
	// The default queue dispatches in PARALLEL, so SET_ALT_INTERFACE can be
	// running Interface_Stop / WdfUsbInterfaceSelectSetting /
	// Interface_DeletePipesAndQueues — which delete the WDFQUEUE and
	// WDFUSBPIPE objects — at the same moment another thread has resolved
	// a PIPE_CONTEXT and is about to hand a request to
	// pipeContext->Queue. That is a use-after-free of a WDF handle, and it
	// is reachable from user mode with two threads on one device handle.
	//
	// Held by DefaultQueue_OnIoControl across every IOCTL that either
	// reconfigures pipes (SET_ALT, RESET_PIPE, ABORT_PIPE, RESET_DEVICE) or
	// resolves and forwards to one (CONTROL_TRANSFER, ISO_SUBMIT_*). Acquired in exactly
	// ONE place so it can never nest — WDFWAITLOCK is not recursive.
	//
	// Requests already forwarded to a pipe queue are NOT covered here and
	// do not need to be: Interface_Stop purges those queues synchronously
	// before anything is deleted.
	WDFWAITLOCK						PipeConfigLock;
} DEVICE_CONTEXT, *PDEVICE_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DEVICE_CONTEXT,
                                   GetDeviceContext)

typedef DEVICE_CONTEXT libusb_device_t;

//
// This context is associated with every open handle.
//
typedef struct _FILE_CONTEXT
{
	PDEVICE_CONTEXT		DeviceContext;
} FILE_CONTEXT, *PFILE_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(FILE_CONTEXT,
                                   GetFileContext)

typedef struct _QUEUE_CONTEXT
{
	WDFUSBPIPE					PipeHandle;	// Pipe handle.		[RO]
	WDF_USB_PIPE_INFORMATION	Info;		// WDF pipe info.	[RO]


	BOOLEAN						IsFreshPipeReset;
	ULONG						NextFrameNumber;
	// The frame number could not be read after the last reset, so there is
	// nothing to chain StartFrame from: every URB goes ASAP (USBD places it
	// after the previous one) until the next reset clears this (audit 2 K6).
	BOOLEAN						IsoStartAsap;

	// Set in EvtResume and CancelRoutine (AUTO_CLEAR_STALL)
	BOOLEAN						ResetPipeForResume;
	BOOLEAN						ResetPipeForStall;

} QUEUE_CONTEXT, *PQUEUE_CONTEXT;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(QUEUE_CONTEXT, GetQueueContext)


// C4201: nonstandard extension used : nameless struct/union
#pragma warning(push)
#pragma warning(disable:4201)
typedef struct _REQUEST_CONTEXT
{
	ULONG Length;

	// Read-Write
	WDF_REQUEST_TYPE RequestType;

	ULONG			IoControlCode;

	PVOID	InputBuffer;
	ULONG	InputBufferLength;

	PQUEUE_CONTEXT		QueueContext;
	PIPE_POLICIES		Policies;
	ULONG				Timeout;

	// Iso submission state. Field name "IsoEx" preserved so existing call
	// sites (XferIsoSubmit + completion, Request_PreIoInitialize) keep working.
	struct
	{
		WDFMEMORY			UrbMemory;       // URB allocation parented to the WDFREQUEST
		WDFMEMORY			ContextMemory;   // probed-and-locked user EMUSBK_ISO_REQUEST

		// CAPTURED copy of the caller's NumberOfPackets, validated once in
		// XferIsoSubmit. The locked user buffer stays mapped and WRITABLE in
		// the calling process, so re-reading isoReq->NumberOfPackets is a
		// double-fetch: a second thread can raise it between the check and
		// the use, and the URB was sized for the checked value. Everything
		// downstream — the write loop here and the completion routine — must
		// use this field, never the user's copy.
		ULONG				NumberOfPackets;
	} IsoEx;

} REQUEST_CONTEXT, *PREQUEST_CONTEXT;
#pragma warning(pop)

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(REQUEST_CONTEXT            ,
                                   GetRequestContext)


//////////////////////////////////////////////////////////////////////////////
//////////////////////// END OF CONTEXT SECTION //////////////////////////////
//////////////////////////////////////////////////////////////////////////////
#endif

//////////////////////////////////////////////////////////////////////////////
// drv_driver.c function prototypes.
//
DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_UNLOAD DriverExit;

//////////////////////////////////////////////////////////////////////////////
// drv_general.c function prototypes.
// strings, guids, etc.
//


//
// GetPipeContextByID()	The pipe collections are indexed by endpoint address as well as the pipe index.
//						Use this macro to get (and set) the pipe context(s) by endpoint address.
//						This macro is safe. i.e: it will always return a valid pointer to a pipe context.
// out pipes (0x0N)  = index 0x01-0x0F
// in  pipes (0x8N)  = index 0x11-0x1F   (the 0x80 direction bit maps to 0x10)
// default pipe (0x80 or 0x00) = index 0x00
// unused = 0x10
//
FORCEINLINE PPIPE_CONTEXT GetPipeContextByID(__in PDEVICE_CONTEXT deviceContext,
        __in UCHAR pipeID)
{
	return (pipeID == 0x80)
	       ? &deviceContext->PipeContextByID[0]
	       : &deviceContext->PipeContextByID[((pipeID) & 0xF) | ((pipeID & 0x80) >> 3)];
}

#endif

