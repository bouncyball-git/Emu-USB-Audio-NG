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
#pragma alloc_text(PAGE, Pipe_Reset)
#pragma alloc_text(PAGE, Pipe_Abort)
#pragma alloc_text(PAGE, Pipe_Start)
#pragma alloc_text(PAGE, Pipe_Stop)
#pragma alloc_text(PAGE, Pipe_StartAll)
#pragma alloc_text(PAGE, Pipe_StopAll)
#endif

// The libusbK "PIPE_xx" file-name table and Pipe_GetContextFromName
// were removed 2026-09-05 (audit T2 / Phase 3): nothing in this project
// opens a device with a trailing pipe name, every transfer addresses its
// pipe by id inside the IOCTL, and the resolver touched a pipe context
// without PipeConfigLock. Device_OnFileCreate now refuses any name.

NTSTATUS Pipe_Reset(__in PDEVICE_CONTEXT deviceContext,
                    __in UCHAR pipeID)
{
	NTSTATUS status = STATUS_INVALID_PARAMETER;
	PPIPE_CONTEXT pipeContext;

	PAGED_CODE();

	pipeContext = GetPipeContextByID(deviceContext, pipeID);
	// IsValid, not just a non-NULL handle. Any pipeID a caller sends maps
	// into PipeContextByID[] (GetPipeContextByID masks it into range), so
	// this always returns a real context - but one for an endpoint not
	// currently configured holds a STALE Pipe handle from a prior alt
	// setting, which teardown does not always clear. IsValid is the
	// struct's "exists and is ready" flag: Pipe_Stop clears it before any
	// teardown, the configure path sets it only once the pipe is live, and
	// both run under PipeConfigLock as this does. Testing the raw handle
	// let a stale one through - RESET_PIPE's twin of the ABORT_PIPE
	// bugcheck ioctlfuzz hit 2026-09-08 (0x3B in WdfUsbTargetPipeAbort).
	if (pipeContext->IsValid && pipeContext->Pipe)
	{
		USBMSG("pipeID=%02Xh\n", pipeID);

		status = WdfUsbTargetPipeResetSynchronously(pipeContext->Pipe, WDF_NO_HANDLE, NULL);
		if (!NT_SUCCESS(status))
		{
			USBERR("WdfUsbTargetPipeResetSynchronously failed pipeID=%02Xh status=%Xh\n", pipeID, status);
		}
		else
		{
			if (pipeContext->Queue)
			{
				PQUEUE_CONTEXT queueContext = GetQueueContext(pipeContext->Queue);
				queueContext->IsFreshPipeReset = TRUE;
				queueContext->IsoStartAsap     = FALSE;   // chain again (audit 2 K6)
			}
		}
	}
	else
	{
		USBERR("pipeID=%02Xh not found\n", pipeID);
	}

	return status;
}

NTSTATUS Pipe_Abort(__in PDEVICE_CONTEXT deviceContext,
                    __in UCHAR pipeID)
{
	NTSTATUS status = STATUS_INVALID_PARAMETER;
	PPIPE_CONTEXT pipeContext;

	PAGED_CODE();

	pipeContext = GetPipeContextByID(deviceContext, pipeID);
	// IsValid, not just a non-NULL handle - see the same guard in
	// Pipe_Reset above. This is the exact site ioctlfuzz bugchecked
	// 2026-09-08: ABORT_PIPE with a pipeID for an unconfigured endpoint
	// whose context still held a stale Pipe from a previous alt setting,
	// so WdfUsbTargetPipeAbortSynchronously dereferenced freed WDF memory
	// (0x3B SYSTEM_SERVICE_EXCEPTION in FxObjectHandleGetPtrAndGlobals).
	if (pipeContext->IsValid && pipeContext->Pipe)
	{
		USBMSG("pipeID=%02Xh\n", pipeID);

		status = WdfUsbTargetPipeAbortSynchronously(pipeContext->Pipe, WDF_NO_HANDLE, NULL);
		if (!NT_SUCCESS(status))
		{
			USBERR("WdfUsbTargetPipeResetSynchronously failed pipeID=%02Xh status=%Xh\n", pipeID, status);
		}
	}
	else
	{
		USBERR("pipeID=%02Xh not found\n", pipeID);
	}

	return status;
}

