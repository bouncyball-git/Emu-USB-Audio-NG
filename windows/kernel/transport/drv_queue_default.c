/*!********************************************************************
libusbK - WDF USB driver.
Copyright (C) 2012 Travis Lee Robinson. All Rights Reserved.
libusb-win32.sourceforge.net

Development : Travis Lee Robinson  (libusbdotnet@gmail.com)
Testing     : Xiaofan Chen         (xiaofanc@gmail.com)

At the discretion of the user of this library, this software may be
licensed under the terms of the GNU Public License v3 or a BSD-Style
license as outlined in the following files:
* LICENSE-gpl3.txt
* LICENSE-bsd.txt

License files are located in a license folder at the root of source and
binary distributions.
********************************************************************!*/

#include "drv_common.h"

// warning C4127: conditional expression is constant.
#pragma warning(disable: 4127)

#if (defined(ALLOC_PRAGMA) && defined(PAGING_ENABLED))
#pragma alloc_text(PAGE, DefaultQueue_OnIoControl)
#pragma alloc_text(PAGE, DefaultQueue_OnRead)
#pragma alloc_text(PAGE, DefaultQueue_OnWrite)
#endif


#define mRequest_InitAndForwardToQueue(mStatus,mRequestType, mIoControlCode, mRequestLength, mRequest, mDeviceContext, mRequestContext, mPipeID, mErrorAction) do { 	\
		PPIPE_CONTEXT tempPipeCtx = GetPipeContextByID(mDeviceContext, mPipeID);  						\
		if (!tempPipeCtx || !tempPipeCtx->IsValid || !tempPipeCtx->Queue) 								\
		{ 																								\
			mStatus = STATUS_NOT_FOUND;   																\
			USBERRN("Invalid pipe context."); 															\
			mErrorAction; 																				\
		} 																								\
		\
		mRequestContext->QueueContext = GetQueueContext(tempPipeCtx->Queue);  							\
		if (!mRequestContext->QueueContext)   															\
		{ 																								\
			mStatus = STATUS_INVALID_PARAMETER;   														\
			USBERRN("Invalid queue context."); 															\
			mErrorAction; 																				\
		} 																								\
		\
		mRequestContext->RequestType        = mRequestType;   												\
		mRequestContext->Length             = (ULONG)mRequestLength;   										\
		mRequestContext->IoControlCode      = mIoControlCode;  												\
		mRequestContext->Policies.values    = tempPipeCtx->Policies.values;  								\
		mRequestContext->Timeout            = tempPipeCtx->TimeoutPolicy;									\
		\
		mStatus = WdfRequestForwardToIoQueue(mRequest, tempPipeCtx->Queue);   							\
		if(!NT_SUCCESS(mStatus))  																		\
		{ 																								\
			USBERRN("WdfRequestForwardToIoQueue failed. Status=%08Xh", mStatus);  						\
			mErrorAction; 																				\
		} 																								\
	}while(0)


