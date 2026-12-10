#pragma once

// Stream engine for emusbk_bridge.sys.
//
// Derived from the AudioCodec ACX sample's CStreamEngine. What is kept
// is the part that is genuinely the work of a hardware-less audio
// driver: the WaveRT packet ring (page-aligned, MDL-backed), the
// high-resolution timer that IS the device clock, packet-complete
// notification and position reporting. What the sample hung off that
// (tone generator, wave reader, disk writer, peak meter, keyword
// spotter) is gone; the bridge's data source and sink is the agent
// in emusbk_panel.exe, reached through the control device (PLAN.md
// phase 3).

#include "Bridge.h"


#define MAX_PACKET_COUNT 2

// Stream callbacks shared between Capture and Render

VOID
EvtStreamDestroy(
    _In_ WDFOBJECT Object
);

PAGED_CODE_SEG
NTSTATUS
EvtStreamGetHwLatency(
    _In_ ACXSTREAM Stream,
    _Out_ ULONG* FifoSize,
    _Out_ ULONG* Delay
);

PAGED_CODE_SEG
NTSTATUS
EvtStreamAllocateRtPackets(
    _In_ ACXSTREAM Stream,
    _In_ ULONG PacketCount,
    _In_ ULONG PacketSize,
    _Out_ PACX_RTPACKET* Packets
);

PAGED_CODE_SEG
VOID
EvtStreamFreeRtPackets(
    _In_ ACXSTREAM Stream,
    _In_ PACX_RTPACKET Packets,
    _In_ ULONG PacketCount
);

PAGED_CODE_SEG
NTSTATUS
EvtStreamPrepareHardware(
    _In_ ACXSTREAM Stream
);

PAGED_CODE_SEG
NTSTATUS
EvtStreamReleaseHardware(
    _In_ ACXSTREAM Stream
);

PAGED_CODE_SEG
NTSTATUS
EvtStreamRun(
    _In_ ACXSTREAM Stream
);

PAGED_CODE_SEG
NTSTATUS
EvtStreamPause(
    _In_ ACXSTREAM Stream
);

PAGED_CODE_SEG
NTSTATUS
EvtStreamGetCurrentPacket(
    _In_ ACXSTREAM          Stream,
    _Out_ PULONG            CurrentPacket
);

PAGED_CODE_SEG
NTSTATUS
EvtStreamGetPresentationPosition(
    _In_ ACXSTREAM          Stream,
    _Out_ PULONGLONG        PositionInBlocks,
    _Out_ PULONGLONG        QPCPosition
);


class CStreamEngine
{
public:
    virtual
    __drv_maxIRQL(PASSIVE_LEVEL)
    PAGED_CODE_SEG
    NTSTATUS
    AllocateRtPackets(
        _In_    ULONG           PacketCount,
        _In_    ULONG           PacketSize,
        _Out_   PACX_RTPACKET * Packets
        );

    virtual
    __drv_maxIRQL(PASSIVE_LEVEL)
    PAGED_CODE_SEG
    VOID
    FreeRtPackets(
        _Frees_ptr_ _In_reads_(PacketCount) PACX_RTPACKET Packets,
        _In_        ULONG           PacketCount
        );

    virtual
    __drv_maxIRQL(PASSIVE_LEVEL)
    PAGED_CODE_SEG
    NTSTATUS
    PrepareHardware();

    virtual
    __drv_maxIRQL(PASSIVE_LEVEL)
    PAGED_CODE_SEG
    NTSTATUS
    ReleaseHardware();

    virtual
    __drv_maxIRQL(PASSIVE_LEVEL)
    PAGED_CODE_SEG
    NTSTATUS
    Run();

    virtual
    __drv_maxIRQL(PASSIVE_LEVEL)
    PAGED_CODE_SEG
    NTSTATUS
    Pause();

