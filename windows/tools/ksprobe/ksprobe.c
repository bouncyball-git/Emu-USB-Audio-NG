// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// ksprobe.c — what does Windows actually SEE on a KS audio filter?
//
// The audio endpoint builder decides whether an endpoint gets a device
// format by opening the KS filter and asking it for its pins and their
// data ranges. If that enumeration comes back empty or fails, the
// endpoint exists in MMDevices with a name and nothing else — which is
// exactly the symptom we have.
//
// So this bypasses all of it and asks the filter directly: how many pins,
// what dataflow/communication, and how many data ranges each advertises.
// Run it against our bridge and against the working sample and the
// difference should be visible rather than inferred.

#include <initguid.h>
#include <windows.h>
#include <setupapi.h>
#include <ks.h>
#include <ksmedia.h>
#include <stdio.h>

// ks.h declares these extern; nothing links them in a plain user-mode
// build, so define them here (same trap as the WASAPI GUIDs).
DEFINE_GUID(KSPROPSETID_Pin, 0x8C134960, 0x51AD, 0x11CF,
            0x87, 0x8A, 0x94, 0xF8, 0x01, 0xC1, 0x00, 0x00);
DEFINE_GUID(KSPROPSETID_AudioSignalProcessing_, 0x4f67b528, 0x30c9, 0x40de,
            0xb2, 0xfb, 0x85, 0x9d, 0xdd, 0x1f, 0x34, 0x70);
DEFINE_GUID(KSPROPSETID_Topology_, 0x720d4ac0, 0x7533, 0x11d0,
            0xa5, 0xd6, 0x28, 0xdb, 0x04, 0xc1, 0x00, 0x00);
DEFINE_GUID(BR_KSCATEGORY_AUDIO, 0x6994ad04, 0x93ef, 0x11d0,
            0xa3, 0xcc, 0x00, 0xa0, 0xc9, 0x22, 0x31, 0x96);

static BOOL KsProp(HANDLE h, const GUID* set, ULONG id, ULONG flags,
                   void* in, ULONG inLen, void* out, ULONG outLen,
                   ULONG* ret) {
    KSPROPERTY p;
    ZeroMemory(&p, sizeof(p));
    p.Set = *set;
    p.Id = id;
    p.Flags = flags;

    // Pin properties need a KSP_PIN header, so the caller passes it in.
    void*  req    = in ? in : &p;
    ULONG  reqLen = in ? inLen : sizeof(p);

    return DeviceIoControl(h, IOCTL_KS_PROPERTY, req, reqLen,
                           out, outLen, ret, NULL);
}

