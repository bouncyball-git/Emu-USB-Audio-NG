// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

/*
 * dump.c (emusbk edition) - descriptor dumper for E-mu USB devices.
 *
 * Replaces the earlier libusbK build. Uses the emusbk kernel driver's
 * own IOCTLs (EMUSBK_IOCTL_GET_DEVICE_DESCRIPTOR / GET_CONFIG_DESCRIPTOR
 * / CONTROL_TRANSFER) so the same INF that ships with the audio stack
 * (emusbk_usb.inf binding emusbk_usb.sys) covers this tool too. No libusbK,
 * no extra dev-kit dependency.
 *
 * Supports all 4 E-mu USB family PIDs:
 *   0x3F02  E-mu 0202 USB
 *   0x3F04  E-mu 0404 USB
 *   0x3F0A  E-mu Tracker Pre USB
 *   0x3F19  E-mu 0204 USB
 *
 * Build: build.ps1
 * Run:   dump.exe                       (prints to stdout)
 *        dump.exe > descriptors.txt      (capture to file)
 */

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>

// INITGUID + devpkey.h instantiates DEVPKEY_Device_DeviceDesc /
// _FriendlyName / _InstanceId so we can query PnP friendly names and
// the full device-instance ID for parity with the libusbK edition's
// header line.
#define INITGUID
#include <initguid.h>
#include <cfgmgr32.h>
#include <devpkey.h>

#include "../../../engine/emusbk_engine.h"
#include "../../../engine/emusbk_descfmt.h"
#include "../../kernel/transport/emusbk_ioctl.h"

#include <stdarg.h>

// The descriptor decoders emit through a callback so the panel can send
// them somewhere other than stdout. Here, stdout is exactly what we want.
static void DescEmit(void* ctx, const char* fmt, ...) {
    va_list ap;
    (void)ctx;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
}

#define DT_DEVICE        0x01
#define DT_CONFIG        0x02
#define DT_STRING        0x03
#define DT_INTERFACE     0x04
#define DT_ENDPOINT      0x05
#define DT_HID           0x21
#define DT_CS_INTERFACE  0x24
#define DT_CS_ENDPOINT   0x25

#define ACS_HEADER          0x01
#define ACS_INPUT_TERMINAL  0x02
#define ACS_OUTPUT_TERMINAL 0x03
#define ACS_MIXER_UNIT      0x04
#define ACS_SELECTOR_UNIT   0x05
#define ACS_FEATURE_UNIT    0x06
#define ACS_PROCESSING_UNIT 0x07
#define ACS_EXTENSION_UNIT  0x08

// Standard USB control-transfer requests / language ID.
#define USB_REQ_GET_DESCRIPTOR  0x06
#define USB_LANGID_EN_US        0x0409
#define USB_BMREQ_DEV_TO_HOST   0x80   // IN, Standard, Device

// =====================================================================
// PnP property helpers - needed to recover the per-device friendly
// description and full device-instance ID that the original libusbK
// build pulled from KLST_DEVINFO_HANDLE. CM_Get_Device_Interface_*
// queries the device-interface object (the \\?\... path), which then
// resolves to the parent devnode for the description.
// =====================================================================

// Read DEVPKEY_Device_InstanceId of the parent devnode for a given
// device-interface path. Output is the full PnP device ID, e.g.
// "USB\VID_041E&PID_3F19\6&abc&11&0000". Returns 1 on success.
static int CmGetDeviceInstanceId(const wchar_t* iface_path,
                                 wchar_t* out, size_t out_chars) {
    out[0] = 0;
    DEVPROPTYPE type = 0;
    ULONG sz = (ULONG)(out_chars * sizeof(wchar_t));
    CONFIGRET cr = CM_Get_Device_Interface_PropertyW(
        iface_path, &DEVPKEY_Device_InstanceId, &type,
        (PBYTE)out, &sz, 0);
    if (cr != CR_SUCCESS || type != DEVPROP_TYPE_STRING) {
        out[0] = 0;
        return 0;
    }
    return 1;
}

// Read a string DEVPKEY (e.g. DeviceDesc / FriendlyName) for the
// devnode whose PnP instance ID is `instance_id`. Returns 1 on
// success.
static int CmGetDevNodeStringProp(const wchar_t* instance_id,
                                  const DEVPROPKEY* key,
                                  wchar_t* out, size_t out_chars) {
    out[0] = 0;
    DEVINST dn;
    CONFIGRET cr = CM_Locate_DevNodeW(&dn, (DEVINSTID_W)instance_id,
                                       CM_LOCATE_DEVNODE_NORMAL);
    if (cr != CR_SUCCESS) return 0;
    DEVPROPTYPE type = 0;
    ULONG sz = (ULONG)(out_chars * sizeof(wchar_t));
    cr = CM_Get_DevNode_PropertyW(dn, key, &type, (PBYTE)out, &sz, 0);
    if (cr != CR_SUCCESS || type != DEVPROP_TYPE_STRING) {
        out[0] = 0;
        return 0;
    }
    return 1;
}

// Read a multi-string DEVPKEY (REG_MULTI_SZ-like list) into a heap
// buffer. Caller frees with HeapFree(GetProcessHeap(), 0, *out_buf).
// Returns the byte length of the buffer on success, 0 on failure.
// The buffer contains a sequence of null-terminated wchar_t strings
// terminated by a final extra null.
static ULONG CmGetDevNodeStringList(const wchar_t* instance_id,
                                    const DEVPROPKEY* key,
                                    wchar_t** out_buf) {
    *out_buf = NULL;
    DEVINST dn;
    CONFIGRET cr = CM_Locate_DevNodeW(&dn, (DEVINSTID_W)instance_id,
                                       CM_LOCATE_DEVNODE_NORMAL);
    if (cr != CR_SUCCESS) return 0;
    DEVPROPTYPE type = 0;
    ULONG sz = 0;
    cr = CM_Get_DevNode_PropertyW(dn, key, &type, NULL, &sz, 0);
    if (cr != CR_BUFFER_SMALL || type != DEVPROP_TYPE_STRING_LIST || sz == 0) return 0;
    wchar_t* buf = (wchar_t*)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sz);
    if (!buf) return 0;
    cr = CM_Get_DevNode_PropertyW(dn, key, &type, (PBYTE)buf, &sz, 0);
    if (cr != CR_SUCCESS) {
        HeapFree(GetProcessHeap(), 0, buf);
        return 0;
    }
    *out_buf = buf;
    return sz;
}

// Generic CM_Get_DevNode_Property reader for any fixed-size value type.
// Returns 1 on success and copies bytes into `out`.
static int CmGetDevNodeRawProp(const wchar_t* instance_id,
                               const DEVPROPKEY* key,
                               DEVPROPTYPE expected_type,
                               void* out, ULONG out_size) {
    DEVINST dn;
    CONFIGRET cr = CM_Locate_DevNodeW(&dn, (DEVINSTID_W)instance_id,
                                       CM_LOCATE_DEVNODE_NORMAL);
    if (cr != CR_SUCCESS) return 0;
    DEVPROPTYPE type = 0;
    ULONG sz = out_size;
    cr = CM_Get_DevNode_PropertyW(dn, key, &type, (PBYTE)out, &sz, 0);
    if (cr != CR_SUCCESS || type != expected_type) return 0;
    return 1;
}

static void print_string_list(const char* prefix, const wchar_t* multi_sz) {
    if (!multi_sz) { printf("%s (none)\n", prefix); return; }
    printf("%s\n", prefix);
    const wchar_t* p = multi_sz;
    while (*p) {
        printf("    %ls\n", p);
        p += wcslen(p) + 1;
    }
}

// ===== USB pipe-type names (mirrors emusbk_ioctl.h) =====
static const char* pipe_type_name(UCHAR t) {
    switch (t) {
        case EMUSBK_PIPE_TYPE_CONTROL:     return "Control";
        case EMUSBK_PIPE_TYPE_ISOCHRONOUS: return "Isochronous";
        case EMUSBK_PIPE_TYPE_BULK:        return "Bulk";
        case EMUSBK_PIPE_TYPE_INTERRUPT:   return "Interrupt";
        default:                           return "?";
    }
}

// Track the most-recently-seen interface descriptor so CS_INTERFACE
// decoding knows whether sub-types are AC (AudioControl) or AS
// (AudioStreaming) - same numeric sub-types have different schemas
// in each context (e.g., 0x02 = INPUT_TERMINAL in AC, FORMAT_TYPE in AS).
// Defined up here (rather than next to dump_iface where it's also used)
// because the topology builder below needs the same enum values.
typedef enum { CTX_UNKNOWN = 0, CTX_AC = 1, CTX_AS = 2 } iface_ctx_t;