    virtual
    __drv_maxIRQL(PASSIVE_LEVEL)
    PAGED_CODE_SEG
    NTSTATUS
    GetPresentationPosition(
        _Out_   PULONGLONG      PositionInBlocks,
        _Out_   PULONGLONG      QPCPosition
        );

    virtual
    __drv_maxIRQL(PASSIVE_LEVEL)
    PAGED_CODE_SEG
    NTSTATUS
    GetCurrentPacket(
        _Out_ PULONG CurrentPacket
        );

    virtual
    __drv_maxIRQL(PASSIVE_LEVEL)
    PAGED_CODE_SEG
    NTSTATUS
    GetHWLatency(
        _Out_   ULONG         * FifoSize,
        _Out_   ULONG         * Delay
        );

    virtual
    __drv_maxIRQL(PASSIVE_LEVEL)
    PAGED_CODE_SEG
    NTSTATUS
    AssignDrmContentId(
        _In_ ULONG          DrmContentId,
        _In_ PACXDRMRIGHTS  DrmRights
        );

    __drv_maxIRQL(PASSIVE_LEVEL)
    PAGED_CODE_SEG
    CStreamEngine(
        _In_    ACXSTREAM           Stream,
        _In_    ACXDATAFORMAT       StreamFormat,
        _In_    PBRIDGE_INSTANCE    Bridge,
        _In_    BOOLEAN             IsCapture
        );

    virtual
    __drv_maxIRQL(PASSIVE_LEVEL)
    PAGED_CODE_SEG
    ~CStreamEngine();

protected:
    PVOID               m_Packets[MAX_PACKET_COUNT];
    ULONG               m_PacketsCount;
    ULONG               m_PacketSize;
    ULONG               m_FirstPacketOffset;
    //
    // The packet is consumed in SLICES, not in one go. See the comment
    // above ComputeSliceSize(): the audio engine keeps only about 20 ms
    // of valid data ahead of the position register, so a driver that
    // reads a 53 ms packet in one copy reads past the engine's write
    // pointer and gets a splice of two generations.
    //
    ULONG               m_SliceBytes;       // bytes consumed per timer pass
    ULONG               m_SlicesPerPacket;  // m_PacketSize / m_SliceBytes
    ULONG               m_SliceIndex;       // next slice within the packet
    LONG                m_ClockPpm;         // trim currently in force (see TrimmedElapsed)
    //
    // SCHEDULE anchor, separate from the POSITION anchor above.
    //
    // The packet counter advances a fixed slice per tick; the position
    // register advances at the TRIMMED rate. Under a trim those two
    // diverge - that is what a trim IS - so they cannot share one
    // anchor. They did, and every re-base then shifted the deadline
    // sequence by however far they had drifted apart: one jump in the
    // schedule per trim change, heard as a click every few seconds.
    //
    ULONGLONG           m_SchedPosition;    // slice-boundary bytes at the anchor
    ULONGLONG           m_SchedTime;        // when that boundary was due (hns)
    ULONGLONG           m_NextDeadline;     // IDEAL time of the pass now running
    WDFTIMER            m_NotificationTimer;
    // Set by StopPassTimer before it cancels the timer, cleared by Run.
    // The pass callback re-arms the timer from inside itself, and
    // WdfTimerStop(Wait) only waits for the callback that is running:
    // one that re-armed after the cancel left the timer queued, to fire
    // once more in Pause (audit A5). With this set, a callback neither
    // processes a slice nor re-arms, whatever order the race lands in.
    volatile LONG       m_PassStopRequested;
    ACX_STREAM_STATE    m_CurrentState;
    ULONG               m_CurrentPacket;
    ULONGLONG           m_Position;
    ACXSTREAM           m_Stream;
    ACXDATAFORMAT       m_StreamFormat;
    ULONGLONG           m_StartTime;
    ULONGLONG           m_StartPosition;
    ULONGLONG           m_GlitchAdjust;
    // Guards the anchor above, m_Position, and the (m_CurrentPacket,
    // m_SliceIndex) pair: written by the pass at DISPATCH, read by
    // GetPresentationPosition at PASSIVE (audit A4). The object is
    // non-paged, so the lock may live in it. See UpdatePosition.
    KSPIN_LOCK          m_PositionLock;
    LARGE_INTEGER       m_PerformanceCounterFrequency;
    LARGE_INTEGER       m_CurrentPacketStart;
    LARGE_INTEGER       m_LastPacketStart;
    PBRIDGE_INSTANCE    m_Bridge;
    BOOLEAN             m_IsCapture;


#if DBG
    // TEMPORARY diagnostic (2026-09-08). The agent receives 320-frame
    // buffers whose two 160-frame halves come from different generations
    // - a tear INSIDE one delivered buffer. These count tears seen in
    // the source the driver is about to copy, which says whether the
    // packet was already torn when we read it (the OS wrote it under us)
    // or whether the damage happens after. Render only, DBG only.
    ULONG               m_DbgTears;
    ULONG               m_DbgSlices;
    ULONGLONG           m_DbgLastLogQpc;
    LONG                m_DbgPrevLast;

