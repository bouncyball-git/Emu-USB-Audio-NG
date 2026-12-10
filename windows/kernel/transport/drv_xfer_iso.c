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

const USHORT Frames_Per_bInterval_HighSpeed[32] =
{
	1, 2, 4, 8, 16, 32, 32,
	32, 32, 32, 32, 32, 32,
	32, 32, 32, 32, 32, 32,
	32, 32, 32, 32, 32, 32,
	32, 32, 32, 32, 32, 32,
	32,
};

const USHORT Frames_Per_bInterval_FullSpeed[32] =
{
	1, 2, 2, 4, 4, 4,
	4, 8, 8, 8, 8, 8,
	8, 8, 8, 16, 16, 16,
	16, 16, 16, 16, 16,
	16, 16, 16, 16, 16,
	16, 16, 16, 32,
};

/* Table index for a pipe's bInterval. bInterval is 1..16 by the USB
 * spec, and the tables have 32 rows for the pre-existing (x-1) % 32
 * habit; but the value comes straight from the device's descriptor, and
 * a descriptor that says 0 made (0-1) % 32 == -1, a read two bytes BEFORE
 * the table (audit T3). Zero is treated as one, and the mask keeps every
 * other value inside the table. */
#define mXfer_IntervalIndex(mInterval) \
	((((mInterval) > 0 ? (mInterval) : 1) - 1) & 31)

// warning C4127: conditional expression is constant.
#pragma warning(disable: 4127)

#define mXfer_IsoInitUrb(mUrb, mUrbSize, mWdmPipeHandle, mNumberOfPackets, mTransferMdl, mTransferLength, mTransferFlags) do {	\
		RtlZeroMemory(mUrb, mUrbSize);																								\
		mUrb->UrbIsochronousTransfer.Hdr.Length           = (USHORT) mUrbSize;														\
		mUrb->UrbIsochronousTransfer.Hdr.Function         = URB_FUNCTION_ISOCH_TRANSFER;  											\
		mUrb->UrbIsochronousTransfer.PipeHandle           = mWdmPipeHandle;   														\
		mUrb->UrbIsochronousTransfer.NumberOfPackets      = mNumberOfPackets; 														\
		mUrb->UrbIsochronousTransfer.TransferBufferMDL    = mTransferMdl; 															\
		mUrb->UrbIsochronousTransfer.TransferBufferLength = mTransferLength;  														\
		mUrb->UrbIsochronousTransfer.TransferFlags        = mTransferFlags;   														\
	}while(0) 																														\
 


#define mXfer_IsoCheckInitNextFrameNumber(mStatus, mWdfUsbTargetDevice, mRequestContext, mIsHS, mOut_UseNextStartFrame) do { 				\
		if (mRequestContext->QueueContext->IsFreshPipeReset) 																					\
		{																																		\
			if (!mRequestContext->Policies.IsoAlwaysStartAsap)   																				\
			{																																	\
				mRequestContext->QueueContext->IsFreshPipeReset = FALSE; 																		\
				mStatus = WdfUsbTargetDeviceRetrieveCurrentFrameNumber(mWdfUsbTargetDevice, &mRequestContext->QueueContext->NextFrameNumber);	\
				if (!NT_SUCCESS(mStatus))																										\
				{																																\
					USBWRNN("WdfUsbTargetDeviceRetrieveCurrentFrameNumber failed. Status=%08Xh",mStatus);    									\
					mOut_UseNextStartFrame = FALSE;  																							\
					mRequestContext->QueueContext->NextFrameNumber = 0;  																		\
					/* NOTHING TO CHAIN FROM (audit 2 K6): this flag is already cleared, so the next URB */ \
					/* chained from frame 0 and failed BAD_START_FRAME until a reset. ASAP until then.   */ \
					mRequestContext->QueueContext->IsoStartAsap = TRUE;  																		\
				}																																\
				else 																															\
				{																																\
					mOut_UseNextStartFrame=TRUE; 																								\
					mRequestContext->QueueContext->NextFrameNumber+=(USHORT)mRequestContext->Policies.IsoStartLatency;   						\
					if (mIsHS && (mRequestContext->QueueContext->NextFrameNumber % 8))   														\
					{																															\
						mRequestContext->QueueContext->NextFrameNumber+=(8-(mRequestContext->QueueContext->NextFrameNumber % 8));				\
					}																															\
				}																																\
			}																																	\
			else 																																\
			{																																	\
				mRequestContext->QueueContext->IsFreshPipeReset = FALSE; 																		\
				mOut_UseNextStartFrame = FALSE;  																								\
			}																																	\
		}																																		\
	}while(0)

