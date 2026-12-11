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
#include "emusbk_guid.h"

extern volatile LONG DeviceInstanceNumber;

// {73CDF6FF-CDDD-43C3-A50D-27E2382B8353}
const GUID EmusbkDeviceGuid =
    { 0x73CDF6FF, 0xCDDD, 0x43C3, { 0xA5, 0x0D, 0x27, 0xE2, 0x38, 0x2B, 0x83, 0x53 } };

#if (defined(ALLOC_PRAGMA) && defined(PAGING_ENABLED))
#pragma alloc_text(PAGE, Device_OnAdd)
#pragma alloc_text(PAGE, Device_OnPrepareHardware)
#pragma alloc_text(PAGE, Device_OnFileCreate)
#pragma alloc_text(PAGE, Device_OnFileClose)
#pragma alloc_text(PAGE, Device_Create)
#pragma alloc_text(PAGE, Device_FetchConfigDescriptor)
#pragma alloc_text(PAGE, Device_Configure)
#endif

NTSTATUS
Device_OnAdd(
    __in WDFDRIVER        Driver,
    __in PWDFDEVICE_INIT  DeviceInit)
/*++
Routine Description:

    EvtDeviceAdd is called by the framework in response to AddDevice
    call from the PnP manager. We create and initialize a device object to
    represent a new instance of the device. All the software resources
    should be allocated in this callback.

Arguments:

    Driver - Handle to a framework driver object created in DriverEntry

    DeviceInit - Pointer to a framework-allocated WDFDEVICE_INIT structure.

Return Value:

    NTSTATUS

--*/
{
	WDF_FILEOBJECT_CONFIG     fileConfig;
	WDF_PNPPOWER_EVENT_CALLBACKS        pnpPowerCallbacks;
	WDF_OBJECT_ATTRIBUTES               fdoAttributes;
	WDF_OBJECT_ATTRIBUTES               fileObjectAttributes;
	WDF_OBJECT_ATTRIBUTES               requestAttributes;
	NTSTATUS                            status;
	WDFDEVICE                           device;
	WDF_DEVICE_PNP_CAPABILITIES         pnpCaps;
	WDF_IO_QUEUE_CONFIG                 ioQueueConfig;
	PDEVICE_CONTEXT                     deviceContext;
	WDFQUEUE                            queue;

	UNREFERENCED_PARAMETER(Driver);

	PAGED_CODE();

	DbgPrint("[emusbk-DIAG] Device_OnAdd: entry\n");

	//
	// Initialize the pnpPowerCallbacks structure.  Callback events for PNP
	// and Power are specified here.  If you don't supply any callbacks,
	// the Framework will take appropriate default actions based on whether
	// DeviceInit is initialized to be an FDO, a PDO or a filter device
	// object.
	//

	WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnpPowerCallbacks);

	pnpPowerCallbacks.EvtDevicePrepareHardware = Device_OnPrepareHardware;
	pnpPowerCallbacks.EvtDeviceD0Entry = Device_OnD0Entry;
	pnpPowerCallbacks.EvtDeviceD0Exit = Device_OnD0Exit;

	WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnpPowerCallbacks);

	//
	// Initialize the request attributes to specify the context size and type
	// for every request created by framework for this device.
	//
	WDF_OBJECT_ATTRIBUTES_INIT(&requestAttributes);
	WDF_OBJECT_ATTRIBUTES_SET_CONTEXT_TYPE(&requestAttributes, REQUEST_CONTEXT);

	WdfDeviceInitSetRequestAttributes(DeviceInit, &requestAttributes);

	//
	// Initialize WDF_FILEOBJECT_CONFIG_INIT struct to tell the
	// framework whether you are interested in handle Create, Close and
	// Cleanup requests that gets genereate when an application or another
	// kernel component opens an handle to the device. If you don't register
	// the framework default behaviour would be complete these requests
	// with STATUS_SUCCESS. A driver might be interested in registering these
	// events if it wants to do security validation and also wants to maintain
	// per handle (fileobject) context.
	//

	WDF_FILEOBJECT_CONFIG_INIT(
	    &fileConfig,
	    Device_OnFileCreate,
	    Device_OnFileClose,
	    WDF_NO_EVENT_CALLBACK
	);

	//
	// Specify a context for FileObject. If you register FILE_EVENT callbacks,
	// the framework by default creates a framework FILEOBJECT corresponding
	// to the WDM fileobject. If you want to track any per handle context,
	// use the context for FileObject. Driver that typically use FsContext
	// field should instead use Framework FileObject context.
	//
	WDF_OBJECT_ATTRIBUTES_INIT(&fileObjectAttributes);
	WDF_OBJECT_ATTRIBUTES_SET_CONTEXT_TYPE(&fileObjectAttributes, FILE_CONTEXT);

	WdfDeviceInitSetFileObjectConfig(DeviceInit,
	                                 &fileConfig,
	                                 &fileObjectAttributes);

