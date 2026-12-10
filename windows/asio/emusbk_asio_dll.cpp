// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_asio_dll.cpp — COM scaffolding for emusbk_asio.dll.
//
// Multi-device CLSID slot architecture:
//
//   - 8 fixed CLSIDs are baked in at compile time (CLSID_EmuAsio_Slot[0..7]).
//   - Slot 0 keeps the legacy CLSID for backward compatibility with old
//     installations (single-device builds that hardcoded that CLSID).
//   - At registration time (DllRegisterServer / regsvr32), every emusbk-
//     bound device currently present is enumerated. Each device is
//     assigned to an empty slot and the binding is persisted to
//     HKLM\SOFTWARE\emusbk\Slots\<i>\InstanceId, with the box's model
//     (Pid) and its number among that model (Number). Each slot also
//     gets its own ASIO host-key, named from those: "ASIO 0204 (1)
//     (emusbk)" (engine/emusbk_devname.h).
//   - At DllGetClassObject time the requested CLSID is mapped to its
//     slot, the slot's instance ID is read from the registry, and an
//     EmuAsioDriver is constructed bound to that specific physical
//     device.
//
// Run as Administrator after building:
//   regsvr32 emusbk_asio.dll          # enumerate devices and register
//   regsvr32 /u emusbk_asio.dll       # remove all entries

#include "emusbk_asio.h"
#include "emusbk_virtual.h"
#include "../../engine/emusbk_limits.h"   // EMU_SLOT_* : slot kinds
#include "emusbk_aggregate.h"          // AggregateEndpointDriver
#include "../../engine/emusbk_devname.h" // a box's name and number

#include <new>
#include <stdio.h>
#include <string.h>

// ---------- Globals ----------

LONG      g_dll_object_count = 0;            // outstanding driver instances + factory locks
HINSTANCE g_dll_hinstance    = NULL;         // captured in DllMain for GetModuleFileName

// ---------- CLSID slot table ----------
//
// One slot per physical emusbk device that can be registered in any
// given installation. 8 is well past the practical max — USB hubs cap
// at 7 logical devices per host controller anyway. Slot 0's CLSID is
// the legacy one used by Phase 0/1 single-device builds, kept stable
// so old DAW projects that reference it don't break on upgrade.

extern "C" const GUID CLSID_EmuAsio_Slot[8] = {
    // {B7E4D5A1-2F3D-4A8B-9C1E-7D5A8C3F2E4B}  legacy / slot 0
    { 0xB7E4D5A1, 0x2F3D, 0x4A8B, { 0x9C, 0x1E, 0x7D, 0x5A, 0x8C, 0x3F, 0x2E, 0x4B } },
    // {B7E4D5A2-2F3D-4A8B-9C1E-7D5A8C3F2E4B}  slot 1
    { 0xB7E4D5A2, 0x2F3D, 0x4A8B, { 0x9C, 0x1E, 0x7D, 0x5A, 0x8C, 0x3F, 0x2E, 0x4B } },
    // slot 2
    { 0xB7E4D5A3, 0x2F3D, 0x4A8B, { 0x9C, 0x1E, 0x7D, 0x5A, 0x8C, 0x3F, 0x2E, 0x4B } },
    // slot 3
    { 0xB7E4D5A4, 0x2F3D, 0x4A8B, { 0x9C, 0x1E, 0x7D, 0x5A, 0x8C, 0x3F, 0x2E, 0x4B } },
    // slot 4
    { 0xB7E4D5A5, 0x2F3D, 0x4A8B, { 0x9C, 0x1E, 0x7D, 0x5A, 0x8C, 0x3F, 0x2E, 0x4B } },
    // slot 5
    { 0xB7E4D5A6, 0x2F3D, 0x4A8B, { 0x9C, 0x1E, 0x7D, 0x5A, 0x8C, 0x3F, 0x2E, 0x4B } },
    // slot 6
    { 0xB7E4D5A7, 0x2F3D, 0x4A8B, { 0x9C, 0x1E, 0x7D, 0x5A, 0x8C, 0x3F, 0x2E, 0x4B } },
    // slot 7
    { 0xB7E4D5A8, 0x2F3D, 0x4A8B, { 0x9C, 0x1E, 0x7D, 0x5A, 0x8C, 0x3F, 0x2E, 0x4B } },
};
// Externally linkable so emusbk_asio.cpp can iterate the slot array
// in QueryInterface (without `extern` here a C++ file-scope `const int`
// has internal linkage and can't be resolved across translation units).
extern const int kEmuAsioSlotCount = (int)(sizeof(CLSID_EmuAsio_Slot) / sizeof(CLSID_EmuAsio_Slot[0]));