// DefaultQueue_OnIoControl
// This event is called when the framework receives IRP_MJ_DEVICE_CONTROL requests from the system.
//
// All DeviceIoControl Requests will come here first; we can either proccess them or forward them to
// other queues for proccessing.
//
VOID DefaultQueue_OnIoControl(__in WDFQUEUE Queue,
                              __in WDFREQUEST Request,
                              __in size_t OutputBufferLength,
                              __in size_t InputBufferLength,
                              __in ULONG IoControlCode)
{
	NTSTATUS				status;
	PDEVICE_CONTEXT			deviceContext;
	PREQUEST_CONTEXT		requestContext;
	ULONG					length = 0;
	BOOLEAN					pipeLockHeld = FALSE;

	UNREFERENCED_PARAMETER(InputBufferLength);

	PAGED_CODE();

	deviceContext  = GetDeviceContext(WdfIoQueueGetDevice(Queue));
	requestContext = GetRequestContext(Request);

	USBDEV("outLength=%u inLength=%u IoFunc=%03Xh\n",
	       OutputBufferLength, InputBufferLength, FUNCTION_FROM_CTL_CODE(IoControlCode));

	if (!deviceContext || !requestContext)
	{
		status = STATUS_INVALID_DEVICE_REQUEST;
		USBERR("invalid device or request context\n");
		WdfRequestCompleteWithInformation(Request, status, 0);
		return;
	}

	// Everything that either reconfigures pipes or resolves one and hands a
	// request to it runs under PipeConfigLock. See DEVICE_CONTEXT for why.
	// Acquired here and ONLY here, so it cannot nest.
	//
	// RESET_DEVICE belongs here too: it walks every PipeContextByIndex[]
	// slot, and a concurrent SET_ALT from another handle NULLs those slots
	// and deletes the WDFQUEUE/WDFUSBPIPE behind them. Panel Reset while a
	// DAW changes rate was enough to hit it.
	switch (IoControlCode)
	{
	case EMUSBK_IOCTL_SET_ALT_INTERFACE:
	case EMUSBK_IOCTL_RESET_PIPE:
	case EMUSBK_IOCTL_ABORT_PIPE:
	case EMUSBK_IOCTL_RESET_DEVICE:
	case EMUSBK_IOCTL_CONTROL_TRANSFER:
	case EMUSBK_IOCTL_ISO_SUBMIT_OUT:
	case EMUSBK_IOCTL_ISO_SUBMIT_IN:
		if (!deviceContext->PipeConfigLock)
		{
			status = STATUS_DEVICE_NOT_READY;
			USBERRN("PipeConfigLock missing; device not fully initialised");
			WdfRequestCompleteWithInformation(Request, status, 0);
			return;
		}
		WdfWaitLockAcquire(deviceContext->PipeConfigLock, NULL);
		pipeLockHeld = TRUE;
		break;
	default:
		break;
	}

	switch(IoControlCode)
	{
	case EMUSBK_IOCTL_GET_DEVICE_DESCRIPTOR:
	{
		PUSB_DEVICE_DESCRIPTOR descOut = NULL;
		size_t descOutLen = 0;
		status = WdfRequestRetrieveOutputBuffer(Request, sizeof(USB_DEVICE_DESCRIPTOR), (PVOID*)&descOut, &descOutLen);
		if (!NT_SUCCESS(status))
		{
			USBERR("GET_DEVICE_DESCRIPTOR: output buffer too small (need %u). Status=%Xh\n",
			       (ULONG)sizeof(USB_DEVICE_DESCRIPTOR), status);
			break;
		}
		RtlCopyMemory(descOut, &deviceContext->UsbDeviceDescriptor, sizeof(USB_DEVICE_DESCRIPTOR));
		length = sizeof(USB_DEVICE_DESCRIPTOR);
		status = STATUS_SUCCESS;
		break;
	}

	case EMUSBK_IOCTL_GET_CONFIG_DESCRIPTOR:
	{
		PUCHAR descOut = NULL;
		size_t descOutLen = 0;
		ULONG copyLen;
		if (!deviceContext->UsbConfigurationDescriptor || !deviceContext->ConfigurationDescriptorSize)
		{
			status = STATUS_DEVICE_NOT_READY;
			USBERR("GET_CONFIG_DESCRIPTOR: not yet fetched\n");
			break;
		}
		status = WdfRequestRetrieveOutputBuffer(Request, deviceContext->ConfigurationDescriptorSize, (PVOID*)&descOut, &descOutLen);
		if (!NT_SUCCESS(status))
		{
			USBERR("GET_CONFIG_DESCRIPTOR: output buffer too small (need %u). Status=%Xh\n",
			       deviceContext->ConfigurationDescriptorSize, status);
			break;
		}
		copyLen = deviceContext->ConfigurationDescriptorSize;
		RtlCopyMemory(descOut, deviceContext->UsbConfigurationDescriptor, copyLen);
		length = copyLen;
		status = STATUS_SUCCESS;
		break;
	}

	case EMUSBK_IOCTL_SET_ALT_INTERFACE:
	{
		EMUSBK_SET_ALT_INTERFACE_IN* in;
		size_t inLen;
		PINTERFACE_CONTEXT iface = NULL;
		WDFFILEOBJECT wdfFileObject;
		PFILE_OBJECT  fileObject;
		status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in), (PVOID*)&in, &inLen);
		if (!NT_SUCCESS(status))
		{
			USBERR("SET_ALT_INTERFACE: WdfRequestRetrieveInputBuffer Status=%Xh\n", status);
			break;
		}
		// Identify which user-mode handle owns this request — needed by
		// the per-interface claim check (single-streamer enforcement).
		wdfFileObject = WdfRequestGetFileObject(Request);
		fileObject    = wdfFileObject ? WdfFileObjectWdmGetFileObject(wdfFileObject) : NULL;
		status = Interface_SetAltSetting(deviceContext, in->InterfaceNumber, in->AlternateSetting, fileObject, &iface);
		break;
	}

	case EMUSBK_IOCTL_GET_CURRENT_ALT_SETTING:
	{
		EMUSBK_GET_ALT_IN* in;
		size_t inLen;
		PINTERFACE_CONTEXT iface = NULL;
		PUCHAR altOut = NULL;
		size_t altOutLen = 0;
		status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in), (PVOID*)&in, &inLen);
		if (!NT_SUCCESS(status)) break;
		status = WdfRequestRetrieveOutputBuffer(Request, 1, (PVOID*)&altOut, &altOutLen);
		if (!NT_SUCCESS(status)) break;
		status = Interface_GetAltSetting(deviceContext, in->InterfaceNumber, &iface);
		if (NT_SUCCESS(status) && iface)
		{
			*altOut = iface->InterfaceDescriptor.bAlternateSetting;
			length = 1;
		}
		break;
	}

	case EMUSBK_IOCTL_QUERY_PIPE_INFO:
	{
		EMUSBK_QUERY_PIPE_IN* in;
		EMUSBK_PIPE_INFO_OUT* out;
		size_t inLen, outLen;
		PINTERFACE_CONTEXT iface;
		WDF_USB_PIPE_INFORMATION pipeInfo;
		status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in), (PVOID*)&in, &inLen);
		if (!NT_SUCCESS(status)) break;
		status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*out), (PVOID*)&out, &outLen);
		if (!NT_SUCCESS(status)) break;
		iface = Interface_GetContextByNumber(deviceContext, in->InterfaceNumber);
		if (!iface || iface->Interface == WDF_NO_HANDLE)
		{
			status = STATUS_NO_MORE_ENTRIES;
			USBERR("QUERY_PIPE_INFO: interface %u not found\n", in->InterfaceNumber);
			break;
		}
		// WdfUsbInterfaceGetEndpointInformation reads the descriptor for any
		// alt setting (not just the currently-configured one), which is what
		// user mode uses to walk alts before claiming one.
		// Both indices come straight from the caller. Bound them against what
		// this interface actually has before handing them to WDF rather than
		// relying on the framework to range-check on our behalf.
		if (in->AlternateSettingIndex >= WdfUsbInterfaceGetNumSettings(iface->Interface) ||
		    in->PipeIndex >= LIBUSB_MAX_ENDPOINT_COUNT)
		{
			status = STATUS_NO_MORE_ENTRIES;
			USBERRN("QUERY_PIPE_INFO: alt %u pipe %u out of range",
			        in->AlternateSettingIndex, in->PipeIndex);
			break;
		}

		WDF_USB_PIPE_INFORMATION_INIT(&pipeInfo);
		WdfUsbInterfaceGetEndpointInformation(iface->Interface, in->AlternateSettingIndex, in->PipeIndex, &pipeInfo);
		if (pipeInfo.MaximumPacketSize == 0 && pipeInfo.EndpointAddress == 0)
		{
			status = STATUS_NO_MORE_ENTRIES;
			USBERR("QUERY_PIPE_INFO: alt %u pipe %u not found\n", in->AlternateSettingIndex, in->PipeIndex);
			break;
		}
		RtlZeroMemory(out, sizeof(*out));
		out->PipeId = pipeInfo.EndpointAddress;
		// WDF_USB_PIPE_TYPE: Invalid=0, Control=1, Iso=2, Bulk=3, Int=4
		// USBD_PIPE_TYPE   : Control=0, Iso=1, Bulk=2, Int=3
		// Our wire format (EMUSBK_PIPE_TYPE_*) uses USBD values, so subtract 1.
		out->PipeType = (pipeInfo.PipeType > 0) ? (UCHAR)((ULONG)pipeInfo.PipeType - 1) : 0;
		// MaximumPacketSize is ULONG in WDF_USB_PIPE_INFORMATION but never
		// exceeds 1024 in practice (HS limit) — safe to truncate to USHORT.
		out->MaximumPacketSize = (USHORT)pipeInfo.MaximumPacketSize;
		out->Interval = pipeInfo.Interval;
		out->MaximumBytesPerInterval = pipeInfo.MaximumPacketSize;
		length = sizeof(*out);
		status = STATUS_SUCCESS;
		break;
	}

	case EMUSBK_IOCTL_RESET_PIPE:
	{
		EMUSBK_PIPE_IN* in;
		size_t inLen;
		status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in), (PVOID*)&in, &inLen);
		if (!NT_SUCCESS(status)) break;
		status = Pipe_Reset(deviceContext, in->PipeId);
		break;
	}

	case EMUSBK_IOCTL_ABORT_PIPE:
	{
		EMUSBK_PIPE_IN* in;
		size_t inLen;
		status = WdfRequestRetrieveInputBuffer(Request, sizeof(*in), (PVOID*)&in, &inLen);
		if (!NT_SUCCESS(status)) break;
		status = Pipe_Abort(deviceContext, in->PipeId);
		break;
	}

	case EMUSBK_IOCTL_RESET_DEVICE:
	{
		// PIPE-level reset: cancel all sent I/O, stop every pipe and its
		// io-target, then bring them back. This is what actually clears the
		// symptom the panel button exists for — a wedged or desynced
		// isochronous endpoint after a firmware hiccup.
		//
		// It does NOT do a USB port reset any more.
		//
		// It used to, and that BUGCHECKED the machine: 0x10D WDF_VIOLATION,
		// raised by Wdf01000 itself, every time the button was pressed.
		// WdfUsbTargetDeviceResetPortSynchronously may not be called while
		// a request from this device's own queue is still outstanding — and
		// this handler runs with the IOCTL request un-completed. The reset
		// needs the device stack to quiesce, which it cannot do while we
		// hold one of its requests. Checking IRQL and pipe I/O was not
		// enough; the request itself is the blocker.
		//
		// Doing it properly means completing the request first and running
		// the port reset from a WDF work item. Until that is written AND
		// tested, this path stays at the pipe level, which is safe and
		// still addresses the real use case.
		//
		// Runs under PipeConfigLock (taken above), so SET_ALT cannot pull
		// the pipe table out from under the two walks below.
		Pipe_StopAll(deviceContext, TRUE);
		Pipe_StartAll(deviceContext, TRUE);
		status = STATUS_SUCCESS;
		break;
	}

	case EMUSBK_IOCTL_CONTROL_TRANSFER:
		// Forward to the default control pipe (id 0). XferCtrl reads
		// EMUSBK_CONTROL_TRANSFER_IN_HEADER from requestContext->InputBuffer
		// and routes the data buffer per setup.bmRequestType direction bit.
		mRequest_InitAndForwardToQueue(status, WdfRequestTypeDeviceControl,
		                               IoControlCode, OutputBufferLength, Request, deviceContext, requestContext,
		                               0, goto Error);
		// The request now belongs to the pipe queue; a later reconfiguration
		// purges that queue synchronously, so the lock is no longer needed.
		if (pipeLockHeld) WdfWaitLockRelease(deviceContext->PipeConfigLock);
		return;

	case EMUSBK_IOCTL_ISO_SUBMIT_OUT:
	case EMUSBK_IOCTL_ISO_SUBMIT_IN:
	{
		PEMUSBK_ISO_REQUEST isoReq;
		UCHAR pipeId;
		BOOLEAN expectedOut = (IoControlCode == EMUSBK_IOCTL_ISO_SUBMIT_OUT);
		BOOLEAN actualOut;

		if (!requestContext->IsoEx.ContextMemory)
		{
			status = STATUS_INVALID_DEVICE_REQUEST;
			USBERR("ISO_SUBMIT: ContextMemory not locked (PreIo failed?)\n");
			break;
		}
		isoReq = (PEMUSBK_ISO_REQUEST)WdfMemoryGetBuffer(requestContext->IsoEx.ContextMemory, NULL);
		if (!isoReq)
		{
			status = STATUS_INVALID_DEVICE_REQUEST;
			USBERR("ISO_SUBMIT: WdfMemoryGetBuffer returned NULL\n");
			break;
		}
		pipeId   = isoReq->PipeId;
		actualOut = !(pipeId & 0x80);
		if (expectedOut != actualOut)
		{
			status = STATUS_INVALID_PARAMETER;
			USBERR("ISO_SUBMIT: direction mismatch (IOCTL %s vs PipeId=%02Xh)\n",
			       expectedOut ? "OUT" : "IN", pipeId);
			break;
		}
		mRequest_InitAndForwardToQueue(status,
		    expectedOut ? WdfRequestTypeWrite : WdfRequestTypeRead,
		    IoControlCode, OutputBufferLength,
		    Request, deviceContext, requestContext, pipeId, goto Error);
		if (pipeLockHeld) WdfWaitLockRelease(deviceContext->PipeConfigLock);
		return;
	}

	default :

		USBERR("unknown IoControlCode %Xh (function=%04Xh)\n", IoControlCode, FUNCTION_FROM_CTL_CODE(IoControlCode));
		status = STATUS_INVALID_DEVICE_REQUEST;
		if (pipeLockHeld) WdfWaitLockRelease(deviceContext->PipeConfigLock);
		WdfRequestCompleteWithInformation(Request, status, 0);

		return;
	}

