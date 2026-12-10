// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_boxctl.c - see emusbk_boxctl.h.

#include "emusbk_boxctl.h"
#include "emusbk_engine.h"       // EngineSetExtensionUnit; brings the transport
#include "emusbk_contract.h"     // EmuRateId, EmuEffectiveRateHz: lock is a rate comparison

int EmuBoxSetHeadphoneSource(const wchar_t* device_path, int aux34) {
    const unsigned char payload[2] = { 0x01, (unsigned char)(aux34 ? 0x02 : 0x01) };
    return EngineSetExtensionUnit(device_path, 14, 0x04, payload, 2);
}

int EmuBoxSetSpdifFormat(const wchar_t* device_path, int aes_pro) {
    const unsigned char v = aes_pro ? 0x03u : 0x01u;
    return EngineSetExtensionUnit(device_path, 14, 0x05, &v, 1);
}

int EmuBoxSetSoftLimit(const wchar_t* device_path, int on) {
    const unsigned char v = on ? 1u : 0u;
    return EngineSetExtensionUnit(device_path, 15, 0x03, &v, 1);
}

int EmuBoxSetClockSource(const wchar_t* device_path, int external) {
    const unsigned char v = external ? 1u : 0u;
    return EngineSetExtensionUnit(device_path, 13, 0x02, &v, 1);
}

int EmuBoxSetRateId(const wchar_t* device_path, int rate_id) {
    if (rate_id < 0 || rate_id > 5) return 1;
    const unsigned char v = (unsigned char)rate_id;
    return EngineSetExtensionUnit(device_path, 12, 0x03, &v, 1);
}

int EmuBoxReadFirmware(const wchar_t* device_path, EmuFirmwareInfo* out) {
    if (!out) return 1;
    EmuFirmwareDecode(NULL, 0, out);              // zero it, valid = 0
    if (!device_path || !device_path[0]) return 1;

    EmuTransport* t = EmuTransportOpen(device_path, NULL);
    if (!t) return 1;

    EmuSetupPacket gs;
    gs.bmRequestType = (UCHAR)EMU_FWINFO_BMREQUESTTYPE;   // IN | VENDOR | OTHER
    gs.bRequest      = (UCHAR)EMU_FWINFO_BREQUEST;
    gs.wValue        = (USHORT)EMU_FWINFO_WVALUE;
    gs.wIndex        = (USHORT)EMU_FWINFO_WINDEX;
    gs.wLength       = (USHORT)EMU_FWINFO_LENGTH;

    unsigned char r[EMU_FWINFO_LENGTH] = {0};
    unsigned got = 0;
    const int ok = EmuTransportControl(t, &gs, r, 1000, &got) == EMU_TR_OK;
    EmuTransportClose(t);

    if (!ok) return 1;
    EmuFirmwareDecode(r, got, out);
    return out->valid ? 0 : 1;
}

int EmuBoxReadSpdif(const wchar_t* device_path, unsigned* rate_hz, int* locked) {
    if (rate_hz) *rate_hz = 0;
    if (locked)  *locked  = 0;
    if (!rate_hz || !locked || !device_path || !device_path[0]) return 1;

    EmuTransport* t = EmuTransportOpen(device_path, NULL);
    if (!t) return 1;

    EmuSetupPacket gs;
    gs.bmRequestType = 0xA1;                  // IN | CLASS | INTERFACE
    gs.bRequest      = 0x81;                  // UAC_GET_CUR
    gs.wIndex        = (USHORT)(14 << 8);     // entity 14, interface 0
    gs.wLength       = 4;

    unsigned char r[4] = {0};
    unsigned got = 0;
    gs.wValue = (USHORT)(0x01 << 8);          // detected rate, channel 0
    const int rate_ok = EmuTransportControl(t, &gs, r, 1000, &got) == EMU_TR_OK && got >= 4;

    // The box's OWN rate-id, EU 12 sel 0x03 - NOT a lock bit, because this
    // hardware has none (see the header). The receiver locks exactly when
    // the input matches this, so this is what lock is made of.
    unsigned char dv[4] = {0};
    unsigned got_d = 0;
    gs.wIndex = (USHORT)(12 << 8);            // entity 12, interface 0
    gs.wValue = (USHORT)(0x03 << 8);          // the rate selector, channel 0
    const int dev_ok = EmuTransportControl(t, &gs, dv, 1000, &got_d) == EMU_TR_OK && got_d >= 1;
    EmuTransportClose(t);

    if (!rate_ok) return 1;
    *rate_hz = (unsigned)r[0] | ((unsigned)r[1] << 8) | ((unsigned)r[2] << 16) |
               ((unsigned)r[3] << 24);

    // Byte 0 only (measured 2026-09-22 - sel 0x03 grew an 0xAC the moment
    // the rate read 0xAC44: the rest is the previous reply's leftovers).
    *locked = EmuSpdifLocked(*rate_hz, dev_ok, dv[0]);
    return 0;
}

int EmuBoxEffectiveRateHz(const wchar_t* device_path, int stored_hz) {
    unsigned rate = 0;
    int locked = 0, external = 0;

    if (!device_path || !device_path[0]) return stored_hz;

    // Which clock the box is ON, from the box rather than the store: the
    // store is an intention, and the External refusal may have overruled
    // it. EU 13 sel 0x02, one byte, 0 Internal / 1 External. A model with
    // no clock selection stalls here, which reads as Internal.
    {
        EmuTransport* t = EmuTransportOpen(device_path, NULL);
        if (t) {
            EmuSetupPacket gs;
            unsigned char v[4] = {0};
            unsigned got = 0;
            gs.bmRequestType = 0xA1;                 // IN | CLASS | INTERFACE
            gs.bRequest      = 0x81;                 // UAC_GET_CUR
            gs.wValue        = (USHORT)(0x02 << 8);  // sync source, channel 0
            gs.wIndex        = (USHORT)(13 << 8);    // entity 13, interface 0
            gs.wLength       = 4;
            if (EmuTransportControl(t, &gs, v, 1000, &got) == EMU_TR_OK && got >= 1) {
                external = (v[0] & 0x01) ? 1 : 0;    // byte 0 only - see above
            }
            EmuTransportClose(t);
        }
    }
    if (!external) return stored_hz;                 // nothing else to ask

    if (EmuBoxReadSpdif(device_path, &rate, &locked) != 0) return stored_hz;
    return EmuEffectiveRateHz(stored_hz, external, locked, rate);
}