#if !defined(BUFFERED_READ_WRITE)
	//
	// I/O type is Buffered by default. We want to do direct I/O for Reads
	// and Writes so set it explicitly.
	WdfDeviceInitSetIoType(DeviceInit, WdfDeviceIoDirect);

#endif


	WdfDeviceInitSetIoInCallerContextCallback(DeviceInit, Request_PreIoInitialize);

	//
	// Now specify the size of device extension where we track per device
	// context.DeviceInit is completely initialized. So call the framework
	// to create the device and attach it to the lower stack.
	//
	WDF_OBJECT_ATTRIBUTES_INIT(&fdoAttributes);
	WDF_OBJECT_ATTRIBUTES_SET_CONTEXT_TYPE(&fdoAttributes, DEVICE_CONTEXT);

	DbgPrint("[emusbk-DIAG] Device_OnAdd: calling WdfDeviceCreate\n");
	status = WdfDeviceCreate(&DeviceInit, &fdoAttributes, &device);
	DbgPrint("[emusbk-DIAG] WdfDeviceCreate returned %08Xh\n", status);
	if (!NT_SUCCESS(status))
	{
		USBERR("WdfDeviceCreate failed. status=%Xh\n", status);
		return status;
	}

	//
	// Get the DeviceObject context by using accessor function specified in
	// the WDF_DECLARE_CONTEXT_TYPE_WITH_NAME macro for DEVICE_CONTEXT.
	//

	deviceContext = GetDeviceContext(device);
	deviceContext->WdfDevice = device;
	deviceContext->InstanceNumber = InterlockedIncrement(&DeviceInstanceNumber);

	// Step 3 strip: registry-driven settings removed. DEVICE_REGSETTINGS struct
	// is zero-initialized by WDF when the device context is created.

	// Step 6 strip: the libusb-win32 legacy "\DosDevices\libusb0-NNNN" symlink
	// loop is gone. User-mode finds the device through the WDF device interface
	// GUID we register below — no \\.\libusb0-XXXX namespace is needed.

	//
	// Tell the framework to set the SurpriseRemovalOK in the DeviceCaps so
	// that you don't get the popup in usermode (on Win2K) when you surprise
	// remove the device.
	//
	WDF_DEVICE_PNP_CAPABILITIES_INIT(&pnpCaps);
	pnpCaps.SurpriseRemovalOK = WdfTrue;

	WdfDeviceSetPnpCapabilities(device, &pnpCaps);

	/*
	Create the default queue. The default queue will be a power managed parallel queue.
	While requests are pending in the default queue the device will not suspend.
	*/
	// Pipe lifetime lock — see DEVICE_CONTEXT::PipeConfigLock. Must exist
	// before the default queue starts dispatching IOCTLs against it, and is
	// parented to the device so it goes away with the device rather than
	// living on the driver object until unload.
	{
		WDF_OBJECT_ATTRIBUTES lockAttributes;
		WDF_OBJECT_ATTRIBUTES_INIT(&lockAttributes);
		lockAttributes.ParentObject = device;
		status = WdfWaitLockCreate(&lockAttributes, &deviceContext->PipeConfigLock);
	}
	if (!NT_SUCCESS(status))
	{
		USBERR("WdfWaitLockCreate failed for PipeConfigLock. status=%Xh\n", status);
		goto Error;
	}

	WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&ioQueueConfig, WdfIoQueueDispatchParallel);

	ioQueueConfig.EvtIoRead = DefaultQueue_OnRead;
	ioQueueConfig.EvtIoWrite = DefaultQueue_OnWrite;
	ioQueueConfig.EvtIoDeviceControl = DefaultQueue_OnIoControl;

	DbgPrint("[emusbk-DIAG] Device_OnAdd: creating default queue\n");
	status = WdfIoQueueCreate(device,
	                          &ioQueueConfig,
	                          WDF_NO_OBJECT_ATTRIBUTES,
	                          &queue);
	DbgPrint("[emusbk-DIAG] WdfIoQueueCreate returned %08Xh\n", status);
	if (!NT_SUCCESS(status))
	{
		USBERR("WdfIoQueueCreate failed  for Default Queue. status=%Xh\n", status);
		goto Error;
	}

	USBD_GetUSBDIVersion(&deviceContext->UsbVersionInfo);

	DbgPrint("[emusbk-DIAG] Device_OnAdd: registering device interface GUID\n");
	status = WdfDeviceCreateDeviceInterface(device, (LPGUID)&EmusbkDeviceGuid, NULL);
	DbgPrint("[emusbk-DIAG] WdfDeviceCreateDeviceInterface returned %08Xh\n", status);
	if (!NT_SUCCESS(status))
	{
		USBERR("WdfDeviceCreateDeviceInterface failed. status=%Xh\n", status);
		goto Error;
	}
	DbgPrint("[emusbk-DIAG] Device_OnAdd: success\n");
	USBMSG("[dev-id=#%d] assigned DeviceInterfaceGUID " EMUSBK_DEVICE_GUID_STRING_A "\n",
	       deviceContext->InstanceNumber);

	return status;

