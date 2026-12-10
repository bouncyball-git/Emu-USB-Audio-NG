// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_descfmt.c - see emusbk_descfmt.h.
//
// Moved verbatim out of windows/tools/dumper/dump.c (the decoders at
// 963-997 and 1066-1284, and the configuration walk at 1759-1789), with
// printf() replaced by an emit callback and the file-scope AC/AS context
// tracker made local to the walk. The output is byte-identical to what
// the dumper produced before the move, which is how the extraction was
// verified.

#include "emusbk_descfmt.h"
#include "emusbk_fwinfo.h"      // the vendor firmware block and its decode

#include <stdint.h>
#include <stddef.h>
#include <string.h>

// Descriptor types (spec ch.9 + UAC1), only the ones the walk switches on.
#define DT_CONFIG        0x02
#define DT_INTERFACE     0x04
#define DT_ENDPOINT      0x05
#define DT_CS_INTERFACE  0x24
#define DT_CS_ENDPOINT   0x25

// AudioControl class-specific subtypes.
#define ACS_HEADER          0x01
#define ACS_INPUT_TERMINAL  0x02
#define ACS_OUTPUT_TERMINAL 0x03
#define ACS_MIXER_UNIT      0x04
#define ACS_SELECTOR_UNIT   0x05
#define ACS_FEATURE_UNIT    0x06
#define ACS_PROCESSING_UNIT 0x07
#define ACS_EXTENSION_UNIT  0x08

// Whether we are inside an AudioControl or an AudioStreaming interface.
// CS_INTERFACE subtypes mean different things in each, and they collide
// numerically, so the walk tracks which one it is in. This used to be a
// file-scope global in the dumper; it is per-walk state now.
// The 0404's interface 3 is a third kind, MIDIStreaming (USB-MIDI 1.0), with
// subtypes of its own again.
typedef enum { CTX_UNKNOWN = 0, CTX_AC = 1, CTX_AS = 2, CTX_MS = 3 } iface_ctx_t;

typedef struct {
    EmuDescEmitFn emit;
    void*         ctx;
    iface_ctx_t   iface_ctx;
} DescState;

#define EMIT(...) s->emit(s->ctx, __VA_ARGS__)

static void hex_dump(DescState* s, const uint8_t* p, size_t len, const char* prefix) {
    size_t i;
    for (i = 0; i < len; i++) {
        if (i % 16 == 0) EMIT("\n%s", prefix);
        EMIT("%02X ", p[i]);
    }
    EMIT("\n");
}

static const char* xfer_name(uint8_t a) {
    switch (a & 0x03) {
        case 0: return "Control";
        case 1: return "Isochronous";
        case 2: return "Bulk";
        case 3: return "Interrupt";
    }
    return "?";
}
static const char* iso_sync_name(uint8_t a) {
    switch ((a >> 2) & 0x03) {
        case 0: return "NoSync";
        case 1: return "Asynchronous";
        case 2: return "Adaptive";
        case 3: return "Synchronous";
    }
    return "?";
}
static const char* iso_usage_name(uint8_t a) {
    switch ((a >> 4) & 0x03) {
        case 0: return "Data";
        case 1: return "Feedback";
        case 2: return "ImplicitFeedbackData";
        case 3: return "Reserved";
    }
    return "?";
}

static void dump_iface(DescState* s, const uint8_t* p) {
    EMIT("\n  --- Interface Descriptor ---\n");
    // THE DEVICE'S bLength BOUNDS EVERY READ (audit 2 E2): the walk only
    // guarantees a descriptor ends inside the blob, so a short one at its
    // end was read past. Shown raw instead.
    if (p[0] < 9) { EMIT("    ! too short (bLength %u):", p[0]); hex_dump(s, p, p[0], "      "); return; }
    EMIT("    bInterfaceNumber   : %u\n", p[2]);
    EMIT("    bAlternateSetting  : %u\n", p[3]);
    EMIT("    bNumEndpoints      : %u\n", p[4]);
    EMIT("    bInterfaceClass    : 0x%02X%s\n", p[5],
        p[5] == 0x01 ? " (AUDIO)" : p[5] == 0xFF ? " (vendor-specific)" : "");
    EMIT("    bInterfaceSubClass : 0x%02X%s\n", p[6],
        p[6] == 0x01 ? " (AUDIOCONTROL)" : p[6] == 0x02 ? " (AUDIOSTREAMING)" : p[6] == 0x03 ? " (MIDISTREAMING)" : "");
    EMIT("    bInterfaceProtocol : 0x%02X\n", p[7]);
    EMIT("    iInterface         : %u\n", p[8]);

    // Some E-mu firmwares advertise class=0xFF (vendor-specific) with
    // standard AC/AS subclass values, so key context tracking off the
    // subclass alone instead of insisting on class=0x01 (AUDIO).
    s->iface_ctx = (p[6] == 0x01) ? CTX_AC :
                   (p[6] == 0x02) ? CTX_AS :
                   (p[6] == 0x03) ? CTX_MS : CTX_UNKNOWN;
}

