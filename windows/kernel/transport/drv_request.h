/*! \file drv_request.h
 *
 * After step 12 strip, the only surviving export is Request_PreIoInitialize
 * (the framework EvtIoInCallerContext that probes-and-locks the user
 * EMUSBK_ISO_REQUEST when an iso submit IOCTL arrives). The synchronous
 * Request_Feature/_Vendor/_Status/_Descriptor helpers and the legacy
 * Format*RequestAsControlTransfer / GetRequestDataPtr macros (all read
 * from the libusb_request union) are gone.
 */

#ifndef __DRV_REQUEST_H__
#define __DRV_REQUEST_H__

#include "drv_private.h"

#define VALIDATE_REQUEST_CONTEXT(RequestContext, NtStatusVar)									\
	if (!RequestContext)																		\
	{ NtStatusVar = STATUS_INVALID_DEVICE_REQUEST; USBERRN("Invalid Request Context"); }		\
	else if (!RequestContext->QueueContext)														\
	{ NtStatusVar = STATUS_PIPE_BROKEN; USBERRN("Invalid Queue Context."); }					\
	else																						\
		NtStatusVar = STATUS_SUCCESS

EVT_WDF_IO_IN_CALLER_CONTEXT Request_PreIoInitialize;

#endif