Error:
	if (DeviceInit)
	{
		WdfDeviceInitFree(DeviceInit);
		DeviceInit = NULL;
	}
	return status;

}

NTSTATUS
Device_OnPrepareHardware(
    __in WDFDEVICE Device,
    __in WDFCMRESLIST ResourceList,
    __in WDFCMRESLIST ResourceListTranslated)
/*++

Routine Description:

    In this callback, the driver does whatever is necessary to make the
    hardware ready to use.  In the case of a USB device, this involves
    reading and selecting descriptors.

    //TODO:

Arguments:

    Device - handle to a device

Return Value:

    NT status value

--*/
{
	NTSTATUS                    status = STATUS_SUCCESS;
	PDEVICE_CONTEXT             deviceContext;

	UNREFERENCED_PARAMETER(ResourceList);
	UNREFERENCED_PARAMETER(ResourceListTranslated);

	DbgPrint("[emusbk-DIAG] OnPrepareHardware: entry\n");

	deviceContext = GetDeviceContext(Device);

	if (deviceContext->WdfUsbTargetDevice)
	{
		DbgPrint("[emusbk-DIAG] OnPrepareHardware: already prepared, skipping\n");
		return STATUS_SUCCESS;
	}

	DbgPrint("[emusbk-DIAG] OnPrepareHardware: calling Device_Create\n");
	status = Device_Create(Device);
	DbgPrint("[emusbk-DIAG] Device_Create returned %08Xh\n", status);
	if (!NT_SUCCESS(status))
	{
		USBERRN("Device_Create Failed. Status=%08Xh", status);
		return status;
	}

	DbgPrint("[emusbk-DIAG] OnPrepareHardware: calling Device_FetchConfigDescriptor\n");
	status = Device_FetchConfigDescriptor(Device);
	DbgPrint("[emusbk-DIAG] Device_FetchConfigDescriptor returned %08Xh\n", status);
	if (!NT_SUCCESS(status))
	{
		USBERRN("Device_FetchConfigDescriptor Failed. Status=%08Xh", status);
		return status;
	}

	DbgPrint("[emusbk-DIAG] OnPrepareHardware: calling Device_Configure\n");
	status = Device_Configure(Device);
	DbgPrint("[emusbk-DIAG] Device_Configure returned %08Xh\n", status);
	if (!NT_SUCCESS(status))
	{
		USBERRN("Device_Configure Failed. Status=%08Xh", status);
		return status;
	}

	DbgPrint("[emusbk-DIAG] OnPrepareHardware: success\n");
	return status;
}

