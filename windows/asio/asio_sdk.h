// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// asio_sdk.h — minimal subset of Steinberg's ASIO SDK types
//
// We intentionally don't bundle Steinberg's headers. The IASIO interface and
// the surrounding type definitions are declared here based on the public ABI
// that every ASIO driver must conform to. If Steinberg's SDK is later wanted
// (e.g. for the IASIO IID and convenience helpers), swap this header for the
// real one — the on-the-wire ABI is identical.

#pragma once

#include <windows.h>
#include <unknwn.h>

#ifdef __cplusplus
extern "C" {
#endif

// ---------- Scalar types ----------

typedef double ASIOSampleRate;
typedef long   ASIOError;
typedef long   ASIOBool;

#define ASIOFalse 0
#define ASIOTrue  1

// 64-bit values represented as two 32-bit halves (hi, lo) for ABI stability.
typedef struct ASIOSamples {
    unsigned long hi;
    unsigned long lo;
} ASIOSamples;

typedef struct ASIOTimeStamp {
    unsigned long hi;
    unsigned long lo;
} ASIOTimeStamp;

// ---------- ASIOError codes ----------

enum {
    ASE_OK              = 0,
    ASE_SUCCESS         = 0x3f4847a0,  // outputReady(), some asioMessage replies
    ASE_NotPresent      = -1000,
    ASE_HWMalfunction   = -999,
    ASE_InvalidParameter = -998,
    ASE_InvalidMode     = -997,
    ASE_SPNotAdvancing  = -996,
    ASE_NoClock         = -995,
    ASE_NoMemory        = -994
};

// ---------- Sample types ----------

typedef long ASIOSampleType;
enum {
    ASIOSTInt16MSB    = 0,
    ASIOSTInt24MSB    = 1,
    ASIOSTInt32MSB    = 2,
    ASIOSTFloat32MSB  = 3,
    ASIOSTFloat64MSB  = 4,
    ASIOSTInt32MSB16  = 8,
    ASIOSTInt32MSB18  = 9,
    ASIOSTInt32MSB20  = 10,
    ASIOSTInt32MSB24  = 11,
    ASIOSTInt16LSB    = 16,
    ASIOSTInt24LSB    = 17,
    ASIOSTInt32LSB    = 18,   // 32-bit container, 24-bit data left-justified — our preferred fmt
    ASIOSTFloat32LSB  = 19,
    ASIOSTFloat64LSB  = 20,
    ASIOSTInt32LSB16  = 24,
    ASIOSTInt32LSB18  = 25,
    ASIOSTInt32LSB20  = 26,
    ASIOSTInt32LSB24  = 27
};

// ---------- ASIOMessage selectors ----------

enum {
    kAsioSelectorSupported    = 1,
    kAsioEngineVersion        = 2,
    kAsioResetRequest         = 3,
    kAsioBufferSizeChange     = 4,
    kAsioResyncRequest        = 5,
    kAsioLatenciesChanged     = 6,
    kAsioSupportsTimeInfo     = 7,
    kAsioSupportsTimeCode     = 8,
    kAsioMMCCommand           = 9,
    kAsioSupportsInputMonitor = 10,
    kAsioSupportsInputGain    = 11,
    kAsioSupportsInputMeter   = 12,
    kAsioSupportsOutputGain   = 13,
    kAsioSupportsOutputMeter  = 14,
    kAsioOverload             = 15
};

// ---------- ASIOTime ----------

// Flags for AsioTimeInfo::flags (per Steinberg ASIO SDK asiosys.h).
enum AsioTimeInfoFlags {
    kSystemTimeValid     = 1,         // must always be valid
    kSamplePositionValid = 1 << 1,
    kSampleRateValid     = 1 << 2,
    kSpeedValid          = 1 << 3,
    kSampleRateChanged   = 1 << 4,
    kClockSourceChanged  = 1 << 5
};

typedef struct AsioTimeInfo {
    double          speed;
    ASIOTimeStamp   systemTime;
    ASIOSamples     samplePosition;
    ASIOSampleRate  sampleRate;
    unsigned long   flags;
    char            reserved[12];
} AsioTimeInfo;

typedef struct ASIOTimeCode {
    double         speed;
    ASIOSamples    timeCodeSamples;
    unsigned long  flags;
    char           future[64];
} ASIOTimeCode;

typedef struct ASIOTime {
    long            reserved[4];
    AsioTimeInfo    timeInfo;
    ASIOTimeCode    timeCode;
} ASIOTime;

// ---------- ASIOCallbacks ----------

typedef struct ASIOCallbacks {
    void  (*bufferSwitch)(long doubleBufferIndex, ASIOBool directProcess);
    void  (*sampleRateDidChange)(ASIOSampleRate sRate);
    long  (*asioMessage)(long selector, long value, void* message, double* opt);
    ASIOTime* (*bufferSwitchTimeInfo)(ASIOTime* params, long doubleBufferIndex, ASIOBool directProcess);
} ASIOCallbacks;

// ---------- Misc structs ----------

typedef struct ASIOClockSource {
    long index;
    long associatedChannel;
    long associatedGroup;
    long isCurrentSource;
    char name[32];
} ASIOClockSource;

typedef struct ASIOChannelInfo {
    long           channel;
    ASIOBool       isInput;
    ASIOBool       isActive;
    long           channelGroup;
    ASIOSampleType type;
    char           name[32];
} ASIOChannelInfo;

typedef struct ASIOBufferInfo {
    ASIOBool isInput;
    long     channelNum;
    void*    buffers[2];   // double-buffered
} ASIOBufferInfo;

#ifdef __cplusplus
}
#endif