static void dump_endpoint(DescState* s, const uint8_t* p) {
    uint8_t addr, attr;
    uint16_t mps;
    EMIT("    --- Endpoint Descriptor ---\n");
    if (p[0] < 7) { EMIT("      ! too short (bLength %u):", p[0]); hex_dump(s, p, p[0], "        "); return; }
    addr = p[2];
    attr = p[3];
    mps  = (uint16_t)(p[4] | (p[5] << 8));
    EMIT("      bEndpointAddress : 0x%02X (EP %u %s)\n", addr, addr & 0x0F, (addr & 0x80) ? "IN" : "OUT");
    EMIT("      bmAttributes     : 0x%02X (xfer=%s, sync=%s, usage=%s)\n",
         attr, xfer_name(attr), iso_sync_name(attr), iso_usage_name(attr));
    EMIT("      wMaxPacketSize   : %u\n", mps);
    EMIT("      bInterval        : %u\n", p[6]);
    if (p[0] >= 9) {
        EMIT("      bRefresh         : %u\n", p[7]);
        EMIT("      bSynchAddress    : 0x%02X\n", p[8]);
    }
}

// Decode an AS_GENERAL descriptor (CS_INTERFACE subtype=1 inside an AS
// interface). Different schema from AC HEADER even though they share
// the numeric subtype.
static void decode_as_general(DescState* s, const uint8_t* p) {
    if (p[0] < 7) return;
    EMIT("      bTerminalLink    : %u\n", p[3]);
    EMIT("      bDelay           : %u (frames)\n", p[4]);
    EMIT("      wFormatTag       : 0x%04X%s\n",
         p[5] | (p[6] << 8),
         (p[5] | (p[6] << 8)) == 0x0001 ? "  (PCM)" : "");
}

// Decode a FORMAT_TYPE (CS_INTERFACE subtype=2 inside AS) descriptor.
// FORMAT_TYPE I (the only kind on these E-mu devices) lists supported
// sample rates - either continuous range or a discrete set.
static void decode_format_type(DescState* s, const uint8_t* p) {
    if (p[0] < 8) return;
    uint8_t bFormatType    = p[3];
    uint8_t bNrChannels    = p[4];
    uint8_t bSubframeSize  = p[5];
    uint8_t bBitResolution = p[6];
    uint8_t bSamFreqType   = p[7];
    EMIT("      bFormatType      : %u%s\n", bFormatType,
         bFormatType == 1 ? "  (FORMAT_TYPE_I PCM)" : "");
    EMIT("      bNrChannels      : %u\n", bNrChannels);
    EMIT("      bSubframeSize    : %u (bytes per sample)\n", bSubframeSize);
    EMIT("      bBitResolution   : %u\n", bBitResolution);
    EMIT("      bSamFreqType     : %u%s\n", bSamFreqType,
         bSamFreqType == 0 ? "  (continuous range)" : "  (discrete count)");
    if (bSamFreqType == 0 && p[0] >= 14) {
        uint32_t lo = (uint32_t)(p[8]  | (p[9]  << 8) | (p[10] << 16));
        uint32_t hi = (uint32_t)(p[11] | (p[12] << 8) | (p[13] << 16));
        EMIT("      tLowerSamFreq    : %u Hz\n", lo);
        EMIT("      tUpperSamFreq    : %u Hz\n", hi);
    } else if (bSamFreqType > 0) {
        int i;
        for (i = 0; i < bSamFreqType && (8 + i*3 + 2) < p[0]; i++) {
            uint32_t r = (uint32_t)(p[8 + i*3] | (p[8 + i*3 + 1] << 8) | (p[8 + i*3 + 2] << 16));
            EMIT("      tSamFreq[%d]      : %u Hz\n", i, r);
        }
    }
}