NTSTATUS Device_OnD0Entry(WDFDEVICE Device, WDF_POWER_DEVICE_STATE WdfPowerDeviceState)
{
	UNREFERENCED_PARAMETER(Device);
	UNREFERENCED_PARAMETER(WdfPowerDeviceState);

	USBMSGN("Active. D%u -> D0", WdfPowerDeviceState - 1);

	return STATUS_SUCCESS;
}

NTSTATUS Device_OnD0Exit(WDFDEVICE Device, WDF_POWER_DEVICE_STATE WdfPowerDeviceState)
{
	PDEVICE_CONTEXT             deviceContext;
	PQUEUE_CONTEXT              queueContext;
	PPIPE_CONTEXT               pipeContext;
	WDFWAITLOCK                 pipeLock;
	int i;

	UNREFERENCED_PARAMETER(WdfPowerDeviceState);

	USBMSGN("Idle.   D0 -> D%u", WdfPowerDeviceState - 1);

	deviceContext = GetDeviceContext(Device);

	/*
	UNDER PipeConfigLock, BOUNDED (audit 2 K3). The walk below reads every
	pipe's Queue and that queue's context; a SET_ALT on another handle
	(the IOCTL dispatcher) or a handle's close (Device_OnFileClose) deletes
	queues under this lock, so walking without it could read a queue that
	was being deleted. Only when sleep or removal coincides with a SET_ALT.

	Bounded, never an unbounded wait: a power callback must not hang behind
	a lock holder that may itself be waiting on the USB target while the
	device leaves D0. If the lock does not come within a second, the
	marking is skipped - it only asks for a pipe reset on resume, and a
	pipe being reconfigured right now gets new queues, each born with
	IsFreshPipeReset set. A timed acquire needs PASSIVE_LEVEL; anywhere
	else (not expected) it is a single try.
	*/
	pipeLock = deviceContext->PipeConfigLock;
	if (pipeLock)
	{
		LONGLONG timeout = (KeGetCurrentIrql() == PASSIVE_LEVEL) ? WDF_REL_TIMEOUT_IN_MS(1000) : 0;
		if (WdfWaitLockAcquire(pipeLock, &timeout) != STATUS_SUCCESS)
		{
			USBWRNN("PipeConfigLock busy; pipes not marked for reset on resume");
			return STATUS_SUCCESS;
		}
	}

	/*
	Mark all Bulk/Int/Iso IN/OUT endpoints which have the Policies.ResetPipeOnResume set.
	These pipes are reset in the xfer routines before the next subsequent transfer. (not in D0 entry)
	*/
	for (i = 1; i < LIBUSB_MAX_ENDPOINT_COUNT; i++)
	{
		pipeContext = &deviceContext->PipeContextByID[i];
		if (pipeContext->IsValid && pipeContext->Pipe && pipeContext->Queue && pipeContext->Policies.ResetPipeOnResume && (pipeContext->PipeInformation.EndpointAddress & 0xF))
		{
			queueContext = GetQueueContext(pipeContext->Queue);
			if (!queueContext)
			{
				USBERRN("Invalid queue context. pipeID=%02Xh queue=%p",
					pipeContext->PipeInformation.EndpointAddress, pipeContext->Queue);

				continue;
			}

			if (!queueContext->ResetPipeForResume)
			{
				USBMSGN("Marking pipe for reset on next request. pipeID=%02Xh queue=%p",
					pipeContext->PipeInformation.EndpointAddress, pipeContext->Queue);
				
				queueContext->ResetPipeForResume = TRUE;
			}
		}
	}

	if (pipeLock) WdfWaitLockRelease(pipeLock);
	return STATUS_SUCCESS;
}

VOID Device_OnFileCreate(__in WDFDEVICE            Device,
                         __in WDFREQUEST           Request,
                         __in WDFFILEOBJECT        FileObject)