// =====================================================================
// Pre-allocated CLSIDs for VIRTUAL endpoints.
//
// Virtual endpoints are user-defined ASIO entries that the standalone
// control-panel creates on demand. Each one routes incoming audio to
// one or more hardware destinations (or the future mixer engine — see
// the routing-matrix design discussion).
//
// We pre-allocate 32 stable CLSIDs at compile time rather than minting
// new GUIDs at runtime: simpler lifecycle (DllRegisterServer always
// registers all 32 in HKLM\Classes\CLSID, regardless of how many are
// in use), and CLSIDs that map to a "TestVirt" today still map to the
// same logical slot tomorrow even after a re-register.
//
// A virtual slot is "active" when its corresponding entry under
//   HKLM\SOFTWARE\emusbk\VirtualSlots\<i>\Name
// has a non-empty REG_SZ. DllRegisterServer reads each slot's Name and
// emits HKLM\SOFTWARE\ASIO\<Name>\CLSID = (this slot's GUID) so DAWs
// see the virtual in their dropdown. Inactive slots get
// CLASS_E_CLASSNOTAVAILABLE from DllGetClassObject.
//
// GUID family: B7E4D6XX (vs hardware's B7E4D5XX) — visually distinct
// so dumps at a glance show whether you're looking at a hw or virt
// slot. The 32-cap is intentional; raise if anyone hits it.
// =====================================================================
extern "C" const GUID CLSID_EmuVirtualSlot[32] = {
    // virt slot 0..7 — {B7E4D601..B7E4D608-2F3D-4A8B-9C1E-7D5A8C3F2E4B}
    { 0xB7E4D601, 0x2F3D, 0x4A8B, { 0x9C, 0x1E, 0x7D, 0x5A, 0x8C, 0x3F, 0x2E, 0x4B } },
    { 0xB7E4D602, 0x2F3D, 0x4A8B, { 0x9C, 0x1E, 0x7D, 0x5A, 0x8C, 0x3F, 0x2E, 0x4B } },
    { 0xB7E4D603, 0x2F3D, 0x4A8B, { 0x9C, 0x1E, 0x7D, 0x5A, 0x8C, 0x3F, 0x2E, 0x4B } },
    { 0xB7E4D604, 0x2F3D, 0x4A8B, { 0x9C, 0x1E, 0x7D, 0x5A, 0x8C, 0x3F, 0x2E, 0x4B } },
    { 0xB7E4D605, 0x2F3D, 0x4A8B, { 0x9C, 0x1E, 0x7D, 0x5A, 0x8C, 0x3F, 0x2E, 0x4B } },
    { 0xB7E4D606, 0x2F3D, 0x4A8B, { 0x9C, 0x1E, 0x7D, 0x5A, 0x8C, 0x3F, 0x2E, 0x4B } },
    { 0xB7E4D607, 0x2F3D, 0x4A8B, { 0x9C, 0x1E, 0x7D, 0x5A, 0x8C, 0x3F, 0x2E, 0x4B } },
    { 0xB7E4D608, 0x2F3D, 0x4A8B, { 0x9C, 0x1E, 0x7D, 0x5A, 0x8C, 0x3F, 0x2E, 0x4B } },
    // virt slot 8..15
    { 0xB7E4D609, 0x2F3D, 0x4A8B, { 0x9C, 0x1E, 0x7D, 0x5A, 0x8C, 0x3F, 0x2E, 0x4B } },
    { 0xB7E4D60A, 0x2F3D, 0x4A8B, { 0x9C, 0x1E, 0x7D, 0x5A, 0x8C, 0x3F, 0x2E, 0x4B } },
    { 0xB7E4D60B, 0x2F3D, 0x4A8B, { 0x9C, 0x1E, 0x7D, 0x5A, 0x8C, 0x3F, 0x2E, 0x4B } },
    { 0xB7E4D60C, 0x2F3D, 0x4A8B, { 0x9C, 0x1E, 0x7D, 0x5A, 0x8C, 0x3F, 0x2E, 0x4B } },
    { 0xB7E4D60D, 0x2F3D, 0x4A8B, { 0x9C, 0x1E, 0x7D, 0x5A, 0x8C, 0x3F, 0x2E, 0x4B } },
    { 0xB7E4D60E, 0x2F3D, 0x4A8B, { 0x9C, 0x1E, 0x7D, 0x5A, 0x8C, 0x3F, 0x2E, 0x4B } },
    { 0xB7E4D60F, 0x2F3D, 0x4A8B, { 0x9C, 0x1E, 0x7D, 0x5A, 0x8C, 0x3F, 0x2E, 0x4B } },
    { 0xB7E4D610, 0x2F3D, 0x4A8B, { 0x9C, 0x1E, 0x7D, 0x5A, 0x8C, 0x3F, 0x2E, 0x4B } },
    // virt slot 16..23
    { 0xB7E4D611, 0x2F3D, 0x4A8B, { 0x9C, 0x1E, 0x7D, 0x5A, 0x8C, 0x3F, 0x2E, 0x4B } },
    { 0xB7E4D612, 0x2F3D, 0x4A8B, { 0x9C, 0x1E, 0x7D, 0x5A, 0x8C, 0x3F, 0x2E, 0x4B } },
    { 0xB7E4D613, 0x2F3D, 0x4A8B, { 0x9C, 0x1E, 0x7D, 0x5A, 0x8C, 0x3F, 0x2E, 0x4B } },
    { 0xB7E4D614, 0x2F3D, 0x4A8B, { 0x9C, 0x1E, 0x7D, 0x5A, 0x8C, 0x3F, 0x2E, 0x4B } },
    { 0xB7E4D615, 0x2F3D, 0x4A8B, { 0x9C, 0x1E, 0x7D, 0x5A, 0x8C, 0x3F, 0x2E, 0x4B } },
    { 0xB7E4D616, 0x2F3D, 0x4A8B, { 0x9C, 0x1E, 0x7D, 0x5A, 0x8C, 0x3F, 0x2E, 0x4B } },
    { 0xB7E4D617, 0x2F3D, 0x4A8B, { 0x9C, 0x1E, 0x7D, 0x5A, 0x8C, 0x3F, 0x2E, 0x4B } },
    { 0xB7E4D618, 0x2F3D, 0x4A8B, { 0x9C, 0x1E, 0x7D, 0x5A, 0x8C, 0x3F, 0x2E, 0x4B } },
    // virt slot 24..31
    { 0xB7E4D619, 0x2F3D, 0x4A8B, { 0x9C, 0x1E, 0x7D, 0x5A, 0x8C, 0x3F, 0x2E, 0x4B } },
    { 0xB7E4D61A, 0x2F3D, 0x4A8B, { 0x9C, 0x1E, 0x7D, 0x5A, 0x8C, 0x3F, 0x2E, 0x4B } },
    { 0xB7E4D61B, 0x2F3D, 0x4A8B, { 0x9C, 0x1E, 0x7D, 0x5A, 0x8C, 0x3F, 0x2E, 0x4B } },
    { 0xB7E4D61C, 0x2F3D, 0x4A8B, { 0x9C, 0x1E, 0x7D, 0x5A, 0x8C, 0x3F, 0x2E, 0x4B } },
    { 0xB7E4D61D, 0x2F3D, 0x4A8B, { 0x9C, 0x1E, 0x7D, 0x5A, 0x8C, 0x3F, 0x2E, 0x4B } },
    { 0xB7E4D61E, 0x2F3D, 0x4A8B, { 0x9C, 0x1E, 0x7D, 0x5A, 0x8C, 0x3F, 0x2E, 0x4B } },
    { 0xB7E4D61F, 0x2F3D, 0x4A8B, { 0x9C, 0x1E, 0x7D, 0x5A, 0x8C, 0x3F, 0x2E, 0x4B } },
    { 0xB7E4D620, 0x2F3D, 0x4A8B, { 0x9C, 0x1E, 0x7D, 0x5A, 0x8C, 0x3F, 0x2E, 0x4B } },
};
// kEmuVirtualSlotCount, the size of the slot pool, is the shared
// library's (windows/shared/emusbk_slots.cpp): the hub walks the slots
// too. One CLSID per slot, so the table must be exactly that long.
extern const int kEmuVirtualSlotCount;
static_assert(sizeof(CLSID_EmuVirtualSlot) / sizeof(CLSID_EmuVirtualSlot[0]) ==
              EMUSBK_VIRT_SLOT_HI,
              "one virtual-slot CLSID per endpoint slot (kEmuVirtualSlotCount)");