#define mXfer_IsoAssignNextFrameNumber(mUrb, mQueueContext, mIsHS, mOut_FramesPerPacket) do {						\
		mUrb->UrbIsochronousTransfer.StartFrame = mQueueContext->NextFrameNumber;   									\
		if (mIsHS)  																									\
		{   																											\
			mOut_FramesPerPacket = Frames_Per_bInterval_HighSpeed[mXfer_IntervalIndex(mQueueContext->Info.Interval)];   			\
			/* POC patch (2026-04-27): the original (NumberOfPackets >> 3) * FramesPerPacket gave  					\
			 * 0 for NumberOfPackets < 8 because of integer-truncating right-shift.										\
			 * Compute total microframes = NumberOfPackets * FramesPerPacket, then /8 for USB frames.					\
			 * Equivalent for multiples of 8, correct for smaller values like Creative's NumberOfPackets=2. */			\
			mQueueContext->NextFrameNumber += (mUrb->UrbIsochronousTransfer.NumberOfPackets * mOut_FramesPerPacket) / 8;	\
		}   																											\
		else																											\
		{   																											\
			mOut_FramesPerPacket = Frames_Per_bInterval_FullSpeed[mXfer_IntervalIndex(mQueueContext->Info.Interval)];   			\
			mQueueContext->NextFrameNumber+=(mUrb->UrbIsochronousTransfer.NumberOfPackets*mOut_FramesPerPacket);		\
		}   																											\
	}while(0)


// Legacy XferIsoEx / XferIsoRead / XferIsoWrite paths were removed here:
// they were disabled at the step-12 strip and had already rotted past
// compiling (they referenced REQUEST_CONTEXT.AutoIso and
// ISO_URB_PACKET_CALC, neither of which still exists). The live path is
// XferIsoSubmit + XferIsoSubmitComplete below.


// =====================================================================
// EMUSBK iso submit path. Reads EMUSBK_ISO_REQUEST from the user buffer
// probed-and-locked in Request_PreIoInitialize into IsoEx.ContextMemory.
// =====================================================================

EVT_WDF_REQUEST_COMPLETION_ROUTINE XferIsoSubmitComplete;

