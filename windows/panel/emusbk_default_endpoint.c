// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_default_endpoint.c - make a bridge Windows' default playback and
// recording device: the second half of the first-run setup (the owner,
// 2026-10-15). The routing alone does nothing until Windows applications
// play to the bridge, and they play to the default device.
//
// THROUGH IPolicyConfig, which is undocumented: Windows has no public way
// to set the default audio device. It is the interface the Sound control
// panel itself uses, unchanged from Windows 7 to 11, and the one every
// audio switcher calls. Its method order below is that interface's; a
// Windows that changed it would fail the CoCreateInstance on the IID, not
// call the wrong method.
//
// Called ONCE per user, by the hub service, right after the first-run
// routing - never again, so a user who picks another default keeps it.

#include <windows.h>
#include <mmdeviceapi.h>
#include <stdio.h>       // swprintf
#include <wchar.h>

#include "emusbk_default_endpoint.h"

// Defined here rather than through INITGUID, as emusbk_panel_bridge.c does.
static const CLSID de_CLSID_MMDeviceEnumerator = { 0xBCDE0395, 0xE52F, 0x467C, {0x8E,0x3D,0xC4,0x57,0x92,0x91,0x69,0x2E} };
static const IID   de_IID_IMMDeviceEnumerator  = { 0xA95664D2, 0x9614, 0x4F35, {0xA7,0x46,0xDE,0x8D,0xB6,0x36,0x17,0xE6} };
static const CLSID de_CLSID_PolicyConfigClient = { 0x870AF99C, 0x171D, 0x4F9E, {0xAF,0x0D,0xE6,0x3D,0xF4,0x0C,0x2B,0xC9} };
static const IID   de_IID_IPolicyConfig        = { 0xF8679F50, 0x850A, 0x41CF, {0x9C,0x72,0x43,0x0F,0x29,0x02,0x90,0xC8} };
// The endpoint's DEVICE name, "Emusbk Audio Bridge1" (emusbk_bridgedev.c
// sets it), and its full name, "Speakers (Emusbk Audio Bridge1)".
static const PROPERTYKEY de_PKEY_DeviceInterface_FriendlyName =
    { { 0x026E516E, 0xB814, 0x414B, {0x83,0xCD,0x85,0x6D,0x6F,0xEF,0x48,0x22} }, 2 };
static const PROPERTYKEY de_PKEY_Device_FriendlyName =
    { { 0xA45C254E, 0xDF1C, 0x4EFD, {0x80,0x20,0x67,0xD1,0x46,0xA8,0x50,0xE0} }, 14 };

typedef struct DePolicyConfig DePolicyConfig;
typedef struct DePolicyConfigVtbl {
    HRESULT (STDMETHODCALLTYPE* QueryInterface)(DePolicyConfig* self, REFIID riid, void** out);
    ULONG   (STDMETHODCALLTYPE* AddRef)(DePolicyConfig* self);
    ULONG   (STDMETHODCALLTYPE* Release)(DePolicyConfig* self);
    // GetMixFormat, GetDeviceFormat, ResetDeviceFormat, SetDeviceFormat,
    // GetProcessingPeriod, SetProcessingPeriod, GetShareMode, SetShareMode,
    // GetPropertyValue, SetPropertyValue: never called, only counted.
    void* unused[10];
    HRESULT (STDMETHODCALLTYPE* SetDefaultEndpoint)(DePolicyConfig* self, LPCWSTR id, ERole role);
    void* SetEndpointVisibility;
} DePolicyConfigVtbl;
struct DePolicyConfig { const DePolicyConfigVtbl* lpVtbl; };

// One string property of an endpoint, compared: whole (`suffix` 0) or as
// the name's ending.
static int DePropIs(IPropertyStore* ps, const PROPERTYKEY* key, const wchar_t* want, int suffix) {
    PROPVARIANT pv;
    int hit = 0;
    PropVariantInit(&pv);
    if (SUCCEEDED(ps->lpVtbl->GetValue(ps, key, &pv)) && pv.vt == VT_LPWSTR && pv.pwszVal) {
        if (!suffix) {
            hit = _wcsicmp(pv.pwszVal, want) == 0;
        } else {
            const size_t n = wcslen(pv.pwszVal), w = wcslen(want);
            hit = n >= w && _wcsicmp(pv.pwszVal + n - w, want) == 0;
        }
    }
    PropVariantClear(&pv);
    return hit;
}