/*++

Routine Description:

    The framework calls a driver's EvtDeviceFileCreate callback
    when the framework receives an IRP_MJ_CREATE request.
    The system sends this request when a user application opens the
    device to perform an I/O operation, such as reading or writing a file.
    This callback is called synchronously, in the context of the thread
    that created the IRP_MJ_CREATE request.

Arguments:

    Device - Handle to a framework device object.
    FileObject - Pointer to fileobject that represents the open handle.
    CreateParams - copy of the create IO_STACK_LOCATION

Return Value:

   NT status code

--*/
{
	NTSTATUS                    status = STATUS_UNSUCCESSFUL;
	PUNICODE_STRING             fileName;
	PFILE_CONTEXT               pFileContext;
	PDEVICE_CONTEXT             deviceContext;
	PEPROCESS					pProcess;
	PAGED_CODE();

	USBMSG("begins\n");

	//
	// initialize variables
	//
	deviceContext = GetDeviceContext(Device);
	pFileContext = GetFileContext(FileObject);
	pFileContext->DeviceContext = deviceContext;

	fileName = WdfFileObjectGetFileName(FileObject);

	pProcess = PsGetCurrentProcess();
	if (pProcess != NULL)
	{
		USBMSG("Process ID=%p\n", PsGetProcessId(pProcess));   // a HANDLE (audit 2 K5)
	}

	if (0 == fileName->Length)
	{
		//
		// The device itself. Every transfer names its pipe inside the
		// IOCTL, so this is the only open this driver has.
		//
		status = STATUS_SUCCESS;
	}
	else
	{
		//
		// libusbK let a handle be opened on "PIPE_xx" and resolved the
		// pipe by name here, touching its context outside PipeConfigLock
		// (audit T2). Nothing in this project ever did that; the name
		// table and the resolver are gone, and a trailing name is
		// refused.
		//
		status = STATUS_INVALID_DEVICE_REQUEST;
	}

	// Counted only for an open that SUCCEEDS (audit 2 K1): KMDF calls no
	// EvtFileClose for a failed create, so the decrement never came and the
	// count drifted up by one per refused open.
	if (NT_SUCCESS(status))
	{
		InterlockedIncrement(&deviceContext->OpenedFileHandleCount);
	}
	WdfRequestComplete(Request, status);

	USBMSG("ends\n");

	return;
}

VOID Device_OnFileClose(__in WDFFILEOBJECT FileObject)
{
	PFILE_CONTEXT               pFileContext;

	PAGED_CODE();

	pFileContext = GetFileContext(FileObject);

	if (pFileContext && pFileContext->DeviceContext)
	{
		// Interface_ReleaseAll reconfigures interfaces back to alt 0, which
		// deletes pipe queues and pipe objects. Another handle's IOCTL may
		// be resolving one of those pipes right now, so take the same lock
		// the IOCTL dispatcher uses. The other site is the D0 exit above
		// (bounded); neither is reachable from the dispatcher - no nesting.
		WDFWAITLOCK pipeLock = pFileContext->DeviceContext->PipeConfigLock;
		if (pipeLock) WdfWaitLockAcquire(pipeLock, NULL);
		Interface_ReleaseAll(pFileContext->DeviceContext, WdfFileObjectWdmGetFileObject(FileObject));
		if (pipeLock) WdfWaitLockRelease(pipeLock);
		InterlockedDecrement(&pFileContext->DeviceContext->OpenedFileHandleCount);
		USBDBGN("OpenedFileHandleCount=%u", pFileContext->DeviceContext->OpenedFileHandleCount);
	}
}


