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

PINTERFACE_CONTEXT Interface_GetContextByNumber(__in PDEVICE_CONTEXT deviceContext,
        __in UCHAR interfaceNumber)
{
	UCHAR interfaceIndex;
	UCHAR interfaceCount;

	interfaceCount = deviceContext->InterfaceCount;
	for (interfaceIndex = 0; interfaceIndex < interfaceCount; interfaceIndex++)
	{
		if (deviceContext->InterfaceContext[interfaceIndex].InterfaceDescriptor.bInterfaceNumber == interfaceNumber)
		{
			return &deviceContext->InterfaceContext[interfaceIndex];
		}
	}
	return NULL;
}

NTSTATUS Interface_Stop(__in PDEVICE_CONTEXT deviceContext, __in PINTERFACE_CONTEXT interfaceContext)
{
	NTSTATUS status = STATUS_SUCCESS;
	UCHAR pipeIndex;
	PPIPE_CONTEXT pipeContext;

	UNREFERENCED_PARAMETER(deviceContext);

	// mark pipe contexts as InValid
	// stop all of the pipes and purge queues
	for (pipeIndex = 0; pipeIndex < interfaceContext->PipeCount; pipeIndex++)
	{
		pipeContext = interfaceContext->PipeContextByIndex[pipeIndex];
		if (pipeContext)
		{
			Pipe_Stop(pipeContext, WdfIoTargetCancelSentIo, TRUE, FALSE);
		}
	}

	return status;
}

NTSTATUS Interface_Start(__in PDEVICE_CONTEXT deviceContext,
                         __in PINTERFACE_CONTEXT interfaceContext)
{
	NTSTATUS					status = STATUS_SUCCESS;
	UCHAR						pipeIndex;
	PPIPE_CONTEXT pipeContext;

	// start all the pipes on interfaceContext.
	for (pipeIndex = 0; pipeIndex < interfaceContext->PipeCount; pipeIndex++)
	{
		pipeContext = interfaceContext->PipeContextByIndex[pipeIndex];
		if (pipeContext)
		{
			Pipe_Start(deviceContext, pipeContext, FALSE);
		}
	}
	return status;
}

VOID Interface_DeletePipesAndQueues(__in PINTERFACE_CONTEXT interfaceContext)
{
	UCHAR pipeIndex;

	for (pipeIndex = 0; pipeIndex < interfaceContext->PipeCount; pipeIndex++)
	{
		PPIPE_CONTEXT pipeContext = interfaceContext->PipeContextByIndex[pipeIndex];
		
		// this needs to be re-initialized in subsequent code but we null it here
		// because nothing else should be using it at this point.
		interfaceContext->PipeContextByIndex[pipeIndex] = NULL;

		if (!pipeContext)
		{
			// should certainly never happen; indicates corrupted memory
			USBERRN("NULL pipeContext at index %u. Memory may be corrupt!", pipeIndex);
			continue;
		}

		// the context should always be marked invalid at this point
		// delete the queues for all pipes associated with this interface
		if (pipeContext->IsValid == FALSE && 
			pipeContext->Queue != WDF_NO_HANDLE && 
			(pipeContext->PipeInformation.EndpointAddress & 0xF))
		{
			USBDBGN("pipeID=%02Xh Destroying pipe queue.", pipeContext->PipeInformation.EndpointAddress);
			WdfObjectDelete(pipeContext->Queue);
			pipeContext->Queue = WDF_NO_HANDLE;
		}

		// mark the pipe handle as null.  The framework destroys these for us.
		pipeContext->Pipe = WDF_NO_HANDLE;
	}

	// set the pipe count to zero
	interfaceContext->PipeCount = 0;
}