NTSTATUS Pipe_Stop(__in PPIPE_CONTEXT pipeContext,
                   __in WDF_IO_TARGET_SENT_IO_ACTION WdfIoTargetSentIoAction,
                   __in BOOLEAN purgeQueue,
				   __in BOOLEAN stopIoTarget)
{
	NTSTATUS status = STATUS_SUCCESS;
	PAGED_CODE();

	if (pipeContext->IsValid == TRUE)
	{
		pipeContext->IsValid = FALSE; // mark context invalid.

		if (pipeContext->Queue && purgeQueue)	// stop queue, cancel any outstanding requests
			WdfIoQueuePurgeSynchronously(pipeContext->Queue);

		if (pipeContext->Pipe && stopIoTarget)
			PipeStop(pipeContext, WdfIoTargetSentIoAction); // stop pipe, cancel any outstanding requests
	}
	else
	{
		USBERRN("Invalid pipeContext");
		status = STATUS_INVALID_PIPE_STATE;
	}
	return status;
}

// sends an abort pipe request on all open pipes.
VOID Pipe_StopAll(__in PDEVICE_CONTEXT deviceContext, __in BOOLEAN stopIoTarget)
{
	PPIPE_CONTEXT pipeContext = NULL;
	UCHAR interfaceIndex, pipeIndex;
	UCHAR interfaceCount, pipeCount;

	PAGED_CODE();

	interfaceCount = deviceContext->InterfaceCount;
	for (interfaceIndex = 0; interfaceIndex < interfaceCount; interfaceIndex++)
	{
		pipeCount = deviceContext->InterfaceContext[interfaceIndex].PipeCount;
		for (pipeIndex = 0; pipeIndex < pipeCount; pipeIndex++)
		{
			pipeContext = deviceContext->InterfaceContext[interfaceIndex].PipeContextByIndex[pipeIndex];
			// Interface_DeletePipesAndQueues leaves NULL slots behind, and
			// Pipe_Stop dereferences unconditionally. Same guard as
			// Interface_Stop; callers hold PipeConfigLock, this is the
			// backstop.
			if (!pipeContext) continue;
			Pipe_Stop(pipeContext, WdfIoTargetCancelSentIo, TRUE, stopIoTarget);
		}
	}
}

VOID Pipe_InitQueueConfig(
    __in PPIPE_CONTEXT pipeContext,
    __out WDF_IO_QUEUE_CONFIG* queueConfig)
{
	if (!pipeContext->Pipe)
	{
		// Default (Control) pipe — sequential dispatch is the simplest contract:
		// at most one control transfer in flight at a time, no parallelism needed.
		WDF_IO_QUEUE_CONFIG_INIT(queueConfig, WdfIoQueueDispatchSequential);
		queueConfig->EvtIoDeviceControl = PipeQueue_OnIoControl;
		return;
	}

	// Step 5 strip: with bulk gone and the libusbK RawIO/SimulParallelRequests
	// policies retired, the only configurable pipe is iso. Iso must be parallel
	// so multiple URBs can be in flight simultaneously (Creative's recipe runs
	// ~8 URBs deep with chained StartFrame).
	//
	// Step 12 strip: only EvtIoDeviceControl is installed. Iso traffic flows
	// exclusively through EMUSBK_IOCTL_ISO_SUBMIT_OUT/IN; ReadFile/WriteFile
	// is rejected by WDF with STATUS_INVALID_DEVICE_REQUEST.
	USBDBGN("Configuring parallel queue..");
	WDF_IO_QUEUE_CONFIG_INIT(queueConfig, WdfIoQueueDispatchParallel);
	queueConfig->EvtIoDeviceControl = PipeQueue_OnIoControl;
}