// Legacy alias — kept so any code that still references CLSID_EmuAsioDriver
// (e.g. About-tab string literal) compiles unchanged.
extern "C" const GUID CLSID_EmuAsioDriver = CLSID_EmuAsio_Slot[0];

// ---------- DllMain ----------
//
// No shared-state setup here in the multi-device build — each
// EmuAsioDriver instance creates its own per-device shared mapping in
// its constructor (see SetupSharedMapping in emusbk_asio.cpp).

extern "C" BOOL WINAPI DllMain(HINSTANCE hInst, DWORD reason, LPVOID /*reserved*/) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_dll_hinstance = hInst;
        DisableThreadLibraryCalls(hInst);
        EMU_DBG_PRINTF("[emusbk_asio] DllMain ATTACH: pid=%lu hInst=%p\n",
                       GetCurrentProcessId(), (void*)hInst);
    }
    return TRUE;
}

// ---------- Slot binding helpers ----------
//
// HKLM\SOFTWARE\emusbk\Slots\<i>\InstanceId  = "USB\VID_xxxx&PID_yyyy\..."
// HKLM\SOFTWARE\emusbk\Slots\<i>\Pid          = 0x3F19 (the model)
// HKLM\SOFTWARE\emusbk\Slots\<i>\Number       = 1 (its number among that model)
// HKLM\SOFTWARE\emusbk\Slots\<i>\FriendlyName = "ASIO 0204 (1) (emusbk)"

static const wchar_t* const kSlotsKey         = EMUSBK_REG_SLOTS_W;

// The slot table's readers are the shared library's, because the hub
// walks the slots too: KIND in windows/shared/emusbk_slots.cpp, NAME in
// hub/emusbk_hub_shared.cpp. Same functions, same semantics.
int ReadVirtualSlotKind(int slot);   // EMU_SLOT_VIRTUAL / _BRIDGE / _AGGREGATE
int ReadVirtualSlotName(int slot, wchar_t* out, size_t out_chars);

// A slot's FriendlyName, read the way ReadSlotInstanceId reads InstanceId
// (audit 2 A7): REG_SZ only, terminated at the returned length. Both sites
// used to take whatever the value held into 80 wchars with no type check
// and no terminator - HKLM, written by an administrator, but a value of
// another type or exactly 80 characters left the buffer unterminated.
static void ReadSlotFriendlyName(const wchar_t* slot_key, wchar_t* out, size_t out_chars) {
    if (!out || out_chars < 1) return;
    out[0] = L'\0';
    HKEY h = NULL;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, slot_key, 0, KEY_QUERY_VALUE, &h) != ERROR_SUCCESS) {
        return;
    }
    DWORD type = 0;
    DWORD bytes = (DWORD)(out_chars * sizeof(wchar_t));
    LSTATUS ls = RegQueryValueExW(h, L"FriendlyName", NULL, &type, (BYTE*)out, &bytes);
    RegCloseKey(h);
    if (ls != ERROR_SUCCESS || type != REG_SZ || bytes < sizeof(wchar_t)) {
        out[0] = L'\0';
        return;
    }
    size_t chars = (size_t)bytes / sizeof(wchar_t);
    if (chars >= out_chars) chars = out_chars - 1;
    out[chars] = L'\0';
}

static bool ReadSlotInstanceId(int slot, wchar_t* out, size_t out_chars) {
    if (slot < 0 || slot >= kEmuAsioSlotCount || !out || out_chars < 1) return false;
    out[0] = L'\0';
    wchar_t key[64];
    _snwprintf_s(key, _countof(key), _TRUNCATE, L"%s\\%d", kSlotsKey, slot);
    HKEY h = NULL;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, key, 0, KEY_QUERY_VALUE, &h) != ERROR_SUCCESS) {
        return false;
    }
    DWORD type = 0;
    DWORD bytes = (DWORD)(out_chars * sizeof(wchar_t));
    LSTATUS ls = RegQueryValueExW(h, L"InstanceId", NULL, &type, (BYTE*)out, &bytes);
    RegCloseKey(h);
    if (ls != ERROR_SUCCESS || type != REG_SZ || bytes < sizeof(wchar_t)) {
        out[0] = L'\0';
        return false;
    }
    // Terminate at the returned length (see ReadVirtualSlotName).
    size_t chars = (size_t)bytes / sizeof(wchar_t);
    if (chars >= out_chars) chars = out_chars - 1;
    out[chars] = L'\0';
    return out[0] != L'\0';
}

static int LookupSlotByClsid(REFCLSID rclsid) {
    for (int i = 0; i < kEmuAsioSlotCount; i++) {
        if (IsEqualCLSID(rclsid, CLSID_EmuAsio_Slot[i])) return i;
    }
    return -1;
}

static int LookupVirtualSlotByClsid(REFCLSID rclsid) {
    for (int i = 0; i < kEmuVirtualSlotCount; i++) {
        if (IsEqualCLSID(rclsid, CLSID_EmuVirtualSlot[i])) return i;
    }
    return -1;
}

// ---------- Class factory ----------