NTSTATUS Interface_InitContext(__in PDEVICE_CONTEXT deviceContext,
                               __in PINTERFACE_CONTEXT interfaceContext)
{
	NTSTATUS status = STATUS_SUCCESS;
	UCHAR pipeIndex;

	if (interfaceContext->Interface == WDF_NO_HANDLE)
	{
		// interface indexes are assigned only once during configuration.
		// memory may be corrupt
		// invalid config descriptor?
		// WDF decided not to give us an interface handle for some unknown reason
		USBERR("WdfUsbTargetDeviceGetInterface returned a null interface handle at index %u\n", interfaceContext->InterfaceIndex);
		return STATUS_FILE_CORRUPT_ERROR;
	}

	// get the configured alt setting index for this inteface
	interfaceContext->SettingIndex = WdfUsbInterfaceGetConfiguredSettingIndex(interfaceContext->Interface);

	// get the interface descriptor
	WdfUsbInterfaceGetDescriptor(
	    interfaceContext->Interface,
	    interfaceContext->SettingIndex,
	    &interfaceContext->InterfaceDescriptor);

	// get the number of configured pipes
	interfaceContext->PipeCount = WdfUsbInterfaceGetNumConfiguredPipes(interfaceContext->Interface);

	// Descriptor-supplied, same hazard as InterfaceCount: PipeContextByIndex[]
	// holds LIBUSB_MAX_ENDPOINT_COUNT entries and nothing below re-checks.
	if (interfaceContext->PipeCount > LIBUSB_MAX_ENDPOINT_COUNT)
	{
		USBWRNN("Interface %u reports %u pipes; using the first %u",
		        interfaceContext->InterfaceDescriptor.bInterfaceNumber,
		        interfaceContext->PipeCount, (ULONG)LIBUSB_MAX_ENDPOINT_COUNT);
		interfaceContext->PipeCount = LIBUSB_MAX_ENDPOINT_COUNT;
	}

	// get the pipe handles and information
	for(pipeIndex = 0; pipeIndex < interfaceContext->PipeCount; pipeIndex++)
	{
		WDF_USB_PIPE_INFORMATION pipeInfo;
		WDFUSBPIPE pipe;
		PPIPE_CONTEXT pipeContext;

		// get the pipe handle and information
		WDF_USB_PIPE_INFORMATION_INIT(&pipeInfo);
		pipe = WdfUsbInterfaceGetConfiguredPipe(interfaceContext->Interface, pipeIndex, &pipeInfo);
		if (!pipe)
		{
			USBERR("WdfUsbInterfaceGetConfiguredPipe returned a null pipe handle at index %u\n", pipeIndex);
			// make sure we can't use this pipe
			interfaceContext->PipeCount = pipeIndex;
			status = STATUS_INSUFFICIENT_RESOURCES;
			return status;
		}

		// get the pipe context by endpoint id from the master pipe list
		// this is never null
		pipeContext = GetPipeContextByID(deviceContext, pipeInfo.EndpointAddress);

		// set the pipe context by index in the interface context
		interfaceContext->PipeContextByIndex[pipeIndex] = pipeContext;

		// update the pipe information
		// this needs to be done BEFORE calling Policy_InitPipe
		RtlCopyMemory(&pipeContext->PipeInformation, &pipeInfo, sizeof(WDF_USB_PIPE_INFORMATION));

		// set the default pipe polices
		// NOTE: This is done only once for any given endpoint ID
		Policy_InitPipe(deviceContext, pipeContext);

		// always update the pipe handle
		pipeContext->Pipe = pipe;

		// Step 5 strip: Pipe_CalcMaxTransferSize was a libusbK clamp on top of
		// the WDF-supplied MaximumTransferSize. Iso submission goes through our
		// own URB construction (drv_xfer_iso.c), which sets TransferBufferLength
		// per-URB based on the user-supplied packet array — the field on
		// pipeInfo is informational only after the strip. Take WDF's value as-is.

		USBDBG("configured %s pipe: PipeID=%02Xh MaximumPacketSize=%u MaximumTransferSize=%u PipeType=%s\n",
		       GetEndpointDirString(pipeInfo.EndpointAddress), pipeInfo.EndpointAddress, pipeInfo.MaximumPacketSize, pipeInfo.MaximumTransferSize, GetPipeTypeString(pipeInfo.PipeType));
	}

	return status;
}

