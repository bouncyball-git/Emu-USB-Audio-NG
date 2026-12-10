/*! \file drv_interface.h
*/

#ifndef __DRV_INTERFACE_H__
#define __DRV_INTERFACE_H__

#include "drv_private.h"

PINTERFACE_CONTEXT Interface_GetContextByNumber(
    __in PDEVICE_CONTEXT deviceContext,
    __in UCHAR interfaceNumber);


NTSTATUS Interface_Start(
    __in PDEVICE_CONTEXT deviceContext,
    __in PINTERFACE_CONTEXT interfaceContext);

NTSTATUS Interface_InitContext(
    __in PDEVICE_CONTEXT deviceContext,
    __in PINTERFACE_CONTEXT interfaceContext);

VOID Interface_DeletePipesAndQueues(
    __in PINTERFACE_CONTEXT interfaceContext);

// fileObject is OPTIONAL: NULL means an in-driver caller that bypasses
// the single-streamer claim (see the exclusivity gate in the body).
// Annotating it __in made PREfast flag the deliberate NULL pass in
// drv_queue_default.c as a contract violation.
NTSTATUS Interface_SetAltSetting(
    __in     PDEVICE_CONTEXT deviceContext,
    __in     UCHAR interfaceNumber,
    __in     UCHAR alternateSetting,
    __in_opt PFILE_OBJECT fileObject,
    __out    PINTERFACE_CONTEXT* interfaceContext);

NTSTATUS Interface_GetAltSetting(
    __in  PDEVICE_CONTEXT deviceContext,
    __in  UCHAR interfaceNumber,
    __out PINTERFACE_CONTEXT* interfaceContext);

NTSTATUS Interface_ReleaseAll(
    __in  PDEVICE_CONTEXT deviceContext,
    __in  PFILE_OBJECT fileObject);

#endif