// Decode a FEATURE_UNIT bmaControls bitmap. UAC1 spec ch.4.3.2.5.
static void decode_feature_unit(DescState* s, const uint8_t* p) {
    static const char* uac_ctrl_names[16] = {
        "Mute", "Volume", "Bass", "Mid", "Treble", "GraphicEQ", "AGC",
        "Delay", "BassBoost", "Loudness", "?10", "?11", "?12", "?13", "?14", "?15"
    };
    uint8_t bUnitID, bSourceID, bControlSize;
    int n_groups, g, b;

    if (p[0] < 7) return;
    bUnitID      = p[3];
    bSourceID    = p[4];
    bControlSize = p[5];
    if (bControlSize == 0) return;
    n_groups = (p[0] - 7) / bControlSize;
    EMIT("      bUnitID          : %u\n", bUnitID);
    EMIT("      bSourceID        : %u\n", bSourceID);
    EMIT("      bControlSize     : %u (bytes per channel-group)\n", bControlSize);
    for (g = 0; g < n_groups; g++) {
        const uint8_t* ctl = p + 6 + g * bControlSize;
        uint16_t bits = 0;
        int first = 1;
        EMIT("      bmaControls(%d)   :", g);
        for (b = 0; b < bControlSize; b++) EMIT(" 0x%02X", ctl[b]);
        // Decode bits across the control bytes, low byte first.
        if (bControlSize >= 1) bits = ctl[0];
        if (bControlSize >= 2) bits |= (uint16_t)ctl[1] << 8;
        EMIT("   [");
        for (b = 0; b < 16; b++) {
            if (bits & (1u << b)) {
                EMIT("%s%s", first ? "" : ",", uac_ctrl_names[b]);
                first = 0;
            }
        }
        EMIT("]%s\n", g == 0 ? "  (master)" : "  (per-channel)");
    }
    if (p[0] >= 7 + n_groups * bControlSize) {
        EMIT("      iFeature         : %u\n", p[6 + n_groups * bControlSize]);
    }
}

// MIDIStreaming class-specific interface descriptors (USB-MIDI 1.0, 6.1.2).
static void dump_cs_midi(DescState* s, const uint8_t* p) {
    const uint8_t sub = p[2];
    EMIT("    --- CS_INTERFACE bDescriptorSubtype=0x%02X %s\n", sub,
         sub == 0x01 ? "(MS_HEADER)" : sub == 0x02 ? "(MIDI_IN_JACK)" : sub == 0x03 ? "(MIDI_OUT_JACK)" :
         sub == 0x04 ? "(ELEMENT)" : "(MS unknown)");
    if (sub == 0x01 && p[0] >= 7) {
        EMIT("      bcdMSC           : 0x%04X\n", p[3] | (p[4] << 8));
        EMIT("      wTotalLength     : %u\n", p[5] | (p[6] << 8));
    }
    if ((sub == 0x02 || sub == 0x03) && p[0] >= 6) {
        EMIT("      bJackType        : %u (%s)\n", p[3], p[3] == 1 ? "embedded" : p[3] == 2 ? "external" : "?");
        EMIT("      bJackID          : %u\n", p[4]);
    }
    if (sub == 0x03 && p[0] >= 7) {
        int i;
        EMIT("      bNrInputPins     : %u\n", p[5]);
        for (i = 0; i < p[5] && 7 + 2 * i < p[0]; i++)     // bounded by bLength (E2)
            EMIT("      baSourceID[%d]    : %u (pin %u)\n", i, p[6 + 2 * i], p[7 + 2 * i]);
    }
    EMIT("      raw bytes        :");
    hex_dump(s, p, p[0], "        ");
}