NTSTATUS Interface_SetAltSetting(__in     PDEVICE_CONTEXT deviceContext,
                                 __in     UCHAR interfaceNumber,
                                 __in     UCHAR alternateSetting,
                                 __in_opt PFILE_OBJECT fileObject,
                                 __out    PINTERFACE_CONTEXT* interfaceContext)
{
	NTSTATUS                                 status;
	WDF_OBJECT_ATTRIBUTES                    pipesAttributes;
	WDF_USB_INTERFACE_SELECT_SETTING_PARAMS  selectSettingParams;
	USB_INTERFACE_DESCRIPTOR                 interfaceDescriptor;
	UCHAR                                    altCount;
	UCHAR                                    altIndex = BYTE_MAX;
	UCHAR                                    altPos;
	PFILE_OBJECT                             currentOwner;

	if (!deviceContext->UsbConfigurationDescriptor)
	{
		status = STATUS_INVALID_DEVICE_STATE;
		USBERR("Interface_SetAltSetting: device not configured\n");
		goto Done;
	}

	*interfaceContext = Interface_GetContextByNumber(deviceContext, interfaceNumber);
	if (!*interfaceContext || (*interfaceContext)->Interface == WDF_NO_HANDLE)
	{
		status = STATUS_NO_MORE_ENTRIES;
		USBERR("Interface_SetAltSetting: interface number %u not found\n", interfaceNumber);
		goto Done;
	}

	// =====================================================================
	// EXCLUSIVITY GATE — single-streamer claim per interface.
	//
	// Only ONE FileObject may hold a non-zero alt setting on any given
	// streaming interface at a time. This prevents two DAWs from both
	// trying to drive the same iso pipe (which would interleave their
	// URBs at the bus level and cause audible glitching).
	//
	//   alt != 0 (claiming the streaming pipe):
	//     - no current owner       → claim it
	//     - current owner == us    → OK (rate change within our session)
	//     - current owner == other → STATUS_SHARING_VIOLATION
	//
	//   alt == 0 (releasing the streaming pipe):
	//     - no current owner       → no-op (already released)
	//     - current owner == us    → release (clear ClaimedByFileObject)
	//     - current owner == other → STATUS_SHARING_VIOLATION
	//                                (don't let us switch off their pipe)
	//
	// Cleanup on file close happens in Interface_ReleaseAll, called from
	// Device_OnFileClose — covers crashed/zombied client processes.
	//
	// fileObject == NULL is allowed for in-driver callers (legacy
	// libusbK paths that don't go through IRP_MJ_DEVICE_CONTROL); they
	// bypass the claim. User-mode callers always have a valid FileObject.
	// =====================================================================
	if (fileObject != NULL)
	{
		currentOwner = (*interfaceContext)->ClaimedByFileObject;
		if (currentOwner != NULL && currentOwner != fileObject)
		{
			USBERR("Interface_SetAltSetting: iface %u alt %u busy — owned by FileObject %p, requesting %p\n",
			       interfaceNumber, alternateSetting,
			       (PVOID)currentOwner, (PVOID)fileObject);
			status = STATUS_SHARING_VIOLATION;
			goto Done;
		}
	}

	// Walk the alt-setting array looking for one whose bAlternateSetting matches.
	altCount = WdfUsbInterfaceGetNumSettings((*interfaceContext)->Interface);
	for (altPos = 0; altPos < altCount; altPos++)
	{
		WdfUsbInterfaceGetDescriptor((*interfaceContext)->Interface, altPos, &interfaceDescriptor);
		if (interfaceDescriptor.bAlternateSetting == alternateSetting)
		{
			altIndex = altPos;
			break;
		}
	}
	if (altIndex == BYTE_MAX)
	{
		status = STATUS_NO_MORE_ENTRIES;
		USBERR("Interface_SetAltSetting: alt setting %u not in interface %u\n",
		       alternateSetting, interfaceNumber);
		goto Done;
	}

	if ((*interfaceContext)->SettingIndex == altIndex)
	{
		USBMSG("alt setting index %u already selected on interface %u\n",
		       altIndex, interfaceNumber);
		status = STATUS_SUCCESS;
		goto Done;
	}

	WDF_OBJECT_ATTRIBUTES_INIT(&pipesAttributes);
	WDF_USB_INTERFACE_SELECT_SETTING_PARAMS_INIT_SETTING(&selectSettingParams, altIndex);

	status = Interface_Stop(deviceContext, (*interfaceContext));
	if (!NT_SUCCESS(status))
	{
		USBERR("Interface_Stop failed. status=%Xh", status);
		goto Done;
	}
	status = WdfUsbInterfaceSelectSetting((*interfaceContext)->Interface, &pipesAttributes, &selectSettingParams);
	if (!NT_SUCCESS(status))
	{
		// RECOVER FROM WDF'S CURRENT TRUTH, never from our cached handles.
		//
		// WdfUsbInterfaceSelectSetting deletes the PREVIOUS setting's pipe
		// objects before it can fail, so by the time we are here every
		// pipeContext->Pipe we still hold is a FREED handle. The old
		// recovery just called Interface_Start, which walks those stale
		// contexts and marks them IsValid=TRUE again over the dangling
		// handles - and the next RESET_PIPE / ABORT_PIPE dereferenced one
		// inside WDF, a 0x3B bugcheck ioctlfuzz hit 2026-09-08 (identical
		// stale handle across two boots, so not a random read - a
		// re-validated dead pipe). Rebuild the contexts exactly as the
		// success path above does: drop the stale handles, re-fetch
		// whatever setting WDF actually landed on, and start only those.
		NTSTATUS recover;

		USBERR("unable to set alt setting index %u on interface number %u\n", altIndex,
		       (*interfaceContext)->InterfaceDescriptor.bInterfaceNumber);

		(*interfaceContext)->SettingIndex =
		    WdfUsbInterfaceGetConfiguredSettingIndex((*interfaceContext)->Interface);
		Interface_DeletePipesAndQueues((*interfaceContext));
		recover = Interface_InitContext(deviceContext, (*interfaceContext));
		if (NT_SUCCESS(recover))
		{
			recover = Interface_Start(deviceContext, (*interfaceContext));
		}
		if (!NT_SUCCESS(recover))
		{
			USBERR("alt-setting recovery failed. status=%Xh", recover);
		}
	}
	else
	{
		USBMSG("selected alt setting index %u on interface number %u\n", altIndex,
		       (*interfaceContext)->InterfaceDescriptor.bInterfaceNumber);

		(*interfaceContext)->SettingIndex = WdfUsbInterfaceGetConfiguredSettingIndex((*interfaceContext)->Interface);

		// Update streaming-pipe claim AFTER the SelectSetting succeeded so
		// a failing transition doesn't strand the claim in an inconsistent
		// state. fileObject is the user-mode caller; NULL = in-driver call.
		if (fileObject != NULL)
		{
			if (alternateSetting != 0)
			{
				(*interfaceContext)->ClaimedByFileObject = fileObject;
			}
			else
			{
				(*interfaceContext)->ClaimedByFileObject = NULL;
			}
		}

		Interface_DeletePipesAndQueues((*interfaceContext));

		status = Interface_InitContext(deviceContext, (*interfaceContext));
		if (!NT_SUCCESS(status))
		{
			USBERR("Interface_InitContext failed. status=%Xh", status);
			goto Done;
		}

		status = Interface_Start(deviceContext, (*interfaceContext));
		if (!NT_SUCCESS(status))
		{
			USBERR("Interface_Start failed. status=%Xh", status);
			goto Done;
		}
	}

Done:
	return status;
}