// ===== UAC1 terminal-type names (USB Audio Termt 1.0 spec, Appendix A.2) =====
// Covers everything we've actually seen on the four E-mu products plus the
// common spec-defined types that *could* turn up on future hardware.
// Returns "?" for anything not in the table.
static const char* term_type_name(uint16_t t) {
    switch (t) {
        // USB streaming
        case 0x0101: return "USB streaming";
        case 0x0100: return "USB undefined";
        // Input (microphones)
        case 0x0201: return "Microphone";
        case 0x0202: return "Desktop microphone";
        case 0x0203: return "Personal microphone";
        case 0x0204: return "Omni-directional microphone";
        case 0x0205: return "Microphone array";
        case 0x0206: return "Processing microphone array";
        // Output (speakers / headphones)
        case 0x0301: return "Speaker";
        case 0x0302: return "Headphones";
        case 0x0303: return "Head-mounted display audio";
        case 0x0304: return "Desktop speaker";
        case 0x0305: return "Room speaker";
        case 0x0306: return "Communication speaker";
        case 0x0307: return "LFE";
        // Bi-directional
        case 0x0401: return "Handset";
        case 0x0402: return "Headset";
        case 0x0403: return "Speakerphone";
        // Telephony
        case 0x0501: return "Phone line";
        case 0x0502: return "Telephone";
        case 0x0503: return "Down line phone";
        // External (line jacks, S/PDIF, ADAT, ...)
        case 0x0601: return "Line connector";
        case 0x0602: return "S/PDIF";
        case 0x0603: return "1394 DA stream";
        case 0x0604: return "1394 DV stream soundtrack";
        case 0x0605: return "ADAT lightpipe";
        case 0x0606: return "TDIF";
        case 0x0607: return "MADI";
        // Embedded function
        case 0x0703: return "CD player";
        case 0x0704: return "DAT";
        case 0x0705: return "DCC";
        case 0x0706: return "MiniDisk";
        case 0x0707: return "Analog tape";
        case 0x0708: return "Phonograph";
        case 0x0709: return "VCR audio";
        case 0x070A: return "Video disc audio";
        case 0x070B: return "DVD audio";
        case 0x070C: return "TV tuner audio";
        case 0x070D: return "Satellite receiver audio";
        case 0x070E: return "Cable tuner audio";
        case 0x070F: return "DSS audio";
        case 0x0710: return "Radio receiver";
        case 0x0711: return "Radio transmitter";
        case 0x0712: return "Multi-track recorder";
        case 0x0713: return "Synthesizer";
        default:     return "?";
    }
}

// ===== AC topology - single representation of every terminal/unit =====
// Built once from the config blob and reused by both the topology
// renderer and the Extension-Unit probe so the two stay consistent.
//
// Indexed by node ID (0..255). All terminal IDs and unit IDs share the
// same numeric namespace per UAC1 spec, so a single 256-entry table is
// enough. nodes[id].kind == TK_NONE means "no entity has this ID".
typedef enum {
    TK_NONE       = 0,
    TK_IN_TERM    = 1,   // ACS_INPUT_TERMINAL
    TK_OUT_TERM   = 2,   // ACS_OUTPUT_TERMINAL
    TK_MIXER      = 3,   // ACS_MIXER_UNIT
    TK_SELECTOR   = 4,   // ACS_SELECTOR_UNIT
    TK_FEATURE    = 5,   // ACS_FEATURE_UNIT
    TK_PROCESSING = 6,   // ACS_PROCESSING_UNIT
    TK_EXTENSION  = 7,   // ACS_EXTENSION_UNIT
} TopoKind;

typedef struct {
    uint8_t  id;            // bUnitID or bTerminalID (0 if TK_NONE)
    TopoKind kind;
    uint8_t  iface;         // interface number this CS_INTERFACE was inside
    uint16_t term_type;     // wTerminalType (terminals only)
    uint8_t  channels;      // bNrChannels (mixers/EUs/PUs/terminals)
    uint8_t  src_count;     // # of sources fed into this node
    uint8_t  src_ids[8];    // bSourceID list
    uint16_t ext_code;      // wExtensionCode (EU only)
    uint8_t  ctrl_size;     // bControlSize (EU only)
    uint8_t  ctrl_bytes[4]; // bmControls bytes (EU only - up to 4 supported)
    int      n_selectors;   // popcount(bmControls) - convenience
} TopoNode;

static TopoNode g_topo[256];

static const char* topo_kind_name(TopoKind k) {
    switch (k) {
        case TK_IN_TERM:    return "Input Terminal";
        case TK_OUT_TERM:   return "Output Terminal";
        case TK_MIXER:      return "Mixer Unit";
        case TK_SELECTOR:   return "Selector Unit";
        case TK_FEATURE:    return "Feature Unit";
        case TK_PROCESSING: return "Processing Unit";
        case TK_EXTENSION:  return "Extension Unit";
        default:            return "?";
    }
}

// Walk every CS_INTERFACE inside an AC interface and record terminals/units
// into g_topo[]. Returns the number of nodes populated.
static int build_topology(const uint8_t* cfg, DWORD cfg_bytes) {
    memset(g_topo, 0, sizeof(g_topo));
    int n_nodes = 0;
    iface_ctx_t ctx = CTX_UNKNOWN;
    uint8_t cur_iface = 0;
    DWORD off = 0;
    while (off + 2 <= cfg_bytes) {
        uint8_t len  = cfg[off];
        uint8_t type = cfg[off + 1];
        if (len == 0 || off + len > cfg_bytes) break;
        if (type == DT_INTERFACE && len >= 9) {
            cur_iface = cfg[off + 2];
            ctx = (cfg[off + 6] == 0x01) ? CTX_AC :
                  (cfg[off + 6] == 0x02) ? CTX_AS : CTX_UNKNOWN;
            off += len;
            continue;
        }
        if (type != DT_CS_INTERFACE || ctx != CTX_AC || len < 4) {
            off += len;
            continue;
        }
        uint8_t sub = cfg[off + 2];
        TopoNode tmp; memset(&tmp, 0, sizeof(tmp));
        tmp.iface = cur_iface;

        if (sub == ACS_INPUT_TERMINAL && len >= 12) {
            tmp.id        = cfg[off + 3];
            tmp.kind      = TK_IN_TERM;
            tmp.term_type = (uint16_t)(cfg[off + 4] | (cfg[off + 5] << 8));
            tmp.channels  = cfg[off + 7];
            // input terminals have no internal source - their source is
            // the physical jack / USB stream named by term_type.
        } else if (sub == ACS_OUTPUT_TERMINAL && len >= 9) {
            tmp.id        = cfg[off + 3];
            tmp.kind      = TK_OUT_TERM;
            tmp.term_type = (uint16_t)(cfg[off + 4] | (cfg[off + 5] << 8));
            tmp.src_count = 1;
            tmp.src_ids[0] = cfg[off + 7];
        } else if (sub == ACS_MIXER_UNIT && len >= 6) {
            tmp.id        = cfg[off + 3];
            tmp.kind      = TK_MIXER;
            uint8_t npins = cfg[off + 4];
            if (npins > 8) npins = 8;
            tmp.src_count = npins;
            for (int i = 0; i < npins && (5 + i) < len; i++)
                tmp.src_ids[i] = cfg[off + 5 + i];
            int after_srcs = 5 + cfg[off + 4];
            if (after_srcs < len) tmp.channels = cfg[off + after_srcs];
        } else if (sub == ACS_SELECTOR_UNIT && len >= 6) {
            tmp.id        = cfg[off + 3];
            tmp.kind      = TK_SELECTOR;
            uint8_t npins = cfg[off + 4];
            if (npins > 8) npins = 8;
            tmp.src_count = npins;
            for (int i = 0; i < npins && (5 + i) < len; i++)
                tmp.src_ids[i] = cfg[off + 5 + i];
        } else if (sub == ACS_FEATURE_UNIT && len >= 7) {
            tmp.id        = cfg[off + 3];
            tmp.kind      = TK_FEATURE;
            tmp.src_count = 1;
            tmp.src_ids[0] = cfg[off + 4];
            tmp.ctrl_size = cfg[off + 5];
        } else if (sub == ACS_PROCESSING_UNIT && len >= 8) {
            tmp.id        = cfg[off + 3];
            tmp.kind      = TK_PROCESSING;
            uint8_t npins = cfg[off + 6];
            if (npins > 8) npins = 8;
            tmp.src_count = npins;
            for (int i = 0; i < npins && (7 + i) < len; i++)
                tmp.src_ids[i] = cfg[off + 7 + i];
        } else if (sub == ACS_EXTENSION_UNIT && len >= 13) {
            tmp.id        = cfg[off + 3];
            tmp.kind      = TK_EXTENSION;
            tmp.ext_code  = (uint16_t)(cfg[off + 4] | (cfg[off + 5] << 8));
            uint8_t npins = cfg[off + 6];
            if (npins > 8) npins = 8;
            tmp.src_count = npins;
            for (int i = 0; i < npins && (7 + i) < len; i++)
                tmp.src_ids[i] = cfg[off + 7 + i];
            int p = 7 + cfg[off + 6];
            if (p + 5 <= len) {
                tmp.channels  = cfg[off + p];
                tmp.ctrl_size = cfg[off + p + 4];
                int bm_off = p + 5;
                int n_ctrl = tmp.ctrl_size;
                if (n_ctrl > (int)sizeof(tmp.ctrl_bytes))
                    n_ctrl = (int)sizeof(tmp.ctrl_bytes);
                for (int i = 0; i < n_ctrl && (bm_off + i) < len; i++)
                    tmp.ctrl_bytes[i] = cfg[off + bm_off + i];
                // Count selectors from the bmControls bitmap.
                for (int i = 0; i < n_ctrl; i++) {
                    uint8_t b = tmp.ctrl_bytes[i];
                    while (b) { tmp.n_selectors += (b & 1); b >>= 1; }
                }
            }
        } else {
            off += len;
            continue;
        }

        if (tmp.id != 0 && g_topo[tmp.id].kind == TK_NONE) {
            g_topo[tmp.id] = tmp;
            n_nodes++;
        }
        off += len;
    }
    return n_nodes;
}

// Pretty-print one node summary to stdout. Used both in the node table and
// as the body of the back-trace chain output.
static void render_node_summary(uint8_t id) {
    const TopoNode* n = &g_topo[id];
    if (n->kind == TK_NONE) { printf("?%u (undefined)", id); return; }
    const char* prefix =
        (n->kind == TK_IN_TERM || n->kind == TK_OUT_TERM) ? "T" :
        (n->kind == TK_MIXER)     ? "MU" :
        (n->kind == TK_SELECTOR)  ? "SU" :
        (n->kind == TK_FEATURE)   ? "FU" :
        (n->kind == TK_EXTENSION) ? "EU" :
        (n->kind == TK_PROCESSING)? "PU" : "U";
    printf("%s%u", prefix, id);
}