VOID XferIsoSubmit(
    __in WDFQUEUE Queue,
    __in WDFREQUEST Request)
{
	NTSTATUS                  status = STATUS_NOT_SUPPORTED;
	PDEVICE_CONTEXT           deviceContext;
	PREQUEST_CONTEXT          requestContext;
	PQUEUE_CONTEXT            queueContext;
	PEMUSBK_ISO_REQUEST       isoReq;
	size_t                    isoReqSize;
	WDF_OBJECT_ATTRIBUTES     attributes;
	PURB                      urb;
	PMDL                      mdl;
	ULONG                     urbSize;
	ULONG                     transferLength;
	USBD_PIPE_HANDLE          usbdPipeHandle;
	BOOLEAN                   isHS;
	BOOLEAN                   isOut;
	USHORT                    framesPerPacket;
	BOOLEAN                   useNextStartFrame;
	LONG                      i;
	ULONG                     numberOfPackets;

	USBISODIAG("XferIsoSubmit: entry\n");

	requestContext = GetRequestContext(Request);
	deviceContext  = GetDeviceContext(WdfIoQueueGetDevice(Queue));
	VALIDATE_REQUEST_CONTEXT(requestContext, status);
	if (!NT_SUCCESS(status)) goto Exit;

	if ((queueContext = GetQueueContext(Queue)) == NULL)
	{
		status = STATUS_INVALID_DEVICE_REQUEST;
		USBERRN("Invalid queue context");
		goto Exit;
	}

	isHS  = IsHighSpeedDevice(deviceContext);
	isOut = (requestContext->IoControlCode == EMUSBK_IOCTL_ISO_SUBMIT_OUT);
	USBISODIAG("XferIsoSubmit: isHS=%d isOut=%d pipeID=%02X\n",
	         isHS, isOut, queueContext->Info.EndpointAddress);

	// PreIo locked the user EMUSBK_ISO_REQUEST into IsoEx.ContextMemory.
	if (!requestContext->IsoEx.ContextMemory)
	{
		status = STATUS_INVALID_DEVICE_REQUEST;
		USBERR("XferIsoSubmit: ContextMemory not locked\n");
		goto Exit;
	}

	isoReq = (PEMUSBK_ISO_REQUEST)WdfMemoryGetBuffer(requestContext->IsoEx.ContextMemory, &isoReqSize);
	if (!isoReq)
	{
		status = STATUS_INVALID_DEVICE_REQUEST;
		USBERR("XferIsoSubmit: WdfMemoryGetBuffer returned NULL\n");
		goto Exit;
	}

	// Capture the count ONCE. isoReq points at pages that remain mapped and
	// writable in the caller, so every re-read is a fresh fetch the caller
	// can change underneath us. Validate and use only the local copy.
	numberOfPackets = isoReq->NumberOfPackets;

	if (!numberOfPackets || numberOfPackets > 1024)
	{
		status = STATUS_INVALID_PARAMETER;
		USBERRN("Invalid NumberOfPackets=%u", numberOfPackets);
		goto Exit;
	}

	if (isoReqSize < EMUSBK_ISO_REQUEST_SIZE(numberOfPackets))
	{
		status = STATUS_INVALID_PARAMETER;
		USBERRN("Truncated EMUSBK_ISO_REQUEST: size=%u expected>=%u for %u packets",
		        (ULONG)isoReqSize, (ULONG)EMUSBK_ISO_REQUEST_SIZE(numberOfPackets), numberOfPackets);
		goto Exit;
	}

	// The completion routine writes per-packet results back through the same
	// user mapping; it must use this captured count, not re-read the user's.
	requestContext->IsoEx.NumberOfPackets = numberOfPackets;

	usbdPipeHandle = WdfUsbTargetPipeWdmGetPipeHandle(queueContext->PipeHandle);
	if (!usbdPipeHandle)
	{
		status = STATUS_INVALID_DEVICE_REQUEST;
		USBERR("WdfUsbTargetPipeWdmGetPipeHandle returned NULL\n");
		goto Exit;
	}

	// Audio buffer MDL: METHOD_IN_DIRECT and METHOD_OUT_DIRECT both lock the
	// OutputBuffer side; OutputWdmMdl is the right call for either direction.
	status = WdfRequestRetrieveOutputWdmMdl(Request, &mdl);
	if (!NT_SUCCESS(status))
	{
		USBERR("WdfRequestRetrieveOutputWdmMdl failed. Status=%08Xh\n", status);
		goto Exit;
	}
	transferLength = MmGetMdlByteCount(mdl);
	USBISODIAG("XferIsoSubmit: numPackets=%u transferLength=%u\n",
	         numberOfPackets, transferLength);

	urbSize = GET_ISO_URB_SIZE(numberOfPackets);

	WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
	attributes.ParentObject = Request;
	status = WdfMemoryCreate(&attributes, NonPagedPool, POOL_TAG, urbSize,
	                         &requestContext->IsoEx.UrbMemory, (PVOID*)&urb);
	USBISODIAG("XferIsoSubmit: WdfMemoryCreate(URB %u B) returned %08Xh\n", urbSize, status);
	if (!NT_SUCCESS(status))
	{
		USBERR("WdfMemoryCreate(URB size=%u) failed. Status=%08Xh\n", urbSize, status);
		goto Exit;
	}

	mXfer_HandlePipeResetScenarios(status, queueContext, requestContext);

	mXfer_IsoInitUrb(
	    urb, urbSize, usbdPipeHandle, numberOfPackets, mdl, transferLength,
	    isOut ? USBD_TRANSFER_DIRECTION_OUT
	          : (USBD_TRANSFER_DIRECTION_IN | USBD_SHORT_TRANSFER_OK));

	// Copy per-packet offsets from user EMUSBK_ISO_PACKET into URB. Length and
	// Status fields on completion are written by USBD; we copy them back in
	// XferIsoSubmitComplete.
	for (i = 0; i < (LONG)numberOfPackets; i++)
	{
		// Capture, then validate, then store the SAME value — reading the
		// user's copy twice would let a racing thread slip an unchecked
		// offset past the bounds test below.
		ULONG packetOffset = isoReq->Packets[i].Offset;

		if (packetOffset >= transferLength)
		{
			status = STATUS_INVALID_BUFFER_SIZE;
			USBERRN("Iso packet %u: Offset=%u exceeds buffer length %u",
			        (ULONG)i, packetOffset, transferLength);
			goto Exit;
		}

		// USBD derives each packet's length as Offset[i+1] - Offset[i], so a
		// non-ascending series wraps that subtraction to a huge ULONG and the
		// HCD would program a transfer far past the caller's buffer.
		if (i > 0 && packetOffset <= urb->UrbIsochronousTransfer.IsoPacket[i - 1].Offset)
		{
			status = STATUS_INVALID_BUFFER_SIZE;
			USBERRN("Iso packet %u: Offset=%u does not ascend (previous=%u)",
			        (ULONG)i, packetOffset,
			        urb->UrbIsochronousTransfer.IsoPacket[i - 1].Offset);
			goto Exit;
		}

		urb->UrbIsochronousTransfer.IsoPacket[i].Offset = packetOffset;
	}

	if (isoReq->Flags & EMUSBK_ISO_FLAG_SET_START_FRAME)
	{
		// User requested a specific start frame (e.g. for sequential chaining
		// across submissions). Fall through, no ASAP, no driver-side chain.
		urb->UrbIsochronousTransfer.StartFrame = isoReq->StartFrame;
	}
	else
	{
		// Driver-side StartFrame chain: if the pipe was just reset and the
		// IsoAlwaysStartAsap policy is FALSE, we initialize NextFrameNumber to
		// (current_frame + IsoStartLatency) and increment it per submission.
		// Otherwise we let USBD pick (USBD_START_ISO_TRANSFER_ASAP).
		// ...or ASAP while the queue has no frame number to chain from
		// (IsoStartAsap, set when the read after a reset failed - audit 2 K6).
		useNextStartFrame = (requestContext->Policies.IsoAlwaysStartAsap ||
		                     queueContext->IsoStartAsap) ? FALSE : TRUE;
		if (useNextStartFrame)
		{
			mXfer_IsoCheckInitNextFrameNumber(status, deviceContext->WdfUsbTargetDevice, requestContext, isHS, useNextStartFrame);
		}
		if (useNextStartFrame)
		{
			framesPerPacket = 0;
			mXfer_IsoAssignNextFrameNumber(urb, queueContext, isHS, framesPerPacket);
		}
		else
		{
			urb->UrbIsochronousTransfer.TransferFlags |= USBD_START_ISO_TRANSFER_ASAP;
		}
	}

	status = WdfUsbTargetPipeFormatRequestForUrb(queueContext->PipeHandle, Request, requestContext->IsoEx.UrbMemory, NULL);
	USBISODIAG("XferIsoSubmit: FormatRequestForUrb returned %08Xh, StartFrame=%08X TransferFlags=%08X\n",
	         status, urb->UrbIsochronousTransfer.StartFrame, urb->UrbIsochronousTransfer.TransferFlags);
	if (!NT_SUCCESS(status))
	{
		USBERR("WdfUsbTargetPipeFormatRequestForUrb failed. Status=%08Xh\n", status);
		goto Exit;
	}

	USBMSGN("HS=%s NumPackets=%u Length=%u IoCtl=%s StartFrame=%08Xh",
	        GetBoolString(isHS), numberOfPackets, transferLength,
	        isOut ? "ISO_SUBMIT_OUT" : "ISO_SUBMIT_IN",
	        urb->UrbIsochronousTransfer.StartFrame);
	USBISODIAG("XferIsoSubmit: calling SubmitAsyncQueueRequest\n");

	status = SubmitAsyncQueueRequest(queueContext, Request, XferIsoSubmitComplete, NULL, isoReq);
	if (NT_SUCCESS(status)) return;

	USBERR("SubmitAsyncQueueRequest failed. Status=%08Xh\n", status);

Exit:
	WdfRequestCompleteWithInformation(Request, status, 0);
}