NTSTATUS Interface_GetAltSetting(
    __in  PDEVICE_CONTEXT deviceContext,
    __in  UCHAR interfaceNumber,
    __out PINTERFACE_CONTEXT* interfaceContext)
{
	if (!deviceContext->UsbConfigurationDescriptor)
	{
		USBERR("Interface_GetAltSetting: device not configured\n");
		return STATUS_INVALID_DEVICE_STATE;
	}
	*interfaceContext = Interface_GetContextByNumber(deviceContext, interfaceNumber);
	if (!*interfaceContext)
	{
		USBERR("Interface_GetAltSetting: interface number %u not found\n", interfaceNumber);
		return STATUS_NO_MORE_ENTRIES;
	}
	return STATUS_SUCCESS;
}

NTSTATUS Interface_ReleaseAll(__in  PDEVICE_CONTEXT deviceContext,
                              __in  PFILE_OBJECT fileObject)
{
	INT i;

	USBMSG("releasing all interfaces bound to file object %p\n", fileObject);   // a pointer (audit 2 K5)

	for (i = 0; i < deviceContext->InterfaceCount; i++)
	{
		PINTERFACE_CONTEXT ic = &deviceContext->InterfaceContext[i];
		if (ic->ClaimedByFileObject == fileObject)
		{
			// BACK TO ALT 0 (audit 2 K2). Clearing only the claim left the
			// interface on its streaming alt, and the controller kept that
			// alt's bandwidth reserved until some client set another - with
			// four boxes on one xHCI controller, enough to refuse a DIFFERENT
			// box its alt. A client that closes properly is already at alt 0
			// (EngineClose sets it, which also drops the claim), so this runs
			// only for one that did not: a host that crashed or was killed.
			//
			// The same SET_ALT the IOCTL path makes, under the same
			// PipeConfigLock (the caller, Device_OnFileClose, holds it) and as
			// the owner, so the claim gate lets it through. By the time a
			// handle closes, its requests have all completed. A select that
			// fails (the box already removed) takes SetAltSetting's own
			// recovery path; the claim goes either way.
			PINTERFACE_CONTEXT unused = NULL;
			NTSTATUS st = Interface_SetAltSetting(deviceContext,
			                                      ic->InterfaceDescriptor.bInterfaceNumber,
			                                      0, fileObject, &unused);
			if (!NT_SUCCESS(st))
			{
				USBWRNN("interface %u not returned to alt 0 on close. status=%08Xh",
				        ic->InterfaceDescriptor.bInterfaceNumber, st);
			}
			ic->ClaimedByFileObject = NULL;
		}
	}

	return STATUS_SUCCESS;
}