// Is this endpoint the bridge `bridge_name`'s? ONE RULE for every lookup of
// a bridge's endpoint - this file's and the panel's (BridgeFindEndpoint;
// audit 2 BP1, whose substring match took Bridge10 for Bridge1). The device
// name is the one to trust, matched WHOLE: "Emusbk Audio Bridge1"
// (emusbk_bridgedev.c sets it). The full name, "<endpoint> (<device>)",
// counts only as an exact "(<device>)" ending, since a user can rename the
// endpoint half in Sound settings.
int DefaultEndpointIsBridge(IPropertyStore* ps, const wchar_t* bridge_name) {
    wchar_t device[96], tail[100];
    if (!ps || !bridge_name || !bridge_name[0]) return 0;
    swprintf(device, _countof(device), L"Emusbk Audio %ls", bridge_name);
    swprintf(tail, _countof(tail), L"(%ls)", device);
    return DePropIs(ps, &de_PKEY_DeviceInterface_FriendlyName, device, 0) ||
           DePropIs(ps, &de_PKEY_Device_FriendlyName, tail, 1);
}

// The id of the ACTIVE endpoint of `flow` that belongs to bridge
// `bridge_name`, or NULL (DefaultEndpointIsBridge). CoTaskMemFree the result.
static LPWSTR DeFindEndpoint(IMMDeviceEnumerator* en, EDataFlow flow, const wchar_t* bridge_name) {
    IMMDeviceCollection* col = NULL;
    LPWSTR id = NULL;
    UINT n = 0;
    if (FAILED(en->lpVtbl->EnumAudioEndpoints(en, flow, DEVICE_STATE_ACTIVE, &col))) return NULL;
    if (SUCCEEDED(col->lpVtbl->GetCount(col, &n))) {
        for (UINT i = 0; i < n && !id; i++) {
            IMMDevice* dev = NULL;
            IPropertyStore* ps = NULL;
            if (FAILED(col->lpVtbl->Item(col, i, &dev))) continue;
            if (SUCCEEDED(dev->lpVtbl->OpenPropertyStore(dev, STGM_READ, &ps))) {
                if (DefaultEndpointIsBridge(ps, bridge_name)) {
                    if (FAILED(dev->lpVtbl->GetId(dev, &id))) id = NULL;
                }
                ps->lpVtbl->Release(ps);
            }
            dev->lpVtbl->Release(dev);
        }
    }
    col->lpVtbl->Release(col);
    return id;
}

// Every role, or it does not count: a default for "console" only would
// leave calls and media players on the old device.
static int DeSetAllRoles(DePolicyConfig* pc, LPCWSTR id) {
    static const ERole roles[3] = { eConsole, eMultimedia, eCommunications };
    for (int i = 0; i < 3; i++) {
        if (FAILED(pc->lpVtbl->SetDefaultEndpoint(pc, id, roles[i]))) return 0;
    }
    return 1;
}

int DefaultEndpointsSetBridge(const wchar_t* bridge_name, int want) {
    IMMDeviceEnumerator* en = NULL;
    DePolicyConfig* pc = NULL;
    int set = 0;
    if (!bridge_name || !bridge_name[0] || !want) return 0;

    // Any apartment will do; RPC_E_CHANGED_MODE means the thread already
    // has one, which is just as good, and is not ours to uninitialise.
    const HRESULT co = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (SUCCEEDED(CoCreateInstance(&de_CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL,
                                   &de_IID_IMMDeviceEnumerator, (void**)&en)) &&
        SUCCEEDED(CoCreateInstance(&de_CLSID_PolicyConfigClient, NULL, CLSCTX_ALL,
                                   &de_IID_IPolicyConfig, (void**)&pc))) {
        LPWSTR id = (want & EMU_DEFAULT_RENDER) ? DeFindEndpoint(en, eRender, bridge_name) : NULL;
        if (id) {
            if (DeSetAllRoles(pc, id)) set |= EMU_DEFAULT_RENDER;
            CoTaskMemFree(id);
        }
        id = (want & EMU_DEFAULT_CAPTURE) ? DeFindEndpoint(en, eCapture, bridge_name) : NULL;
        if (id) {
            if (DeSetAllRoles(pc, id)) set |= EMU_DEFAULT_CAPTURE;
            CoTaskMemFree(id);
        }
    }
    if (pc) pc->lpVtbl->Release(pc);
    if (en) en->lpVtbl->Release(en);
    if (SUCCEEDED(co)) CoUninitialize();
    return set;
}
