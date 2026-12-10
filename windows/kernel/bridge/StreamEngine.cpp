/*++

    THIS CODE AND INFORMATION IS PROVIDED "AS IS" WITHOUT WARRANTY OF ANY
    KIND, EITHER EXPRESSED OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE
    IMPLIED WARRANTIES OF MERCHANTABILITY AND/OR FITNESS FOR A PARTICULAR
    PURPOSE.

Module Name:

    StreamEngine.cpp

Abstract:

    Virtual Streaming Engine - this module controls streaming logic for
    the device. Derived from the AudioCodec ACX sample; see StreamEngine.h
    for what was kept and why.

Environment:

    Kernel mode

--*/

#include "private.h"
#include "public.h"
#include <devguid.h>
#include <ks.h>
#include <mmsystem.h>
#include <ksmedia.h>
#include "streamengine.h"

#ifndef __INTELLISENSE__
#include "streamengine.tmh"
#endif

#if DBG
//
// Read the timing-offset knob from the driver's own service key.
// PASSIVE only - Run() is the one caller. Absent or unreadable means
// zero, which is the driver's normal behaviour.
//
PAGED_CODE_SEG
static ULONG
DbgReadTimingOffsetHns()
{
    WDFKEY          key = NULL;
    ULONG           value = 0;
    NTSTATUS        status;
    DECLARE_CONST_UNICODE_STRING(name, L"DbgTimingOffsetHns");

    PAGED_CODE();

    // The driver's Parameters subkey, through WDF rather than by hand:
    // it knows where its own key is, and there is no path to get wrong.
    status = WdfDriverOpenParametersRegistryKey(WdfGetDriver(), KEY_READ,
                                                WDF_NO_OBJECT_ATTRIBUTES, &key);
    if (!NT_SUCCESS(status))
    {
        // %08X, not WPP's %!STATUS!: this is DbgPrintEx, and the WPP
        // form left `status` as an argument nothing consumed (PREfast
        // C6271, found 2026-09-08).
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                   "[emusbk_bridge] timing offset: open params failed %08X\n",
                   (unsigned)status);
        return 0;
    }

    status = WdfRegistryQueryULong(key, &name, &value);
    if (!NT_SUCCESS(status))
    {
        value = 0;
    }
    WdfRegistryClose(key);

    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
               "[emusbk_bridge] timing offset = %u hns (status %08X)\n",
               value, status);
    return value;
}
#endif

_Use_decl_annotations_
PAGED_CODE_SEG
CStreamEngine::CStreamEngine(
    _In_ ACXSTREAM Stream,
    _In_ ACXDATAFORMAT StreamFormat,
    _In_ PBRIDGE_INSTANCE Bridge,
    _In_ BOOLEAN IsCapture
)
    : m_PacketsCount(0),
    m_PacketSize(0),
    m_FirstPacketOffset(0),
    m_SliceBytes(0),
    m_SlicesPerPacket(1),
    m_SliceIndex(0),
    m_ClockPpm(0),
    m_SchedPosition(0),
    m_SchedTime(0),
    m_NextDeadline(0),
    m_NotificationTimer(NULL),
    m_PassStopRequested(0),
#if DBG
    m_DbgTimingOffsetHns(0),
    m_DbgTears(0),
    m_DbgSlices(0),
    m_DbgLastLogQpc(0),
    m_DbgPrevLast(0),
#endif
    m_CurrentState(AcxStreamStateStop),
    m_CurrentPacket(0),
    m_Position(0),
    m_Stream(Stream),
    m_StreamFormat(StreamFormat),
    m_StartTime(0),
    m_StartPosition(0),
    m_GlitchAdjust(0),
    m_Bridge(Bridge),
    m_IsCapture(IsCapture)
{
    PAGED_CODE();

    KeQueryPerformanceCounter(&m_PerformanceCounterFrequency);
    KeInitializeSpinLock(&m_PositionLock);
    RtlZeroMemory(m_Packets, sizeof(m_Packets));
    m_CurrentPacketStart.QuadPart = 0;
    m_LastPacketStart.QuadPart = 0;
}

_Use_decl_annotations_
PAGED_CODE_SEG
CStreamEngine::~CStreamEngine()
{
    PAGED_CODE();
}

_Use_decl_annotations_
PAGED_CODE_SEG
NTSTATUS
CStreamEngine::AllocateRtPackets(
    _In_    ULONG           PacketCount,
    _In_    ULONG           PacketSize,
    _Out_   PACX_RTPACKET* Packets
)
{
    NTSTATUS status = STATUS_SUCCESS;
    PACX_RTPACKET packets = NULL;
    PVOID packetBuffer = NULL;
    ULONG i;
    ULONG packetAllocSizeInPages = 0;
    ULONG packetAllocSizeInBytes = 0;
    ULONG firstPacketOffset = 0;
    size_t packetsSize = 0;

    PAGED_CODE();

    if (PacketCount > MAX_PACKET_COUNT)
    {
        ASSERT(FALSE);
        status = STATUS_INVALID_PARAMETER;
        goto exit;
    }

    status = RtlSizeTMult(PacketCount, sizeof(ACX_RTPACKET), &packetsSize);
    if (!NT_SUCCESS(status))
    {
        ASSERT(FALSE);
        goto exit;
    }

    packets = (PACX_RTPACKET)ExAllocatePool2(POOL_FLAG_NON_PAGED, packetsSize, DeviceDriverTag);
    if (!packets)
    {
        status = STATUS_NO_MEMORY;
        ASSERT(FALSE);
        goto exit;
    }

    //
    // We need to allocate page-aligned buffers, to ensure no kernel memory leaks
    // to user space. Round up the packet size to page aligned, then calculate
    // the first packet's buffer offset so packet 0 ends on a page boundary and
    // packet 1 begins on a page boundary.
    //
    status = RtlULongAdd(PacketSize, PAGE_SIZE - 1, &packetAllocSizeInPages);
    if (!NT_SUCCESS(status))
    {
        ASSERT(FALSE);
        goto exit;
    }
    packetAllocSizeInPages = packetAllocSizeInPages / PAGE_SIZE;
    packetAllocSizeInBytes = PAGE_SIZE * packetAllocSizeInPages;
    firstPacketOffset = packetAllocSizeInBytes - PacketSize;

    for (i = 0; i < PacketCount; ++i)
    {
        PMDL pMdl = NULL;

        ACX_RTPACKET_INIT(&packets[i]);

        packetBuffer = ExAllocatePool2(POOL_FLAG_NON_PAGED, packetAllocSizeInBytes, DeviceDriverTag);
        if (packetBuffer == NULL)
        {
            status = STATUS_NO_MEMORY;
            goto exit;
        }

        pMdl = IoAllocateMdl(packetBuffer, packetAllocSizeInBytes, FALSE, TRUE, NULL);
        if (pMdl == NULL)
        {
            status = STATUS_NO_MEMORY;
            goto exit;
        }

        MmBuildMdlForNonPagedPool(pMdl);

        WDF_MEMORY_DESCRIPTOR_INIT_MDL(&((packets)[i].RtPacketBuffer), pMdl, packetAllocSizeInBytes);

        packets[i].RtPacketSize = PacketSize;
        if (i == 0)
        {
            packets[i].RtPacketOffset = firstPacketOffset;
        }
        else
        {
            packets[i].RtPacketOffset = 0;
        }
        m_Packets[i] = packetBuffer;

        packetBuffer = NULL;
    }

    *Packets = packets;
    packets = NULL;
    m_PacketsCount = PacketCount;
    m_PacketSize = PacketSize;
    m_FirstPacketOffset = firstPacketOffset;
    ComputeSliceSize();

exit:
    if (packetBuffer)
    {
        ExFreePoolWithTag(packetBuffer, DeviceDriverTag);
    }
    if (packets)
    {
        FreeRtPackets(packets, PacketCount);
    }
    return status;
}