// Try to INSTANTIATE a pin, the way the audio engine would. If Windows
// cannot open a stream on the filter, no endpoint can be built from it -
// and that failure is invisible to the property queries above.
static void TryPin(HANDLE hFilter, ULONG pinId, ULONG rate, ULONG bits) {
    struct {
        KSPIN_CONNECT                     c;
        KSDATAFORMAT_WAVEFORMATEXTENSIBLE f;
    } cn;
    ZeroMemory(&cn, sizeof(cn));

    cn.c.Interface.Set = KSINTERFACESETID_Standard;
    cn.c.Interface.Id  = KSINTERFACE_STANDARD_STREAMING;
    cn.c.Medium.Set    = KSMEDIUMSETID_Standard;
    cn.c.Medium.Id     = KSMEDIUM_TYPE_ANYINSTANCE;
    cn.c.PinId         = pinId;
    cn.c.Priority.PriorityClass    = KSPRIORITY_NORMAL;
    cn.c.Priority.PrioritySubClass = 1;

    cn.f.DataFormat.FormatSize  = sizeof(KSDATAFORMAT_WAVEFORMATEXTENSIBLE);
    cn.f.DataFormat.MajorFormat = KSDATAFORMAT_TYPE_AUDIO;
    cn.f.DataFormat.SubFormat   = KSDATAFORMAT_SUBTYPE_PCM;
    cn.f.DataFormat.Specifier   = KSDATAFORMAT_SPECIFIER_WAVEFORMATEX;

    cn.f.WaveFormatExt.Format.wFormatTag      = WAVE_FORMAT_EXTENSIBLE;
    cn.f.WaveFormatExt.Format.nChannels       = 2;
    cn.f.WaveFormatExt.Format.nSamplesPerSec  = rate;
    cn.f.WaveFormatExt.Format.wBitsPerSample  = (WORD)bits;
    cn.f.WaveFormatExt.Format.nBlockAlign     = (WORD)(2 * bits / 8);
    cn.f.WaveFormatExt.Format.nAvgBytesPerSec = rate * 2 * bits / 8;
    cn.f.WaveFormatExt.Format.cbSize =
        sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
    cn.f.WaveFormatExt.Samples.wValidBitsPerSample = (WORD)bits;
    cn.f.WaveFormatExt.dwChannelMask = KSAUDIO_SPEAKER_STEREO;
    cn.f.WaveFormatExt.SubFormat     = KSDATAFORMAT_SUBTYPE_PCM;

    HANDLE hPin = INVALID_HANDLE_VALUE;
    DWORD  err  = KsCreatePin(hFilter, &cn.c, GENERIC_READ | GENERIC_WRITE, &hPin);
    if (err == 0 && hPin != INVALID_HANDLE_VALUE) {
        wprintf(L"    pin %lu instantiate @%lu/%lubit: OK\n", pinId, rate, bits);
        CloseHandle(hPin);
    } else {
        wprintf(L"    pin %lu instantiate @%lu/%lubit: FAILED err=%lu\n",
                pinId, rate, bits, err);
    }
}