NTSTATUS Device_Create(__in WDFDEVICE Device)
/*++

Routine Description:

    This routine configures the USB device.
    In this routines we get the device descriptor,
    the configuration descriptor and select the
    configuration.

Arguments:

    Device - Handle to a framework device

Return Value:

    NTSTATUS - NT status value.

--*/
{
	NTSTATUS               status;
	PDEVICE_CONTEXT        deviceContext;
	WDF_USB_DEVICE_INFORMATION  info;

	PAGED_CODE();

	//
	// initialize variables
	//
	deviceContext = GetDeviceContext(Device);

	//
	// Create a usb handle so that we can communicate with the
	// underlying USB stack. The WDFUSBDEVICE handle is used to query,
	// configure, and manage all aspects of the USB device.
	// These aspects include device properties, bus properties,
	// and I/O creation and synchronization. We only create device the first
	// the PrepareHardware is called. If the device is restarted by pnp manager
	// for resource rebalance, we will use the same device handle but then select
	// the interfaces again because the USB stack could reconfigure the device on
	// restart.
	//
	if (deviceContext->WdfUsbTargetDevice == NULL)
	{
		status = WdfUsbTargetDeviceCreate(Device,
		                                  WDF_NO_OBJECT_ATTRIBUTES,
		                                  &deviceContext->WdfUsbTargetDevice);
		if (!NT_SUCCESS(status))
		{
			USBERR("WdfUsbTargetDeviceCreate failed. status=%08Xh\n", status);
			return status;
		}
	}

	WdfUsbTargetDeviceGetDeviceDescriptor(deviceContext->WdfUsbTargetDevice,
	                                      &deviceContext->UsbDeviceDescriptor);

	ASSERT(deviceContext->UsbDeviceDescriptor.bNumConfigurations);

	WDF_USB_DEVICE_INFORMATION_INIT(&info);

	//
	// Retrieve USBD version information, port driver capabilites and device
	// capabilites such as speed, power, etc.
	//
	deviceContext->DeviceSpeed = UsbLowSpeed;
	deviceContext->RemoteWakeCapable = FALSE;
	deviceContext->SelfPowered = FALSE;

	status = WdfUsbTargetDeviceRetrieveInformation(deviceContext->WdfUsbTargetDevice, &info);
	if (NT_SUCCESS(status))
	{
		if ((info.Traits & WDF_USB_DEVICE_TRAIT_AT_HIGH_SPEED))
		{
			deviceContext->DeviceSpeed = UsbHighSpeed;
		}
		if ((info.Traits & WDF_USB_DEVICE_TRAIT_REMOTE_WAKE_CAPABLE))
		{
			deviceContext->RemoteWakeCapable = TRUE;
		}
		if ((info.Traits & WDF_USB_DEVICE_TRAIT_SELF_POWERED))
		{
			deviceContext->SelfPowered = TRUE;
		}
	}
	else
	{
		USBWRN("WdfUsbTargetDeviceRetrieveInformation failed, status=%Xh. Cannot properly determine device speed.\n", status);
	}

	// Step 8 strip: cached DEVICE_SPEED in DevicePolicy[] removed — that slot
	// fed the libusbK QUERY_DEVICE_INFORMATION IOCTL we deleted in step 4. The
	// live DeviceContext->DeviceSpeed field is what the driver reads.

	USBMSG("DeviceSpeed=%s RemoteWakeCapable=%s SelfPowered=%s\n",
	       GetDeviceSpeedString(deviceContext->DeviceSpeed),
	       GetBoolString(deviceContext->RemoteWakeCapable),
	       GetBoolString(deviceContext->SelfPowered));

	return status;
}

NTSTATUS Device_FetchConfigDescriptor(__in WDFDEVICE Device)
/*++

Routine Description:

    This helper routine reads the configuration descriptor
    for the device in couple of steps.

Arguments:

    Device - Handle to a framework device

Return Value:

    NTSTATUS - NT status value

--*/
{
	USHORT                        size = 0;
	NTSTATUS                      status;
	PDEVICE_CONTEXT               deviceContext;
	PUSB_CONFIGURATION_DESCRIPTOR configurationDescriptor;
	WDF_OBJECT_ATTRIBUTES attributes;
	WDFMEMORY   memory;

	PAGED_CODE();

	//
	// initialize the variables
	//
	configurationDescriptor = NULL;
	deviceContext = GetDeviceContext(Device);

	//
	// Read the first configuration descriptor
	// This requires two steps:
	// 1. Ask the WDFUSBDEVICE how big it is
	// 2. Allocate it and get it from the WDFUSBDEVICE
	//
	status = WdfUsbTargetDeviceRetrieveConfigDescriptor(deviceContext->WdfUsbTargetDevice,
	         NULL,
	         &size);

	if (status != STATUS_BUFFER_TOO_SMALL || size == 0)
	{
		USBERR("WdfUsbTargetDeviceRetrieveConfigDescriptor failed. status=%08Xh\n", status);
		return status;
	}

	//
	// Create a memory object and specify usbdevice as the parent so that
	// it will be freed automatically.
	//
	WDF_OBJECT_ATTRIBUTES_INIT(&attributes);

	attributes.ParentObject = deviceContext->WdfDevice;
	deviceContext->ConfigurationDescriptorSize = 0;

	status = WdfMemoryCreate(&attributes,
	                         NonPagedPool,
	                         POOL_TAG,
	                         size,
	                         &memory,
	                         &configurationDescriptor);
	if (!NT_SUCCESS(status))
	{
		USBERR("WdfMemoryCreate failed. size=%u status=%08Xh\n", size, status);
		return status;
	}

	status = WdfUsbTargetDeviceRetrieveConfigDescriptor(deviceContext->WdfUsbTargetDevice,
	         configurationDescriptor,
	         &size);

	if (!NT_SUCCESS(status))
	{
		USBERR("WdfUsbTargetDeviceRetrieveConfigDescriptor failed. status=%08Xh\n", status);
		return status;
	}

	deviceContext->ConfigurationDescriptorSize = size;
	deviceContext->UsbConfigurationDescriptor = configurationDescriptor;

	return status;
}