// Recursive back-walk from a node through its sources, formatted inline.
// Stops at input terminals (kind=TK_IN_TERM) and prints their term_type.
// `depth` guards against degenerate cycles - flat-out shouldn't happen
// for valid descriptors but we cap defensively.
static void render_chain(uint8_t id, int depth) {
    if (depth > 16) { printf("...?"); return; }
    const TopoNode* n = &g_topo[id];
    render_node_summary(id);
    if (n->kind == TK_NONE) return;
    if (n->kind == TK_IN_TERM) {
        printf(" [%s]", term_type_name(n->term_type));
        return;
    }
    if (n->src_count == 0) return;
    printf(" <- ");
    if (n->src_count == 1) {
        render_chain(n->src_ids[0], depth + 1);
    } else {
        printf("{");
        for (int i = 0; i < n->src_count; i++) {
            if (i) printf(", ");
            render_chain(n->src_ids[i], depth + 1);
        }
        printf("}");
    }
}

// Print the AC topology section: a per-node table and an output-terminal
// back-trace section that walks every output terminal back to its input
// terminals. Reads g_topo[] populated by build_topology().
static void dump_topology(void) {
    printf("\n=== AudioControl Topology ===\n");

    // Pass 1 - Node table, sorted by ID for deterministic output.
    printf("\n  Nodes (sorted by ID):\n");
    int any = 0;
    for (int id = 1; id < 256; id++) {
        const TopoNode* n = &g_topo[id];
        if (n->kind == TK_NONE) continue;
        any = 1;
        // Header: prefix + id, kind, key attributes
        const char* prefix =
            (n->kind == TK_IN_TERM || n->kind == TK_OUT_TERM) ? "T" :
            (n->kind == TK_MIXER)     ? "MU" :
            (n->kind == TK_SELECTOR)  ? "SU" :
            (n->kind == TK_FEATURE)   ? "FU" :
            (n->kind == TK_EXTENSION) ? "EU" :
            (n->kind == TK_PROCESSING)? "PU" : "U";
        printf("    %-3s%-3u  iface %u  %-17s",
               prefix, n->id, n->iface, topo_kind_name(n->kind));
        if (n->kind == TK_IN_TERM || n->kind == TK_OUT_TERM) {
            printf("  type=0x%04X (%s)", n->term_type, term_type_name(n->term_type));
        } else if (n->kind == TK_EXTENSION) {
            printf("  ext=0x%04X", n->ext_code);
        }
        if (n->channels) printf("  %uch", n->channels);
        if (n->kind == TK_EXTENSION) {
            printf("  selectors=[");
            int first = 1;
            for (int byte_i = 0; byte_i < n->ctrl_size && byte_i < 4; byte_i++) {
                for (int b = 0; b < 8; b++) {
                    if (n->ctrl_bytes[byte_i] & (1u << b)) {
                        if (!first) printf(",");
                        printf("0x%02X", byte_i * 8 + b + 1);
                        first = 0;
                    }
                }
            }
            printf("]");
        }
        if (n->src_count) {
            printf("  src=");
            for (int i = 0; i < n->src_count; i++) {
                if (i) printf(",");
                printf("%u", n->src_ids[i]);
            }
        }
        printf("\n");
    }
    if (!any) {
        printf("    (no AC topology found)\n");
        return;
    }

    // Pass 2 - Output-terminal back-traces. For each Output Terminal,
    // walk back through baSourceID until we hit an input terminal.
    printf("\n  Output-terminal back-traces:\n");
    for (int id = 1; id < 256; id++) {
        const TopoNode* n = &g_topo[id];
        if (n->kind != TK_OUT_TERM) continue;
        printf("    T%-3u %-22s : ", n->id, term_type_name(n->term_type));
        render_chain(n->id, 0);
        printf("\n");
    }
}

// =====================================================================
// Hardware Block Diagram - 2D rendering of the AC topology graph using
// Unicode box-drawing chars over UTF-8.
//
// Generic across any UAC1 device:
//   - Compute level (column) for each non-output node by longest path
//     from any input terminal. Output terminals are pushed to max+1.
//   - Sort rows within each column: input terminals by signal-source
//     priority (USB first, S/PDIF last); output terminals by signal-
//     sink priority (Speaker first, USB-capture last); middle nodes
//     by mean-source-row to minimise wire crossings.
//   - Per-level column widths derived from the longest descriptive
//     label at that level, so e.g. "T1 USB-IN (host playback)" doesn't
//     have to fit the same width as "EU 12".
//   - Draw edges as L-shaped paths via per-cell direction mask, then
//     pick box-drawing chars (└ ┐ ┤ ┬ ┼ ...) from the mask at render
//     time. Arrows are written explicitly as → on the cell preceding
//     destination's left edge.
// =====================================================================

// Memoized DFS - longest distance from any input terminal.
static int compute_node_level(uint8_t id, int* memo, int depth) {
    if (depth > 32) return 0;
    if (memo[id] >= 0) return memo[id];
    const TopoNode* n = &g_topo[id];
    if (n->kind == TK_NONE)    { memo[id] = 0; return 0; }
    if (n->kind == TK_IN_TERM) { memo[id] = 0; return 0; }
    int max_src = -1;
    for (int i = 0; i < n->src_count; i++) {
        int sl = compute_node_level(n->src_ids[i], memo, depth + 1);
        if (sl > max_src) max_src = sl;
    }
    int level = max_src + 1;
    if (level < 0) level = 0;
    memo[id] = level;
    return level;
}

// Forward DFS - count of output terminals reachable from `id`. Used by
// the row-sort heuristic: nodes that feed many outputs are visually
// "more important" and sort earlier (toward row 0) so the main audio
// chain ends up on a single horizontal row, with side-paths (e.g. the
// USB-capture mixer) banished to lower rows.
static int compute_downstream(uint8_t id, int* memo, int depth) {
    if (depth > 32) return 0;
    if (memo[id] >= 0) return memo[id];
    const TopoNode* n = &g_topo[id];
    if (n->kind == TK_NONE)    { memo[id] = 0; return 0; }
    if (n->kind == TK_OUT_TERM){ memo[id] = 1; return 1; }
    int total = 0;
    for (int cid = 1; cid < 256; cid++) {
        const TopoNode* cn = &g_topo[cid];
        if (cn->kind == TK_NONE) continue;
        for (int j = 0; j < cn->src_count; j++) {
            if (cn->src_ids[j] == id) {
                total += compute_downstream((uint8_t)cid, memo, depth + 1);
                break;
            }
        }
    }
    memo[id] = total;
    return total;
}

// ----- Descriptive labels (one line per node, used inline in the
// diagram - no separate legend section).
static void hw_long_label(uint8_t id, char* out, size_t outsz) {
    const TopoNode* n = &g_topo[id];
    if (n->kind == TK_IN_TERM) {
        const char* desc;
        switch (n->term_type) {
            case 0x0101: desc = "USB-IN (host playback)"; break;
            case 0x0601: desc = "Line in"; break;
            case 0x0602: desc = "S/PDIF in"; break;
            case 0x0201: case 0x0202: case 0x0203:
            case 0x0204: case 0x0205: case 0x0206:
                         desc = "Microphone in"; break;
            case 0x0605: desc = "ADAT in"; break;
            default:     desc = term_type_name(n->term_type); break;
        }
        snprintf(out, outsz, "T%u %s", id, desc);
    } else if (n->kind == TK_OUT_TERM) {
        const char* desc;
        switch (n->term_type) {
            case 0x0101: desc = "USB-OUT (host capture)"; break;
            case 0x0301: desc = "Speaker"; break;
            case 0x0302: desc = "Headphones"; break;
            case 0x0602: desc = "S/PDIF out"; break;
            case 0x0605: desc = "ADAT out"; break;
            default:     desc = term_type_name(n->term_type); break;
        }
        snprintf(out, outsz, "T%u %s", id, desc);
    } else if (n->kind == TK_EXTENSION) {
        if (id == 12) snprintf(out, outsz, "EU %u (rate)", id);
        else          snprintf(out, outsz, "EU %u", id);
    } else if (n->kind == TK_FEATURE) {
        snprintf(out, outsz, "FU %u", id);
    } else if (n->kind == TK_MIXER) {
        snprintf(out, outsz, "MU %u", id);
    } else if (n->kind == TK_SELECTOR) {
        snprintf(out, outsz, "SU %u", id);
    } else if (n->kind == TK_PROCESSING) {
        snprintf(out, outsz, "PU %u", id);
    } else {
        snprintf(out, outsz, "?%u", id);
    }
    out[outsz - 1] = 0;
}

// ----- Row-sort priorities so the most expected sources/sinks land at
// natural positions (USB-IN at top, S/PDIF at bottom, Speaker first
// among outputs, USB-capture last). Lower number = higher row.
static int hw_input_priority(uint16_t t) {
    switch (t) {
        case 0x0101: return 0;   // USB streaming (host playback) - top
        case 0x0601: return 1;   // Line connector
        case 0x0201: case 0x0202: case 0x0203:
        case 0x0204: case 0x0205: case 0x0206: return 2; // Microphones
        case 0x0602: return 3;   // S/PDIF in
        case 0x0605: case 0x0606: case 0x0607: return 4; // ADAT/TDIF/MADI
        default:     return 9;
    }
}
static int hw_output_priority(uint16_t t) {
    switch (t) {
        case 0x0301: return 0;   // Speaker - top
        case 0x0302: return 1;   // Headphones
        case 0x0307: return 2;   // LFE
        case 0x0602: return 3;   // S/PDIF out
        case 0x0605: case 0x0606: case 0x0607: return 4;
        case 0x0101: return 5;   // USB-OUT (host capture) - bottom
        default:     return 9;
    }
}

