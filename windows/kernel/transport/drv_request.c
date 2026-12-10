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

// Request_Feature / _Vendor / _Status / _Descriptor were removed here —
// the legacy libusb_request IOCTL family they served is gone; control
// transfers now arrive as EMUSBK_IOCTL_CONTROL_TRANSFER (drv_xfer_control.c).


VOID Request_PreIoInitialize(__in WDFDEVICE Device,
                             __in WDFREQUEST Request)
{
	NTSTATUS  status = STATUS_SUCCESS;
	WDF_REQUEST_PARAMETERS  params;
	PREQUEST_CONTEXT requestContext = NULL;
	PVOID inputBuffer = NULL;
	size_t inputBufferLength = 0;
	ULONG ioControlCode;

	// get the request parameters
	WDF_REQUEST_PARAMETERS_INIT(&params);
	WdfRequestGetParameters(Request, &params);

	// If this is not a DeviceIoControl then there is nothing to do.
	if (params.Type != WdfRequestTypeDeviceControl) goto Done;

	// get the request context
	requestContext = GetRequestContext(Request);
	if (!requestContext)
	{
		status = STATUS_INVALID_DEVICE_REQUEST;
		USBERR("NULL request context status=%08Xh\n", status);
		goto Done;
	}

	ioControlCode = params.Parameters.DeviceIoControl.IoControlCode;

	// Retrieve the input buffer with min size 0. This handles both EMUSBK
	// IOCTLs (which have small per-IOCTL inputs) and legacy LIBUSB IOCTLs
	// (which always carry a libusb_request). STATUS_BUFFER_TOO_SMALL means
	// "no input buffer at all" — valid for IOCTLs like GET_DEVICE_DESCRIPTOR.
	status = WdfRequestRetrieveInputBuffer(Request, 0, &inputBuffer, &inputBufferLength);
	if (status == STATUS_BUFFER_TOO_SMALL)
	{
		inputBuffer = NULL;
		inputBufferLength = 0;
		status = STATUS_SUCCESS;
	}
	else if (!NT_SUCCESS(status))
	{
		USBERR("WdfRequestRetrieveInputBuffer failed. status=%08Xh\n", status);
		goto Done;
	}

	requestContext->InputBuffer = inputBuffer;
	requestContext->InputBufferLength = (ULONG)inputBufferLength;

	if (ioControlCode == EMUSBK_IOCTL_ISO_SUBMIT_OUT ||
	    ioControlCode == EMUSBK_IOCTL_ISO_SUBMIT_IN)
	{
		EMUSBK_ISO_SUBMIT_IN* submit = (EMUSBK_ISO_SUBMIT_IN*)inputBuffer;
		if (inputBufferLength < sizeof(EMUSBK_ISO_SUBMIT_IN) ||
		    !submit->Request ||
		    submit->RequestSize < sizeof(EMUSBK_ISO_REQUEST) ||
		    submit->RequestSize > 0x10000)
		{
			status = STATUS_INVALID_PARAMETER;
			// The fields are only readable once the buffer is at least a
			// whole struct: for a 1-15 byte input `submit` is non-NULL but
			// `submit->Request` reads past the end of it (audit T6). The
			// `||` chain above short-circuits on the length, so this log
			// line was the only place the short read could happen.
			USBERR("EMUSBK_IOCTL_ISO_SUBMIT: bad submit struct (inLen=%u user=%p reqSize=%u)\n",
			       (ULONG)inputBufferLength,
			       (submit && inputBufferLength >= sizeof(EMUSBK_ISO_SUBMIT_IN)) ? submit->Request : NULL,
			       (submit && inputBufferLength >= sizeof(EMUSBK_ISO_SUBMIT_IN)) ? submit->RequestSize : 0);
			goto Done;
		}
		// Lock the user EMUSBK_ISO_REQUEST for write so per-packet status/length
		// can be written back on completion. Reuses IsoEx.ContextMemory until
		// REQUEST_CONTEXT is restructured.
		status = WdfRequestProbeAndLockUserBufferForWrite(Request, submit->Request, submit->RequestSize, &requestContext->IsoEx.ContextMemory);
		if (!NT_SUCCESS(status))
		{
			USBERR("EMUSBK_IOCTL_ISO_SUBMIT: probe-and-lock failed. status=%08Xh\n", status);
			goto Done;
		}
	}

Done:
	if(NT_SUCCESS(status))
	{
		status = WdfDeviceEnqueueRequest(Device, Request);
		if(NT_SUCCESS(status)) return;

		USBERR("WdfDeviceEnqueueRequest failed. status=%08Xh\n", status);
	}

	WdfRequestComplete(Request, status);
	return;
}