static void Probe(const wchar_t* path) {
    wprintf(L"\n=== %s\n", path);

    HANDLE h = CreateFileW(path, GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        wprintf(L"  OPEN FAILED err=%lu\n", GetLastError());
        return;
    }

    ULONG pinCount = 0, ret = 0;
    KSP_PIN kp;
    ZeroMemory(&kp, sizeof(kp));
    kp.Property.Set   = KSPROPSETID_Pin;
    kp.Property.Id    = KSPROPERTY_PIN_CTYPES;
    kp.Property.Flags = KSPROPERTY_TYPE_GET;

    if (!DeviceIoControl(h, IOCTL_KS_PROPERTY, &kp, sizeof(kp.Property),
                         &pinCount, sizeof(pinCount), &ret, NULL)) {
        wprintf(L"  PIN_CTYPES failed err=%lu\n", GetLastError());
        CloseHandle(h);
        return;
    }
    wprintf(L"  pins: %lu\n", pinCount);

    // The endpoint builder needs the NODE GRAPH, not just pins: nodes
    // (DAC, volume, mute) and the connections between them. A filter with
    // pins but no topology is not a complete audio device.
    {
        struct { ULONG id; const wchar_t* nm; } t[] = {
            { 1, L"nodes" }, { 2, L"connections" }, { 0, L"categories" },
        };
        for (int q = 0; q < 3; q++) {
            KSPROPERTY tp;
            ZeroMemory(&tp, sizeof(tp));
            tp.Set   = KSPROPSETID_Topology_;
            tp.Id    = t[q].id;
            tp.Flags = KSPROPERTY_TYPE_GET;
            ULONG need2 = 0;
            DeviceIoControl(h, IOCTL_KS_PROPERTY, &tp, sizeof(tp), NULL, 0,
                            &need2, NULL);
            ULONG cnt = 0;
            if (need2 >= sizeof(KSMULTIPLE_ITEM)) {
                BYTE* bb = (BYTE*)malloc(need2);
                if (bb && DeviceIoControl(h, IOCTL_KS_PROPERTY, &tp, sizeof(tp),
                                          bb, need2, &ret, NULL))
                    cnt = ((KSMULTIPLE_ITEM*)bb)->Count;
                free(bb);
            }
            wprintf(L"  topology %s: %lu (bytes=%lu)\n", t[q].nm, cnt, need2);
        }
    }

    for (ULONG i = 0; i < pinCount; i++) {
        ZeroMemory(&kp, sizeof(kp));
        kp.Property.Set   = KSPROPSETID_Pin;
        kp.Property.Flags = KSPROPERTY_TYPE_GET;
        kp.PinId          = i;

        KSPIN_DATAFLOW flow = (KSPIN_DATAFLOW)0;
        kp.Property.Id = KSPROPERTY_PIN_DATAFLOW;
        BOOL okFlow = DeviceIoControl(h, IOCTL_KS_PROPERTY, &kp, sizeof(kp),
                                      &flow, sizeof(flow), &ret, NULL);

        KSPIN_COMMUNICATION comm = (KSPIN_COMMUNICATION)0;
        kp.Property.Id = KSPROPERTY_PIN_COMMUNICATION;
        BOOL okComm = DeviceIoControl(h, IOCTL_KS_PROPERTY, &kp, sizeof(kp),
                                      &comm, sizeof(comm), &ret, NULL);

        // SIGNAL PROCESSING MODES - what the endpoint builder asks for
        // in GetConnectorProcessingModeDataFormatsFromDriver. A pin that
        // reports no modes yields no per-mode formats, and therefore no
        // device format, however good its data ranges look.
        {
            KSP_PIN mp;
            ZeroMemory(&mp, sizeof(mp));
            mp.Property.Set   = KSPROPSETID_AudioSignalProcessing_;
            mp.Property.Id    = 0;   // KSPROPERTY_AUDIOSIGNALPROCESSING_MODES
            mp.Property.Flags = KSPROPERTY_TYPE_GET;
            mp.PinId          = i;
            ULONG mneed = 0;
            DeviceIoControl(h, IOCTL_KS_PROPERTY, &mp, sizeof(mp), NULL, 0,
                            &mneed, NULL);
            DWORD merr = GetLastError();
            ULONG mcnt = 0;
            if (mneed >= sizeof(KSMULTIPLE_ITEM)) {
                BYTE* mb = (BYTE*)malloc(mneed);
                if (mb && DeviceIoControl(h, IOCTL_KS_PROPERTY, &mp, sizeof(mp),
                                          mb, mneed, &ret, NULL))
                    mcnt = ((KSMULTIPLE_ITEM*)mb)->Count;
                free(mb);
            }
            wprintf(L"    pin %lu: signal-processing modes=%lu (bytes=%lu, err=%lu)\n",
                    i, mcnt, mneed, (mneed == 0) ? merr : 0);
        }

        // Data ranges: ask for the size first.
        kp.Property.Id = KSPROPERTY_PIN_DATARANGES;
        ULONG needed = 0;
        DeviceIoControl(h, IOCTL_KS_PROPERTY, &kp, sizeof(kp), NULL, 0,
                        &needed, NULL);
        DWORD rangeErr = GetLastError();

        ULONG rangeCount = 0;
        if (needed >= sizeof(KSMULTIPLE_ITEM)) {
            BYTE* buf = (BYTE*)malloc(needed);
            if (buf && DeviceIoControl(h, IOCTL_KS_PROPERTY, &kp, sizeof(kp),
                                       buf, needed, &ret, NULL)) {
                KSMULTIPLE_ITEM* mi = (KSMULTIPLE_ITEM*)buf;
                rangeCount = mi->Count;
                // Walk the ranges and print the audio parameters. This is
                // what the endpoint builder reads to decide a format.
                // Bounded by the bytes that came back, not the driver's
                // Count and sizes: this probes ANY audio driver's filter.
                BYTE* p2 = buf + sizeof(KSMULTIPLE_ITEM);
                BYTE* end = buf + (ret < needed ? ret : needed);
                for (ULONG r = 0; r < mi->Count; r++) {
                    KSDATARANGE_AUDIO* a = (KSDATARANGE_AUDIO*)p2;
                    if (p2 + sizeof(KSDATARANGE) > end ||
                        a->DataRange.FormatSize < sizeof(KSDATARANGE) ||
                        a->DataRange.FormatSize > (ULONG)(end - p2)) break;
                    if (a->DataRange.FormatSize < sizeof(KSDATARANGE_AUDIO)) {
                        wprintf(L"        range %lu: size=%lu (not an audio range)\n",
                                r, a->DataRange.FormatSize);
                        p2 += ((a->DataRange.FormatSize + 7) & ~7u);
                        continue;
                    }
                    wprintf(L"        range %lu: size=%lu ch=%lu bits=%lu-%lu "
                            L"rate=%lu-%lu\n",
                            r, a->DataRange.FormatSize, a->MaximumChannels,
                            a->MinimumBitsPerSample, a->MaximumBitsPerSample,
                            a->MinimumSampleFrequency, a->MaximumSampleFrequency);
                    p2 += ((a->DataRange.FormatSize + 7) & ~7u);
                }
            }
            free(buf);
        }

        wprintf(L"    pin %lu: dataflow=%s comm=%s ranges=%lu (bytes=%lu%s)\n",
                i,
                okFlow ? (flow == KSPIN_DATAFLOW_IN ? L"IN " : L"OUT") : L"?  ",
                okComm ? (comm == KSPIN_COMMUNICATION_SINK   ? L"SINK  " :
                          comm == KSPIN_COMMUNICATION_SOURCE ? L"SOURCE" :
                          comm == KSPIN_COMMUNICATION_NONE   ? L"NONE  " : L"other ")
                       : L"?     ",
                rangeCount, needed,
                (needed == 0 && rangeErr) ? L", query failed" : L"");
    }
    TryPin(h, 0, 48000, 32);
    TryPin(h, 0, 48000, 16);
    CloseHandle(h);
}