static void dump_cs_interface(DescState* s, const uint8_t* p) {
    uint8_t sub = p[2];
    const char* label = "(unknown)";
    int decoded_in_as = 0;
    if (s->iface_ctx == CTX_MS) { dump_cs_midi(s, p); return; }
    if (s->iface_ctx == CTX_AS) {
        switch (sub) {
            case 0x01: label = "(AS_GENERAL)";  decoded_in_as = 1; break;
            case 0x02: label = "(FORMAT_TYPE)"; decoded_in_as = 1; break;
            case 0x03: label = "(FORMAT_SPECIFIC)"; break;
            default:   label = "(AS unknown)";  break;
        }
    } else { // AC or unknown - default to AC schema
        switch (sub) {
            case ACS_HEADER:          label = "(AC HEADER)"; break;
            case ACS_INPUT_TERMINAL:  label = "(AC INPUT_TERMINAL)"; break;
            case ACS_OUTPUT_TERMINAL: label = "(AC OUTPUT_TERMINAL)"; break;
            case ACS_MIXER_UNIT:      label = "(AC MIXER_UNIT)"; break;
            case ACS_SELECTOR_UNIT:   label = "(AC SELECTOR_UNIT)"; break;
            case ACS_FEATURE_UNIT:    label = "(AC FEATURE_UNIT)"; break;
            case ACS_PROCESSING_UNIT: label = "(AC PROCESSING_UNIT)"; break;
            case ACS_EXTENSION_UNIT:  label = "(AC EXTENSION_UNIT)"; break;
            default:                  label = "(AC unknown)"; break;
        }
    }
    EMIT("    --- CS_INTERFACE bDescriptorSubtype=0x%02X %s\n", sub, label);

    if (decoded_in_as) {
        if (sub == 0x01) decode_as_general(s, p);
        if (sub == 0x02) decode_format_type(s, p);
    } else {
        if (sub == ACS_HEADER && p[0] >= 9) {
            uint16_t bcd  = (uint16_t)(p[3] | (p[4] << 8));
            uint16_t wtot = (uint16_t)(p[5] | (p[6] << 8));
            int i;
            EMIT("      bcdADC           : 0x%04X\n", bcd);
            EMIT("      wTotalLength     : %u\n", wtot);
            EMIT("      bInCollection    : %u\n", p[7]);
            for (i = 0; i < p[7] && (8 + i) < p[0]; i++)
                EMIT("      baInterfaceNr[%d] : %u\n", i, p[8 + i]);
        }
        if (sub == ACS_INPUT_TERMINAL && p[0] >= 12) {
            EMIT("      bTerminalID      : %u\n", p[3]);
            EMIT("      wTerminalType    : 0x%04X\n", p[4] | (p[5] << 8));
            EMIT("      bAssocTerminal   : %u\n", p[6]);
            EMIT("      bNrChannels      : %u\n", p[7]);
            EMIT("      wChannelConfig   : 0x%04X\n", p[8] | (p[9] << 8));
            EMIT("      iChannelNames    : %u\n", p[10]);
            EMIT("      iTerminal        : %u\n", p[11]);
        }
        if (sub == ACS_OUTPUT_TERMINAL && p[0] >= 9) {
            EMIT("      bTerminalID      : %u\n", p[3]);
            EMIT("      wTerminalType    : 0x%04X\n", p[4] | (p[5] << 8));
            EMIT("      bAssocTerminal   : %u\n", p[6]);
            EMIT("      bSourceID        : %u\n", p[7]);
            EMIT("      iTerminal        : %u\n", p[8]);
        }
        if (sub == ACS_FEATURE_UNIT) decode_feature_unit(s, p);
        if (sub == ACS_EXTENSION_UNIT && p[0] >= 13) {
            uint8_t unitId = p[3];
            uint8_t npins;
            int i, off;
            EMIT("      bUnitID          : %u%s\n", unitId,
                 (unitId == 12) ? "  *** UNIT 12 - sample-rate Extension Unit per ALSA ***" : "");
            EMIT("      wExtensionCode   : 0x%04X\n", p[4] | (p[5] << 8));
            npins = p[6];
            EMIT("      bNrInPins        : %u\n", npins);
            // Up to 255 pins, bounded by bLength (audit 2 E2).
            for (i = 0; i < npins && 7 + i < p[0]; i++)
                EMIT("      baSourceID[%d]    : %u\n", i, p[7 + i]);
            off = 7 + npins;
            if (off + 5 <= p[0]) {
                uint8_t cs;
                EMIT("      bNrChannels      : %u\n", p[off]);
                EMIT("      wChannelConfig   : 0x%04X\n", p[off+1] | (p[off+2] << 8));
                EMIT("      iChannelNames    : %u\n", p[off+3]);
                cs = p[off+4];
                EMIT("      bControlSize     : %u\n", cs);
                EMIT("      bmControls       :");
                for (i = 0; i < cs && (off + 5 + i) < p[0]; i++) EMIT(" 0x%02X", p[off + 5 + i]);
                EMIT("    <-- bit positions = control selectors for SET_CUR\n");
            }
        }
        if (sub == ACS_MIXER_UNIT && p[0] >= 6) {
            uint8_t npins;
            int i;
            EMIT("      bUnitID          : %u\n", p[3]);
            npins = p[4];
            EMIT("      bNrInPins        : %u\n", npins);
            for (i = 0; i < npins && 5 + i < p[0]; i++)     // bounded by bLength (E2)
                EMIT("      baSourceID[%d]    : %u\n", i, p[5 + i]);
        }
    }
    EMIT("      raw bytes        :");
    hex_dump(s, p, p[0], "        ");
}