// The 4th parameter must be WDFCONTEXT so this matches the
// EVT_WDF_REQUEST_COMPLETION_ROUTINE forward declaration above (and
// XferCtrlComplete). Declaring it as the typed PEMUSBK_ISO_REQUEST worked --
// WDFCONTEXT is PVOID, so the same pointer arrives either way -- but the
// signature mismatch made PREfast report C28208 and stop trusting its own
// analysis of this function, on the iso completion path of all places.
VOID XferIsoSubmitComplete(
    __in WDFREQUEST Request,
    __in WDFIOTARGET Target,
    __in PWDF_REQUEST_COMPLETION_PARAMS CompletionParams,
    __in WDFCONTEXT Context)
{
	PEMUSBK_ISO_REQUEST IsoReq = (PEMUSBK_ISO_REQUEST)Context;
	ULONG                     capturedPackets;
	PURB             urb;
	NTSTATUS         status;
	PREQUEST_CONTEXT requestContext;
	ULONG            transferred = 0;
	LONG             i;

	UNREFERENCED_PARAMETER(Target);

	requestContext = GetRequestContext(Request);
	status         = CompletionParams->IoStatus.Status;
	USBISODIAG("XferIsoSubmitComplete: status=%08Xh\n", status);
	Xfer_CheckPipeStatus(status, requestContext->QueueContext->Info.EndpointAddress);

	urb = (PURB)WdfMemoryGetBuffer(requestContext->IsoEx.UrbMemory, NULL);

	if (!urb || !IsoReq)
	{
		USBERRN("Critical Error! urb=%p IsoReq=%p", urb, IsoReq);
		if (NT_SUCCESS(status)) status = STATUS_INVALID_ADDRESS;
		WdfRequestComplete(Request, status);
		return;
	}

	USBISODIAG("XferIsoSubmitComplete: UrbStatus=%08Xh ErrorCount=%u XferLen=%u StartFrame=%08X\n",
	         urb->UrbHeader.Status, urb->UrbIsochronousTransfer.ErrorCount,
	         urb->UrbIsochronousTransfer.TransferBufferLength,
	         urb->UrbIsochronousTransfer.StartFrame);

	if (status == STATUS_CANCELLED || status == STATUS_DEVICE_NOT_CONNECTED)
	{
		USBWRNN("[Cancelled] PipeID=%02Xh Status=%08Xh USBD=%08Xh ErrCount=%u",
		        requestContext->QueueContext->Info.EndpointAddress, status,
		        urb->UrbHeader.Status, urb->UrbIsochronousTransfer.ErrorCount);
		WdfRequestComplete(Request, status);
		return;
	}

	if (!NT_SUCCESS(status))
	{
		USBERRN("[Failure] PipeID=%02Xh Status=%08Xh USBD=%08Xh ErrCount=%u",
		        requestContext->QueueContext->Info.EndpointAddress, status,
		        urb->UrbHeader.Status, urb->UrbIsochronousTransfer.ErrorCount);

		if (urb->UrbHeader.Status != USBD_STATUS_SUCCESS)
		{
			WdfRequestComplete(Request, status);
			return;
		}
	}

	mXfer_HandlePipeResetScenariosForComplete(status, requestContext->QueueContext, requestContext);

	IsoReq->ErrorCount  = (USHORT)urb->UrbIsochronousTransfer.ErrorCount;
	IsoReq->StartFrame  = urb->UrbIsochronousTransfer.StartFrame;
	IsoReq->UrbStatus   = urb->UrbHeader.Status;

	// Captured at submit time — see REQUEST_CONTEXT.IsoEx.NumberOfPackets.
	// The user's copy is still writable and cannot be trusted as a bound for
	// either the URB's IsoPacket[] array or the user buffer we write into.
	capturedPackets = requestContext->IsoEx.NumberOfPackets;

	for (i = 0; i < (LONG)capturedPackets; i++)
	{
		IsoReq->Packets[i].Length = (USHORT)urb->UrbIsochronousTransfer.IsoPacket[i].Length;
		// USBD_STATUS is a 32-bit code with severity in the high bits.
		// Truncate to 16 bits the same way XferIsoExComplete did.
		IsoReq->Packets[i].Status = (USHORT)((urb->UrbIsochronousTransfer.IsoPacket[i].Status & 0xFFFF) |
		                                    (urb->UrbIsochronousTransfer.IsoPacket[i].Status >> 16));
		if (urb->UrbIsochronousTransfer.IsoPacket[i].Status)
		{
			USBWRNN("IsoPacket[%u].Status=%08Xh", (ULONG)i, urb->UrbIsochronousTransfer.IsoPacket[i].Status);
		}
	}

	if (NT_SUCCESS(status))
	{
		transferred = (ULONG)urb->UrbIsochronousTransfer.TransferBufferLength;
		USBMSGN("Transferred=%u StartFrame=%08Xh ErrCount=%d",
		        transferred, urb->UrbIsochronousTransfer.StartFrame,
		        urb->UrbIsochronousTransfer.ErrorCount);
	}

	WdfRequestCompleteWithInformation(Request, status, transferred);
}
