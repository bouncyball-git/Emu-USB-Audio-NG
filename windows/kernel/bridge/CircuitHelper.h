/*++

Copyright (c) Microsoft Corporation.  All rights reserved.

    THIS CODE AND INFORMATION IS PROVIDED "AS IS" WITHOUT WARRANTY OF ANY
    KIND, EITHER EXPRESSED OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE
    IMPLIED WARRANTIES OF MERCHANTABILITY AND/OR FITNESS FOR A PARTICULAR
    PURPOSE.

Module Name:

    CircuitHelper.h

Abstract:

    The one circuit helper both circuits use. The AudioCodec sample's
    remaining eight (attribute-list traversal, stream bridges, element
    wiring, jack creation, CPU-resource callbacks) served pins and
    elements this driver does not create and were removed on 2026-09-05
    (audit, Phase 3). The bridge's jacks are created in the circuits
    themselves and their presence callback lives in Bridge.cpp.

Environment:

    Kernel mode

--*/

#pragma once

PAGED_CODE_SEG
NTSTATUS AllocateFormat(
    _In_ KSDATAFORMAT_WAVEFORMATEXTENSIBLE      WaveFormat,
    _In_ ACXCIRCUIT                             Circuit,
    _In_ WDFDEVICE                              Device,
    _Out_ ACXDATAFORMAT*                        Format
);