    // THE TIMING-OFFSET KNOB.
    //
    // NOT audio phase. This is the timing relationship between two
    // clocks running at the same rate - where our periodic slice read
    // falls relative to the OS's write cursor - and it never touches a
    // sample. It was called the "phase knob" until 2026-09-10, which in
    // a project full of real audio controls read like one.
    //
    // The generation splice only happens when a slice read lands on the
    // OS's write frontier inside the one shared packet buffer, and which
    // it is was decided by the timing offset at stream start - so it
    // reproduced four times in fourteen of the user's sessions and not
    // once in sixty of mine. Unreproducible means unfixable: any
    // candidate fix would be judged by a coin toss.
    //
    // This delays every deadline by a settable amount, sweeping the read
    // point across the OS's writes on purpose. Read once per Run from
    //   HKLM\SYSTEM\CurrentControlSet\Services\emusbk_bridge
    //       \Parameters\DbgTimingOffsetHns
    // in 100 ns units; a slice is 66,667 of them at 48 kHz. Zero, and
    // the driver behaves exactly as it always has. The Parameters
    // subkey is where WdfDriverOpenParametersRegistryKey looks - the
    // path here used to omit it, which would have sent the next reader
    // to a value the driver never reads.
    ULONG               m_DbgTimingOffsetHns;
#endif

    // Tell the bridge this stream started or stopped (PASSIVE_LEVEL).
    __drv_maxIRQL(PASSIVE_LEVEL)
    PAGED_CODE_SEG
    VOID
    PublishState(
        _In_ BOOLEAN Running
        );

    static
    __drv_maxIRQL(DISPATCH_LEVEL)
    _Function_class_(EVT_WDF_TIMER)
    VOID s_EvtStreamPassCallback(
        _In_    WDFTIMER        Timer
        );

    // This is run every time the stream timer fires: one pass, then every
    // pass already due after it - in a loop, never a recursion (B1).
    virtual
    __drv_maxIRQL(DISPATCH_LEVEL)
    VOID
    StreamPassCallback();

    // One slice: hand it on (render) or fill it (capture), advance the
    // (packet, slice) pair, and complete the packet to ACX at its
    // boundary. Schedules nothing - StreamPassCallback does that.
    __drv_maxIRQL(DISPATCH_LEVEL)
    VOID
    PassOnce();

    // Arm the timer for the next slice's deadline. TRUE when that deadline
    // has ALREADY PASSED: the caller must run the pass now (and does, in
    // StreamPassCallback's loop). FALSE when armed, or when Pause/Stop has
    // asked the passes to end.
    virtual
    __drv_maxIRQL(DISPATCH_LEVEL)
    BOOLEAN
    ScheduleNextPass();

    VOID
    StopPassTimer();

    virtual
    __drv_maxIRQL(DISPATCH_LEVEL)
    VOID
    UpdatePosition();