_Use_decl_annotations_
PAGED_CODE_SEG
VOID
CStreamEngine::FreeRtPackets(
    PACX_RTPACKET   Packets,
    ULONG           PacketCount
)
{
    ULONG i;
    PVOID buffer;

    PAGED_CODE();

    for (i = 0; i < PacketCount; ++i)
    {
        if (Packets[i].RtPacketBuffer.u.MdlType.Mdl)
        {
            buffer = MmGetMdlVirtualAddress(Packets[i].RtPacketBuffer.u.MdlType.Mdl);
            IoFreeMdl(Packets[i].RtPacketBuffer.u.MdlType.Mdl);
            ExFreePool(buffer);
        }
    }

    ExFreePool(Packets);
}

_Use_decl_annotations_
PAGED_CODE_SEG
NTSTATUS
CStreamEngine::PrepareHardware()
{
    NTSTATUS                status = STATUS_UNSUCCESSFUL;
    WDF_TIMER_CONFIG        timerConfig;
    WDF_OBJECT_ATTRIBUTES   timerAttributes;
    PSTREAM_TIMER_CONTEXT   timerCtx;

    PAGED_CODE();

    //
    // If already in this state, do nothing.
    //
    if (m_CurrentState == AcxStreamStatePause)
    {
        // Nothing to do.
        status = STATUS_SUCCESS;
        goto exit;
    }

    if (m_CurrentState != AcxStreamStateStop)
    {
        // Error out.
        status = STATUS_INVALID_STATE_TRANSITION;
        goto exit;
    }

    //
    // Stop to Pause.
    //
    WDF_TIMER_CONFIG_INIT(&timerConfig, CStreamEngine::s_EvtStreamPassCallback);
    timerConfig.AutomaticSerialization = TRUE;
    timerConfig.UseHighResolutionTimer = WdfTrue;
    timerConfig.Period = 0;

    WDF_OBJECT_ATTRIBUTES_INIT(&timerAttributes);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&timerAttributes, STREAM_TIMER_CONTEXT);
    timerAttributes.ParentObject = m_Stream;

    status = WdfTimerCreate(&timerConfig, &timerAttributes, &m_NotificationTimer);
    if (!NT_SUCCESS(status))
    {
        goto exit;
    }

    timerCtx = GetStreamTimerContext(m_NotificationTimer);
    timerCtx->StreamEngine = this;

    m_CurrentState = AcxStreamStatePause;
    status = STATUS_SUCCESS;

exit:
    return status;
}