// KSCATEGORY_TOPOLOGY - the other half of an audio device's public face.
DEFINE_GUID(BR_KSCATEGORY_TOPOLOGY, 0xdda54a40, 0x1e4c, 0x11d1,
            0xa0, 0x50, 0x40, 0x57, 0x05, 0xc1, 0x00, 0x00);

int wmain(int argc, wchar_t** argv) {
    const wchar_t* filter = (argc > 1) ? argv[1] : NULL;
    const GUID* cat = (argc > 2 && argv[2][0] == L't') ? &BR_KSCATEGORY_TOPOLOGY
                                                       : &BR_KSCATEGORY_AUDIO;

    HDEVINFO di = SetupDiGetClassDevsW(cat, NULL, NULL,
                                       DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (di == INVALID_HANDLE_VALUE) {
        wprintf(L"SetupDiGetClassDevs failed %lu\n", GetLastError());
        return 1;
    }

    SP_DEVICE_INTERFACE_DATA ifd;
    ifd.cbSize = sizeof(ifd);
    for (DWORD i = 0; SetupDiEnumDeviceInterfaces(di, NULL, cat, i, &ifd); i++) {
        DWORD need = 0;
        SetupDiGetDeviceInterfaceDetailW(di, &ifd, NULL, 0, &need, NULL);
        SP_DEVICE_INTERFACE_DETAIL_DATA_W* d =
            (SP_DEVICE_INTERFACE_DETAIL_DATA_W*)malloc(need);
        if (!d) continue;
        d->cbSize = sizeof(*d);
        if (SetupDiGetDeviceInterfaceDetailW(di, &ifd, d, need, NULL, NULL)) {
            if (!filter || wcsstr(d->DevicePath, filter)) Probe(d->DevicePath);
        }
        free(d);
    }
    SetupDiDestroyDeviceInfoList(di);
    return 0;
}