    // The body of UpdatePosition; caller holds m_PositionLock.
    __drv_maxIRQL(DISPATCH_LEVEL)
    VOID
    UpdatePositionLocked();

    // Move the anchor to the current position at this instant and clear
    // the stall debt, under m_PositionLock. Non-paged: Run is pageable
    // and must not raise IRQL in its own body.
    __drv_maxIRQL(DISPATCH_LEVEL)
    VOID
    RebaseAnchor();

    virtual
    __drv_maxIRQL(DISPATCH_LEVEL)
    ULONG
    GetBytesPerSecond();

    // Address of the packet the clock is currently on, offset-adjusted.
    __drv_maxIRQL(DISPATCH_LEVEL)
    PBYTE
    CurrentPacketBuffer();

    // Elapsed stream time with the clock trim applied, and the re-base
    // that keeps the position continuous when the trim changes.
    __drv_maxIRQL(DISPATCH_LEVEL)
    ULONGLONG
    TrimmedElapsed(
        _In_ ULONGLONG Hns
        );

    __drv_maxIRQL(DISPATCH_LEVEL)
    VOID
    SyncClockTrim();

    // Work out the slice size for this packet size and format.
    __drv_maxIRQL(DISPATCH_LEVEL)
    VOID
    ComputeSliceSize();

    virtual
    __drv_maxIRQL(DISPATCH_LEVEL)
    VOID
    ProcessSlice(
        _In_ ULONG Offset,
        _In_ ULONG Bytes
        ) = 0;
};

class CRenderStreamEngine : public CStreamEngine
{
public:
    __drv_maxIRQL(PASSIVE_LEVEL)
    PAGED_CODE_SEG
    CRenderStreamEngine(
        _In_    ACXSTREAM           Stream,
        _In_    ACXDATAFORMAT       StreamFormat,
        _In_    PBRIDGE_INSTANCE    Bridge
        );

    __drv_maxIRQL(PASSIVE_LEVEL)
    PAGED_CODE_SEG
    ~CRenderStreamEngine();

    __drv_maxIRQL(PASSIVE_LEVEL)
    PAGED_CODE_SEG
    NTSTATUS
    SetRenderPacket(
        _In_    ULONG           Packet,
        _In_    ULONG           Flags,
        _In_    ULONG           EosPacketLength
        );

protected:
    virtual
    __drv_maxIRQL(DISPATCH_LEVEL)
    VOID
    ProcessSlice(
        _In_ ULONG Offset,
        _In_ ULONG Bytes
        );
};

class CCaptureStreamEngine : public CStreamEngine
{
public:
    __drv_maxIRQL(PASSIVE_LEVEL)
    PAGED_CODE_SEG
    CCaptureStreamEngine(
        _In_    ACXSTREAM           Stream,
        _In_    ACXDATAFORMAT       StreamFormat,
        _In_    PBRIDGE_INSTANCE    Bridge
        );

    __drv_maxIRQL(PASSIVE_LEVEL)
    PAGED_CODE_SEG
    ~CCaptureStreamEngine();

    __drv_maxIRQL(PASSIVE_LEVEL)
    PAGED_CODE_SEG
    NTSTATUS
    GetCapturePacket(
        _Out_   ULONG         * LastCapturePacket,
        _Out_   ULONGLONG     * QPCPacketStart,
        _Out_   BOOLEAN       * MoreData
        );

protected:
    virtual
    __drv_maxIRQL(DISPATCH_LEVEL)
    VOID
    ProcessSlice(
        _In_ ULONG Offset,
        _In_ ULONG Bytes
        );
};

// Define circuit/stream pin context.
//
typedef struct _STREAM_TIMER_CONTEXT {
    CStreamEngine * StreamEngine;
} STREAM_TIMER_CONTEXT, *PSTREAM_TIMER_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(STREAM_TIMER_CONTEXT, GetStreamTimerContext)
