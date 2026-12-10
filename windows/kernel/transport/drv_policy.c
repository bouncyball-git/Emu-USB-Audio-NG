/*!********************************************************************
emusbk - WDF USB driver, derived from libusbK.

After step 4 strip, this TU only seeds the per-pipe policy bits the iso
transfer code reads. All libusbK runtime get/set surfaces are gone:
  - pipe policies (raw IO, short-packet, partial reads, auto-flush, etc.)
  - power policies (auto-suspend, suspend-delay)
  - device info queries (DEVICE_SPEED)
  - the WDF S0-idle / Sx-wake configuration in Policy_InitPower

DEVICE_REGSETTINGS is left zero-initialized in the device context (the
old registry path is gone, see step 3), which means even if any of the
above were called they would no-op. They are removed instead, so the
binary does not pay for them.
********************************************************************!*/

#include "drv_common.h"

#if (defined(ALLOC_PRAGMA) && defined(PAGING_ENABLED))
#pragma alloc_text(PAGE, Policy_InitPipe)
#endif

VOID Policy_InitPipe(
    __in PDEVICE_CONTEXT deviceContext,
    __inout PPIPE_CONTEXT pipeContext)
{
	if (pipeContext && pipeContext->PipePoliciesInitialized == FALSE)
	{
		PIPE_POLICIES defaultPolicies;

		defaultPolicies.values = 0;

		// Iso latency at HS = 32 microframes after the current frame, matching
		// what we measured in Creative's emusba10 captures and what libusbK
		// shipped as default. At FS the same default of 8 ms applies.
		defaultPolicies.IsoStartLatency = IsHighSpeedDevice(deviceContext) ? 32 : 8;

		// Both OUT data and IN feedback URBs use chained StartFrame
		// (IsoAlwaysStartAsap = FALSE), matching Creative's emusba10 captures
		// (project_creative_urb_recipe.md) and ALSA's behaviour as ported in
		// engine/emusbk_engine.c. Without chained StartFrame, fractional rates (44.1k, 88.2k,
		// 176.4k) distort because packets of varying length land at
		// non-deterministic frames. Integer rates tolerate ASAP because every
		// URB is identical.
		defaultPolicies.IsoAlwaysStartAsap = FALSE;

		pipeContext->Policies.values = defaultPolicies.values;
		pipeContext->PipePoliciesInitialized = TRUE;
	}
}
