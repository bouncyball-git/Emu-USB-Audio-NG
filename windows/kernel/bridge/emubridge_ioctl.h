// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emubridge_ioctl.h - the contract between emusbk_bridge.sys and the
// bridge agent inside emusbk_panel.exe.
//
// SHARED HEADER. Compiled into the kernel driver and into the panel, so
// it must stay free of anything either side cannot see: no WDF types, no
// Win32 types, no ACX. Plain integers only.
//
// ---------------------------------------------------------------------
// The shape: ONE control device, INVERTED CALL
// ---------------------------------------------------------------------
// The driver owns the WaveRT buffer that Windows reads and writes, and a
// high-resolution timer advances the position - the driver is the clock,
// which is what every virtual audio driver has to be when there is no
// oscillator behind it.
//
// The agent talks to a single CONTROL DEVICE (\\.\EmusbkBridge), not to
// the audio device nodes. ACX owns the audio FDOs' I/O queues for KS, so
// custom IOCTLs on them would contend with its dispatch; a control
// device is ours alone, and the agent's handle survives endpoints being
// added and removed. Every per-endpoint IOCTL names the INSTANCE it
// targets (0 .. EMUBRIDGE_MAX_INSTANCES-1).
//
// Audio reaches the agent by INVERTED CALL: the agent keeps a few
// IOCTLs pended, and the stream timer completes one per period with
// that period's audio. The alternative - mapping WaveRT pages into the
// agent - is exactly the class of cross-boundary lifetime problem this
// project has already paid for in user mode. At 48 kHz stereo int32 a
// 10 ms period is 3840 bytes; the IRP costs nothing measurable.
//
// The same mechanism paces the capture direction: WRITE_CAPTURE is
// pended too, and the timer consumes one per period. The pended
// requests ARE the buffer, so an agent that keeps two or three in
// flight is paced by the driver's clock with no extra signalling.
//
// ---------------------------------------------------------------------
// The format is NOT negotiable, deliberately
// ---------------------------------------------------------------------
// Every endpoint advertises int32 interleaved stereo at six rates, and
// nothing else. That is byte-for-byte the ring format in
// asio/emusbk_virtual.h, so the driver never converts: Windows converts
// on its side before we see a sample, which is where that work belongs.

#ifndef EMUBRIDGE_IOCTL_H
#define EMUBRIDGE_IOCTL_H

#define EMUBRIDGE_CONTROL_PATH      L"\\\\.\\EmusbkBridge"      // user mode: CreateFile
#define EMUBRIDGE_NT_DEVICE_NAME    L"\\Device\\EmusbkBridge"   // kernel: WdfDeviceInitAssignName
#define EMUBRIDGE_DOS_DEVICE_NAME   L"\\DosDevices\\EmusbkBridge"

#define EMUBRIDGE_MAX_INSTANCES     8
#define EMUBRIDGE_INSTANCE_ID_CCH   200       // MAX_DEVICE_ID_LEN
#define EMUBRIDGE_NAME_CCH          64

// Device property carrying the bridge NAME, set on the device node by
// the panel's helper (emusbk_bridgedev.exe) when it creates the node,
// read by the driver at AddDevice and reported through ENUM. The name
// is how the agent binds a slot to a node; the PnP instance id is
// only a diagnostic. Both sides build the DEVPROPKEY from these.
// {7F3A1C52-9B2E-4D61-A40C-5E2B8F136AD7}, pid 2, DEVPROP_TYPE_STRING
#define EMUBRIDGE_DEVPKEY_NAME_GUID \
    { 0x7f3a1c52, 0x9b2e, 0x4d61, { 0xa4, 0x0c, 0x5e, 0x2b, 0x8f, 0x13, 0x6a, 0xd7 } }
#define EMUBRIDGE_DEVPKEY_NAME_PID  2

// Hardware ID the INF matches and the helper assigns to every node.
#define EMUBRIDGE_HARDWARE_ID       L"ROOT\\emusbk_bridge"

#define EMUBRIDGE_CHANNELS          2
#define EMUBRIDGE_BYTES_PER_SAMPLE  4         // int32
#define EMUBRIDGE_FRAME_BYTES       (EMUBRIDGE_CHANNELS * EMUBRIDGE_BYTES_PER_SAMPLE)

#ifndef CTL_CODE
#error "include winioctl.h (user mode) or wdm.h (kernel) before this header"
#endif

#define EMUBRIDGE_IOCTL_BASE    0xA00
#define EMUBRIDGE_CTL(i, method, access) \
    CTL_CODE(FILE_DEVICE_UNKNOWN, EMUBRIDGE_IOCTL_BASE + (i), method, access)

// List every instance. Output: EmuBridgeEnum.
#define IOCTL_EMUBRIDGE_ENUM \
    EMUBRIDGE_CTL(0, METHOD_BUFFERED, FILE_READ_ACCESS)

// RENDER - Windows applications playing INTO us.
// Input: EmuBridgeSelect. Output (direct): one period of audio;
// Information = byte count. Pended until the stream timer has a packet.
// Completes with STATUS_DEVICE_REMOVED if the instance goes away.
#define IOCTL_EMUBRIDGE_READ_RENDER \
    EMUBRIDGE_CTL(1, METHOD_OUT_DIRECT, FILE_READ_ACCESS)