Error:

	if (pipeLockHeld) WdfWaitLockRelease(deviceContext->PipeConfigLock);

	if (!NT_SUCCESS(status))
	{
		USBDBG("status=%Xh\n", status);
	}

	WdfRequestCompleteWithInformation(Request, status, length);

	return;
}

// Step 12 strip: ReadFile/WriteFile dispatch not supported. emusbk uses
// EMUSBK_IOCTL_ISO_SUBMIT_OUT/IN exclusively for iso traffic; vendor control
// goes via EMUSBK_IOCTL_CONTROL_TRANSFER. ReadFile/WriteFile callers get
// STATUS_NOT_SUPPORTED so they don't silently misbehave.

VOID DefaultQueue_OnRead(__in WDFQUEUE Queue,
                         __in WDFREQUEST Request,
                         __in size_t Length)
{
	UNREFERENCED_PARAMETER(Queue);
	UNREFERENCED_PARAMETER(Length);
	WdfRequestCompleteWithInformation(Request, STATUS_NOT_SUPPORTED, 0);
}

VOID DefaultQueue_OnWrite(__in WDFQUEUE Queue,
                          __in WDFREQUEST Request,
                          __in size_t Length)
{
	UNREFERENCED_PARAMETER(Queue);
	UNREFERENCED_PARAMETER(Length);
	WdfRequestCompleteWithInformation(Request, STATUS_NOT_SUPPORTED, 0);
}