NTSTATUS Pipe_InitQueue(
    __in PDEVICE_CONTEXT deviceContext,
    __in PPIPE_CONTEXT pipeContext,
    __out WDFQUEUE* queueRef)
{
	WDF_IO_QUEUE_CONFIG queueConfig;
	WDF_OBJECT_ATTRIBUTES objectAttributes;
	NTSTATUS status = STATUS_INVALID_HANDLE;
	WDFQUEUE queue = NULL;
	PQUEUE_CONTEXT queueContext;

	WDF_OBJECT_ATTRIBUTES_INIT(&objectAttributes);
	objectAttributes.SynchronizationScope = WdfSynchronizationScopeQueue;

	*queueRef = NULL;

	// All queues get a context. At the very least, they will use a local copy of policy and pipe information
	WDF_OBJECT_ATTRIBUTES_SET_CONTEXT_TYPE(&objectAttributes, QUEUE_CONTEXT);

	queueConfig.DispatchType = WdfIoQueueDispatchInvalid;
	Pipe_InitQueueConfig(pipeContext, &queueConfig);

	if (queueConfig.DispatchType != WdfIoQueueDispatchInvalid)
	{
		status = WdfIoQueueCreate(deviceContext->WdfDevice,
		                          &queueConfig,
		                          &objectAttributes,
		                          &queue);
		if (!NT_SUCCESS(status))
		{
			USBERR("WdfIoQueueCreate failed. pipeID=%02Xh status=%Xh\n", pipeContext->PipeInformation.EndpointAddress, status);
			goto Exit;
		}

		queueContext = GetQueueContext(queue);

		queueContext->IsFreshPipeReset = TRUE;
		queueContext->IsoStartAsap     = FALSE;   // (zeroed context; stated for the reader - audit 2 K6)

		queueContext->PipeHandle = pipeContext->Pipe;

		RtlCopyMemory(&queueContext->Info, &pipeContext->PipeInformation, sizeof(queueContext->Info));

		// Step 5 strip: bulk over-run buffer (OverMem/OverBuf) gone — that
		// existed for libusbK's ALLOW_PARTIAL_READS / AUTO_FLUSH on bulk pipes,
		// which we don't have any of.
	}

	*queueRef = queue;

Exit:
	return status;
}


//
// PRE REQUIREMENTS:
// * pipeContext->IsValid == FALSE
// * Queue(if any) must be stopped
// * IoTarget must be stopped
//
// On return the pipe and queue are started and the context is marked valid again.
//
NTSTATUS Pipe_InitContext(__in PDEVICE_CONTEXT deviceContext,
                          __in PPIPE_CONTEXT pipeContext,
						  __in BOOLEAN startIoTarget)
{
	NTSTATUS status = STATUS_INVALID_HANDLE;
	WDFQUEUE queueOld	= pipeContext->Queue;
	WDFQUEUE queueNew	= NULL;

	if (!pipeContext->Pipe && pipeContext->PipeInformation.PipeType != WdfUsbPipeTypeControl)
	{
		USBERR("pipeID=%02Xh invalid pipe handle\n", pipeContext->PipeInformation.EndpointAddress);
		goto Done;
	}

	// A queue, once created, lives as long as the pipe context: nothing
	// ever changed the policies in a way that needed it rebuilt (the
	// IsQueueDirty flag this used to test was never set anywhere).
	if (queueOld == NULL)
	{
		if (queueOld != NULL)
		{
			// We need to delete the old pipe queue.
			USBDBGN("pipeID=%02Xh Destroying old pipe queue.", pipeContext->PipeInformation.EndpointAddress);
			WdfObjectDelete(queueOld);
			queueOld = NULL;
		}
		USBDBGN("pipeID=%02Xh Creating pipe queue.", pipeContext->PipeInformation.EndpointAddress);
		status = Pipe_InitQueue(deviceContext, pipeContext, &queueNew);
		if (!NT_SUCCESS(status))
		{
			pipeContext->Queue = NULL;
			pipeContext->IsValid = FALSE;
			USBERRN("Pipe_InitQueue failed. pipeID=%02Xh status=%08Xh", pipeContext->PipeInformation.EndpointAddress, status);
			goto Done;
		}

		pipeContext->Queue = queueNew;
		
	}
	else
	{
		// Queue is already created and does not need to be updated.
		status = STATUS_SUCCESS;
		queueNew = queueOld;
	}
	if (!queueNew && NT_SUCCESS(status))
		status = STATUS_INVALID_PIPE_STATE;

	if (NT_SUCCESS(status))
	{
		if (pipeContext->PipeInformation.PipeType != WdfUsbPipeTypeControl)
		{
			if (startIoTarget)
			{
				// start pipe
				USBDBG("pipeID=%02Xh starting..\n", pipeContext->PipeInformation.EndpointAddress);
				
				status = PipeStart(pipeContext);
				if (!NT_SUCCESS(status))
				{
					pipeContext->IsValid = FALSE;
					USBERR("WdfIoTargetStart failed. status=%Xh\n", status);
					goto Done;
				}
			}
		}

		// start queue
		USBDBG("pipeID=%02Xh queue starting..\n", pipeContext->PipeInformation.EndpointAddress);
		WdfIoQueueStart(queueNew);
		pipeContext->IsValid = TRUE;

	}
	else
	{
		USBERR("WdfIoQueueCreate failed. status=%Xh\n", status);
		pipeContext->IsValid = FALSE;
		goto Done;
	}

Done:
	return status;
}