// CAPTURE - Windows applications recording FROM us.
// Input: EmuBridgeSelect. Direct buffer: one period of audio, read by
// the driver. Pended until the stream timer consumes it; Information =
// bytes consumed (at most one period). A short buffer is padded with
// silence: the clock is authoritative, audio is not stretched.
#define IOCTL_EMUBRIDGE_WRITE_CAPTURE \
    EMUBRIDGE_CTL(2, METHOD_IN_DIRECT, FILE_WRITE_ACCESS)

// Block until the instance's state differs from the `seq` the caller
// last saw. Input: EmuBridgeWait. Output: EmuBridgeState. Completes
// immediately when the seq has already moved, so no transition can be
// missed between two waits.
#define IOCTL_EMUBRIDGE_WAIT_STATE \
    EMUBRIDGE_CTL(3, METHOD_BUFFERED, FILE_READ_ACCESS)

// Jack presence. The endpoint EXISTS because the user created it; it is
// PLUGGED IN when the agent is running and a route is assigned.
// Input: EmuBridgeJack.
#define IOCTL_EMUBRIDGE_SET_JACK \
    EMUBRIDGE_CTL(4, METHOD_BUFFERED, FILE_WRITE_ACCESS)

// Clock trim, in parts per million, applied to THIS endpoint's stream
// clock. Input: EmuBridgeClock.
//
// The bridge is a virtual device: with nothing to pace it, its stream
// timer and its position register run off QPC at the nominal rate, so
// Windows renders on the SYSTEM clock. When the audio is going straight
// out of an E-mu box, that box's crystal is the real clock, and the two
// differ by tens of ppm - the ring cursor between them then walks until
// it underruns or laps, which is heard as a click every few minutes.
//
// The agent owns the E-mu engine, so it can see the drift (as ring
// occupancy) and it is the only thing that can. This is how it tells the
// driver: positive ppm runs the endpoint's clock FASTER. The driver
// re-bases its position on every change, so the register stays
// continuous and Windows follows it without a step.
//
// A real hardware driver never needs this - its position register
// advances with its own DMA. This is the software equivalent of that
// wire.
#define IOCTL_EMUBRIDGE_SET_CLOCK \
    EMUBRIDGE_CTL(5, METHOD_BUFFERED, FILE_WRITE_ACCESS)

// Clamp. Two free-running crystals are tens of ppm apart; anything past
// this is a bug in the servo, not a clock difference, and a big trim
// would be audible as pitch.
#define EMUBRIDGE_CLOCK_PPM_MAX 300

#pragma pack(push, 8)

typedef struct _EmuBridgeClock {
    unsigned long struct_size;
    unsigned long instance;
    unsigned long is_capture;   // 0 = render (Windows -> agent)
    long          ppm;          // + = faster, clamped to +-EMUBRIDGE_CLOCK_PPM_MAX
} EmuBridgeClock;

typedef struct _EmuBridgeSelect {
    unsigned long struct_size;
    unsigned long instance;
} EmuBridgeSelect;

typedef struct _EmuBridgeInfo {
    unsigned long  struct_size;
    unsigned long  instance;
    unsigned long  present;                           // 0 = slot empty
    unsigned short instance_id[EMUBRIDGE_INSTANCE_ID_CCH];   // PnP instance ID, UTF-16, NUL-terminated
    unsigned short name[EMUBRIDGE_NAME_CCH];                 // bridge name from the device property; empty if none
} EmuBridgeInfo;

typedef struct _EmuBridgeEnum {
    unsigned long struct_size;
    unsigned long count;                              // slots that are present
    EmuBridgeInfo inst[EMUBRIDGE_MAX_INSTANCES];
} EmuBridgeEnum;

// One endpoint's two streams. `seq` increments on every transition.
typedef struct _EmuBridgeState {
    unsigned long struct_size;
    unsigned long instance;
    unsigned long seq;
    unsigned long render_running;
    unsigned long render_rate;
    unsigned long render_period_bytes;    // what one READ_RENDER completes with
    unsigned long capture_running;
    unsigned long capture_rate;
    unsigned long capture_period_bytes;   // what one WRITE_CAPTURE should carry
    unsigned long jack_connected;
    //
    // APPENDED. Everything above keeps its offset; a consumer built
    // against the shorter struct still reads every field it knows.
    //
    // A STARVED period is one the stream clock reached with no request
    // pended: for render, audio Windows produced that never reached the
    // ring; for capture, a period Windows read as silence. Either way it
    // is a hole in the audio, and until now nothing anywhere counted it -
    // the only symptom was a click the user could hear and no tool could
    // see.
    //
    unsigned long render_periods;
    unsigned long render_starved;
    unsigned long capture_periods;
    unsigned long capture_starved;
} EmuBridgeState;

typedef struct _EmuBridgeWait {
    unsigned long struct_size;
    unsigned long instance;
    unsigned long seq_seen;
} EmuBridgeWait;

typedef struct _EmuBridgeJack {
    unsigned long struct_size;
    unsigned long instance;
    unsigned long connected;              // 0 = "Not plugged in" in Sound Settings
} EmuBridgeJack;

#pragma pack(pop)

#endif // EMUBRIDGE_IOCTL_H