static void dump_cs_endpoint(DescState* s, const uint8_t* p) {
    if (s->iface_ctx == CTX_MS) {                         // MS_GENERAL: the embedded jacks on this endpoint
        int i;
        EMIT("    --- CS_ENDPOINT bDescriptorSubtype=0x%02X (MS_GENERAL) ---\n", p[2]);
        if (p[0] >= 4) {
            EMIT("      bNumEmbMIDIJack  : %u\n", p[3]);
            for (i = 0; i < p[3] && 4 + i < p[0]; i++) EMIT("      baAssocJackID[%d] : %u\n", i, p[4 + i]);
        }
        EMIT("      raw bytes        :");
        hex_dump(s, p, p[0], "        ");
        return;
    }
    EMIT("    --- CS_ENDPOINT bDescriptorSubtype=0x%02X (UAC AS_ENDPOINT) ---\n", p[2]);
    if (p[0] >= 7) {
        EMIT("      bmAttributes     : 0x%02X\n", p[3]);
        EMIT("      bLockDelayUnits  : %u\n", p[4]);
        EMIT("      wLockDelay       : %u\n", p[5] | (p[6] << 8));
    }
    EMIT("      raw bytes        :");
    hex_dump(s, p, p[0], "        ");
}

// =====================================================================
// Public entry points.
// =====================================================================

void EmuDescFormatDevice(EmuDescEmitFn emit, void* ctx,
                         const unsigned char* dd, unsigned long bytes) {
    DescState st;
    DescState* s = &st;
    if (!emit || !dd || bytes < 18) return;
    st.emit = emit;
    st.ctx  = ctx;
    st.iface_ctx = CTX_UNKNOWN;

    EMIT("  bLength            : %u\n", dd[0]);
    EMIT("  bDescriptorType    : 0x%02X (DEVICE)\n", dd[1]);
    EMIT("  bcdUSB             : 0x%04X (USB %u.%u)\n",
         dd[2] | (dd[3] << 8), (dd[2] | (dd[3] << 8)) >> 8,
         ((dd[2] | (dd[3] << 8)) >> 4) & 0xF);
    EMIT("  bDeviceClass       : 0x%02X\n", dd[4]);
    EMIT("  bDeviceSubClass    : 0x%02X\n", dd[5]);
    EMIT("  bDeviceProtocol    : 0x%02X\n", dd[6]);
    EMIT("  bMaxPacketSize0    : %u\n", dd[7]);
    EMIT("  idVendor           : 0x%04X\n", dd[8]  | (dd[9]  << 8));
    EMIT("  idProduct          : 0x%04X\n", dd[10] | (dd[11] << 8));
    EMIT("  bcdDevice          : 0x%04X\n", dd[12] | (dd[13] << 8));
    EMIT("  iManufacturer      : %u\n", dd[14]);
    EMIT("  iProduct           : %u\n", dd[15]);
    EMIT("  iSerialNumber      : %u\n", dd[16]);
    EMIT("  bNumConfigurations : %u\n", dd[17]);
}

