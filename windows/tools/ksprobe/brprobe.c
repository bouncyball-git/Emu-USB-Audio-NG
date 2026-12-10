// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// brprobe.c — open a named render endpoint and run a stream on it.
//
// Verifies the bridge driver end to end from the Windows side: does the
// endpoint open, does the engine accept a format, does the stream RUN,
// and — the part that matters — does the position keep advancing?
//
// A virtual audio driver that opens but whose clock never moves is the
// classic failure: the application hangs on its buffer event and the
// endpoint looks fine in Sound Settings. So this reports padding over
// time rather than just "it opened".

#include <initguid.h>
#include <windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <functiondiscoverykeys_devpkey.h>
#include <stdio.h>
#include <stdlib.h>

// uuid.lib does not carry the WASAPI GUIDs; same trap the panel's bridge
// agent hit. Define them here, after initguid.h.
DEFINE_GUID(CLSID_MMDeviceEnumerator, 0xBCDE0395, 0xE52F, 0x467C,
            0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E);
DEFINE_GUID(IID_IMMDeviceEnumerator, 0xA95664D2, 0x9614, 0x4F35,
            0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6);
DEFINE_GUID(IID_IAudioClient, 0x1CB9AD4C, 0xDBFA, 0x4C32,
            0xB1, 0x78, 0xC2, 0xF5, 0x68, 0xA7, 0x03, 0xB2);
DEFINE_GUID(IID_IAudioRenderClient, 0xF294ACFC, 0x3146, 0x4483,
            0xA7, 0xBF, 0xAD, 0xDC, 0xA7, 0xC2, 0x60, 0xE2);

static int fail(const char* what, HRESULT hr) {
    printf("FAIL %s hr=0x%08lX\n", what, (unsigned long)hr);
    return 1;
}

int main(int argc, char** argv) {
    //   brprobe.exe [name-substring] [seconds]     default "Emusbk", 2 s
    // A long run is the render-side soak for the bridge driver under
    // Driver Verifier; the padding is printed once a second past 5 s.
    const char* want = (argc > 1) ? argv[1] : "Emusbk";
    const int   secs = (argc > 2) ? atoi(argv[2]) : 2;
    HRESULT hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (FAILED(hr)) return fail("CoInitializeEx", hr);

    IMMDeviceEnumerator* denum = NULL;
    hr = CoCreateInstance(&CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL,
                          &IID_IMMDeviceEnumerator, (void**)&denum);
    if (FAILED(hr)) return fail("CoCreateInstance", hr);

    IMMDeviceCollection* coll = NULL;
    hr = denum->lpVtbl->EnumAudioEndpoints(denum, eRender, DEVICE_STATE_ACTIVE,
                                           &coll);
    if (FAILED(hr)) return fail("EnumAudioEndpoints", hr);

    UINT count = 0;
    coll->lpVtbl->GetCount(coll, &count);

    IMMDevice* dev = NULL;
    for (UINT i = 0; i < count && !dev; i++) {
        IMMDevice* d = NULL;
        if (FAILED(coll->lpVtbl->Item(coll, i, &d))) continue;
        IPropertyStore* props = NULL;
        if (SUCCEEDED(d->lpVtbl->OpenPropertyStore(d, STGM_READ, &props))) {
            PROPVARIANT pv; PropVariantInit(&pv);
            if (SUCCEEDED(props->lpVtbl->GetValue(props,
                    &PKEY_Device_FriendlyName, &pv)) && pv.vt == VT_LPWSTR) {
                char name[256];
                WideCharToMultiByte(CP_ACP, 0, pv.pwszVal, -1, name,
                                    sizeof(name), NULL, NULL);
                if (strstr(name, want)) {
                    printf("endpoint: %s\n", name);
                    dev = d; d = NULL;
                }
            }
            PropVariantClear(&pv);
            props->lpVtbl->Release(props);
        }
        if (d) d->lpVtbl->Release(d);
    }
    if (!dev) { printf("FAIL no active render endpoint matching \"%s\"\n", want); return 1; }

    IAudioClient* ac = NULL;
    hr = dev->lpVtbl->Activate(dev, &IID_IAudioClient, CLSCTX_ALL, NULL,
                               (void**)&ac);
    if (FAILED(hr)) return fail("Activate", hr);

    WAVEFORMATEX* wf = NULL;
    hr = ac->lpVtbl->GetMixFormat(ac, &wf);
    if (FAILED(hr)) return fail("GetMixFormat", hr);
    printf("mix format: %u Hz, %u ch, %u bits\n",
           wf->nSamplesPerSec, wf->nChannels, wf->wBitsPerSample);

    hr = ac->lpVtbl->Initialize(ac, AUDCLNT_SHAREMODE_SHARED, 0,
                                2000000, 0, wf, NULL);
    if (FAILED(hr)) return fail("Initialize", hr);

    UINT32 frames = 0;
    hr = ac->lpVtbl->GetBufferSize(ac, &frames);
    if (FAILED(hr)) return fail("GetBufferSize", hr);
    printf("buffer: %u frames\n", frames);

    IAudioRenderClient* rc = NULL;
    hr = ac->lpVtbl->GetService(ac, &IID_IAudioRenderClient, (void**)&rc);
    if (FAILED(hr)) return fail("GetService", hr);

    // Prime with silence, then start.
    BYTE* data = NULL;
    hr = rc->lpVtbl->GetBuffer(rc, frames, &data);
    if (FAILED(hr)) return fail("GetBuffer(prime)", hr);
    rc->lpVtbl->ReleaseBuffer(rc, frames, AUDCLNT_BUFFERFLAGS_SILENT);

    hr = ac->lpVtbl->Start(ac);
    if (FAILED(hr)) return fail("Start", hr);
    printf("started; watching the clock...\n");

    // THE ACTUAL TEST: does padding fall as the driver consumes packets?
    // A frozen clock shows up here as a padding value that never moves.
    UINT32 prev = 0xFFFFFFFF;
    int moved = 0;
    for (int i = 0; i < secs * 10; i++) {
        Sleep(100);
        UINT32 pad = 0;
        if (FAILED(ac->lpVtbl->GetCurrentPadding(ac, &pad))) break;
        if (prev != 0xFFFFFFFF && pad != prev) moved++;
        if (secs <= 5 || (i + 1) % 10 == 0)
            printf("  t=%6d ms  padding=%6u frames\n", (i + 1) * 100, pad);
        prev = pad;

        // Keep it fed so padding reflects the driver, not starvation.
        UINT32 avail = frames - pad;
        if (avail > 0 && SUCCEEDED(rc->lpVtbl->GetBuffer(rc, avail, &data))) {
            rc->lpVtbl->ReleaseBuffer(rc, avail, AUDCLNT_BUFFERFLAGS_SILENT);
        }
    }

    ac->lpVtbl->Stop(ac);
    printf(moved > 0 ? "\nPASS: stream ran and the clock advanced (%d changes)\n"
                     : "\nFAIL: padding never changed - the clock is frozen\n",
           moved);

    rc->lpVtbl->Release(rc);
    ac->lpVtbl->Release(ac);
    dev->lpVtbl->Release(dev);
    coll->lpVtbl->Release(coll);
    denum->lpVtbl->Release(denum);
    CoTaskMemFree(wf);
    CoUninitialize();
    return moved > 0 ? 0 : 1;
}