// =====================================================================
// SVG topology renderer
// =====================================================================
// Real SVG block diagram of the AC topology - boxes per node, arrowed
// edges, color-coded by node kind. Layout reuses level/row/downstream
// (input terminals at left column, units laid out by topological
// distance, output terminals at right column).
//
// SVG is written next to whichever .txt path stdout is being redirected
// to; if stdout is the console (no redirect) we skip it entirely and
// tell the user via stderr.

// Color palette per node kind. Pastel-ish but distinct.
static const char* svg_fill_for(TopoKind k) {
    switch (k) {
        case TK_IN_TERM:    return "#dcfce7"; // mint green
        case TK_OUT_TERM:   return "#dbeafe"; // light blue
        case TK_MIXER:      return "#f3e8ff"; // lavender
        case TK_FEATURE:    return "#e0e7ff"; // indigo light
        case TK_EXTENSION:  return "#fed7aa"; // peach
        case TK_SELECTOR:   return "#fef3c7"; // yellow
        case TK_PROCESSING: return "#fce7f3"; // pink
        default:            return "#f1f5f9";
    }
}

// Result of layout pass: assigns level (column) and row (within column)
// to every populated node in g_topo[].
typedef struct {
    int level[256];
    int row[256];
    int max_lvl;
    int out_lvl;
    int max_row;
} TopoLayout;

static void compute_topo_layout(TopoLayout* lay) {
    for (int i = 0; i < 256; i++) {
        lay->level[i] = -1;
        lay->row[i]   = -1;
    }
    int max_lvl = 0;
    for (int id = 1; id < 256; id++) {
        if (g_topo[id].kind == TK_NONE)     continue;
        if (g_topo[id].kind == TK_OUT_TERM) continue;
        int l = compute_node_level((uint8_t)id, lay->level, 0);
        if (l > max_lvl) max_lvl = l;
    }
    int out_lvl = max_lvl + 1;
    for (int id = 1; id < 256; id++)
        if (g_topo[id].kind == TK_OUT_TERM) lay->level[id] = out_lvl;
    lay->max_lvl = max_lvl;
    lay->out_lvl = out_lvl;

    int ds_memo[256];
    for (int i = 0; i < 256; i++) ds_memo[i] = -1;
    for (int id = 1; id < 256; id++)
        if (g_topo[id].kind != TK_NONE)
            compute_downstream((uint8_t)id, ds_memo, 0);

    int max_row = 0;
    for (int l = 0; l <= out_lvl; l++) {
        int ids[64], n_at = 0;
        for (int id = 1; id < 256; id++) {
            if (lay->level[id] != l || g_topo[id].kind == TK_NONE) continue;
            if (n_at < (int)(sizeof(ids)/sizeof(ids[0]))) ids[n_at++] = id;
        }
        int key[64];
        for (int i = 0; i < n_at; i++) {
            int id = ids[i];
            const TopoNode* n = &g_topo[id];
            if (n->kind == TK_IN_TERM) {
                key[i] = hw_input_priority(n->term_type) * 1000 + id;
            } else if (n->kind == TK_OUT_TERM) {
                key[i] = hw_output_priority(n->term_type) * 1000 + id;
            } else {
                int sum = 0, count = 0;
                for (int j = 0; j < n->src_count; j++) {
                    int sr = lay->row[n->src_ids[j]];
                    if (sr >= 0) { sum += sr * 100; count++; }
                }
                int meanrow = count ? (sum / count) : (id * 100);
                int ds = (ds_memo[id] >= 0) ? ds_memo[id] : 1;
                key[i] = -ds * 100000 + meanrow;
            }
        }
        for (int i = 0; i < n_at; i++)
            for (int j = i + 1; j < n_at; j++)
                if (key[j] < key[i]) {
                    int tk = key[i]; key[i] = key[j]; key[j] = tk;
                    int ti = ids[i]; ids[i] = ids[j]; ids[j] = ti;
                }
        for (int i = 0; i < n_at; i++) lay->row[ids[i]] = i;
        if (n_at > max_row) max_row = n_at;
    }
    lay->max_row = max_row;
}

// Approx pixel width for label rect at our 12px font.
static int svg_label_w(const char* s) {
    return (int)strlen(s) * 7 + 24;
}

static void svg_emit_text(FILE* f, const char* s) {
    while (*s) {
        switch (*s) {
            case '<': fputs("&lt;",   f); break;
            case '>': fputs("&gt;",   f); break;
            case '&': fputs("&amp;",  f); break;
            case '"': fputs("&quot;", f); break;
            default:  fputc(*s,       f); break;
        }
        s++;
    }
}

// Write SVG topology to `path`. Returns 1 on success.
static int write_topo_svg(const char* path, const EmusbkDeviceInfo* dev) {
    FILE* f = fopen(path, "w");
    if (!f) return 0;

    TopoLayout lay;
    compute_topo_layout(&lay);

    // Per-level column width = widest label at that level + padding.
    int  col_w[64]   = {0};
    int  node_w[256] = {0};
    char label[256];
    for (int id = 1; id < 256; id++) {
        if (g_topo[id].kind == TK_NONE) continue;
        hw_long_label((uint8_t)id, label, sizeof(label));
        int w = svg_label_w(label);
        node_w[id] = w;
        int l = lay.level[id];
        if (l >= 0 && l < 64 && w > col_w[l]) col_w[l] = w;
    }
    const int COL_GAP = 60;
    const int PAD_X   = 30;
    int col_x[64] = {0};
    col_x[0] = PAD_X;
    for (int l = 1; l <= lay.out_lvl && l < 64; l++)
        col_x[l] = col_x[l-1] + col_w[l-1] + COL_GAP;
    int total_w = (lay.out_lvl < 64 ? col_x[lay.out_lvl] + col_w[lay.out_lvl] : 200) + PAD_X;

    const int ROW_PITCH = 60;
    const int BOX_H     = 36;
    const int HEADER_Y  = 70;
    int total_h = HEADER_Y + lay.max_row * ROW_PITCH + BOX_H + 40;

    int n_nodes = 0;
    for (int id = 1; id < 256; id++)
        if (g_topo[id].kind != TK_NONE) n_nodes++;

    // ---- SVG document.
    fprintf(f, "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n");
    fprintf(f, "<svg xmlns=\"http://www.w3.org/2000/svg\" "
               "width=\"%d\" height=\"%d\" viewBox=\"0 0 %d %d\">\n",
            total_w, total_h, total_w, total_h);
    fprintf(f, "  <defs>\n");
    fprintf(f, "    <marker id=\"arrow\" viewBox=\"0 0 10 10\" refX=\"9\" refY=\"5\" "
               "markerWidth=\"7\" markerHeight=\"7\" orient=\"auto\">\n");
    fprintf(f, "      <path d=\"M 0 0 L 10 5 L 0 10 z\" fill=\"#475569\"/>\n");
    fprintf(f, "    </marker>\n");
    fprintf(f, "  </defs>\n");
    fprintf(f, "  <style>\n");
    fprintf(f, "    text { font-family: 'Segoe UI', 'Helvetica', sans-serif; fill: #1e293b; }\n");
    fprintf(f, "    .ttl  { font-size: 18px; font-weight: 600; }\n");
    fprintf(f, "    .sub  { font-size: 11px; fill: #475569; }\n");
    fprintf(f, "    .lbl  { font-size: 12px; }\n");
    fprintf(f, "    .box  { stroke: #475569; stroke-width: 1.5; }\n");
    fprintf(f, "    .edge { fill: none; stroke: #64748b; stroke-width: 1.6; }\n");
    fprintf(f, "  </style>\n");
    fprintf(f, "  <rect width=\"100%%\" height=\"100%%\" fill=\"#f8fafc\"/>\n");

    // Header text.
    fprintf(f, "  <text x=\"%d\" y=\"30\" class=\"ttl\">E-mu %s — AudioControl Topology</text>\n",
            PAD_X, dev->family_name);
    char sub[256];
    snprintf(sub, sizeof(sub),
             "USB VID 0x041E PID 0x%04X — %d nodes across %d levels",
             dev->pid, n_nodes, lay.out_lvl + 1);
    fprintf(f, "  <text x=\"%d\" y=\"50\" class=\"sub\">", PAD_X);
    svg_emit_text(f, sub);
    fprintf(f, "</text>\n");

    // ---- Edges first (so node boxes overlay them at endpoints).
    //
    // Routing convention:
    //   - Same-row edges: direct horizontal (no bend).
    //   - Cross-row edges: L-shape through a single shared bus column
    //     positioned right at the destination level's entry. ALL
    //     cross-row edges arriving at the same level share the same
    //     vertical bus, so the diagram shows one column per level
    //     transition instead of multiple parallel verticals.
    //   - Same-row edges pass through the bus column as overlapping
    //     horizontals; SVG just stacks them, which reads naturally.
    for (int id = 1; id < 256; id++) {
        const TopoNode* n = &g_topo[id];
        if (n->kind == TK_NONE || n->src_count == 0) continue;
        int dx = col_x[lay.level[id]];
        int dy = HEADER_Y + lay.row[id] * ROW_PITCH + BOX_H/2;
        // Shared bus column at this level's entry. Same x for every
        // destination at the same level, so MU 5 and MU 11 (both at
        // level 2) collapse onto a single vertical.
        int bus_x = dx - 8;
        for (int i = 0; i < n->src_count; i++) {
            uint8_t s = n->src_ids[i];
            if (g_topo[s].kind == TK_NONE) continue;
            int sx = col_x[lay.level[s]] + node_w[s];
            int sy = HEADER_Y + lay.row[s] * ROW_PITCH + BOX_H/2;
            if (sy == dy) {
                // Same-row edge: straight line, no bend, no bus.
                fprintf(f, "  <path class=\"edge\" marker-end=\"url(#arrow)\" "
                           "d=\"M %d,%d L %d,%d\"/>\n",
                        sx, sy, dx - 2, dy);
            } else {
                // Cross-row edge: route through the shared bus column.
                int jx = bus_x;
                if (jx < sx + 8) jx = sx + 8;
                if (jx > dx - 4) jx = dx - 4;
                fprintf(f, "  <path class=\"edge\" marker-end=\"url(#arrow)\" "
                           "d=\"M %d,%d L %d,%d L %d,%d L %d,%d\"/>\n",
                        sx, sy, jx, sy, jx, dy, dx - 2, dy);
            }
        }
    }

    // ---- Nodes.
    for (int id = 1; id < 256; id++) {
        const TopoNode* n = &g_topo[id];
        if (n->kind == TK_NONE) continue;
        hw_long_label((uint8_t)id, label, sizeof(label));
        int x = col_x[lay.level[id]];
        int y = HEADER_Y + lay.row[id] * ROW_PITCH;
        int w = node_w[id];
        fprintf(f, "  <g>\n");
        fprintf(f, "    <rect class=\"box\" fill=\"%s\" x=\"%d\" y=\"%d\" "
                   "width=\"%d\" height=\"%d\" rx=\"6\" ry=\"6\"/>\n",
                svg_fill_for(n->kind), x, y, w, BOX_H);
        fprintf(f, "    <text class=\"lbl\" x=\"%d\" y=\"%d\" text-anchor=\"middle\">",
                x + w/2, y + BOX_H/2 + 4);
        svg_emit_text(f, label);
        fprintf(f, "</text>\n");
        fprintf(f, "  </g>\n");
    }

    fprintf(f, "</svg>\n");
    fclose(f);
    return 1;
}