void EmuDescFormatConfig(EmuDescEmitFn emit, void* ctx,
                         const unsigned char* cfg, unsigned long bytes) {
    DescState st;
    DescState* s = &st;
    unsigned long i = 0;

    if (!emit || !cfg || bytes == 0) return;
    st.emit = emit;
    st.ctx  = ctx;
    st.iface_ctx = CTX_UNKNOWN;

    while (i < bytes) {
        uint8_t len  = cfg[i];
        uint8_t type = (i + 1 < bytes) ? cfg[i + 1] : 0;
        if (len == 0) {
            EMIT("  ! zero-length descriptor at offset %lu, stopping\n", i);
            break;
        }
        if (i + len > bytes) {
            EMIT("  ! descriptor at offset %lu runs past the blob, stopping\n", i);
            break;
        }
        switch (type) {
            case DT_CONFIG:
                EMIT("--- CONFIGURATION ---\n");
                if (len < 9) {          // bounded by bLength (audit 2 E2)
                    EMIT("  ! too short (bLength %u):", len);
                    hex_dump(s, &cfg[i], len, "    ");
                    break;
                }
                EMIT("  wTotalLength        : %u\n", cfg[i+2] | (cfg[i+3] << 8));
                EMIT("  bNumInterfaces      : %u\n", cfg[i+4]);
                EMIT("  bConfigurationValue : %u\n", cfg[i+5]);
                EMIT("  iConfiguration      : %u\n", cfg[i+6]);
                EMIT("  bmAttributes        : 0x%02X\n", cfg[i+7]);
                EMIT("  bMaxPower           : %u (%u mA)\n", cfg[i+8], cfg[i+8]*2);
                break;
            case DT_INTERFACE:    dump_iface(s, &cfg[i]); break;
            case DT_ENDPOINT:     dump_endpoint(s, &cfg[i]); break;
            case DT_CS_INTERFACE: dump_cs_interface(s, &cfg[i]); break;
            case DT_CS_ENDPOINT:  dump_cs_endpoint(s, &cfg[i]); break;
            default:
                EMIT("    --- Other type=0x%02X len=%u ---", type, len);
                hex_dump(s, &cfg[i], len, "      ");
                break;
        }
        i += len;
    }
}

// =====================================================================
// The probe: the sections that must ask the device.
// =====================================================================

#define DT_STRING 0x03

// Hex with an ASCII gutter. Hex FIRST is the point: an ASCII-only view of
// an erased string shows a row of '?' and hides that every byte is 0xFF,
// which is exactly how two erased serials went unexplained for an hour.
static void probe_hex(DescState* s, const uint8_t* p, int n, const char* indent) {
    int i, j;
    for (i = 0; i < n; i += 16) {
        EMIT("%s%04X  ", indent, i);
        for (j = 0; j < 16; j++) {
            if (i + j < n) EMIT("%02X ", p[i + j]);
            else           EMIT("   ");
            if (j == 7) EMIT(" ");
        }
        EMIT(" |");
        for (j = 0; j < 16 && i + j < n; j++) {
            uint8_t c = p[i + j];
            EMIT("%c", (c >= 0x20 && c < 0x7F) ? (char)c : '.');
        }
        EMIT("|\n");
    }
}