NTSTATUS Device_Configure(WDFDEVICE Device)
{
	WDF_USB_DEVICE_SELECT_CONFIG_PARAMS		params;
	PWDF_USB_INTERFACE_SETTING_PAIR			settingPairs = NULL;
	NTSTATUS								status;
	PDEVICE_CONTEXT							deviceContext;
	PINTERFACE_CONTEXT						interfaceContext;
	UCHAR									interfaceIndex;

	PAGED_CODE();

	deviceContext = GetDeviceContext(Device);

	deviceContext->InterfaceCount = WdfUsbTargetDeviceGetNumInterfaces(deviceContext->WdfUsbTargetDevice);

	// bNumInterfaces is device-supplied (a UCHAR, so up to 255) while
	// InterfaceContext[] is fixed at LIBUSB_MAX_INTERFACE_COUNT. Without this
	// clamp a device claiming more interfaces than the array holds writes
	// past the device context during enumeration.
	if (deviceContext->InterfaceCount > LIBUSB_MAX_INTERFACE_COUNT)
	{
		USBWRNN("Device reports %u interfaces; using the first %u",
		        deviceContext->InterfaceCount, (ULONG)LIBUSB_MAX_INTERFACE_COUNT);
		deviceContext->InterfaceCount = LIBUSB_MAX_INTERFACE_COUNT;
	}
	DbgPrint("[emusbk-DIAG] Device_Configure: InterfaceCount=%u\n", deviceContext->InterfaceCount);

	if (deviceContext->InterfaceCount == 1)
	{
		DbgPrint("[emusbk-DIAG] Device_Configure: single-interface config\n");
		WDF_USB_DEVICE_SELECT_CONFIG_PARAMS_INIT_SINGLE_INTERFACE(&params);
	}
	else
	{
		DbgPrint("[emusbk-DIAG] Device_Configure: multi-interface config, allocating settingPairs\n");
		// BUG fix: ExAllocatePool2 takes POOL_FLAGS (bitfield), not POOL_TYPE.
		// libusbK passed `PagedPool` (= 1 = POOL_FLAG_USE_QUOTA), which has
		// neither POOL_FLAG_PAGED nor POOL_FLAG_NON_PAGED set, so the allocator
		// returns NULL on Windows 10/11 / WDK 22000+. Use POOL_FLAG_PAGED.
		settingPairs = ExAllocatePool2(
		                   POOL_FLAG_PAGED,
		                   sizeof(WDF_USB_INTERFACE_SETTING_PAIR) * deviceContext->InterfaceCount,
		                   POOL_TAG);

		if (settingPairs == NULL)
		{
			status = STATUS_INSUFFICIENT_RESOURCES;
			DbgPrint("[emusbk-DIAG] Device_Configure: ExAllocatePool2 NULL -> INSUFFICIENT_RESOURCES\n");
			return status;
		}

		for (interfaceIndex = 0; interfaceIndex < deviceContext->InterfaceCount; interfaceIndex++)
		{
			settingPairs[interfaceIndex].UsbInterface =
			    WdfUsbTargetDeviceGetInterface(deviceContext->WdfUsbTargetDevice, interfaceIndex);

			DbgPrint("[emusbk-DIAG] Device_Configure: GetInterface[%u]=%p\n",
			         interfaceIndex, settingPairs[interfaceIndex].UsbInterface);

			settingPairs[interfaceIndex].SettingIndex = 0;
		}

		WDF_USB_DEVICE_SELECT_CONFIG_PARAMS_INIT_MULTIPLE_INTERFACES(&params, deviceContext->InterfaceCount, settingPairs);
	}

	DbgPrint("[emusbk-DIAG] Device_Configure: calling WdfUsbTargetDeviceSelectConfig\n");
	status = WdfUsbTargetDeviceSelectConfig(deviceContext->WdfUsbTargetDevice, NULL, &params);
	DbgPrint("[emusbk-DIAG] Device_Configure: SelectConfig returned %08Xh\n", status);
	if (!NT_SUCCESS(status))
	{
		USBERR("WdfUsbTargetDeviceSelectConfig failed. status=%Xh", status);
		goto Error;
	}
	else
	{
		deviceContext->InterfaceCount = WdfUsbTargetDeviceGetNumInterfaces(deviceContext->WdfUsbTargetDevice);

		// Clamp AGAIN. This re-read overwrites the value bounded above, and it
		// is this one that drives the InterfaceContext[] loop below — without
		// the second clamp the first one protects nothing that writes.
		if (deviceContext->InterfaceCount > LIBUSB_MAX_INTERFACE_COUNT)
		{
			USBWRNN("Post-select interface count %u; using the first %u",
			        deviceContext->InterfaceCount, (ULONG)LIBUSB_MAX_INTERFACE_COUNT);
			deviceContext->InterfaceCount = LIBUSB_MAX_INTERFACE_COUNT;
		}
		DbgPrint("[emusbk-DIAG] Device_Configure: post-Select InterfaceCount=%u; calling Pipe_InitDefaultContext\n", deviceContext->InterfaceCount);
		status = Pipe_InitDefaultContext(deviceContext);
		DbgPrint("[emusbk-DIAG] Device_Configure: Pipe_InitDefaultContext returned %08Xh\n", status);
		if (!NT_SUCCESS(status))
		{
			USBERR("failed initializing default pipe! status=%Xh", status);
			goto Error;
		}
		for (interfaceIndex = 0; interfaceIndex < deviceContext->InterfaceCount; interfaceIndex++)
		{
			interfaceContext = &deviceContext->InterfaceContext[interfaceIndex];
			interfaceContext->InterfaceIndex = interfaceIndex;
			interfaceContext->Interface = WdfUsbTargetDeviceGetInterface(deviceContext->WdfUsbTargetDevice, interfaceContext->InterfaceIndex);
			DbgPrint("[emusbk-DIAG] Device_Configure: iface[%u] handle=%p, calling Interface_InitContext\n", interfaceIndex, interfaceContext->Interface);

			status = Interface_InitContext(deviceContext, interfaceContext);
			DbgPrint("[emusbk-DIAG] Device_Configure: Interface_InitContext[%u] returned %08Xh\n", interfaceIndex, status);
			if (!NT_SUCCESS(status))
			{
				USBERR("Interface_InitContext failed. status=%Xh", status);
				deviceContext->InterfaceCount = interfaceIndex;
				goto Error;
			}

			status = Interface_Start(deviceContext, interfaceContext);
			DbgPrint("[emusbk-DIAG] Device_Configure: Interface_Start[%u] returned %08Xh\n", interfaceIndex, status);
			if (!NT_SUCCESS(status))
			{
				USBERR("Interface_Start failed. status=%Xh", status);
				deviceContext->InterfaceCount = interfaceIndex;
				goto Error;
			}
		}
	}

Error:
	if (settingPairs)
	{
		ExFreePoolWithTag(settingPairs, POOL_TAG);
		settingPairs = NULL;
	}
	return status;
}

// This routine calls WdfUsbTargetDeviceResetPortSynchronously to reset the device if it's still connected.
//