// Detect stdout's redirected file path; if stdout isn't a regular
// file, emit a stderr note and skip SVG entirely.
static void write_topo_svg_alongside_stdout(const EmusbkDeviceInfo* dev) {
    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    if (h == INVALID_HANDLE_VALUE || h == NULL) return;
    if (GetFileType(h) != FILE_TYPE_DISK) {
        fprintf(stderr,
                "(stdout is not a redirected file - SVG topology not "
                "written. Run as `> file.txt` to enable.)\n");
        return;
    }
    wchar_t wpath[1024];
    DWORD got = GetFinalPathNameByHandleW(h, wpath, 1024,
                                          FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (got == 0 || got >= 1024) {
        fprintf(stderr,
                "GetFinalPathNameByHandle failed (GLE=%lu) - SVG skipped.\n",
                GetLastError());
        return;
    }
    // Strip the \\?\ extended-path prefix the API tends to return.
    wchar_t* p = wpath;
    if (got >= 4 && wpath[0] == L'\\' && wpath[1] == L'\\' &&
        wpath[2] == L'?' && wpath[3] == L'\\') {
        p += 4;
    }
    // Replace extension with .svg (or append if there isn't one).
    int wlen = (int)wcslen(p);
    int dot_at = -1;
    for (int i = wlen - 1; i >= 0 && p[i] != L'\\' && p[i] != L'/'; i--) {
        if (p[i] == L'.') { dot_at = i; break; }
    }
    wchar_t svg_w[1024];
    int copy_len;
    if (dot_at > 0) {
        copy_len = (dot_at < 1019) ? dot_at : 1019;
    } else {
        copy_len = (wlen < 1019) ? wlen : 1019;
    }
    for (int i = 0; i < copy_len; i++) svg_w[i] = p[i];
    svg_w[copy_len]     = L'.';
    svg_w[copy_len + 1] = L's';
    svg_w[copy_len + 2] = L'v';
    svg_w[copy_len + 3] = L'g';
    svg_w[copy_len + 4] = 0;

    char svg_path[2048];
    int n = WideCharToMultiByte(CP_UTF8, 0, svg_w, -1,
                                svg_path, sizeof(svg_path), NULL, NULL);
    if (n <= 0) {
        fprintf(stderr, "WideCharToMultiByte failed - SVG skipped.\n");
        return;
    }
    if (write_topo_svg(svg_path, dev)) {
        fprintf(stderr, "SVG topology written: %s\n", svg_path);
    } else {
        fprintf(stderr, "Failed to open %s for SVG write.\n", svg_path);
    }
}

static void hex_dump(const uint8_t *p, size_t len, const char *prefix) {
    for (size_t i = 0; i < len; i++) {
        if (i % 16 == 0) printf("\n%s", prefix);
        printf("%02X ", p[i]);
    }
    printf("\n");
}


// Issue EMUSBK_IOCTL_CONTROL_TRANSFER for a Device-to-Host control read.
// Returns the number of bytes received, or 0 on failure.
static DWORD ctrl_in(HANDLE h, UCHAR bRequest, USHORT wValue, USHORT wIndex,
                     UCHAR* out, USHORT out_size) {
    EMUSBK_CONTROL_TRANSFER_IN_HEADER hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.Setup.bmRequestType = USB_BMREQ_DEV_TO_HOST;
    hdr.Setup.bRequest      = bRequest;
    hdr.Setup.wValue        = wValue;
    hdr.Setup.wIndex        = wIndex;
    hdr.Setup.wLength       = out_size;
    hdr.TimeoutMs           = 5000;

    DWORD bytes = 0;
    if (!DeviceIoControl(h, EMUSBK_IOCTL_CONTROL_TRANSFER,
                         &hdr, sizeof(hdr),
                         out, out_size,
                         &bytes, NULL)) {
        return 0;
    }
    return bytes;
}

// Read a USB string descriptor at index `idx` (langid 0x0409 / English-US)
// and copy its ASCII-clamped text into out[]. Returns 1 on success.
static int fetch_string(HANDLE h, uint8_t idx, char *out, size_t outsz) {
    out[0] = 0;
    if (!idx) return 0;
    UCHAR buf[256];
    DWORD got = ctrl_in(h, USB_REQ_GET_DESCRIPTOR,
                        (USHORT)((DT_STRING << 8) | idx),
                        USB_LANGID_EN_US,
                        buf, sizeof(buf));
    if (got < 2 || buf[1] != DT_STRING) return 0;
    // Read no further than what both the descriptor claims AND what came
    // back: a box with an erased string sends odd headers (bLength 3 with
    // one byte of payload, or more than it delivers), and bLength < 2
    // would wrap the count.
    size_t len = buf[0] < got ? buf[0] : got;
    size_t chars = len >= 2 ? (len - 2) / 2 : 0;
    size_t i;
    for (i = 0; i < chars && (i + 1) < outsz; i++) {
        WCHAR w = (WCHAR)(buf[2 + i*2] | (buf[2 + i*2 + 1] << 8));
        out[i] = (w < 128) ? (char)w : '?';
    }
    out[i] = 0;
    return 1;
}

static void dump_device_descriptor(const uint8_t *p, HANDLE h) {
    printf("=== Device Descriptor ===\n");
    // Fields from the shared decoder; the -> string lines below need live
    // control transfers, so they stay here.
    EmuDescFormatDevice(DescEmit, NULL, p, 18);
    char s[128];
    if (p[14] && fetch_string(h, p[14], s, sizeof(s))) printf("    -> Manufacturer  : \"%s\"\n", s);
    if (p[15] && fetch_string(h, p[15], s, sizeof(s))) printf("    -> Product       : \"%s\"\n", s);
    if (p[16] && fetch_string(h, p[16], s, sizeof(s))) printf("    -> SerialNumber  : \"%s\"\n", s);
}


// =====================================================================
// PnP topology - everything Setup/CfgMgr knows that's interesting
// for an audio-driver developer: who's bound, location in the USB
// tree, power state, hardware/compatible ID lists, child interfaces.
// =====================================================================
static void dump_pnp_topology(const wchar_t* iface_path,
                               const wchar_t* pnp_instance_id) {
    printf("\n=== PnP Topology ===\n");
    if (!pnp_instance_id || !pnp_instance_id[0]) {
        printf("  (CM_Get_Device_Interface_Property failed - skipping)\n");
        (void)iface_path;
        return;
    }
    wchar_t s[260];

    if (CmGetDevNodeStringProp(pnp_instance_id, &DEVPKEY_Device_Manufacturer,
                               s, _countof(s)) && s[0])
        printf("  Manufacturer (PnP)  : %ls\n", s);

    if (CmGetDevNodeStringProp(pnp_instance_id, &DEVPKEY_Device_BusReportedDeviceDesc,
                               s, _countof(s)) && s[0])
        printf("  BusReportedDeviceDesc: %ls\n", s);

    if (CmGetDevNodeStringProp(pnp_instance_id, &DEVPKEY_Device_Service,
                               s, _countof(s)) && s[0])
        printf("  Service (driver)    : %ls\n", s);

    FILETIME drv_date = {0};
    if (CmGetDevNodeRawProp(pnp_instance_id, &DEVPKEY_Device_DriverDate,
                            DEVPROP_TYPE_FILETIME, &drv_date, sizeof(drv_date))) {
        SYSTEMTIME st;
        FileTimeToSystemTime(&drv_date, &st);
        printf("  Driver Date         : %04u-%02u-%02u\n",
               st.wYear, st.wMonth, st.wDay);
    }
    if (CmGetDevNodeStringProp(pnp_instance_id, &DEVPKEY_Device_DriverVersion,
                               s, _countof(s)) && s[0])
        printf("  Driver Version      : %ls\n", s);

    ULONG bus_num = 0;
    if (CmGetDevNodeRawProp(pnp_instance_id, &DEVPKEY_Device_BusNumber,
                            DEVPROP_TYPE_UINT32, &bus_num, sizeof(bus_num)))
        printf("  Bus Number          : %lu\n", bus_num);
    ULONG bus_addr = 0;
    if (CmGetDevNodeRawProp(pnp_instance_id, &DEVPKEY_Device_Address,
                            DEVPROP_TYPE_UINT32, &bus_addr, sizeof(bus_addr)))
        printf("  Bus Address         : %lu\n", bus_addr);

    if (CmGetDevNodeStringProp(pnp_instance_id, &DEVPKEY_Device_LocationInfo,
                               s, _countof(s)) && s[0])
        printf("  Location Info       : %ls\n", s);

    wchar_t* multi = NULL;
    if (CmGetDevNodeStringList(pnp_instance_id, &DEVPKEY_Device_LocationPaths, &multi)) {
        print_string_list("  Location Paths      :", multi);
        HeapFree(GetProcessHeap(), 0, multi);
    }

    if (CmGetDevNodeStringList(pnp_instance_id, &DEVPKEY_Device_HardwareIds, &multi)) {
        print_string_list("  Hardware IDs        :", multi);
        HeapFree(GetProcessHeap(), 0, multi);
    }
    if (CmGetDevNodeStringList(pnp_instance_id, &DEVPKEY_Device_CompatibleIds, &multi)) {
        print_string_list("  Compatible IDs      :", multi);
        HeapFree(GetProcessHeap(), 0, multi);
    }
    if (CmGetDevNodeStringList(pnp_instance_id, &DEVPKEY_Device_Children, &multi)) {
        print_string_list("  Child Interfaces    :", multi);
        HeapFree(GetProcessHeap(), 0, multi);
    }

    if (CmGetDevNodeStringProp(pnp_instance_id, &DEVPKEY_Device_DriverInfPath,
                               s, _countof(s)) && s[0])
        printf("  Driver INF          : %ls\n", s);
}

// =====================================================================
// Standard USB request snapshots - GET_STATUS, GET_CONFIGURATION,
// per-interface GET_INTERFACE. All issued via the driver's generic
// CONTROL_TRANSFER IOCTL.
// =====================================================================
static void dump_status_requests(HANDLE h, const uint8_t* cfg, DWORD cfg_bytes) {
    printf("\n=== Standard USB Request Snapshots ===\n");
    UCHAR buf[64];

    // GET_STATUS (Device): bmRequestType=0x80 bRequest=0x00 wValue=0 wIndex=0 wLength=2
    DWORD got = 0;
    {
        EMUSBK_CONTROL_TRANSFER_IN_HEADER hdr = {0};
        hdr.Setup.bmRequestType = USB_BMREQ_DEV_TO_HOST;
        hdr.Setup.bRequest      = 0x00;
        hdr.Setup.wValue        = 0;
        hdr.Setup.wIndex        = 0;
        hdr.Setup.wLength       = 2;
        hdr.TimeoutMs           = 5000;
        if (DeviceIoControl(h, EMUSBK_IOCTL_CONTROL_TRANSFER,
                            &hdr, sizeof(hdr), buf, 2, &got, NULL) && got >= 2) {
            uint16_t st = buf[0] | (buf[1] << 8);
            printf("  GET_STATUS (Device)        : 0x%04X (self-powered=%u, remote-wakeup=%u)\n",
                   st, st & 0x01, (st >> 1) & 0x01);
        } else {
            printf("  GET_STATUS (Device)        : <failed, GLE=%lu>\n", GetLastError());
        }
    }
    // GET_CONFIGURATION: bmRequestType=0x80 bRequest=0x08 wLength=1
    {
        EMUSBK_CONTROL_TRANSFER_IN_HEADER hdr = {0};
        hdr.Setup.bmRequestType = USB_BMREQ_DEV_TO_HOST;
        hdr.Setup.bRequest      = 0x08;
        hdr.Setup.wLength       = 1;
        hdr.TimeoutMs           = 5000;
        if (DeviceIoControl(h, EMUSBK_IOCTL_CONTROL_TRANSFER,
                            &hdr, sizeof(hdr), buf, 1, &got, NULL) && got >= 1) {
            printf("  GET_CONFIGURATION          : %u\n", buf[0]);
        } else {
            printf("  GET_CONFIGURATION          : <failed, GLE=%lu>\n", GetLastError());
        }
    }
    // GET_INTERFACE per interface: bmRequestType=0x81 bRequest=0x0A wIndex=ifnum wLength=1
    if (cfg) {
        DWORD off = 0;
        while (off + 2 <= cfg_bytes) {
            uint8_t len  = cfg[off];
            uint8_t type = cfg[off + 1];
            if (len == 0 || off + len > cfg_bytes) break;
            if (type == DT_INTERFACE && len >= 9 && cfg[off + 3] == 0) {
                // Only query alt 0 - one query per interface number.
                uint8_t ifnum = cfg[off + 2];
                EMUSBK_CONTROL_TRANSFER_IN_HEADER hdr = {0};
                hdr.Setup.bmRequestType = 0x81;   // IN, Standard, Interface
                hdr.Setup.bRequest      = 0x0A;   // GET_INTERFACE
                hdr.Setup.wIndex        = ifnum;
                hdr.Setup.wLength       = 1;
                hdr.TimeoutMs           = 5000;
                if (DeviceIoControl(h, EMUSBK_IOCTL_CONTROL_TRANSFER,
                                    &hdr, sizeof(hdr), buf, 1, &got, NULL) && got >= 1) {
                    printf("  GET_INTERFACE iface %u      : alt %u\n", ifnum, buf[0]);
                } else {
                    printf("  GET_INTERFACE iface %u      : <failed, GLE=%lu>\n",
                           ifnum, GetLastError());
                }
            }
            off += len;
        }
    }
}

// =====================================================================
// Supported language IDs - from string descriptor 0.
// =====================================================================
static void dump_supported_langids(HANDLE h) {
    printf("\n=== Supported String Languages ===\n");
    UCHAR buf[256];
    DWORD got = ctrl_in(h, USB_REQ_GET_DESCRIPTOR,
                        (USHORT)((DT_STRING << 8) | 0),
                        0, buf, sizeof(buf));
    if (got < 4 || buf[1] != DT_STRING || buf[0] < 4) {
        printf("  (string descriptor 0 unavailable)\n");
        return;
    }
    int n = (buf[0] - 2) / 2;
    for (int i = 0; i < n; i++) {
        USHORT id = (USHORT)(buf[2 + i*2] | (buf[2 + i*2 + 1] << 8));
        printf("  LANGID 0x%04X%s\n", id,
               id == 0x0409 ? "  (en-US)" :
               id == 0x0809 ? "  (en-GB)" :
               id == 0x0407 ? "  (de-DE)" :
               id == 0x040C ? "  (fr-FR)" :
               id == 0x0411 ? "  (ja-JP)" : "");
    }
}

// =====================================================================
// Optional descriptors that may or may not be present:
//   - Device Qualifier (DT 0x06): HS device's view of FS, or vice versa
//   - Other Speed Configuration (DT 0x07): config offered at the other speed
//   - BOS (DT 0x0F): USB 2.1+ Binary Object Store
// =====================================================================
static void dump_optional_descriptor(HANDLE h, uint8_t type, const char* label) {
    printf("\n=== %s Descriptor ===\n", label);
    UCHAR buf[256];
    DWORD got = ctrl_in(h, USB_REQ_GET_DESCRIPTOR,
                        (USHORT)(type << 8), 0, buf, sizeof(buf));
    if (got == 0) {
        printf("  (not supported / device returned STALL)\n");
        return;
    }
    printf("  bytes (%lu) :", got);
    hex_dump(buf, got, "    ");
}

// =====================================================================
// Live driver state - via emusbk's own IOCTLs. For each interface
// number found in the config, ask the driver for the current alt
// setting and walk every alt's pipes to print the runtime view
// (PipeId / type / wMaxPacketSize / Interval / MaxBytesPerInterval).
// MaxBytesPerInterval includes high-bandwidth multipliers at HS, so
// it's the closest proxy to "what the engine actually budgets per
// microframe" - useful when comparing against the static descriptor.
// =====================================================================
static void dump_live_driver_state(HANDLE h, const uint8_t* cfg, DWORD cfg_bytes) {
    printf("\n=== Live Driver State (emusbk IOCTLs) ===\n");

    // Walk the config to collect (interface, alt, num_endpoints) tuples.
    // Then group by interface and emit. Cheap fixed table - 0204 has
    // <= 3 interfaces, each with <= 8 alts.
    struct { uint8_t inum, alt_idx, num_eps; } alts[64];
    int alts_n = 0;
    DWORD off = 0;
    while (off + 2 <= cfg_bytes && alts_n < (int)(sizeof(alts)/sizeof(alts[0]))) {
        uint8_t len  = cfg[off];
        uint8_t type = cfg[off + 1];
        if (len == 0 || off + len > cfg_bytes) break;
        if (type == DT_INTERFACE && len >= 9) {
            // We use the alt's *position* per interface as
            // AlternateSettingIndex (matches emusbk_ioctl.h spec).
            uint8_t inum = cfg[off + 2];
            uint8_t neps = cfg[off + 4];
            uint8_t cur_idx = 0;
            for (int j = 0; j < alts_n; j++) {
                if (alts[j].inum == inum) cur_idx++;
            }
            alts[alts_n].inum    = inum;
            alts[alts_n].alt_idx = cur_idx;
            alts[alts_n].num_eps = neps;
            alts_n++;
        }
        off += len;
    }

    // For each unique interface, query current alt and per-alt pipes.
    uint8_t seen_iface[16] = {0};
    int seen_n = 0;
    for (int i = 0; i < alts_n; i++) {
        uint8_t inum = alts[i].inum;
        int already = 0;
        for (int j = 0; j < seen_n; j++) if (seen_iface[j] == inum) { already = 1; break; }
        if (already) continue;
        if (seen_n < (int)(sizeof(seen_iface)/sizeof(seen_iface[0])))
            seen_iface[seen_n++] = inum;

        printf("\n  Interface %u:\n", inum);

        EMUSBK_GET_ALT_IN gin = {0};
        gin.InterfaceNumber = inum;
        UCHAR cur_alt = 0xFF;
        DWORD got = 0;
        if (DeviceIoControl(h, EMUSBK_IOCTL_GET_CURRENT_ALT_SETTING,
                            &gin, sizeof(gin), &cur_alt, sizeof(cur_alt),
                            &got, NULL) && got == 1) {
            printf("    Current bAlternateSetting : %u  (driver view)\n", cur_alt);
        } else {
            printf("    Current bAlternateSetting : <IOCTL failed, GLE=%lu>\n",
                   GetLastError());
        }

        for (int a = 0; a < alts_n; a++) {
            if (alts[a].inum != inum) continue;
            printf("    Alt index %u (bNumEndpoints=%u):\n",
                   alts[a].alt_idx, alts[a].num_eps);
            for (int p = 0; p < alts[a].num_eps; p++) {
                EMUSBK_QUERY_PIPE_IN qin = {0};
                qin.InterfaceNumber       = inum;
                qin.AlternateSettingIndex = alts[a].alt_idx;
                qin.PipeIndex             = (UCHAR)p;
                EMUSBK_PIPE_INFO_OUT pi = {0};
                if (DeviceIoControl(h, EMUSBK_IOCTL_QUERY_PIPE_INFO,
                                    &qin, sizeof(qin), &pi, sizeof(pi),
                                    &got, NULL) && got >= sizeof(pi)) {
                    printf("      Pipe %d: 0x%02X %-12s mps=%u  bInterval=%u  "
                           "MaxBytesPerInterval=%lu\n",
                           p, pi.PipeId, pipe_type_name(pi.PipeType),
                           pi.MaximumPacketSize, pi.Interval,
                           pi.MaximumBytesPerInterval);
                } else {
                    printf("      Pipe %d: <QUERY_PIPE_INFO failed, GLE=%lu>\n",
                           p, GetLastError());
                }
            }
        }
    }
}

// =====================================================================
// UAC1 Extension Unit control probe.
//
// CS request layout (UAC1):
//   bmRequestType = 0xA1 (D2H, Class, Interface)
//   bRequest      = 0x81 (GET_CUR), 0x82 (GET_MIN), 0x83 (GET_MAX),
//                   0x84 (GET_RES)
//   wValue        = (CS << 8) | CN     -- CS = control selector,
//                                          CN = channel (0=master)
//   wIndex        = (entity_id << 8) | iface_num
// =====================================================================
static int probe_ext_unit_cn(HANDLE h, uint8_t entity, uint8_t iface,
                             uint8_t cs, uint8_t cn, uint8_t breq,
                             uint8_t* out_buf, USHORT out_len) {
    EMUSBK_CONTROL_TRANSFER_IN_HEADER hdr = {0};
    hdr.Setup.bmRequestType = 0xA1;
    hdr.Setup.bRequest      = breq;
    hdr.Setup.wValue        = (USHORT)((cs << 8) | cn);
    hdr.Setup.wIndex        = (USHORT)((entity << 8) | iface);
    hdr.Setup.wLength       = out_len;
    hdr.TimeoutMs           = 5000;
    DWORD got = 0;
    if (!DeviceIoControl(h, EMUSBK_IOCTL_CONTROL_TRANSFER,
                         &hdr, sizeof(hdr), out_buf, out_len, &got, NULL)) {
        return 0;
    }
    return (int)got;
}

// Probes EVERY AC EXTENSION_UNIT in g_topo[]. Selector list is derived
// from each EU's bmControls bitmap (no more hardcoded 0x01..0x04 range,
// so 5+ selector EUs like the 0404's EU 14 are covered). For each
// selector we probe master CN=0 plus per-channel CN=1..bNrChannels;
// (CS,CN) pairs the device doesn't implement STALL and are reported
// as such so you can tell apart "no such control" from "all-zero state".
static void dump_extension_unit_probe(HANDLE h) {
    printf("\n=== Extension Unit Probe ===\n");
    static const struct { const char* name; uint8_t breq; } reqs[] = {
        { "GET_CUR", 0x81 }, { "GET_MIN", 0x82 },
        { "GET_MAX", 0x83 }, { "GET_RES", 0x84 },
    };
    int found_any = 0;
    for (int id = 1; id < 256; id++) {
        const TopoNode* n = &g_topo[id];
        if (n->kind != TK_EXTENSION) continue;
        found_any = 1;

        printf("\n  Entity %u on interface %u  (ext=0x%04X, %uch, %d selector%s)%s:\n",
               n->id, n->iface, n->ext_code, n->channels,
               n->n_selectors, n->n_selectors == 1 ? "" : "s",
               n->id == 12 ? "  (ALSA sample-rate ExtensionUnit)" : "");

        // Walk every advertised selector by scanning bmControls bits.
        for (int byte_i = 0; byte_i < n->ctrl_size && byte_i < 4; byte_i++) {
            for (int b = 0; b < 8; b++) {
                if (!(n->ctrl_bytes[byte_i] & (1u << b))) continue;
                uint8_t cs = (uint8_t)(byte_i * 8 + b + 1);

                printf("    Selector 0x%02X:\n", cs);

                // Master channel (CN=0) - the most common case.
                printf("      CN=0 (master):\n");
                for (int r = 0; r < (int)(sizeof(reqs)/sizeof(reqs[0])); r++) {
                    uint8_t buf[8] = {0};
                    int got = probe_ext_unit_cn(h, n->id, n->iface,
                                                cs, 0, reqs[r].breq, buf, 4);
                    if (got <= 0) {
                        printf("        %-7s : <stalled / not supported>\n",
                               reqs[r].name);
                    } else {
                        printf("        %-7s :", reqs[r].name);
                        for (int i = 0; i < got; i++) printf(" %02X", buf[i]);
                        printf("\n");
                    }
                }

                // Per-channel CN=1..bNrChannels. Most STALL (the typical
                // master-only case) but any non-STALL response reveals
                // hidden per-channel state worth knowing about.
                // int, not uint8_t: a descriptor that says 255 channels
                // would wrap a byte counter and never end.
                for (int cn = 1; cn <= n->channels; cn++) {
                    uint8_t buf[8] = {0};
                    int got_cur = probe_ext_unit_cn(h, n->id, n->iface,
                                                    cs, (uint8_t)cn, 0x81, buf, 4);
                    if (got_cur <= 0) {
                        printf("      CN=%d           : GET_CUR <stalled>\n", cn);
                        continue;
                    }
                    // First CN that responds gets the full GET_CUR/MIN/MAX/RES
                    // dump - subsequent channels usually hold similar shape.
                    printf("      CN=%d:\n", cn);
                    printf("        %-7s :", "GET_CUR");
                    for (int i = 0; i < got_cur; i++) printf(" %02X", buf[i]);
                    printf("\n");
                    for (int r = 1; r < (int)(sizeof(reqs)/sizeof(reqs[0])); r++) {
                        memset(buf, 0, sizeof(buf));
                        int got = probe_ext_unit_cn(h, n->id, n->iface,
                                                    cs, (uint8_t)cn, reqs[r].breq, buf, 4);
                        if (got <= 0) {
                            printf("        %-7s : <stalled / not supported>\n",
                                   reqs[r].name);
                        } else {
                            printf("        %-7s :", reqs[r].name);
                            for (int i = 0; i < got; i++) printf(" %02X", buf[i]);
                            printf("\n");
                        }
                    }
                }
            }
        }
    }
    if (!found_any) printf("  (no AC EXTENSION_UNIT in config)\n");
}

static int dump_one(const EmusbkDeviceInfo* dev) {
    // Recover the PnP devnode info that the libusbK build read from
    // KLST_DEVINFO_HANDLE: full instance ID, generic DeviceDesc, and
    // (where present) the user-visible FriendlyName. Failures are
    // non-fatal - we just emit what we have.
    wchar_t pnp_instance_id[200] = L"";
    wchar_t device_desc[200]     = L"";
    wchar_t friendly[200]        = L"";
    CmGetDeviceInstanceId(dev->interface_path,
                          pnp_instance_id, _countof(pnp_instance_id));
    if (pnp_instance_id[0]) {
        CmGetDevNodeStringProp(pnp_instance_id, &DEVPKEY_Device_DeviceDesc,
                               device_desc, _countof(device_desc));
        CmGetDevNodeStringProp(pnp_instance_id, &DEVPKEY_Device_FriendlyName,
                               friendly, _countof(friendly));
    }
    const wchar_t* desc_to_show = device_desc[0] ? device_desc : L"";

    printf("\n##############################################################\n");
    printf("# Device:    VID=0x041E PID=0x%04X  %ls%s%s\n",
           dev->pid,
           desc_to_show,
           desc_to_show[0] ? "  " : "",
           dev->family_name);
    if (friendly[0])
        printf("# Friendly:  %ls\n", friendly);
    if (pnp_instance_id[0])
        printf("# DeviceID:  %ls\n", pnp_instance_id);
    printf("# Path:      %ls\n", dev->interface_path);
    printf("##############################################################\n");

    // PnP topology section (uses CfgMgr only - no device handle needed).
    dump_pnp_topology(dev->interface_path, pnp_instance_id);

    HANDLE h = CreateFileW(dev->interface_path,
                           GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                           OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED,
                           NULL);
    if (h == INVALID_HANDLE_VALUE) {
        printf("\nCreateFileW failed: %lu  (skipping the rest of the dump)\n",
               GetLastError());
        return 1;
    }

    // Device descriptor.
    UCHAR dd[18] = {0};
    DWORD got = 0;
    int dd_ok = DeviceIoControl(h, EMUSBK_IOCTL_GET_DEVICE_DESCRIPTOR,
                                NULL, 0, dd, sizeof(dd), &got, NULL) &&
                got >= sizeof(dd);
    if (!dd_ok) {
        printf("\nEMUSBK_IOCTL_GET_DEVICE_DESCRIPTOR failed: %lu\n", GetLastError());
    } else {
        printf("\n");
        dump_device_descriptor(dd, h);
    }

    // Configuration descriptor. emusbk's IOCTL requires the user-mode
    // output buffer to be >= the full ConfigurationDescriptorSize, so
    // we just hand it a generously oversized buffer rather than
    // probing. 8 KB easily covers every audio-class config blob.
    UCHAR* cfg = (UCHAR*)malloc(8192);
    DWORD  cfg_bytes = 0;
    if (cfg && DeviceIoControl(h, EMUSBK_IOCTL_GET_CONFIG_DESCRIPTOR,
                               NULL, 0, cfg, 8192, &got, NULL)) {
        cfg_bytes = got;
    } else if (cfg) {
        free(cfg);
        cfg = NULL;
    }

    // Standard request snapshots and supported langids - both useful
    // even when the config descriptor blob isn't available.
    dump_status_requests(h, cfg, cfg_bytes);
    dump_supported_langids(h);

    // Optional descriptors (may STALL on devices that don't implement them).
    dump_optional_descriptor(h, 0x06, "Device Qualifier");
    dump_optional_descriptor(h, 0x07, "Other Speed Configuration");
    dump_optional_descriptor(h, 0x0F, "BOS");

    if (cfg) {
        printf("\n=== Configuration Descriptor (wTotalLength=%lu) ===\n", cfg_bytes);
        // The walk and every decoder live in engine/emusbk_descfmt.c now,
        // so the control panel renders the identical text from the same
        // code rather than carrying a second, shallower decoder.
        EmuDescFormatConfig(DescEmit, NULL, cfg, cfg_bytes);

        // Build the AC topology table once - both dump_topology and the
        // Extension-Unit probe read it. Topology section comes first so
        // a reader can look at the EU probe rows knowing what each EU
        // sits on (S/PDIF input chain, output chain, etc.).
        build_topology(cfg, cfg_bytes);
        dump_topology();

        // Live driver state still needs the raw cfg blob to enumerate
        // interfaces and alts via emusbk IOCTLs.
        dump_live_driver_state(h, cfg, cfg_bytes);
        dump_extension_unit_probe(h);

        // SVG topology diagram is emitted as a sibling .svg file when
        // stdout is being redirected to a regular file (so the dump
        // .txt and .svg land next to each other). When stdout is the
        // console, no SVG is written - run with `> file.txt` to enable.
        write_topo_svg_alongside_stdout(dev);
        free(cfg);
    } else {
        printf("\nEMUSBK_IOCTL_GET_CONFIG_DESCRIPTOR failed: %lu\n", GetLastError());
    }

    CloseHandle(h);
    return 0;
}

// =====================================================================
// CLI / device selection
// =====================================================================
//
// Selection is mandatory because a combined dump of every plugged-in
// E-mu device into one .txt makes diff/review awkward. One device per
// run; pipe stdout to per-device .txt files yourself.

static void print_usage(const char* argv0) {
    fprintf(stderr,
        "Usage:\n"
        "  %s --device <name> [--instance <substr>] > out.txt\n"
        "  %s --pid <hex>     [--instance <substr>] > out.txt\n"
        "  %s --list\n"
        "\n"
        "  --device <name>    Match by family name (substring, case-insensitive).\n"
        "                     Examples: 0202 / 0204 / 0404 / Tracker\n"
        "  --pid <hex>        Match by USB product ID (e.g. 0x3F02 / 0x3F04 /\n"
        "                     0x3F0A / 0x3F19).\n"
        "  --instance <sub>   Disambiguate when more than one device matches\n"
        "                     the --device or --pid filter. Substring is matched\n"
        "                     against the PnP instance ID.\n"
        "  --list             List bound E-mu USB devices and exit.\n"
        "\n"
        "Selection is mandatory; running without args prints this help and\n"
        "exits non-zero.\n",
        argv0, argv0, argv0);
}

static int ascii_case_eq(char a, char b) {
    if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
    if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
    return a == b;
}

static int substr_ci(const char* hay, const char* needle) {
    if (!hay || !needle || !*needle) return 1;
    size_t hlen = strlen(hay), nlen = strlen(needle);
    if (nlen > hlen) return 0;
    for (size_t i = 0; i + nlen <= hlen; i++) {
        size_t k = 0;
        while (k < nlen && ascii_case_eq(hay[i + k], needle[k])) k++;
        if (k == nlen) return 1;
    }
    return 0;
}

// Wide-string substring match for the PnP instance ID. ASCII-only chars
// (which is what every USB instance ID actually contains).
static int wsubstr_ci(const wchar_t* hay, const char* needle) {
    if (!hay || !needle || !*needle) return 1;
    size_t hlen = wcslen(hay), nlen = strlen(needle);
    if (nlen > hlen) return 0;
    for (size_t i = 0; i + nlen <= hlen; i++) {
        size_t k = 0;
        while (k < nlen) {
            wchar_t hc = hay[i + k];
            if (hc > 0x7F) break;
            if (!ascii_case_eq((char)hc, needle[k])) break;
            k++;
        }
        if (k == nlen) return 1;
    }
    return 0;
}

static void list_devices(const EmusbkDeviceInfo* devs, int n, FILE* out) {
    fprintf(out, "Bound E-mu USB devices (%d):\n", n);
    for (int i = 0; i < n; i++) {
        fprintf(out, "  [%d] PID=0x%04X  family=\"%s\"  instance=%ls\n",
                i, devs[i].pid, devs[i].family_name, devs[i].instance_id);
    }
}

int main(int argc, char** argv) {
    const char* sel_device   = NULL;
    const char* sel_pid_str  = NULL;
    const char* sel_instance = NULL;
    int list_only = 0;

    for (int i = 1; i < argc; i++) {
        const char* a = argv[i];
        if (!strcmp(a, "--list")) {
            list_only = 1;
        } else if (!strcmp(a, "--device") && i + 1 < argc) {
            sel_device = argv[++i];
        } else if (!strcmp(a, "--pid") && i + 1 < argc) {
            sel_pid_str = argv[++i];
        } else if (!strcmp(a, "--instance") && i + 1 < argc) {
            sel_instance = argv[++i];
        } else if (!strcmp(a, "-h") || !strcmp(a, "--help") || !strcmp(a, "/?")) {
            print_usage(argv[0]);
            return 0;
        } else {
            fprintf(stderr, "Unknown / malformed argument: %s\n\n", a);
            print_usage(argv[0]);
            return 2;
        }
    }

    if (!list_only && !sel_device && !sel_pid_str) {
        print_usage(argv[0]);
        return 2;
    }

    unsigned int sel_pid = 0;
    if (sel_pid_str) {
        // Accept 0x-prefixed hex or decimal.
        char* endp = NULL;
        sel_pid = (unsigned int)strtoul(sel_pid_str, &endp, 0);
        if (!endp || *endp != '\0' || sel_pid == 0) {
            fprintf(stderr, "Invalid --pid value: %s (expected e.g. 0x3F04)\n",
                    sel_pid_str);
            return 2;
        }
    }

    EmusbkDeviceInfo devs[16];
    int n = (int)(sizeof(devs)/sizeof(devs[0]));
    if (EngineEnumerateDevices(devs, &n) != 0) {
        fprintf(stderr, "EngineEnumerateDevices failed.\n");
        return 1;
    }
    if (n == 0) {
        fprintf(stderr,
            "No E-mu USB devices bound to emusbk_usb.sys.\n"
            "Checklist:\n"
            "  1. INF installed?  pnputil /enum-drivers | findstr emusbk\n"
            "  2. Device plugged in?\n"
            "  3. Bound to emusbk?  Get-PnpDevice -PresentOnly "
                 "-FriendlyName *E-mu*\n");
        return 2;
    }

    if (list_only) {
        list_devices(devs, n, stdout);
        return 0;
    }

    // Filter by --device / --pid / --instance. All filters must match.
    int match_idx[16];
    int match_n = 0;
    for (int i = 0; i < n; i++) {
        if (sel_pid_str && devs[i].pid != sel_pid) continue;
        if (sel_device && !substr_ci(devs[i].family_name, sel_device)) continue;
        if (sel_instance && !wsubstr_ci(devs[i].instance_id, sel_instance)) continue;
        match_idx[match_n++] = i;
    }

    if (match_n == 0) {
        fprintf(stderr, "No bound device matches the selector.\n\n");
        list_devices(devs, n, stderr);
        return 2;
    }
    if (match_n > 1) {
        fprintf(stderr,
            "Ambiguous selector - %d devices match. Add --instance <substr>\n"
            "to disambiguate (substring match against the instance ID).\n\n",
            match_n);
        for (int j = 0; j < match_n; j++) {
            int i = match_idx[j];
            fprintf(stderr, "  [%d] PID=0x%04X  family=\"%s\"  instance=%ls\n",
                    j, devs[i].pid, devs[i].family_name, devs[i].instance_id);
        }
        return 2;
    }

    int i = match_idx[0];
    int rc = dump_one(&devs[i]);
    fprintf(stderr,
            "\nDumped 1 device  (PID=0x%04X  family=\"%s\").\n",
            devs[i].pid, devs[i].family_name);
    return rc;
}