class EmuAsioClassFactory : public IClassFactory {
public:
    EmuAsioClassFactory(int slot) : m_refCount(1), m_slot(slot) {
        InterlockedIncrement(&g_dll_object_count);
    }
    virtual ~EmuAsioClassFactory() {
        InterlockedDecrement(&g_dll_object_count);
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IClassFactory)) {
            *ppv = static_cast<IClassFactory*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override {
        return (ULONG)InterlockedIncrement(&m_refCount);
    }
    ULONG STDMETHODCALLTYPE Release() override {
        LONG c = InterlockedDecrement(&m_refCount);
        if (c == 0) delete this;
        return (ULONG)c;
    }

    HRESULT STDMETHODCALLTYPE CreateInstance(IUnknown* outer, REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (outer) return CLASS_E_NOAGGREGATION;

        // Resolve which physical device this slot is bound to (if any).
        // If the slot has no binding (e.g. registration was done with no
        // devices present), we still construct an EmuAsioDriver — it
        // falls back to "first detected" so the panel at least opens.
        wchar_t instance_id[128] = L"";
        ReadSlotInstanceId(m_slot, instance_id, _countof(instance_id));

        EmuAsioDriver* drv = new (std::nothrow) EmuAsioDriver(instance_id);
        if (!drv) return E_OUTOFMEMORY;
        // A host's open: the only path that sets this (see the member).
        drv->m_host_opened = true;

        HRESULT hr = drv->QueryInterface(riid, ppv);
        drv->Release();   // drop our local ref; caller now owns via QI
        return hr;
    }
    HRESULT STDMETHODCALLTYPE LockServer(BOOL lock) override {
        if (lock) InterlockedIncrement(&g_dll_object_count);
        else      InterlockedDecrement(&g_dll_object_count);
        return S_OK;
    }

private:
    LONG m_refCount;
    int  m_slot;
};

// ---------- Virtual class factory ----------
//
// Parallel to EmuAsioClassFactory but constructs VirtualEndpointDriver
// instances. The slot-to-name lookup happens in CreateInstance so the
// most recent Name (in case the user renamed via the panel mid-session)
// is what the driver gets.
class EmuVirtualClassFactory : public IClassFactory {
public:
    EmuVirtualClassFactory(int slot) : m_refCount(1), m_slot(slot) {
        InterlockedIncrement(&g_dll_object_count);
    }
    virtual ~EmuVirtualClassFactory() {
        InterlockedDecrement(&g_dll_object_count);
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IClassFactory)) {
            *ppv = static_cast<IClassFactory*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override {
        return (ULONG)InterlockedIncrement(&m_refCount);
    }
    ULONG STDMETHODCALLTYPE Release() override {
        LONG c = InterlockedDecrement(&m_refCount);
        if (c == 0) delete this;
        return (ULONG)c;
    }

    HRESULT STDMETHODCALLTYPE CreateInstance(IUnknown* outer, REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (outer) return CLASS_E_NOAGGREGATION;

        // Resolve the user-given name from HKLM. If the slot has no
        // Name (slot was deactivated between registration and DAW
        // open), refuse — DllGetClassObject's caller will surface this
        // as "Could not open the driver" which is the correct UX for a
        // disappeared endpoint.
        wchar_t name[80];
        if (!ReadVirtualSlotName(m_slot, name, _countof(name))) {
            return CLASS_E_CLASSNOTAVAILABLE;
        }

        // WHICH CLASS depends on the slot's kind. An aggregate shares
        // the pool, the CLSID table and this factory - what differs is
        // that it presents 2 channels PER MEMBER and publishes one ring
        // per pair, so it is a different class rather than a mode.
        IASIO* drv = NULL;
        if (ReadVirtualSlotKind(m_slot) == EMU_SLOT_AGGREGATE) {
            drv = new (std::nothrow) AggregateEndpointDriver(m_slot, name);
        } else {
            drv = new (std::nothrow) VirtualEndpointDriver(m_slot, name);
        }
        if (!drv) return E_OUTOFMEMORY;

        HRESULT hr = drv->QueryInterface(riid, ppv);
        drv->Release();   // drop our local ref; caller now owns via QI
        return hr;
    }
    HRESULT STDMETHODCALLTYPE LockServer(BOOL lock) override {
        if (lock) InterlockedIncrement(&g_dll_object_count);
        else      InterlockedDecrement(&g_dll_object_count);
        return S_OK;
    }

private:
    LONG m_refCount;
    int  m_slot;
};

// ---------- DllGetClassObject ----------
//
// Two CLSID families are routed:
//   1. CLSID_EmuAsio_Slot[0..7]    → EmuAsioClassFactory (hardware)
//   2. CLSID_EmuVirtualSlot[0..31] → EmuVirtualClassFactory (virtual)
// Anything else → CLASS_E_CLASSNOTAVAILABLE.

_Use_decl_annotations_
STDAPI DllGetClassObject(REFCLSID rclsid, REFIID riid, void** ppv) {
    if (!ppv) return E_POINTER;
    *ppv = nullptr;

    int slot = LookupSlotByClsid(rclsid);
    if (slot >= 0) {
        EmuAsioClassFactory* cf = new (std::nothrow) EmuAsioClassFactory(slot);
        if (!cf) return E_OUTOFMEMORY;
        HRESULT hr = cf->QueryInterface(riid, ppv);
        cf->Release();
        return hr;
    }

    int vslot = LookupVirtualSlotByClsid(rclsid);
    if (vslot >= 0) {
        EmuVirtualClassFactory* vf = new (std::nothrow) EmuVirtualClassFactory(vslot);
        if (!vf) return E_OUTOFMEMORY;
        HRESULT hr = vf->QueryInterface(riid, ppv);
        vf->Release();
        return hr;
    }

    return CLASS_E_CLASSNOTAVAILABLE;
}

// ---------- DllCanUnloadNow ----------

_Use_decl_annotations_
STDAPI DllCanUnloadNow() {
    return (g_dll_object_count == 0) ? S_OK : S_FALSE;
}

// ---------- Registry helpers ----------

static HRESULT WriteRegStringW(HKEY parent, const wchar_t* subkey,
                               const wchar_t* value_name, const wchar_t* data) {
    HKEY h;
    LSTATUS ls = RegCreateKeyExW(parent, subkey, 0, NULL, REG_OPTION_NON_VOLATILE,
                                 KEY_WRITE, NULL, &h, NULL);
    if (ls != ERROR_SUCCESS) return HRESULT_FROM_WIN32(ls);
    DWORD bytes = (DWORD)((wcslen(data) + 1) * sizeof(wchar_t));
    ls = RegSetValueExW(h, value_name, 0, REG_SZ, (const BYTE*)data, bytes);
    RegCloseKey(h);
    return ls == ERROR_SUCCESS ? S_OK : HRESULT_FROM_WIN32(ls);
}

