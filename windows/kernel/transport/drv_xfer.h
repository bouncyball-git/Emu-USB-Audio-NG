/*! \file drv_xfer.h
*/

#ifndef __KUSB_XFER_H__
#define __KUSB_XFER_H__

#include "drv_private.h"

#define mXfer_HandlePipeResetScenarios(mStatus,mQueueContext, mRequestContext) do { 															\
		/* handle pipe reset scenarios: ResetPipeOnResume, AutoClearStall */																		\
		if ((mQueueContext->ResetPipeForResume && mRequestContext->Policies.ResetPipeOnResume) ||   												\
		        (mQueueContext->ResetPipeForStall && mRequestContext->Policies.AutoClearStall)) 													\
		{   																																		\
			mStatus = WdfUsbTargetPipeResetSynchronously(mQueueContext->PipeHandle, WDF_NO_HANDLE, NULL);   										\
			if (!NT_SUCCESS(mStatus))   																											\
			{   																																	\
				USBERR(" PipeID=%02Xh WdfUsbTargetPipeResetSynchronously failed. Status=%08Xh\n", mQueueContext->Info.EndpointAddress, mStatus);	\
			}   																																	\
			else																																	\
			{   																																	\
				mQueueContext->IsFreshPipeReset=TRUE;																								\
				mQueueContext->IsoStartAsap = FALSE;	/* chain again (audit 2 K6) */  															\
				mQueueContext->ResetPipeForResume = FALSE;  																						\
				mQueueContext->ResetPipeForStall = FALSE;   																						\
			}   																																	\
		}   																																		\
	} while(0)


#define mXfer_HandlePipeResetScenariosForComplete(mStatus, mQueueContext, mRequestContext) do {									\
		if (!NT_SUCCESS(mStatus)) 																									\
		{ 																															\
			if ((mRequestContext->Policies.AutoClearStall) && (mStatus != STATUS_DEVICE_NOT_CONNECTED && mStatus != STATUS_CANCELLED))	\
			{ 																														\
				USBMSGN("PipeID=%02Xh AutoClearStall engaged.", mQueueContext->Info.EndpointAddress); 								\
				mQueueContext->ResetPipeForStall = TRUE;  																			\
			} 																														\
		} 																															\
	}while(0)

// STATUS_IO_TIMEOUT is set by the driver when a timeout policy expires.
// STATUS_CANCELLED is set as a result of the user cancelling the request.
#define Xfer_CheckPipeStatus(status, pipeID)																	\
	switch(status)																								\
	{ 																											\
	case STATUS_SUCCESS:  																						\
		break;																									\
	case STATUS_TIMEOUT:  																						\
	case STATUS_IO_TIMEOUT:   																					\
		USBWRNN("[Timeout] PipeID=%02Xh Status=%08Xh",pipeID, status); 											\
		break;																									\
	case STATUS_CANCELLED:																						\
		USBWRNN("[Cancelled] PipeID=%02Xh Status=%08Xh",pipeID, status);										\
		break;																									\
	default:  																									\
		USBERRN("[Failure] PipeID=%02Xh Status=%08Xh",pipeID, status); 											\
		break;																									\
	}

VOID XferCtrl (
    __in WDFQUEUE Queue,
    __in WDFREQUEST Request,
    __in size_t InputBufferLength,
    __in size_t OutputBufferLength);

// EMUSBK_IOCTL_ISO_SUBMIT_OUT / EMUSBK_IOCTL_ISO_SUBMIT_IN handler. Reads
// the user EMUSBK_ISO_REQUEST (probed-and-locked by Request_PreIoInitialize
// into requestContext->IsoEx.ContextMemory) and submits the iso URB.
VOID XferIsoSubmit(
    __in WDFQUEUE Queue,
    __in WDFREQUEST Request);

FORCEINLINE NTSTATUS SetRequestTimeout(__in PREQUEST_CONTEXT requestContext,
                                       __in WDFREQUEST wdfRequest,
                                       __inout PWDF_REQUEST_SEND_OPTIONS wdfSendOptions)
{
	NTSTATUS status = STATUS_SUCCESS;
	UINT timeoutMS = requestContext->Timeout;
	if (timeoutMS && timeoutMS != (UINT) - 1)
	{
		USBDBG("timeout=%ums\n", timeoutMS);
		WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(wdfSendOptions, WDF_REL_TIMEOUT_IN_MS(timeoutMS));
		if (!NT_SUCCESS((status = WdfRequestAllocateTimer(wdfRequest))))
		{
			USBERR("WdfRequestAllocateTimer failed. status=%Xh\n", status);
		}
	}

	return status;
}

// wdfSendOptions is OPTIONAL: NULL is the documented way to call
// WdfRequestSend with default options, and every iso/control caller here
// passes NULL. Annotating it __in made PREfast flag those calls.
FORCEINLINE NTSTATUS SubmitAsyncQueueRequest(
    __in PQUEUE_CONTEXT queueContext,
    __in WDFREQUEST wdfRequest,
    __in EVT_WDF_REQUEST_COMPLETION_ROUTINE completionRoutine,
    __in_opt PWDF_REQUEST_SEND_OPTIONS wdfSendOptions,
    __in_opt WDFCONTEXT completionContext)
{
	NTSTATUS status = STATUS_SUCCESS;
	WdfRequestSetCompletionRoutine(wdfRequest, completionRoutine, completionContext);
	if (!WdfRequestSend(wdfRequest, WdfUsbTargetPipeGetIoTarget(queueContext->PipeHandle), wdfSendOptions))
	{
		status = WdfRequestGetStatus(wdfRequest);
		USBERR("WdfRequestSend failed. pipeID=%02Xh status=%Xh\n", queueContext->Info.EndpointAddress, status);
	}
	return status;
}

// UrbFormatBulkRequestContext and friends were removed here: bulk support
// went at the step-5 strip, and the code referenced REQUEST_CONTEXT fields
// (TotalTransferred, OriginalTransferMDL) that no longer exist.

#endif
