/*! \file drv_policy.h
 *
 * After step 4 strip, the only surviving entry point is Policy_InitPipe.
 * It seeds PIPE_CONTEXT.Policies with the iso defaults the rest of the
 * driver (and the Creative-equivalent URB recipe) depends on:
 *
 *   IsoStartLatency      = 32 frames at HS / 8 frames at FS
 *   IsoAlwaysStartAsap   = FALSE for every pipe — both OUT data and IN
 *                          feedback URBs use chained StartFrame scheduling,
 *                          which is what keeps fractional rates clean
 *
 * No runtime get/set IOCTLs. The libusbK pipe-policy / power-policy /
 * device-info surfaces and the s0-idle / sx-wake configuration are gone.
 */

#ifndef __DRV_POLICY_H__
#define __DRV_POLICY_H__

#include "drv_private.h"

VOID Policy_InitPipe(
    __in PDEVICE_CONTEXT deviceContext,
    __inout PPIPE_CONTEXT pipeContext);

#endif