static void ClsidToStringW(REFCLSID clsid, wchar_t* out, size_t out_chars) {
    swprintf_s(out, out_chars,
        L"{%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}",
        clsid.Data1, clsid.Data2, clsid.Data3,
        clsid.Data4[0], clsid.Data4[1], clsid.Data4[2], clsid.Data4[3],
        clsid.Data4[4], clsid.Data4[5], clsid.Data4[6], clsid.Data4[7]);
}

static HRESULT WriteRegDwordW(HKEY parent, const wchar_t* subkey,
                              const wchar_t* value_name, DWORD data) {
    HKEY h;
    LSTATUS ls = RegCreateKeyExW(parent, subkey, 0, NULL, REG_OPTION_NON_VOLATILE,
                                 KEY_WRITE, NULL, &h, NULL);
    if (ls != ERROR_SUCCESS) return HRESULT_FROM_WIN32(ls);
    ls = RegSetValueExW(h, value_name, 0, REG_DWORD, (const BYTE*)&data, sizeof(data));
    RegCloseKey(h);
    return ls == ERROR_SUCCESS ? S_OK : HRESULT_FROM_WIN32(ls);
}

// A box's ASIO name is DERIVED from its slot's model and number
// (engine/emusbk_devname.h): "ASIO 0404 (2) (emusbk)", the same name the
// panel shows as "0404 (2)". The number is what is persistent, and it is
// handed out in DllRegisterServer below - lowest free for the model, in
// (model, instance id) order, so it never depends on the order Windows
// enumerated the boxes in. The instance id is the serial-bearing identity
// (emusbk_identity.h), so a number stays with its box.
//
// Runtime binding never involved the name: a DAW's name -> CLSID -> slot
// -> stored InstanceId.

// Forward decl — DllRegisterServer wipes prior state via this.
STDAPI DllUnregisterServer();

// Walk HKLM\SOFTWARE\ASIO\* and delete every entry whose CLSID value
// matches one of OUR pre-allocated slot CLSIDs (hardware or virtual).
//
// Why this exists: the per-slot cleanup in DllUnregisterServer
// reads the slot binding's CURRENT FriendlyName / Name and deletes
// HKLM\SOFTWARE\ASIO\<that-name>. That works as long as the name in
// the slot binding always matches what was registered with it. But
// if a slot was renamed between regsvr32 calls (a virtual user-rename,
// or an older build that produced a different name like "ASIO1
// (emuskb)") the OLD ASIO host-key never gets cleaned up — it lingers
// in DAW dropdowns even though the slot now points elsewhere.
//
// This scan-by-CLSID pass catches orphans by ownership: if the host-
// key's CLSID is in our slot tables, it's ours, so we drop it. Only
// other-vendor ASIO entries (Fireface, ZOOM, etc.) are left alone.
//
// Robust against stale slot bindings, name typos in old builds,
// renames, and partial-uninstall states.
static void RemoveOrphanAsioHostKeys() {
    HKEY hAsio = NULL;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\ASIO", 0,
                      KEY_READ | KEY_WRITE, &hAsio) != ERROR_SUCCESS) {
        return;
    }

    // Snapshot subkey names first; deleting under enumeration is
    // brittle on some Windows versions.
    wchar_t names[128][80];
    int n_names = 0;
    for (DWORD i = 0; ; i++) {
        DWORD cb = (DWORD)_countof(names[n_names]);
        LSTATUS ls = RegEnumKeyExW(hAsio, i, names[n_names], &cb,
                                    NULL, NULL, NULL, NULL);
        // A subkey name that does not fit is some other vendor's ASIO
        // driver; it is not ours to clean, so skip it and keep scanning.
        // Treating it as end-of-list stopped the whole snapshot at that
        // key and left any orphan of ours listed after it uncleaned
        // (audit A24).
        if (ls == ERROR_MORE_DATA) continue;
        if (ls != ERROR_SUCCESS) break;
        if (n_names < (int)(sizeof(names) / sizeof(names[0])) - 1) n_names++;
    }

    for (int i = 0; i < n_names; i++) {
        // Read CLSID value.
        HKEY hChild = NULL;
        if (RegOpenKeyExW(hAsio, names[i], 0, KEY_QUERY_VALUE, &hChild)
            != ERROR_SUCCESS) continue;
        wchar_t clsid_str[80] = L"";
        DWORD type = 0, bytes = sizeof(clsid_str);
        LSTATUS ls = RegQueryValueExW(hChild, L"CLSID", NULL, &type,
                                       (BYTE*)clsid_str, &bytes);
        RegCloseKey(hChild);
        if (ls != ERROR_SUCCESS || type != REG_SZ || !clsid_str[0]) continue;

        CLSID parsed;
        if (CLSIDFromString(clsid_str, &parsed) != NOERROR) continue;

        bool ours = false;
        for (int j = 0; j < kEmuAsioSlotCount && !ours; j++) {
            if (IsEqualCLSID(parsed, CLSID_EmuAsio_Slot[j])) ours = true;
        }
        for (int j = 0; j < kEmuVirtualSlotCount && !ours; j++) {
            if (IsEqualCLSID(parsed, CLSID_EmuVirtualSlot[j])) ours = true;
        }
        if (ours) {
            RegDeleteKeyW(hAsio, names[i]);
        }
    }
    RegCloseKey(hAsio);
}

// ---------- DllRegisterServer ----------
//
// Called by `regsvr32 emusbk_asio.dll`. Enumerates currently-connected
// emusbk devices, assigns each to a CLSID slot, and writes:
//
//   HKCR\CLSID\{slot-CLSID}\(default)              = friendly name
//   HKCR\CLSID\{slot-CLSID}\InprocServer32\(default) = path to this DLL
//   HKCR\CLSID\{slot-CLSID}\InprocServer32\ThreadingModel = "Apartment"
//   HKLM\SOFTWARE\ASIO\<friendly name>\CLSID       = "{slot-CLSID}"
//   HKLM\SOFTWARE\ASIO\<friendly name>\Description = friendly name
//   HKLM\SOFTWARE\emusbk\Slots\<i>\InstanceId      = device instance ID
//   HKLM\SOFTWARE\emusbk\Slots\<i>\Pid             = its model
//   HKLM\SOFTWARE\emusbk\Slots\<i>\Number          = its number among that model
//   HKLM\SOFTWARE\emusbk\Slots\<i>\FriendlyName    = friendly name (for unregister)
//
// Slots beyond the device count are explicitly cleared so previously-
// bound but now-removed devices don't leave stale ASIO entries.

