// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// cprobe.c - open a CAPTURE endpoint by friendly-name substring through
// WASAPI (shared mode), report the mix format, initialize, start, and
// count frames arriving for two seconds. The capture-side twin of
// brprobe.c: brprobe proves Windows can play INTO an endpoint, this
// proves it can record FROM one.
//
//   cprobe.exe [name-substring]      default "Emusbk"
//
// Exit 0 on PASS (frames arrived), 1 otherwise.

#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <functiondiscoverykeys_devpkey.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const CLSID my_CLSID_MMDeviceEnumerator = { 0xBCDE0395, 0xE52F, 0x467C, {0x8E,0x3D,0xC4,0x57,0x92,0x91,0x69,0x2E} };
static const IID   my_IID_IMMDeviceEnumerator  = { 0xA95664D2, 0x9614, 0x4F35, {0xA7,0x46,0xDE,0x8D,0xB6,0x36,0x17,0xE6} };
static const IID   my_IID_IAudioClient         = { 0x1CB9AD4C, 0xDBFA, 0x4C32, {0xB1,0x78,0xC2,0xF5,0x68,0xA7,0x03,0xB2} };
static const IID   my_IID_IAudioCaptureClient  = { 0xC8ADBD64, 0xE71E, 0x48A0, {0xA4,0xDE,0x18,0x5C,0x39,0x5C,0xD3,0x17} };

static int fail(const char* what, HRESULT hr) { printf("FAIL %s hr=0x%08lx\n", what, (unsigned long)hr); return 1; }

int main(int argc, char** argv)
{
    const char* want = (argc > 1) ? argv[1] : "Emusbk";
    // Seconds to record. Two was enough to prove frames arrive; a clock
    // servo needs long enough to measure its target and then act on it.
    const int secs = (argc > 2) ? atoi(argv[2]) : 2;
    HRESULT hr;
    IMMDeviceEnumerator* en = NULL; IMMDeviceCollection* col = NULL; IMMDevice* dev = NULL;
    IAudioClient* ac = NULL; IAudioCaptureClient* cc = NULL; WAVEFORMATEX* wf = NULL;
    UINT n = 0, i; char name[256] = {0};

    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    hr = CoCreateInstance(&my_CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL, &my_IID_IMMDeviceEnumerator, (void**)&en);
    if (FAILED(hr)) return fail("CoCreateInstance", hr);
    hr = IMMDeviceEnumerator_EnumAudioEndpoints(en, eCapture, DEVICE_STATE_ACTIVE, &col);
    if (FAILED(hr)) return fail("EnumAudioEndpoints", hr);
    IMMDeviceCollection_GetCount(col, &n);
    for (i = 0; i < n && !dev; ++i) {
        IMMDevice* d = NULL; IPropertyStore* ps = NULL; PROPVARIANT pv; PropVariantInit(&pv);
        if (FAILED(IMMDeviceCollection_Item(col, i, &d))) continue;
        if (SUCCEEDED(IMMDevice_OpenPropertyStore(d, STGM_READ, &ps))) {
            if (SUCCEEDED(IPropertyStore_GetValue(ps, &PKEY_Device_FriendlyName, &pv)) && pv.vt == VT_LPWSTR) {
                WideCharToMultiByte(CP_ACP, 0, pv.pwszVal, -1, name, sizeof name, NULL, NULL);
                if (strstr(name, want)) dev = d;
            }
            PropVariantClear(&pv); IPropertyStore_Release(ps);
        }
        if (!dev) IMMDevice_Release(d);
    }
    if (!dev) { printf("FAIL no active capture endpoint matching \"%s\"\n", want); return 1; }
    printf("endpoint: %s\n", name);

    hr = IMMDevice_Activate(dev, &my_IID_IAudioClient, CLSCTX_ALL, NULL, (void**)&ac);
    if (FAILED(hr)) return fail("Activate(IAudioClient)", hr);
    hr = IAudioClient_GetMixFormat(ac, &wf);
    if (FAILED(hr)) return fail("GetMixFormat", hr);
    printf("mix format: %lu Hz, %u ch, %u bits\n", wf->nSamplesPerSec, wf->nChannels, wf->wBitsPerSample);
    hr = IAudioClient_Initialize(ac, AUDCLNT_SHAREMODE_SHARED, 0, 2000000, 0, wf, NULL);
    if (FAILED(hr)) return fail("Initialize", hr);
    hr = IAudioClient_GetService(ac, &my_IID_IAudioCaptureClient, (void**)&cc);
    if (FAILED(hr)) return fail("GetService(IAudioCaptureClient)", hr);
    hr = IAudioClient_Start(ac);
    if (FAILED(hr)) return fail("Start", hr);
    printf("started; reading for %d s...\n", secs);

    {
        DWORD t0 = GetTickCount(); unsigned long long frames = 0; unsigned long long nonzero = 0; UINT32 packets = 0;
        while (GetTickCount() - t0 < (DWORD)secs * 1000) {
            UINT32 avail = 0;
            if (FAILED(IAudioCaptureClient_GetNextPacketSize(cc, &avail))) break;
            if (avail == 0) { Sleep(5); continue; }
            {
                BYTE* data = NULL; UINT32 cnt = 0; DWORD flags = 0;
                if (FAILED(IAudioCaptureClient_GetBuffer(cc, &data, &cnt, &flags, NULL, NULL))) break;
                if (data && !(flags & AUDCLNT_BUFFERFLAGS_SILENT)) {
                    UINT32 k; const float* f = (const float*)data;
                    for (k = 0; k < cnt * wf->nChannels; ++k) if (f[k] != 0.0f) nonzero++;
                }
                frames += cnt; packets++;
                IAudioCaptureClient_ReleaseBuffer(cc, cnt);
            }
        }
        IAudioClient_Stop(ac);
        printf("frames=%llu packets=%u nonzero-samples=%llu (expected ~%lu frames)\n", frames, packets, nonzero, wf->nSamplesPerSec * 2);
        if (frames == 0) { printf("FAIL: no frames arrived\n"); return 1; }
        printf("PASS: capture delivered %llu frames\n", frames);
    }
    return 0;
}