NTSTATUS Pipe_Start(__in PDEVICE_CONTEXT deviceContext,
                    __in PPIPE_CONTEXT pipeContext,
					__in BOOLEAN startIoTarget)
{
	NTSTATUS status = STATUS_INVALID_PIPE_STATE;

	PAGED_CODE();

	if (!pipeContext)
		return status;

	if (pipeContext->IsValid == FALSE)
	{
		status = Pipe_InitContext(deviceContext, pipeContext, startIoTarget);
		if (!NT_SUCCESS(status))
		{
			USBERR("pipeID=%02Xh failed initializing pipe\n",
			       pipeContext->PipeInformation.EndpointAddress);
		}
	}
	else
	{
		USBERRN("pipeContext already valid!");
	}
	return status;
}

VOID Pipe_StartAll(__in PDEVICE_CONTEXT deviceContext, __in BOOLEAN startIoTarget)
{
	PPIPE_CONTEXT pipeContext = NULL;
	UCHAR interfaceIndex, pipeIndex;
	UCHAR interfaceCount, pipeCount;
	NTSTATUS status;

	PAGED_CODE();

	interfaceCount = deviceContext->InterfaceCount;
	for (interfaceIndex = 0; interfaceIndex < interfaceCount; interfaceIndex++)
	{
		pipeCount = deviceContext->InterfaceContext[interfaceIndex].PipeCount;
		for (pipeIndex = 0; pipeIndex < pipeCount; pipeIndex++)
		{
			pipeContext = deviceContext->InterfaceContext[interfaceIndex].PipeContextByIndex[pipeIndex];
			if (!pipeContext) continue; // see Pipe_StopAll
			status = Pipe_Start(deviceContext, pipeContext, startIoTarget);
		}
	}
}


NTSTATUS Pipe_InitDefaultContext(__in PDEVICE_CONTEXT deviceContext)
{
	PPIPE_CONTEXT pipeContext = GetPipeContextByID(deviceContext, 0);
	Policy_InitPipe(deviceContext, pipeContext);

	pipeContext->Pipe = WDF_NO_HANDLE;
	pipeContext->Queue = WDF_NO_HANDLE;

	pipeContext->PipeInformation.MaximumPacketSize		= deviceContext->UsbDeviceDescriptor.bMaxPacketSize0;
	pipeContext->PipeInformation.MaximumTransferSize	= MAX_CONTROL_TRANSFER_SIZE;
	pipeContext->PipeInformation.EndpointAddress		= 0x00;
	pipeContext->PipeInformation.PipeType				= WdfUsbPipeTypeControl;

	pipeContext->TimeoutPolicy							= 5000;

	return Pipe_InitContext(deviceContext, pipeContext, FALSE);
}