static void probe_strings(DescState* s, EmuDescReadFn read, void* io,
                          const uint8_t* dd) {
    uint8_t  buf[512];
    int      got, i, idx;
    uint16_t langid = 0x0409;

    EMIT("\n=== Supported String Languages ===\n");
    got = read(io, 0x80, 0x06, (uint16_t)((DT_STRING << 8) | 0), 0, buf, 255);
    if (got < 4 || buf[1] != DT_STRING || buf[0] < 4) {
        EMIT("  (string descriptor 0 unavailable - assuming 0x0409)\n");
    } else {
        int n = (buf[0] - 2) / 2;
        for (i = 0; i < n; i++) {
            uint16_t id = (uint16_t)(buf[2 + i*2] | (buf[2 + i*2 + 1] << 8));
            if (i == 0) langid = id;
            EMIT("  LANGID 0x%04X%s\n", id,
                 id == 0x0409 ? "  (en-US)" :
                 id == 0x0809 ? "  (en-GB)" :
                 id == 0x0407 ? "  (de-DE)" :
                 id == 0x040C ? "  (fr-FR)" :
                 id == 0x0411 ? "  (ja-JP)" : "");
        }
    }

    EMIT("\n=== String Descriptors ===\n");
    EMIT("  device declares iManufacturer=%u iProduct=%u iSerialNumber=%u\n",
         dd ? dd[14] : 0, dd ? dd[15] : 0, dd ? dd[16] : 0);
    // Past the three the device descriptor names: a string can exist at an
    // index nothing points at, and a named index can be missing.
    for (idx = 1; idx <= 7; idx++) {
        const char* role = "";
        if (dd) {
            if (idx == dd[14])      role = "  <- iManufacturer";
            else if (idx == dd[15]) role = "  <- iProduct";
            else if (idx == dd[16]) role = "  <- iSerialNumber";
        }
        // 255 in one shot, never a two-stage read: this firmware answers a
        // 2-byte request with bLength=2 even when the real string is 76
        // bytes, so "ask for the header, then ask for bLength" reads EVERY
        // string on this hardware as empty.
        got = read(io, 0x80, 0x06, (uint16_t)((DT_STRING << 8) | idx), langid,
                   buf, 255);
        if (got <= 0) {
            EMIT("\n  index %u%s : <stalled / no such string>\n", idx, role);
            continue;
        }
        EMIT("\n  index %u%s : %d bytes, bLength=%u type=0x%02X%s\n",
             idx, role, got, buf[0], buf[1],
             (buf[0] & 1) ? "   ** ODD bLength: malformed, Windows rejects it **" : "");
        probe_hex(s, buf, got, "    ");
        EMIT("    text: \"");
        for (i = 2; i + 1 < got; i += 2) {
            uint16_t w = (uint16_t)(buf[i] | (buf[i+1] << 8));
            EMIT("%c", (w >= 0x20 && w < 0x7F) ? (char)w : '?');
        }
        EMIT("\"\n");
    }
}

static void probe_optional(DescState* s, EmuDescReadFn read, void* io,
                           uint8_t type, const char* label) {
    uint8_t buf[512];
    int got;
    EMIT("\n=== %s Descriptor ===\n", label);
    got = read(io, 0x80, 0x06, (uint16_t)(type << 8), 0, buf, 255);
    if (got <= 0) {
        EMIT("  (not supported / device returned STALL)\n");
        return;
    }
    EMIT("  %d bytes:\n", got);
    probe_hex(s, buf, got, "    ");
}

// The vendor firmware block. Not a descriptor at all - a vendor control
// read with recipient OTHER, which is why no standard walk finds it - but
// it belongs in the probe for the same reason the strings do: it can only
// be had by asking the device. The request, the decode and what each box
// answered are in engine/emusbk_fwinfo.h.
static void probe_firmware(DescState* s, EmuDescReadFn read, void* io) {
    uint8_t buf[EMU_FWINFO_LENGTH];
    EmuFirmwareInfo fw;
    int got;

    EMIT("\n=== Firmware Information (vendor %02X/%02X, wLength %u) ===\n",
         (unsigned)EMU_FWINFO_BMREQUESTTYPE, (unsigned)EMU_FWINFO_BREQUEST,
         (unsigned)EMU_FWINFO_LENGTH);
    memset(buf, 0, sizeof(buf));
    got = read(io, (unsigned char)EMU_FWINFO_BMREQUESTTYPE,
               (unsigned char)EMU_FWINFO_BREQUEST,
               (unsigned short)EMU_FWINFO_WVALUE,
               (unsigned short)EMU_FWINFO_WINDEX,
               buf, (unsigned short)EMU_FWINFO_LENGTH);
    if (got <= 0) {
        EMIT("  (device returned STALL - no firmware block)\n");
        return;
    }
    EmuFirmwareDecode(buf, (unsigned)got, &fw);
    EMIT("  %d bytes:\n", got);
    probe_hex(s, buf, got, "    ");
    if (!fw.valid) {
        EMIT("  too short to decode (needs 8 bytes for version + date)\n");
        return;
    }
    // 0.00 is a real answer on the 0204. Print what the device said.
    EMIT("  Firmware version : %d.%02d        (raw %04X)\n",
         fw.major, fw.minor, fw.version_raw);
    if (fw.date_raw)
        EMIT("  Firmware built   : %02d.%02d.%02d    (raw %04X, DOS-packed, epoch 2000)\n",
             fw.day, fw.month, fw.year % 100, fw.date_raw);
    else
        EMIT("  Firmware built   : (not reported)\n");
}