_Use_decl_annotations_
PAGED_CODE_SEG
NTSTATUS
CStreamEngine::ReleaseHardware()
{
    PAGED_CODE();

    //
    // If already in this state, do nothing.
    //
    if (m_CurrentState == AcxStreamStateStop)
    {
        // Nothing to do.
        goto exit;
    }

    //
    // Just assert we are in the correct state.
    // On the way down we always want to succeed.
    //
    ASSERT(m_CurrentState == AcxStreamStatePause);

    //
    // Pause to Stop.
    //
    if (m_NotificationTimer)
    {
        StopPassTimer();
        WdfObjectDelete(m_NotificationTimer);
        m_NotificationTimer = NULL;
    }

    KeFlushQueuedDpcs();

    m_Position = 0;
    m_GlitchAdjust = 0;
    m_CurrentPacket = 0;
    m_SliceIndex = 0;

    m_CurrentState = AcxStreamStateStop;
    PublishState(FALSE);

exit:
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
PAGED_CODE_SEG
NTSTATUS
CStreamEngine::Pause()
{
    NTSTATUS status = STATUS_UNSUCCESSFUL;

    PAGED_CODE();

    if (m_CurrentState == AcxStreamStatePause)
    {
        // Nothing to do.
        status = STATUS_SUCCESS;
        goto exit;
    }

    if (m_CurrentState != AcxStreamStateRun)
    {
        // Error out.
        status = STATUS_INVALID_STATE_TRANSITION;
        goto exit;
    }

    //
    // Run to Pause.
    //
    StopPassTimer();

    // Save the position we paused at.
    UpdatePosition();

    m_CurrentState = AcxStreamStatePause;
    PublishState(FALSE);
    status = STATUS_SUCCESS;

exit:
    return status;
}

_Use_decl_annotations_
PAGED_CODE_SEG
NTSTATUS
CStreamEngine::Run()
{
    NTSTATUS status = STATUS_UNSUCCESSFUL;

    PAGED_CODE();

    if (m_CurrentState == AcxStreamStateRun)
    {
        // Nothing to do.
        status = STATUS_SUCCESS;
        goto exit;
    }

    if (m_CurrentState != AcxStreamStatePause)
    {
        status = STATUS_INVALID_STATE_TRANSITION;
        goto exit;
    }

    //
    // Pause to Run.
    //
    // Save the time and position - if we ran and paused previously, the StartTime and StartPosition will allow
    // us to continue scheduling packet completions correctly, while still reporting absolute position from the
    // start of the stream.
    //
    // The position anchor is written in exactly one place, under its lock
    // (audit A4). No pass runs in Pause, so the lock is uncontended here;
    // what matters is that this and the pass's re-base are the same code.
    RebaseAnchor();

    // The schedule is anchored in PACKET-COUNTER bytes - the units its
    // deadlines are computed in - at the same instant.
    m_SchedTime     = m_StartTime;
    m_NextDeadline  = m_StartTime;

#if DBG
    // Sweep the read point across the OS's writes on purpose - see the
    // header. Delays every deadline, so the slice we hand up is taken
    // this much later relative to the position the OS is filling from.
    m_DbgTimingOffsetHns = DbgReadTimingOffsetHns();
    m_SchedTime += m_DbgTimingOffsetHns;
    m_NextDeadline += m_DbgTimingOffsetHns;
#endif
    m_SchedPosition = (ULONGLONG)m_CurrentPacket * m_PacketSize
                    + (ULONGLONG)m_SliceIndex * m_SliceBytes;

    // Reset time we've lost to glitches
    m_GlitchAdjust = 0;

    // Passes may arm the timer again (see m_PassStopRequested).
    InterlockedExchange(&m_PassStopRequested, 0);

    // Already due (only if Run itself was late): run it now, as the
    // recursive schedule used to - the loop then carries on as a pass.
    if (ScheduleNextPass())
    {
        StreamPassCallback();
    }

    m_CurrentState = AcxStreamStateRun;
    PublishState(TRUE);
    status = STATUS_SUCCESS;

exit:
    return status;
}

_Use_decl_annotations_
PAGED_CODE_SEG
NTSTATUS
CStreamEngine::GetPresentationPosition(
    _Out_   PULONGLONG      PositionInBlocks,
    _Out_   PULONGLONG      QPCPosition
)
{
    ULONG blockAlign;
    LARGE_INTEGER qpc;

    PAGED_CODE();

    blockAlign = AcxDataFormatGetBlockAlign(m_StreamFormat);

    // Update the position based on the current time
    UpdatePosition();
    qpc = KeQueryPerformanceCounter(NULL);

    *PositionInBlocks = m_Position / blockAlign;
    *QPCPosition = (ULONGLONG)qpc.QuadPart;

    return STATUS_SUCCESS;
}

_Use_decl_annotations_
PAGED_CODE_SEG
NTSTATUS
CStreamEngine::AssignDrmContentId(
    ULONG          DrmContentId,
    PACXDRMRIGHTS  DrmRights
)
{
    PAGED_CODE();

    UNREFERENCED_PARAMETER(DrmContentId);
    UNREFERENCED_PARAMETER(DrmRights);

    //
    // Nothing downstream of this driver can be DRM-authenticated: the
    // audio goes to a user-mode agent. Accepting the rights is what
    // the sample does; enforcing them is out of scope.
    //
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
PAGED_CODE_SEG
NTSTATUS
CStreamEngine::GetHWLatency(
    _Out_   ULONG* FifoSize,
    _Out_   ULONG* Delay
)
{
    PAGED_CODE();

    *FifoSize = 128;
    *Delay = 0;

    return STATUS_SUCCESS;
}

_Use_decl_annotations_
PAGED_CODE_SEG
VOID
CStreamEngine::PublishState(
    _In_ BOOLEAN Running
)
{
    PAGED_CODE();

    BridgeStreamState(m_Bridge,
                      m_IsCapture,
                      Running ? 1 : 0,
                      AcxDataFormatGetSampleRate(m_StreamFormat),
                      m_SliceBytes ? m_SliceBytes : m_PacketSize);
}

_Use_decl_annotations_
VOID
CStreamEngine::s_EvtStreamPassCallback(
    _In_    WDFTIMER        Timer
)
{
    CStreamEngine* This;
    PSTREAM_TIMER_CONTEXT timerCtx;

    // Get our stream engine pointer from the timer context
    timerCtx = GetStreamTimerContext(Timer);
    This = timerCtx->StreamEngine;

    // A timer that fired after Pause or Stop asked for it to end: the
    // one instance WdfTimerStop(Wait) could not cancel, because the
    // callback it waited for re-armed it. Not a pass any more.
    if (InterlockedCompareExchange(&This->m_PassStopRequested, 0, 0))
    {
        return;
    }

    // Call the StreamPassCallback for the engine
    This->StreamPassCallback();
}

//
// Stop the pass timer for good - until Run arms it again.
//
// The flag goes up FIRST, so a callback running alongside declines to
// re-arm. Then the cancel, twice: a callback that read the flag as clear
// an instant before it was set can still re-arm after the first cancel;
// the second cancel catches that instance, and if it is already running
// it sees the flag and arms nothing. After the second return nothing is
// queued and nothing will queue.
//
VOID
CStreamEngine::StopPassTimer()
{
    InterlockedExchange(&m_PassStopRequested, 1);
    WdfTimerStop(m_NotificationTimer, TRUE);
    WdfTimerStop(m_NotificationTimer, TRUE);
}

//
// Lateness past this is a STALL, not jitter: too much to catch up on, so
// the schedule re-bases and the lost audio is simply lost. Below it, the
// pass runs immediately and the schedule is left alone, so the long-run
// rate stays exact. 100 ms - far above any scheduling jitter, far below
// a debugger break.
#define GLITCH_REBASE_HNS (100 * 10000ULL)

//
// How much of a packet one timer pass consumes.
//
// The sample consumed a WHOLE packet per pass, which is right only if a
// packet is about as long as the audio engine's own period. It is not.
// Measured on this driver the engine allocated ONE packet of 20480 bytes
// (2560 frames, 53.3 ms at 48k) and kept only ~20 ms of valid data ahead
// of the position register. Copying the whole packet at the end of its
// window therefore reached 53 ms back through a buffer whose first 20 ms
// had already been overwritten with the NEXT cycle's audio, so every
// packet handed to the agent was a splice of two generations exactly one
// packet apart - a forward jump mid-packet, about 37 times a second.
// That is the machine-gun sound. Measured with a 1 s sawtooth through
// the endpoint and the ring recorded frame for frame: 100% of packets
// torn, tear offset stepping 800 / 1120 / 960 frames on a three-packet
// beat, which is exactly the engine's 480-frame period against our
// 2560-frame packet.
//
// Reading in slices puts every frame's copy near its own due time, which
// keeps the read behind the engine's write pointer by construction, and
// is correct whether the engine allocated one packet or two.
//
// A slice must divide the packet exactly - the packet boundary is where
// AcxRtStreamNotifyPacketComplete is owed - and must be frame-aligned,
// so the target is "about 10 ms" rather than exactly 10 ms.
//
_Use_decl_annotations_
VOID
CStreamEngine::ComputeSliceSize()
{
    ULONG blockAlign;
    ULONG bytesPerSecond;
    ULONG target;
    ULONG slices;

    m_SlicesPerPacket = 1;
    m_SliceBytes = m_PacketSize;
    m_SliceIndex = 0;

    if (m_PacketSize == 0)
    {
        return;
    }

    blockAlign = AcxDataFormatGetBlockAlign(m_StreamFormat);
    bytesPerSecond = GetBytesPerSecond();
    if (blockAlign == 0 || bytesPerSecond == 0)
    {
        return;
    }

    target = bytesPerSecond / 100;              // 10 ms
    if (target < blockAlign)
    {
        target = blockAlign;
    }
    if (m_PacketSize <= target)
    {
        return;                                 // already short enough
    }

    //
    // Smallest slice count whose slice is at most the target AND divides
    // the packet on a frame boundary. Bounded, so a pathological packet
    // size cannot spin the timer: give up and keep the single slice.
    //
    for (slices = (m_PacketSize + target - 1) / target; slices <= 64; slices++)
    {
        if ((m_PacketSize % slices) == 0 &&
            ((m_PacketSize / slices) % blockAlign) == 0)
        {
            m_SlicesPerPacket = slices;
            m_SliceBytes = m_PacketSize / slices;
            break;
        }
    }
}

// This is run every time the stream timer fires.
//
// A LOOP, NOT A RECURSION (audit 2026-10-24, B1). A pass whose successor
// is already due runs that successor at once - the late-pass catch-up in
// ScheduleNextPass - and it used to do so by calling back into this
// function: one ScheduleNextPass/StreamPassCallback frame pair per late
// slice, at DISPATCH on the DPC stack, each also completing a packet to
// ACX. The depth was bounded only by the 100 ms re-base: ~10 at 10 ms
// slices, ~37 at the 2.67 ms minimum packet. Both calls were tail calls,
// so this loop does the same passes in the same order on a constant stack.
_Use_decl_annotations_
VOID
CStreamEngine::StreamPassCallback()
{
    do
    {
        PassOnce();
    } while (ScheduleNextPass());
}

_Use_decl_annotations_
VOID
CStreamEngine::PassOnce()
{
    ULONGLONG completedPacket = 0;    // assigned under the lock when a packet completes
    ULONGLONG qpcCompleted;

    // Pick up a trim change at a slice boundary - never mid-packet, and
    // never while a deadline computed from the old rate is still pending.
    SyncClockTrim();

    // Hand on (render) or fill (capture) THIS slice of the current packet.
    ProcessSlice(m_SliceIndex * m_SliceBytes, m_SliceBytes);

    // Advance the consumption pair as one, under the position lock: the
    // clamp in UpdatePositionLocked reads (packet, slice) together, and a
    // reader between "packet++" and "slice = 0" saw a packet more than we
    // have taken - the exact over-claim that clamp exists to prevent
    // (audit A4). Released before anything is called.
    {
        KIRQL   irql;
        BOOLEAN packetDone;

        KeAcquireSpinLock(&m_PositionLock, &irql);
        m_SliceIndex++;
        packetDone = (m_SliceIndex >= m_SlicesPerPacket);
        if (packetDone)
        {
            m_SliceIndex = 0;
            // We've completed a packet! Increment our currently active packet
            completedPacket = (ULONG)InterlockedIncrement((LONG*)&m_CurrentPacket) - 1;
        }
        KeReleaseSpinLock(&m_PositionLock, irql);

        if (!packetDone)
        {
            // Mid-packet: nothing is owed to ACX yet.
            return;
        }
    }
    // Save the time at which we moved to the next packet
    qpcCompleted = (ULONGLONG)KeQueryPerformanceCounter(NULL).QuadPart;

    InterlockedExchange64(&m_LastPacketStart.QuadPart, m_CurrentPacketStart.QuadPart);
    InterlockedExchange64(&m_CurrentPacketStart.QuadPart, qpcCompleted);

    // Tell ACX we've completed the packet.
    (void)AcxRtStreamNotifyPacketComplete(m_Stream, completedPacket, qpcCompleted);
}

//
// THE CLOCK.
//
// This driver has no hardware, so its stream timer and its position
// register are generated from QPC at the nominal rate - which means
// Windows renders on the SYSTEM clock. When the audio goes straight out
// of an E-mu box, the real clock is that box's crystal, and two
// free-running crystals differ by tens of ppm. Nothing in the path can
// absorb that indefinitely: the ring cursor between them walks until it
// underruns or laps, once every few minutes, and each one is a click.
//
// The agent owns the E-mu engine, measures the drift and sends it here
// as ppm (IOCTL_EMUBRIDGE_SET_CLOCK). Applying it to the elapsed time
// makes both the deadline and the position follow the device, which is
// exactly what a real driver's position register does by construction.
//
// First order is enough: at the 300 ppm clamp the error in ignoring the
// second-order term is under 0.1 ppm.
//
_Use_decl_annotations_
ULONGLONG
CStreamEngine::TrimmedElapsed(
    ULONGLONG Hns
)
{
    LONGLONG adj;

    if (m_ClockPpm == 0)
    {
        return Hns;
    }
    adj = (LONGLONG)Hns * m_ClockPpm / 1000000;
    if (adj < 0 && (ULONGLONG)(-adj) >= Hns)
    {
        return 0;
    }
    return Hns + (ULONGLONG)adj;
}

//
// Adopt a new trim WITHOUT moving the position.
//
// The trim scales elapsed time since m_StartTime, so changing it would
// re-scale all the time already elapsed and step the position register -
// which Windows treats as the truth, and which it would hear as a jump.
// Re-basing first (position and time to now, glitch debt cleared) means
// the new rate applies only from here on.
//
_Use_decl_annotations_
VOID
CStreamEngine::SyncClockTrim()
{
    LONG ppm = BridgeGetClockPpm(m_Bridge, m_IsCapture);

    if (ppm == m_ClockPpm)
    {
        return;
    }
    if (m_CurrentState == AcxStreamStateRun)
    {
        // POSITION anchor: hold the register exactly where it is, so
        // Windows sees no step. The new rate applies from here on.
        //
        // One call, under the position lock: the position is brought up
        // to date with the OLD trim and the anchor moved to it in the
        // same critical section. This ran here as three plain stores
        // after an unlocked UpdatePosition, at DISPATCH, while
        // GetPresentationPosition read the same fields at PASSIVE; a
        // reader landing between the stores computed from a new base
        // and an old time, or the reverse, and reported a step of up to
        // the whole segment since the last re-base (audit A4). The new
        // trim is stored a few instructions later, outside the lock;
        // a reader in that window applies the old trim to the near-zero
        // time elapsed since the re-base, which is under a byte.
        RebaseAnchor();

        // SCHEDULE anchor: re-base to the IDEAL time of this boundary,
        // never to `now`.
        //
        // `now` is when the callback actually ran, which is always a
        // little late - timer granularity alone guarantees it. Anchoring
        // to it hands that lateness to the schedule permanently, exactly
        // as m_GlitchAdjust used to. It went unnoticed while the trim
        // changed every ~15 s; feed-forward changes it EVERY TICK, and
        // the stream immediately ran ~1% slow again (measured 2026-08-23:
        // 47504 frames/s into the ring against 48000).
        //
        // m_NextDeadline is the time this pass was DUE, which is what the
        // schedule has been computing all along, so re-basing on it is a
        // pure change of parameters: no time is created or lost.
        // The pairing matters: m_NextDeadline is the due time of the
        // slice boundary at m_SliceIndex + 1, because it was computed on
        // the PREVIOUS pass, when the index was one lower. Anchoring it
        // against m_SliceIndex declares the schedule one slice later than
        // it really is, and gives that slice away at every re-base -
        // 6.67 ms per trim change, which with a trim change every 750 ms
        // tick is 0.89% slow (measured -7793 ppm against +530 with the
        // servo off).
        //
        // No wrap case is needed: m_SlicesPerPacket * m_SliceBytes is
        // m_PacketSize, so index+1 at the end of a packet is already the
        // first boundary of the next one.
        m_SchedTime     = m_NextDeadline;
        m_SchedPosition = (ULONGLONG)m_CurrentPacket * m_PacketSize
                        + (ULONGLONG)(m_SliceIndex + 1) * m_SliceBytes;
    }
    m_ClockPpm = ppm;
}

//
// floor(Value * Mul / Div) without the 64-bit product (audit 2 B2).
//
// The two conversions below - bytes to time in ScheduleNextPass, time to
// bytes in UpdatePositionLocked - multiplied first to keep the precision.
// The product of a byte count and 10^7, or of elapsed hns and the byte
// rate, passes 2^64 after about 14 days of streaming at 192 kHz with no
// re-anchor (about 55 at 48 kHz), and the pass schedule and the position
// register then wrap. Inherited from the ACX sample.
//
// Splitting Value into whole multiples of Div and a remainder gives the
// SAME result, exactly:
//     floor((q*Div + r) * Mul / Div) = q*Mul + floor(r*Mul / Div)
// and r*Mul < Div*Mul <= (2^32 - 1)^2 < 2^64, so no step overflows before
// the result itself would. Non-paged (no PAGED_CODE_SEG): both callers run
// at DISPATCH. Div 0 returns 0 instead of dividing by it.
//
static inline
ULONGLONG
MulDivU64(
    _In_ ULONGLONG Value,
    _In_ ULONG     Mul,
    _In_ ULONG     Div
)
{
    if (Div == 0)
    {
        return 0;
    }
    return (Value / Div) * Mul + (Value % Div) * Mul / Div;
}

_Use_decl_annotations_
BOOLEAN
CStreamEngine::ScheduleNextPass()
{
    LONGLONG delay = 0;
    ULONG bytesPerSecond;
    ULONGLONG nextPacket = 0;
    ULONGLONG nextPacketStartPosition = 0;
    ULONGLONG nextPacketPositionFromLastPause = 0;
    ULONGLONG nextPacketTimeFromLastPauseHns = 0;
    ULONGLONG nextPacketTime = 0;
    ULONGLONG currentTime;
    BOOLEAN inTimerQueue = FALSE;

    // Pause or Stop has asked the passes to end. Arm nothing - and take
    // neither the immediate-fire path below, which would run a pass.
    if (InterlockedCompareExchange(&m_PassStopRequested, 0, 0))
    {
        return FALSE;
    }

    // Get the number of bytes per second from our stored stream format
    bytesPerSecond = GetBytesPerSecond();

    // Absolute stream position at which the NEXT SLICE ends. Slices are
    // consumed at their own due times; a packet boundary is simply the
    // slice whose end coincides with it.
    nextPacket = m_CurrentPacket;
    nextPacketStartPosition = nextPacket * (ULONGLONG)m_PacketSize
                            + (ULONGLONG)(m_SliceIndex + 1) * m_SliceBytes;

    // Adjust next packet position to account for the last time we resumed from Pause
    nextPacketPositionFromLastPause = nextPacketStartPosition - m_SchedPosition;

    // Convert from bytes to HNS: the full-precision result, without the
    // product that wrapped after two weeks (MulDivU64).
    nextPacketTimeFromLastPauseHns = MulDivU64(nextPacketPositionFromLastPause,
                                               HNS_PER_SEC, bytesPerSecond);

    // A faster clock (+ppm) reaches the same byte position SOONER, so the
    // wait shrinks - the inverse of what the trim does to elapsed time.
    if (m_ClockPpm != 0)
    {
        LONGLONG adj = (LONGLONG)nextPacketTimeFromLastPauseHns * m_ClockPpm / 1000000;
        if (adj > 0 && (ULONGLONG)adj < nextPacketTimeFromLastPauseHns)
        {
            nextPacketTimeFromLastPauseHns -= (ULONGLONG)adj;
        }
        else if (adj < 0)
        {
            nextPacketTimeFromLastPauseHns += (ULONGLONG)(-adj);
        }
    }

    // Next packet time is Time @ resume from Pause, offset for lost time due to glitch, with next packet time added
    nextPacketTime = m_SchedTime + m_GlitchAdjust + nextPacketTimeFromLastPauseHns;

    currentTime = KSCONVERT_PERFORMANCE_TIME(m_PerformanceCounterFrequency.QuadPart, KeQueryPerformanceCounter(NULL));

    // Determine how long we want to wait, in HNS. Negative since it's a relative wait
    delay = -(LONGLONG)(nextPacketTime - currentTime);

    //
    // We are already past this slice's deadline.
    //
    // The sample's answer was to add the lateness to m_GlitchAdjust,
    // which is added to EVERY future deadline - i.e. give up on the lost
    // time and let the whole stream run permanently later. That is right
    // for what it was written for (a debugger break, seconds long) and
    // wrong for ordinary jitter, because the loss is never recovered.
    //
    // It only worked because a packet was ~53 ms, so this path fired
    // rarely. Slicing made a period ~6.7 ms, close enough to the system
    // timer's granularity that most ticks land a little late - and the
    // losses accumulated into a stream running 0.9% SLOW (measured
    // 2026-08-23: 148.6 slices/s against 150, 47560 frames/s against
    // 48000). A driver that consumes its WaveRT buffer slower than
    // Windows fills it gets overrun and reads torn audio: distortion on
    // loud material, with a click at each overrun.
    //
    // So ordinary lateness is now CAUGHT UP instead of absorbed: fire
    // the pass immediately and leave the schedule where it was, so the
    // next deadline is still on the original grid and the long-run rate
    // is exact. Only a gap too large to catch up on - a real stall -
    // still re-bases, because trying to catch up on seconds of audio
    // would burst the entire backlog at once.
    //
    if (delay >= 0)
    {
        if ((ULONGLONG)delay > GLITCH_REBASE_HNS)
        {
            // Part of the position anchor: see m_PositionLock (audit A4).
            KIRQL irql;
            KeAcquireSpinLock(&m_PositionLock, &irql);
            m_GlitchAdjust += delay;
            KeReleaseSpinLock(&m_PositionLock, irql);
        }

        m_NextDeadline = nextPacketTime;

        // Due now: the caller runs it (StreamPassCallback's loop - B1).
        return TRUE;
    }

    // Remember what this pass is DUE at, so a trim re-base can anchor on
    // the ideal time rather than on whenever the callback got scheduled.
    m_NextDeadline = nextPacketTime;

    // Start the timer for our next pass! Note the timer isn't periodic.
    inTimerQueue = WdfTimerStart(m_NotificationTimer, delay);

    // We shouldn't be scheduling our next pass if the timer was previously still pending
    ASSERT(inTimerQueue == FALSE);
    return FALSE;
}

//
// THE POSITION LOCK (audit A4).
//
// The anchor (m_StartTime, m_StartPosition, m_GlitchAdjust), the register
// computed from it (m_Position) and the consumption pair the clamp reads
// (m_CurrentPacket, m_SliceIndex) are written by the pass at DISPATCH -
// SyncClockTrim re-bases the anchor at every trim change, ScheduleNextPass
// adds stall debt, PassOnce advances the pair - and read by
// GetPresentationPosition at PASSIVE, on whatever thread Windows asks
// from. They were plain fields. A reader between two of the re-base's
// stores computed the position from a new base and an old time, or the
// reverse, and reported a step of up to the whole segment since the last
// re-base, which the audio engine treats as the truth and re-syncs to.
//
// Every write to those fields and every read that combines them now
// happens under m_PositionLock. The regions are a few dozen instructions;
// no region calls out, and none nests: RebaseAnchor calls the Locked
// variant, and ScheduleNextPass takes the lock only around its own add.
//
_Use_decl_annotations_
VOID
CStreamEngine::UpdatePosition()
{
    KIRQL irql;

    KeAcquireSpinLock(&m_PositionLock, &irql);
    UpdatePositionLocked();
    KeReleaseSpinLock(&m_PositionLock, irql);
}

//
// Bring the position up to date with the anchor as it stands, then move
// the anchor to that position at this instant and clear the stall debt.
// The one writer of the anchor: Run (Pause -> Run, no pass running) and
// SyncClockTrim (a trim change, from the pass). Non-paged, because the
// lock raises to DISPATCH and Run is pageable code.
//
_Use_decl_annotations_
VOID
CStreamEngine::RebaseAnchor()
{
    KIRQL irql;

    KeAcquireSpinLock(&m_PositionLock, &irql);
    UpdatePositionLocked();           // a no-op unless running, by design
    m_StartPosition = m_Position;
    m_StartTime     = KSCONVERT_PERFORMANCE_TIME(
                          m_PerformanceCounterFrequency.QuadPart,
                          KeQueryPerformanceCounter(NULL));
    m_GlitchAdjust  = 0;
    KeReleaseSpinLock(&m_PositionLock, irql);
}

_Use_decl_annotations_
VOID
CStreamEngine::UpdatePositionLocked()
{
    ULONGLONG currentTime;
    ULONG bytesPerSecond;
    ULONGLONG elapsed;

    if (m_CurrentState != AcxStreamStateRun)
    {
        return;
    }
    bytesPerSecond = GetBytesPerSecond();
    currentTime = KSCONVERT_PERFORMANCE_TIME(m_PerformanceCounterFrequency.QuadPart, KeQueryPerformanceCounter(NULL));

    //
    // m_GlitchAdjust is TIME (hns) the stream stood still, so it comes off
    // the elapsed time before that is converted to bytes - the sample's
    // (currentTime - m_StartTime - m_GlitchAdjust) with the trim applied
    // to the result. It used to be subtracted from the byte position
    // directly, hns from bytes: a 100 ms stall is 1,000,000 hns but only
    // 19,200 bytes at 48k/16-bit stereo, so every re-base knocked the
    // position register back by almost a megabyte, modulo the buffer.
    //
    // The debt can never exceed the elapsed time it was accrued in, but
    // clamp anyway: an unsigned underflow here is a position 2^64 bytes on.
    //
    elapsed = currentTime - m_StartTime;
    if (m_GlitchAdjust < elapsed)
    {
        elapsed -= m_GlitchAdjust;
    }
    else
    {
        elapsed = 0;
    }

    ULONGLONG timeBased = m_StartPosition
                        + MulDivU64(TrimmedElapsed(elapsed), bytesPerSecond, HNS_PER_SEC);

    //
    // NEVER CLAIM MORE THAN WE HAVE ACTUALLY TAKEN.
    //
    // This register is what the OS overwrites behind: it refills the
    // buffer up to the position we report as consumed. The figure above
    // is pure elapsed TIME, and our consumption is driven by the pass
    // timer - two different clocks. While passes are on time they agree,
    // but under load a pass runs late, the byte was never handed to the
    // agent, and the position register says it was anyway. The OS then
    // rewrites a region we have not read, and with a single packet
    // buffer (pkts=1, 2560 frames) the next slice we take carries two
    // generations exactly one packet apart. That is the crackle.
    //
    // Measured 2026-09-08: the driver's own check saw its SOURCE already
    // torn, up to 581 tears a second, only ever while the machine was
    // busy. Delaying the reads instead widened this same gap and doubled
    // the tears (20% of seconds to 39%), which is the direction this
    // explanation predicts.
    //
    // So clamp. On time the two agree and nothing changes; late, we tell
    // the truth and the OS keeps its hands off what we have not read.
    //
    const ULONGLONG consumed =
          (ULONGLONG)(ULONG)InterlockedCompareExchange((LONG*)&m_CurrentPacket, -1, -1)
              * m_PacketSize
        + (ULONGLONG)m_SliceIndex * m_SliceBytes;

    m_Position = (timeBased < consumed) ? timeBased : consumed;
}

_Use_decl_annotations_
ULONG
CStreamEngine::GetBytesPerSecond()
{
    ULONG bytesPerSecond;

    bytesPerSecond = AcxDataFormatGetAverageBytesPerSec(m_StreamFormat);

    return bytesPerSecond;
}

_Use_decl_annotations_
PBYTE
CStreamEngine::CurrentPacketBuffer()
{
    ULONG currentPacket;
    ULONG packetIndex;
    PBYTE packetBuffer;

    currentPacket = (ULONG)InterlockedCompareExchange((LONG*)&m_CurrentPacket, -1, -1);

    packetIndex = currentPacket % m_PacketsCount;
    packetBuffer = (PBYTE)m_Packets[packetIndex];

    // Packet 0 starts at an offset if the size isn't a multiple of page_size
    if (packetIndex == 0)
    {
        packetBuffer += m_FirstPacketOffset;
    }

    return packetBuffer;
}

_Use_decl_annotations_
PAGED_CODE_SEG
NTSTATUS
CStreamEngine::GetCurrentPacket(
    _Out_   PULONG          CurrentPacket
)
{
    ULONG currentPacket;
    PAGED_CODE();

    currentPacket = (ULONG)InterlockedCompareExchange((LONG*)&m_CurrentPacket, -1, -1);

    *CurrentPacket = currentPacket;

    return STATUS_SUCCESS;
}

//
// Render
//

_Use_decl_annotations_
PAGED_CODE_SEG
CRenderStreamEngine::CRenderStreamEngine(
    _In_    ACXSTREAM           Stream,
    _In_    ACXDATAFORMAT       StreamFormat,
    _In_    PBRIDGE_INSTANCE    Bridge
)
    : CStreamEngine(Stream, StreamFormat, Bridge, FALSE)
{
    PAGED_CODE();
}

_Use_decl_annotations_
PAGED_CODE_SEG
CRenderStreamEngine::~CRenderStreamEngine()
{
    PAGED_CODE();
}

_Use_decl_annotations_
PAGED_CODE_SEG
NTSTATUS
CRenderStreamEngine::SetRenderPacket(
    _In_    ULONG           Packet,
    _In_    ULONG           Flags,
    _In_    ULONG           EosPacketLength
)
{
    NTSTATUS status = STATUS_SUCCESS;
    ULONG currentPacket;

    UNREFERENCED_PARAMETER(Flags);
    UNREFERENCED_PARAMETER(EosPacketLength);

    PAGED_CODE();

    currentPacket = (ULONG)InterlockedCompareExchange((LONG*)&m_CurrentPacket, -1, -1);

    // MEASURED 2026-09-08: this callback never fires in this streaming
    // mode - zero calls across a whole stream, logged and counted. So
    // there is no "packet N is filled" signal to gate the pass on, which
    // is why the reader has to be kept honest from our side instead (see
    // the clamp in UpdatePosition).
    if (Packet <= currentPacket)
    {
        status = STATUS_DATA_LATE_ERROR;
    }
    else if (Packet > currentPacket + 1)
    {
        status = STATUS_DATA_OVERRUN;
    }

    return status;
}

_Use_decl_annotations_
VOID
CRenderStreamEngine::ProcessSlice(
    ULONG Offset,
    ULONG Bytes
)
{
    //
    // The slice of the packet whose playback time has just elapsed goes
    // to the agent.
    //
    PBYTE src = CurrentPacketBuffer() + Offset;

    // NOTE (2026-09-08): a guard here that refused to play a packet the
    // OS had not announced via EvtAcxStreamSetRenderPacket silenced the
    // stream completely - that callback is not used in this streaming
    // mode, so the mark it kept never advanced. Reverted. The
    // generation splice it was meant to close is real (see the header),
    // but the OS's write frontier has to be learned some other way.

#if DBG
    // TEMPORARY: is this slice already torn BEFORE we copy it?
    //
    // The test signal is a sawtooth, so consecutive samples differ by a
    // small constant and a splice is a large step. Count steps far above
    // the local one, and report once a second - never per slice, which
    // would itself perturb what it measures.
    {
        const LONG* s = (const LONG*)src;
        const ULONG n = Bytes / sizeof(LONG) / 2;      // stereo frames
        ULONG tears = 0;
        if (n > 2)
        {
            // Median-free scale: a sawtooth's own wrap is the only step
            // that may be huge, so compare against a generous bound and
            // ignore one wrap per slice.
            LONG prev = s[0];
            ULONG big = 0;
            for (ULONG k = 1; k < n; k++)
            {
                const LONG v = s[k * 2];
                LONGLONG d = (LONGLONG)v - (LONGLONG)prev;
                if (d < 0) d = -d;
                if (d > 200000000LL) big++;            // ~0.09 FS in one sample
                prev = v;
            }
            if (big > 1) tears = big - 1;              // allow the wrap
        }
        m_DbgTears += tears;
        m_DbgSlices++;

        const ULONGLONG nowQpc =
            (ULONGLONG)KeQueryPerformanceCounter(NULL).QuadPart;
        const ULONGLONG hz = (ULONGLONG)m_PerformanceCounterFrequency.QuadPart;
        if (hz && (nowQpc - m_DbgLastLogQpc) > hz)
        {
            DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                     "[emusbk_bridge] render slices=%u tears=%u "
                     "pkt=%u slice=%u slices/pkt=%u pkts=%u toffs=%u\n",
                     m_DbgSlices, m_DbgTears, m_PacketSize, m_SliceBytes,
                     m_SlicesPerPacket, m_PacketsCount, m_DbgTimingOffsetHns);
            m_DbgLastLogQpc = nowQpc;
            m_DbgTears = 0;
            m_DbgSlices = 0;
        }
    }
#endif

    BridgeRenderPacket(m_Bridge, src, Bytes);
}

//
// Capture
//

_Use_decl_annotations_
PAGED_CODE_SEG
CCaptureStreamEngine::CCaptureStreamEngine(
    _In_    ACXSTREAM           Stream,
    _In_    ACXDATAFORMAT       StreamFormat,
    _In_    PBRIDGE_INSTANCE    Bridge
)
    : CStreamEngine(Stream, StreamFormat, Bridge, TRUE)
{
    PAGED_CODE();
}

_Use_decl_annotations_
PAGED_CODE_SEG
CCaptureStreamEngine::~CCaptureStreamEngine()
{
    PAGED_CODE();
}

_Use_decl_annotations_
PAGED_CODE_SEG
NTSTATUS
CCaptureStreamEngine::GetCapturePacket(
    _Out_   ULONG* LastCapturePacket,
    _Out_   ULONGLONG* QPCPacketStart,
    _Out_   BOOLEAN* MoreData
)
{
    NTSTATUS status = STATUS_SUCCESS;
    ULONG currentPacket;
    LONGLONG qpcPacketStart;

    PAGED_CODE();

    currentPacket = (ULONG)InterlockedCompareExchange((LONG*)&m_CurrentPacket, -1, -1);
    qpcPacketStart = InterlockedCompareExchange64(&m_LastPacketStart.QuadPart, -1, -1);

    *LastCapturePacket = currentPacket - 1;
    *QPCPacketStart = (ULONGLONG)qpcPacketStart;
    *MoreData = FALSE;

    return status;
}

_Use_decl_annotations_
VOID
CCaptureStreamEngine::ProcessSlice(
    ULONG Offset,
    ULONG Bytes
)
{
    //
    // The slice Windows is about to read comes from the agent; silence
    // when the agent has nothing pended. The clock is authoritative -
    // audio is never stretched to cover a late packet.
    //
    BridgeCapturePacket(m_Bridge, CurrentPacketBuffer() + Offset, Bytes);
}

//
// Streamengine callbacks
//

VOID
EvtStreamDestroy(
    _In_ WDFOBJECT Object
)
{
    PSTREAMENGINE_CONTEXT ctx;
    CStreamEngine* streamEngine = NULL;

    ctx = GetStreamEngineContext((ACXSTREAM)Object);

    streamEngine = (CStreamEngine*)ctx->StreamEngine;
    ctx->StreamEngine = NULL;
    delete streamEngine;
}

PAGED_CODE_SEG
NTSTATUS
EvtStreamGetHwLatency(
    _In_ ACXSTREAM Stream,
    _Out_ ULONG* FifoSize,
    _Out_ ULONG* Delay
)
{
    PSTREAMENGINE_CONTEXT ctx;
    CStreamEngine* streamEngine = NULL;

    PAGED_CODE();

    ctx = GetStreamEngineContext(Stream);

    streamEngine = (CStreamEngine*)ctx->StreamEngine;

    return streamEngine->GetHWLatency(FifoSize, Delay);
}

PAGED_CODE_SEG
NTSTATUS
EvtStreamAllocateRtPackets(
    _In_ ACXSTREAM        Stream,
    _In_ ULONG            PacketCount,
    _In_ ULONG            PacketSize,
    _Out_ PACX_RTPACKET* Packets
)
{
    PSTREAMENGINE_CONTEXT ctx;
    CStreamEngine* streamEngine = NULL;

    PAGED_CODE();

    ctx = GetStreamEngineContext(Stream);

    streamEngine = (CStreamEngine*)ctx->StreamEngine;

    return streamEngine->AllocateRtPackets(PacketCount, PacketSize, Packets);
}

PAGED_CODE_SEG
VOID
EvtStreamFreeRtPackets(
    _In_ ACXSTREAM     Stream,
    _In_ PACX_RTPACKET Packets,
    _In_ ULONG         PacketCount
)
{
    PSTREAMENGINE_CONTEXT ctx;
    CStreamEngine* streamEngine = NULL;

    PAGED_CODE();

    ctx = GetStreamEngineContext(Stream);

    streamEngine = (CStreamEngine*)ctx->StreamEngine;

    return streamEngine->FreeRtPackets(Packets, PacketCount);
}

PAGED_CODE_SEG
NTSTATUS
EvtStreamPrepareHardware(
    _In_ ACXSTREAM Stream
)
{
    PSTREAMENGINE_CONTEXT ctx;
    CStreamEngine* streamEngine = NULL;

    PAGED_CODE();

    ctx = GetStreamEngineContext(Stream);

    streamEngine = (CStreamEngine*)ctx->StreamEngine;

    return streamEngine->PrepareHardware();
}

PAGED_CODE_SEG
NTSTATUS
EvtStreamReleaseHardware(
    _In_ ACXSTREAM Stream
)
{
    PSTREAMENGINE_CONTEXT ctx;
    CStreamEngine* streamEngine = NULL;

    PAGED_CODE();

    ctx = GetStreamEngineContext(Stream);

    streamEngine = (CStreamEngine*)ctx->StreamEngine;

    return streamEngine->ReleaseHardware();
}

PAGED_CODE_SEG
NTSTATUS
EvtStreamRun(
    _In_ ACXSTREAM Stream
)
{
    PSTREAMENGINE_CONTEXT ctx;
    CStreamEngine* streamEngine = NULL;

    PAGED_CODE();

    ctx = GetStreamEngineContext(Stream);

    streamEngine = (CStreamEngine*)ctx->StreamEngine;

    return streamEngine->Run();
}


PAGED_CODE_SEG
NTSTATUS
EvtStreamPause(
    _In_ ACXSTREAM Stream
)
{
    PSTREAMENGINE_CONTEXT ctx;
    CStreamEngine* streamEngine = NULL;

    PAGED_CODE();

    ctx = GetStreamEngineContext(Stream);

    streamEngine = (CStreamEngine*)ctx->StreamEngine;

    return streamEngine->Pause();
}

PAGED_CODE_SEG
NTSTATUS
EvtStreamGetCurrentPacket(
    _In_ ACXSTREAM          Stream,
    _Out_ PULONG            CurrentPacket
)
{
    PSTREAMENGINE_CONTEXT ctx;
    CStreamEngine* streamEngine = NULL;

    PAGED_CODE();

    ctx = GetStreamEngineContext(Stream);

    streamEngine = static_cast<CStreamEngine*>(ctx->StreamEngine);

    return streamEngine->GetCurrentPacket(CurrentPacket);
}

PAGED_CODE_SEG
NTSTATUS
EvtStreamGetPresentationPosition(
    _In_ ACXSTREAM          Stream,
    _Out_ PULONGLONG        PositionInBlocks,
    _Out_ PULONGLONG        QPCPosition
)
{
    PSTREAMENGINE_CONTEXT ctx;
    CStreamEngine* streamEngine = NULL;

    PAGED_CODE();

    ctx = GetStreamEngineContext(Stream);

    streamEngine = static_cast<CStreamEngine*>(ctx->StreamEngine);

    return streamEngine->GetPresentationPosition(PositionInBlocks, QPCPosition);
}