STDAPI DllRegisterServer() {
    wchar_t dll_path[MAX_PATH];
    if (GetModuleFileNameW(g_dll_hinstance, dll_path, MAX_PATH) == 0) {
        return HRESULT_FROM_WIN32(GetLastError());
    }

    // 1) Clear the COM + ASIO surface. This deliberately does NOT drop
    //    the slot bindings under HKLM\SOFTWARE\emusbk\Slots — those are
    //    persistent configuration, exactly like VirtualSlots\<i>\Name.
    //    A real uninstall still removes them: asio/uninstall.ps1 deletes
    //    the whole emusbk key.
    DllUnregisterServer();

    // 2) Load the bindings we already have.
    //
    //    THIS is what lets an entry survive its device being switched
    //    off. Registration used to rebuild the entire table from a live
    //    enumeration, so a device powered down at that instant lost the
    //    entry it had already earned — and the devices that WERE present
    //    could shift slots, repointing a DAW project that had saved one
    //    of them by name. Every other ASIO driver (RME, Zoom, Focusrite)
    //    registers once and resolves the device at OPEN time; our open
    //    path already worked that way (slot -> InstanceId), so only this
    //    function was out of step.
    struct SlotBind {
        wchar_t  inst[128];  // "" = unbound, or the generic fallback
        wchar_t  name[80];
        int      used;
        unsigned pid;        // the box's model, 0 = not recorded
        int      number;     // its number among that model, 0 = none yet
    };
    // Sized from the CLSID table, which is the real compile-time bound;
    // kEmuAsioSlotCount is a runtime const and cannot size an array.
    SlotBind slots[sizeof(CLSID_EmuAsio_Slot) / sizeof(CLSID_EmuAsio_Slot[0])];
    memset(slots, 0, sizeof(slots));

    for (int i = 0; i < kEmuAsioSlotCount; i++) {
        ReadSlotInstanceId(i, slots[i].inst, _countof(slots[i].inst));

        wchar_t slot_key[80];
        _snwprintf_s(slot_key, _countof(slot_key), _TRUNCATE, L"%s\\%d", kSlotsKey, i);
        ReadSlotFriendlyName(slot_key, slots[i].name, _countof(slots[i].name));
        DWORD v = 0, cb = sizeof(v);
        if (RegGetValueW(HKEY_LOCAL_MACHINE, slot_key, L"Pid", RRF_RT_REG_DWORD,
                         NULL, &v, &cb) == ERROR_SUCCESS) {
            slots[i].pid = (unsigned)v;
        }
        v = 0; cb = sizeof(v);
        if (slots[i].pid &&
            RegGetValueW(HKEY_LOCAL_MACHINE, slot_key, L"Number", RRF_RT_REG_DWORD,
                         NULL, &v, &cb) == ERROR_SUCCESS &&
            v >= 1 && v <= EMUSBK_DEV_NUMBER_MAX) {
            slots[i].number = (int)v;
        }
        slots[i].used = (slots[i].inst[0] || slots[i].name[0]) ? 1 : 0;
        // A number already held by an earlier slot of the same model is
        // a hand edit or a corrupt store; two boxes with one name would
        // collapse into one ASIO entry. The later slot is renumbered
        // below, like a box seen for the first time.
        for (int j = 0; j < i && slots[i].number; j++) {
            if (slots[j].number == slots[i].number && slots[j].pid == slots[i].pid) {
                slots[i].number = 0;
            }
        }
    }

    // 3) Number every box that has no number yet, and give a box seen for
    //    the first time a free slot. A box that has one keeps its slot
    //    and its number for good; its name is derived from them.
    //
    //    ORDER: by model, then by instance id - the order the panel's
    //    rule for a box with no slot assumes (EmuDeviceNumber), so a rig
    //    named before its first registration keeps its names after it.
    //    Each takes the lowest number its model's slots leave free.
    EmusbkDeviceInfo devs[sizeof(CLSID_EmuAsio_Slot) / sizeof(CLSID_EmuAsio_Slot[0])];
    int n_devs = kEmuAsioSlotCount;
    EngineEnumerateDevices(devs, &n_devs);
    if (n_devs < 0) n_devs = 0;
    if (n_devs > kEmuAsioSlotCount) n_devs = kEmuAsioSlotCount;

    int order[sizeof(CLSID_EmuAsio_Slot) / sizeof(CLSID_EmuAsio_Slot[0])];
    for (int d = 0; d < n_devs; d++) {
        int k = d;
        while (k > 0 &&
               (devs[order[k - 1]].pid > devs[d].pid ||
                (devs[order[k - 1]].pid == devs[d].pid &&
                 _wcsicmp(devs[order[k - 1]].instance_id, devs[d].instance_id) > 0))) {
            order[k] = order[k - 1];
            k--;
        }
        order[k] = d;
    }

    for (int o = 0; o < n_devs; o++) {
        const EmusbkDeviceInfo* dev = &devs[order[o]];
        int s = -1;
        for (int i = 0; i < kEmuAsioSlotCount; i++) {
            if (slots[i].inst[0] && _wcsicmp(slots[i].inst, dev->instance_id) == 0) {
                s = i;
                break;
            }
        }
        if (s < 0) {
            for (int i = 0; i < kEmuAsioSlotCount; i++) {
                if (!slots[i].used) { s = i; break; }
            }
            if (s < 0) continue;              // every slot spoken for
            wcsncpy_s(slots[s].inst, _countof(slots[s].inst),
                      dev->instance_id, _TRUNCATE);
            slots[s].used   = 1;
            slots[s].number = 0;
        }
        // The box present is the authority on its own model.
        if (slots[s].pid != dev->pid) {
            slots[s].pid    = dev->pid;
            slots[s].number = 0;
        }
        if (slots[s].number == 0) {
            unsigned char taken[EMUSBK_DEV_NUMBER_MAX + 1];
            memset(taken, 0, sizeof(taken));
            for (int i = 0; i < kEmuAsioSlotCount; i++) {
                if (i != s && slots[i].used && slots[i].pid == dev->pid &&
                    slots[i].number > 0) {
                    taken[slots[i].number] = 1;
                }
            }
            slots[s].number = EmuNthFreeNumber(taken, 0);
        }
    }

    // Every numbered slot's name, present box or not. A slot from before
    // numbers existed whose box is absent keeps the name it had: there
    // is no model to derive one from until the box is seen again.
    for (int i = 0; i < kEmuAsioSlotCount; i++) {
        if (slots[i].used && slots[i].pid && slots[i].number > 0) {
            EmuDeviceAsioNameW(slots[i].pid, slots[i].number,
                               slots[i].name, _countof(slots[i].name));
        }
    }

    // 4) Nothing bound at all — a first install with no hardware
    //    attached. Register slot 0 under a generic name so the DLL is
    //    visible to DAWs at all; an empty InstanceId means "fall back to
    //    first detected".
    {
        int any = 0;
        for (int i = 0; i < kEmuAsioSlotCount; i++) if (slots[i].used) any = 1;
        if (!any) {
            wcscpy_s(slots[0].name, _countof(slots[0].name),
                     L"E-mu USB (emusbk)");
            slots[0].inst[0] = L'\0';
            slots[0].used = 1;
        }
    }

    // 5) Emit COM + ASIO entries for EVERY bound slot, present or not.
    //    An entry whose device is off opens and fails cleanly, which is
    //    what every other vendor's driver does — and is far better than
    //    an entry that silently vanished.
    for (int i = 0; i < kEmuAsioSlotCount; i++) {
        if (!slots[i].used || !slots[i].name[0]) continue;

        wchar_t clsid_str[64];
        ClsidToStringW(CLSID_EmuAsio_Slot[i], clsid_str, _countof(clsid_str));

        wchar_t key[256];
        _snwprintf_s(key, _countof(key), _TRUNCATE, L"CLSID\\%s", clsid_str);
        HRESULT hr = WriteRegStringW(HKEY_CLASSES_ROOT, key, NULL, slots[i].name);
        if (FAILED(hr)) return hr;
        _snwprintf_s(key, _countof(key), _TRUNCATE, L"CLSID\\%s\\InprocServer32", clsid_str);
        hr = WriteRegStringW(HKEY_CLASSES_ROOT, key, NULL, dll_path);
        if (FAILED(hr)) return hr;
        hr = WriteRegStringW(HKEY_CLASSES_ROOT, key, L"ThreadingModel", L"Apartment");
        if (FAILED(hr)) return hr;

        wchar_t asio_key[160];
        _snwprintf_s(asio_key, _countof(asio_key), _TRUNCATE, L"SOFTWARE\\ASIO\\%s", slots[i].name);
        hr = WriteRegStringW(HKEY_LOCAL_MACHINE, asio_key, L"CLSID", clsid_str);
        if (FAILED(hr)) return hr;
        hr = WriteRegStringW(HKEY_LOCAL_MACHINE, asio_key, L"Description", slots[i].name);
        if (FAILED(hr)) return hr;

        wchar_t slot_key[80];
        _snwprintf_s(slot_key, _countof(slot_key), _TRUNCATE, L"%s\\%d", kSlotsKey, i);
        hr = WriteRegStringW(HKEY_LOCAL_MACHINE, slot_key, L"InstanceId", slots[i].inst);
        if (FAILED(hr)) return hr;
        hr = WriteRegStringW(HKEY_LOCAL_MACHINE, slot_key, L"FriendlyName", slots[i].name);
        if (FAILED(hr)) return hr;
        if (slots[i].pid && slots[i].number > 0) {
            hr = WriteRegDwordW(HKEY_LOCAL_MACHINE, slot_key, L"Pid", (DWORD)slots[i].pid);
            if (FAILED(hr)) return hr;
            hr = WriteRegDwordW(HKEY_LOCAL_MACHINE, slot_key, L"Number", (DWORD)slots[i].number);
            if (FAILED(hr)) return hr;
        }
    }

    // 4) Register VIRTUAL slots. Each slot is active when its
    //    HKLM\SOFTWARE\emusbk\VirtualSlots\<i>\Name is a non-empty REG_SZ
    //    (the panel writes that on "Add virtual"). Inactive slots are
    //    skipped — their CLSIDs stay unregistered, so DAWs see only the
    //    active virtual entries in their dropdown.
    //
    //    DllUnregisterServer (called at the top of this function) already
    //    cleared any prior virtual CLSID + ASIO entries, so this loop
    //    rebuilds from current Names and is idempotent.
    for (int i = 0; i < kEmuVirtualSlotCount; i++) {
        wchar_t name[80];
        if (!ReadVirtualSlotName(i, name, _countof(name))) continue;

        // BRIDGE slots share this pool but are NOT ASIO drivers.
        //
        // A bridge is a Windows audio endpoint (kernel/bridge/README.md);
        // giving it a CLSID and an HKLM\\SOFTWARE\\ASIO entry would put it
        // in every DAW's driver dropdown as something that cannot
        // stream. It still owns its slot, its name, its ring and its
        // matrix row and column - just not a COM registration.
        // AGGREGATES ARE REGISTERED, as of phase 2: the endpoint
        // publishes one ring per member pair and the hub plays each of
        // them, so a DAW that opens it hears its devices. It was
        // deliberately withheld until then, for the reason a bridge
        // still is - an endpoint in every dropdown that opens and stays
        // silent is the failure this project refuses everywhere else.
        const int kind = ReadVirtualSlotKind(i);
        if (kind == EMU_SLOT_BRIDGE) continue;

        // The name a DAW lists. An AGGREGATE is dressed like a box -
        // "ASIO Aggr1 (emusbk)" (EmuAggregateAsioNameW); a virtual keeps
        // its bare name. Only the entry: `name` stays the slot's Name,
        // which keys the aggregate's rings, settings and routes.
        wchar_t asio_name[128];
        if (kind == EMU_SLOT_AGGREGATE) {
            EmuAggregateAsioNameW(name, asio_name, _countof(asio_name));
        } else {
            wcsncpy_s(asio_name, _countof(asio_name), name, _TRUNCATE);
        }

        wchar_t clsid_str[64];
        ClsidToStringW(CLSID_EmuVirtualSlot[i], clsid_str, _countof(clsid_str));

        // HKCR\CLSID\{virt-CLSID}\... — same shape as a hardware slot.
        wchar_t key[256];
        _snwprintf_s(key, _countof(key), _TRUNCATE, L"CLSID\\%s", clsid_str);
        HRESULT hr = WriteRegStringW(HKEY_CLASSES_ROOT, key, NULL, asio_name);
        if (FAILED(hr)) return hr;
        _snwprintf_s(key, _countof(key), _TRUNCATE, L"CLSID\\%s\\InprocServer32", clsid_str);
        hr = WriteRegStringW(HKEY_CLASSES_ROOT, key, NULL, dll_path);
        if (FAILED(hr)) return hr;
        hr = WriteRegStringW(HKEY_CLASSES_ROOT, key, L"ThreadingModel", L"Apartment");
        if (FAILED(hr)) return hr;

        // HKLM\SOFTWARE\ASIO\<asio name>\... — DAW-visible ASIO host entry.
        wchar_t asio_key[160];
        _snwprintf_s(asio_key, _countof(asio_key), _TRUNCATE, L"SOFTWARE\\ASIO\\%s", asio_name);
        hr = WriteRegStringW(HKEY_LOCAL_MACHINE, asio_key, L"CLSID", clsid_str);
        if (FAILED(hr)) return hr;
        hr = WriteRegStringW(HKEY_LOCAL_MACHINE, asio_key, L"Description", asio_name);
        if (FAILED(hr)) return hr;

        // VirtualSlots\<i>\Name itself is NOT touched here — it's the
        // user's configuration written by the panel. Registering merely
        // emits the consequent CLSID + ASIO entries from that Name.
    }

    return S_OK;
}