// Extension units, straight out of the config blob. The dumper reads these
// from its full topology graph; everything the sweep needs - unit id, the
// interface it sits on, ext code, channel count, bmControls - is in the
// descriptor itself, so no graph is required.
static void probe_extension_units(DescState* s, EmuDescReadFn read, void* io,
                                  const uint8_t* cfg, unsigned long cfg_bytes) {
    static const char* const req_name[4] = { "GET_CUR", "GET_MIN", "GET_MAX", "GET_RES" };
    static const uint8_t     req_code[4] = { 0x81, 0x82, 0x83, 0x84 };
    unsigned long i = 0;
    uint8_t iface = 0;
    int found_any = 0;

    EMIT("\n=== Extension Unit Probe ===\n");
    while (i + 2 <= cfg_bytes) {
        uint8_t len = cfg[i], type = cfg[i+1];
        if (len == 0 || i + len > cfg_bytes) break;
        if (type == DT_INTERFACE && len >= 9) iface = cfg[i+2];
        if (type == DT_CS_INTERFACE && len >= 13 && cfg[i+2] == ACS_EXTENSION_UNIT) {
            const uint8_t* p = &cfg[i];
            uint8_t  unit_id = p[3];
            uint16_t extcode = (uint16_t)(p[4] | (p[5] << 8));
            uint8_t  npins   = p[6];
            int      off     = 7 + npins;
            if (off + 5 <= p[0]) {
                uint8_t nch   = p[off];
                uint8_t csize = p[off+4];
                int byte_i, b, r, cn;
                found_any = 1;
                EMIT("\n  Entity %u on interface %u  (ext=0x%04X, %uch)%s:\n",
                     unit_id, iface, extcode, nch,
                     unit_id == 12 ? "  (ALSA sample-rate ExtensionUnit)" : "");
                for (byte_i = 0; byte_i < csize && byte_i < 4 &&
                                 off + 5 + byte_i < p[0]; byte_i++) {   // bLength (E2)
                    uint8_t ctrl = p[off + 5 + byte_i];
                    for (b = 0; b < 8; b++) {
                        uint8_t cs;
                        if (!(ctrl & (1u << b))) continue;
                        cs = (uint8_t)(byte_i * 8 + b + 1);
                        EMIT("    Selector 0x%02X:\n", cs);
                        for (cn = 0; cn <= nch && cn <= 4; cn++) {
                            int printed_hdr = (cn == 0);
                            if (cn == 0) EMIT("      CN=0 (master):\n");
                            for (r = 0; r < 4; r++) {
                                uint8_t rb[8];
                                int got, k;
                                memset(rb, 0, sizeof(rb));
                                got = read(io, 0xA1, req_code[r],
                                           (uint16_t)((cs << 8) | cn),
                                           (uint16_t)((unit_id << 8) | iface),
                                           rb, 4);
                                // Per-channel almost always STALLs, so only
                                // a channel that answers earns its heading.
                                if (cn != 0 && got <= 0) continue;
                                if (!printed_hdr) {
                                    EMIT("      CN=%d:\n", cn);
                                    printed_hdr = 1;
                                }
                                if (got <= 0) {
                                    EMIT("        %-7s : <stalled / not supported>\n",
                                         req_name[r]);
                                } else {
                                    EMIT("        %-7s :", req_name[r]);
                                    for (k = 0; k < got; k++) EMIT(" %02X", rb[k]);
                                    EMIT("\n");
                                }
                            }
                        }
                    }
                }
            }
        }
        i += len;
    }
    if (!found_any) EMIT("  (no extension units in the configuration)\n");
}

void EmuDescFormatProbe(EmuDescEmitFn emit, void* ctx,
                        EmuDescReadFn read, void* io,
                        const unsigned char* dd,
                        const unsigned char* cfg, unsigned long cfg_bytes) {
    DescState st;
    DescState* s = &st;
    if (!emit || !read) return;
    st.emit = emit;
    st.ctx  = ctx;
    st.iface_ctx = CTX_UNKNOWN;

    probe_strings(s, read, io, dd);
    probe_optional(s, read, io, 0x06, "Device Qualifier");
    probe_optional(s, read, io, 0x07, "Other Speed Configuration");
    probe_optional(s, read, io, 0x0F, "BOS");
    probe_firmware(s, read, io);
    if (cfg && cfg_bytes) probe_extension_units(s, read, io, cfg, cfg_bytes);
}
