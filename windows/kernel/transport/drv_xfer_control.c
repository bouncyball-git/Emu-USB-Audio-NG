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

EVT_WDF_REQUEST_COMPLETION_ROUTINE XferCtrlComplete;

#if (defined(ALLOC_PRAGMA) && defined(PAGING_ENABLED))

#endif

VOID XferCtrl (
    __in WDFQUEUE Queue,
    __in WDFREQUEST Request,
    __in size_t InputBufferLength,
    __in size_t OutputBufferLength)
{
	NTSTATUS                status;
	PDEVICE_CONTEXT         deviceContext;
	PREQUEST_CONTEXT        requestContext;
	WDFMEMORY				transferMemory = NULL;
	PWDF_USB_CONTROL_SETUP_PACKET setupPacket;
	WDF_USB_CONTROL_SETUP_PACKET emusbkSetup;
	WDF_REQUEST_SEND_OPTIONS sendOptions;
	WDFMEMORY_OFFSET		_transferOffset;
	PWDFMEMORY_OFFSET		transferOffset = &_transferOffset;
	BOOLEAN                 isEmusbkPath;

	UNREFERENCED_PARAMETER(InputBufferLength);
	UNREFERENCED_PARAMETER(OutputBufferLength);

	deviceContext = GetDeviceContext(WdfIoQueueGetDevice(Queue));
	requestContext = GetRequestContext(Request);

	isEmusbkPath = (requestContext->IoControlCode == EMUSBK_IOCTL_CONTROL_TRANSFER);

	if (isEmusbkPath)
	{
		// Step 10: new EMUSBK control transfer path.
		// Input layout: [EMUSBK_CONTROL_TRANSFER_IN_HEADER][HOST->DEVICE payload]
		// Output:        [DEVICE->HOST payload]
		EMUSBK_CONTROL_TRANSFER_IN_HEADER* hdr =
		    (EMUSBK_CONTROL_TRANSFER_IN_HEADER*)requestContext->InputBuffer;

		if (!hdr || requestContext->InputBufferLength < sizeof(*hdr))
		{
			status = STATUS_INVALID_PARAMETER;
			USBERR("EMUSBK_IOCTL_CONTROL_TRANSFER: input %u < header %u\n",
			       requestContext->InputBufferLength, (ULONG)sizeof(*hdr));
			goto Exit;
		}

		// Copy our wire-format setup packet into the WDF struct's byte overlay.
		// Both are 8 bytes byte-packed and byte-identical to USB's spec.
		RtlCopyMemory(&emusbkSetup.Generic.Bytes[0], &hdr->Setup, 8);
		setupPacket = &emusbkSetup;

		if (hdr->TimeoutMs)
		{
			requestContext->Timeout = hdr->TimeoutMs;
		}
	}
	else
	{
		// Step 12: legacy LIBUSB_IOCTL_* control paths are gone. XferCtrl is
		// only reachable from EMUSBK_IOCTL_CONTROL_TRANSFER.
		status = STATUS_INVALID_DEVICE_REQUEST;
		USBERRN("XferCtrl reached with non-EMUSBK IoControlCode %08Xh", requestContext->IoControlCode);
		WdfRequestCompleteWithInformation(Request, status, 0);
		return;
	}

	USBDBG("bmDir=%s bmType=%s bmRecipient=%s bmReserved=%03u bRequest=%u wIndex=%u wValue=%u wLength=%u\n",
	       GetBmRequestDirString(setupPacket->Packet.bm.Request.Dir),
	       GetBmRequestTypeString(setupPacket->Packet.bm.Request.Type),
	       GetBmRequestRecipientString(setupPacket->Packet.bm.Request.Recipient),
	       setupPacket->Packet.bm.Request.Reserved,
	       setupPacket->Packet.bRequest,
	       setupPacket->Packet.wIndex.Value,
	       setupPacket->Packet.wValue.Value,
	       setupPacket->Packet.wLength);

	if (isEmusbkPath)
	{
		// EMUSBK transfer-buffer placement: data direction is read directly
		// from the setup packet, NOT from requestContext->RequestType.
		USHORT wLength = setupPacket->Packet.wLength;

		if (setupPacket->Packet.bm.Request.Dir == BMREQUEST_DEVICE_TO_HOST)
		{
			// Data goes in the output buffer, BOUNDED TO wLength.
			//
			// This used to hand WDF the whole output buffer with no offset,
			// so the URB's transfer length was whatever the caller allocated
			// rather than what the setup packet asked for, and
			// MAX_CONTROL_TRANSFER_SIZE - the control pipe's documented
			// ceiling - was never checked by anything of ours (audit T5).
			// Now: refuse a wLength past the ceiling, require a buffer that
			// can hold wLength, and size the transfer to exactly wLength.
			if (wLength > 0)
			{
				size_t outLen = 0;

				if (wLength > MAX_CONTROL_TRANSFER_SIZE)
				{
					status = STATUS_INVALID_BUFFER_SIZE;
					USBERRN("CONTROL_TRANSFER read: wLength %u exceeds MAX_CONTROL_TRANSFER_SIZE %u",
					        (ULONG)wLength, (ULONG)MAX_CONTROL_TRANSFER_SIZE);
					goto Exit;
				}
				status = WdfRequestRetrieveOutputMemory(Request, &transferMemory);
				if (!NT_SUCCESS(status))
				{
					USBERR("EMUSBK CONTROL_TRANSFER read: WdfRequestRetrieveOutputMemory failed. status=%Xh\n", status);
					goto Exit;
				}
				(void)WdfMemoryGetBuffer(transferMemory, &outLen);
				if (outLen < wLength)
				{
					status = STATUS_BUFFER_TOO_SMALL;
					USBERRN("CONTROL_TRANSFER read: output %u < wLength %u",
					        (ULONG)outLen, (ULONG)wLength);
					goto Exit;
				}
				transferOffset->BufferOffset = 0;
				transferOffset->BufferLength = wLength;
			}
			else
			{
				transferMemory = NULL;
				transferOffset = NULL;
			}
		}
		else
		{
			// Data follows the header in the input buffer.
			if (wLength > 0)
			{
				status = WdfRequestRetrieveInputMemory(Request, &transferMemory);
				if (!NT_SUCCESS(status))
				{
					USBERR("EMUSBK CONTROL_TRANSFER write: WdfRequestRetrieveInputMemory failed. status=%Xh\n", status);
					goto Exit;
				}
				// The payload follows the header in the same buffered input;
				// make sure the caller actually supplied wLength bytes rather
				// than trusting the framework to catch a short buffer.
				if (requestContext->InputBufferLength <
				        sizeof(EMUSBK_CONTROL_TRANSFER_IN_HEADER) + (ULONG)wLength)
				{
					status = STATUS_INVALID_BUFFER_SIZE;
					USBERRN("CONTROL_TRANSFER: input %u < header+wLength %u",
					        requestContext->InputBufferLength,
					        (ULONG)(sizeof(EMUSBK_CONTROL_TRANSFER_IN_HEADER) + wLength));
					goto Exit;
				}

				transferOffset->BufferOffset = sizeof(EMUSBK_CONTROL_TRANSFER_IN_HEADER);
				transferOffset->BufferLength = wLength;
			}
			else
			{
				transferMemory = NULL;
				transferOffset = NULL;
			}
		}

	}
	else
	{
		// Step 12: legacy LIBUSB_IOCTL_* control paths gone; XferCtrl is only
		// reachable from EMUSBK_IOCTL_CONTROL_TRANSFER.
		status = STATUS_INVALID_DEVICE_REQUEST;
		USBERRN("XferCtrl reached with non-EMUSBK IoControlCode %08Xh", requestContext->IoControlCode);
		goto Exit;
	}

	status = WdfUsbTargetDeviceFormatRequestForControlTransfer(
	             deviceContext->WdfUsbTargetDevice,
	             Request,
	             setupPacket,
	             transferMemory,
	             transferOffset);

	if (!NT_SUCCESS(status))
	{
		USBERR("WdfUsbTargetDeviceFormatRequestForControlTransfer failed. status=%Xh\n", status);
		goto Exit;
	}

	WdfRequestSetCompletionRoutine(Request,
	                               XferCtrlComplete,
	                               NULL);

	WDF_REQUEST_SEND_OPTIONS_INIT(&sendOptions, 0);
	status = SetRequestTimeout(requestContext, Request, &sendOptions);
	if (!NT_SUCCESS(status))
	{
		USBERR("SetRequestTimeout failed. status=%Xh\n", status);
		goto Exit;
	}

	if (!WdfRequestSend(Request,
	                    WdfUsbTargetDeviceGetIoTarget(deviceContext->WdfUsbTargetDevice),
	                    &sendOptions))
	{
		status = WdfRequestGetStatus(Request);
		USBERR("WdfRequestSend failed. status=%Xh\n", status);
	}
	else
	{
		USBMSGN("[Ok] status=%Xh", status);
		return;
	}


Exit:
	if (!NT_SUCCESS(status))
	{
		WdfRequestCompleteWithInformation(Request, status, 0);
	}

	return;
}

VOID XferCtrlComplete(__in WDFREQUEST Request,
                      __in WDFIOTARGET Target,
                      __in PWDF_REQUEST_COMPLETION_PARAMS Params,
                      __in WDFCONTEXT Context)
{
	NTSTATUS status = Params->IoStatus.Status;
	PWDF_USB_REQUEST_COMPLETION_PARAMS usbCompletionParams = Params->Parameters.Usb.Completion;
	ULONG length = usbCompletionParams->Parameters.DeviceControlTransfer.Length;

	UNREFERENCED_PARAMETER(Target);
	UNREFERENCED_PARAMETER(Context);

	if (NT_SUCCESS(status))
	{
		USBMSGN("[Ok] transferred=%u", length);
		WdfRequestCompleteWithInformation(Request, status, length);

	}
	else
	{
		USBERR("status=%Xh\n", status);
		WdfRequestComplete(Request, status);
	}
}