// ---------- DllUnregisterServer ----------
//
// Walks all 8 slots, reads each one's persisted FriendlyName (so we know
// which ASIO host-key to delete), and removes everything. Idempotent —
// safe to call even if no slots are currently bound.

STDAPI DllUnregisterServer() {
    // First pass: orphan-scan by CLSID ownership. Catches host-keys
    // whose names don't match any current slot binding — typically
    // because a slot was just deleted (Name cleared) or renamed, or
    // an older build registered under a different name. Drops them
    // independently of what the per-slot loop below thinks.
    RemoveOrphanAsioHostKeys();

    for (int i = 0; i < kEmuAsioSlotCount; i++) {
        wchar_t clsid_str[64];
        ClsidToStringW(CLSID_EmuAsio_Slot[i], clsid_str, _countof(clsid_str));

        // Read the friendly name from the slot binding (if any) so we
        // know which ASIO host-key to remove.
        wchar_t friendly[80] = L"";
        wchar_t slot_key[80];
        _snwprintf_s(slot_key, _countof(slot_key), _TRUNCATE, L"%s\\%d", kSlotsKey, i);
        ReadSlotFriendlyName(slot_key, friendly, _countof(friendly));

        // Remove the ASIO host-key (if known).
        if (friendly[0]) {
            wchar_t asio_key[160];
            _snwprintf_s(asio_key, _countof(asio_key), _TRUNCATE, L"SOFTWARE\\ASIO\\%s", friendly);
            RegDeleteKeyW(HKEY_LOCAL_MACHINE, asio_key);
        }

        // Remove the CLSID entries.
        wchar_t key[256];
        _snwprintf_s(key, _countof(key), _TRUNCATE, L"CLSID\\%s\\InprocServer32", clsid_str);
        RegDeleteKeyW(HKEY_CLASSES_ROOT, key);
        _snwprintf_s(key, _countof(key), _TRUNCATE, L"CLSID\\%s", clsid_str);
        RegDeleteKeyW(HKEY_CLASSES_ROOT, key);

        // The slot BINDING (InstanceId + FriendlyName) is deliberately
        // kept. It is persistent configuration — "this box owns this
        // slot and this name" — not part of the COM surface, and it is
        // what lets a device that is currently switched off keep its
        // ASIO entry across a re-register.
        //
        // Same rule VirtualSlots\<i>\Name already follows below. A real
        // uninstall still clears both: asio/uninstall.ps1 deletes the
        // whole HKLM\SOFTWARE\emusbk key.
    }

    // VIRTUAL slots — drop CLSID + ASIO host-keys, but PRESERVE each
    // VirtualSlots\<i>\Name. Names are the user's configuration that
    // says "this slot is in use as <name>"; deleting them on unregister
    // would erase the user's virtuals every regsvr32 cycle. Names are
    // only cleared when the panel's "Delete virtual" action runs.
    for (int i = 0; i < kEmuVirtualSlotCount; i++) {
        wchar_t name[80];
        int active = ReadVirtualSlotName(i, name, _countof(name));

        wchar_t clsid_str[64];
        ClsidToStringW(CLSID_EmuVirtualSlot[i], clsid_str, _countof(clsid_str));

        // ASIO host-key (only if we know the name — slots without a Name
        // never had host-keys to begin with, so nothing to delete). An
        // aggregate's is the dressed name; the bare one an older build
        // wrote is removed by the orphan scan above, which drops every
        // host key whose CLSID is ours.
        if (active) {
            wchar_t asio_name[128];
            if (ReadVirtualSlotKind(i) == EMU_SLOT_AGGREGATE) {
                EmuAggregateAsioNameW(name, asio_name, _countof(asio_name));
            } else {
                wcsncpy_s(asio_name, _countof(asio_name), name, _TRUNCATE);
            }
            wchar_t asio_key[160];
            _snwprintf_s(asio_key, _countof(asio_key), _TRUNCATE,
                       L"SOFTWARE\\ASIO\\%s", asio_name);
            RegDeleteKeyW(HKEY_LOCAL_MACHINE, asio_key);
        }

        // CLSID entries — cleared unconditionally so a half-registered
        // state (CLSID present but ASIO host-key gone, or vice versa)
        // self-corrects on the next register.
        wchar_t key[256];
        _snwprintf_s(key, _countof(key), _TRUNCATE, L"CLSID\\%s\\InprocServer32", clsid_str);
        RegDeleteKeyW(HKEY_CLASSES_ROOT, key);
        _snwprintf_s(key, _countof(key), _TRUNCATE, L"CLSID\\%s", clsid_str);
        RegDeleteKeyW(HKEY_CLASSES_ROOT, key);

        // VirtualSlots\<i>\Name preserved — DO NOT delete the slot key.
    }

    return S_OK;
}
