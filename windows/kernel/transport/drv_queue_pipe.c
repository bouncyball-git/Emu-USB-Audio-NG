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

// warning C4127: conditional expression is constant.
#pragma warning(disable: 4127)

#include "drv_common.h"

#if (defined(ALLOC_PRAGMA) && defined(PAGING_ENABLED))
//#pragma alloc_text(PAGE, PipeQueue_OnIoControl)
//#pragma alloc_text(PAGE, PipeQueue_OnRead)
//#pragma alloc_text(PAGE, PipeQueue_OnWrite)
#endif

VOID PipeQueue_OnIoControl(__in WDFQUEUE Queue,
						   __in WDFREQUEST Request,
						   __in size_t OutputBufferLength,
						   __in size_t InputBufferLength,
						   __in ULONG IoControlCode)
{
	NTSTATUS status;
	ULONG length = 0;
	PREQUEST_CONTEXT requestContext = GetRequestContext(Request);
	PQUEUE_CONTEXT queueContext = NULL;

	VALIDATE_REQUEST_CONTEXT(requestContext, status);
	if (!NT_SUCCESS(status)) goto Done;

	if ((queueContext = GetQueueContext(Queue)) == NULL)
	{
		status = STATUS_INVALID_DEVICE_REQUEST;
		USBERRN("Invalid queue context");
		goto Done;
	}

	switch(IoControlCode)
	{
	case EMUSBK_IOCTL_ISO_SUBMIT_OUT:
	case EMUSBK_IOCTL_ISO_SUBMIT_IN:
		if (queueContext->Info.PipeType == WdfUsbPipeTypeIsochronous)
		{
			XferIsoSubmit(Queue, Request);
			return;
		}
		status = STATUS_INVALID_PARAMETER;
		USBERRN("EMUSBK_IOCTL_ISO_SUBMIT on non-iso pipe %s",
		        GetPipeTypeString(queueContext->Info.PipeType));
		break;

	case EMUSBK_IOCTL_CONTROL_TRANSFER:
		XferCtrl(Queue, Request, InputBufferLength, OutputBufferLength);
		return;

	default:

		USBERR("unknown IoControlCode %Xh (function=%04Xh)\n", IoControlCode, FUNCTION_FROM_CTL_CODE(IoControlCode));
		status = STATUS_INVALID_DEVICE_REQUEST;
		WdfRequestCompleteWithInformation(Request, status, 0);

		return;
	}

Done:
	WdfRequestCompleteWithInformation(Request, status, length);
	return;

}
// Step 12 strip: PipeQueue_OnRead / PipeQueue_OnWrite removed. emusbk does not
// support ReadFile/WriteFile semantics on iso pipes; iso traffic flows via
// EMUSBK_IOCTL_ISO_SUBMIT_OUT/IN exclusively. Pipe_InitQueueConfig no longer
// installs EvtIoRead/EvtIoWrite, so any ReadFile/WriteFile attempt fails fast
// with STATUS_INVALID_DEVICE_REQUEST from WDF.

// Step 5 strip: Queue_OnStop / Queue_OnResume removed. They were only ever
// installed on the libusbK sequential bulk-pipe queue (gone in step 2). The
// iso parallel queue uses default WDF stop/resume — in-flight URBs cancel on
// power-down, the device-remove path completes them with STATUS_CANCELLED.
