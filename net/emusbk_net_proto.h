// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_net_proto.h — the Vaux wire format (docs/vaux-plan.md).
//
// Two channels on ONE port number:
//
//   TCP  the control channel: records of a 12-byte header and a payload.
//        Everything that has to arrive goes here - the hello, the
//        endpoint list, the open, status, the probe's answer, the close.
//        The session's end IS the stream's end.
//   UDP  the audio: RTP (RFC 3550) with plain PCM, L24 or L16
//        big-endian, nothing retransmitted.
//
// Everything multi-byte on the wire is BIG-endian (network order).
//
// Plain C with no platform header and no <stdint.h>: this file is
// compiled by every build of the Netplay, the Windows 98 one
// included, whose toolchain predates C99. `unsigned int` is 32 bits on
// every target we build for.
#ifndef EMUSBK_NET_PROTO_H
#define EMUSBK_NET_PROTO_H

typedef unsigned char  EmuNetU8;
typedef unsigned short EmuNetU16;
typedef unsigned int   EmuNetU32;
typedef int            EmuNetI32;

// VERSION 2 (2026-11-24, docs/vaux-plan.md, the redesign's step 1): both
// directions in one session, the endpoints' capabilities in LIST, a
// length per LIST entry. A peer at version 1 is still read and answered
// at 1: the lower of the two versions is the session's (HELLO_ACK says
// which), and every message's v2 fields sit at its end or, for LIST, in
// an entry's own length.
#define EMUNET_PROTO_VERSION      2
#define EMUNET_PROTO_MIN_VERSION  1

// The Player's port when none is set. Any port works; this one is in the
// registered range and unassigned.
#define EMUNET_DEFAULT_PORT    47000

// What an emusbk hub's HELLO_ACK `os` starts with (its listening Vauxes,
// docs/vaux-plan.md item 8), so a client can tell a hub from a Netplay -
// "" asks a hub for its ONLY listening Vaux, not a device's default. Then
// ", " and the OS in the words a Netplay's `os` uses (EmuNetOsString):
// "emusbk hub, Windows 10.0.22631 (64-bit)".
#define EMUNET_HUB_OS          "emusbk hub"
#define EMUNET_HUB_OS_W       L"emusbk hub"
#define EMUNET_HUB_OS_SEP      EMUNET_HUB_OS ", "

// ---- control channel (TCP) -------------------------------------------
//
// Record = header + payload:
//   u32 magic  EMUNET_CTL_MAGIC ("EMNP")
//   u16 type   EMUNET_MSG_*
//   u16 zero   reserved, sent 0, ignored
//   u32 length payload bytes, at most EMUNET_CTL_MAX_PAYLOAD
//
// A record with a bad magic or an oversized length ends the session:
// the stream has lost its framing and nothing after it can be trusted.
// An unknown TYPE is skipped, so a newer peer can add messages.
#define EMUNET_CTL_MAGIC        0x454D4E50u     // "EMNP"
#define EMUNET_CTL_HDR_BYTES    12
#define EMUNET_CTL_MAX_PAYLOAD  65536

// Payload fields are u8 / u16 / u32 / i32 and strings. A string is a u16
// byte count followed by that many bytes of UTF-8, no terminator. A
// message may grow fields at its end; a reader ignores bytes past what
// it knows, and a field missing at the end reads as 0 / "".
enum {
    // client -> Player: u16 version (the highest it speaks), str client name
    EMUNET_MSG_HELLO       = 1,
    // Player -> client: u16 version (the SESSION's: the lower of the two),
    // str Player name (the computer's), str OS, u32 session token. The
    // token is the SSRC both sides' RTP carries; the Player plays only
    // packets with it, from the address of this TCP session.
    EMUNET_MSG_HELLO_ACK   = 2,
    // client -> Player: empty
    EMUNET_MSG_LIST_REQ    = 3,
    // Player -> client: u16 count, then per endpoint
    //   v2: u16 entry bytes, then the entry (a reader skips what it does
    //       not know by the length);
    //   v1: the entry's first six fields back to back.
    // The entry: str id (opaque to the client, sent back in OPEN; an
    //   endpoint offered in two modes has two ids), str name, u8 api
    //   (EMUNET_API_*), u8 flags (EMUNET_EPF_*), u32 rate (the endpoint's
    //   own rate, 0 = unknown), u16 channels;
    //   v2 on: u8 direction (EMUNET_DIR_*), u8 mode (EMUNET_MODE_*), u8
    //   formats (EMUNET_FMT_* the device takes, as a mask), u8 rate count,
    //   then that many u32 rates (at most EMUNET_MAX_RATES; none with
    //   EMUNET_EPF_ANY_RATE: the system converts whatever comes).
    EMUNET_MSG_LIST        = 4,
    // client -> Player: str endpoint id ("" = the default endpoint),
    //   u32 rate, u16 channels, u8 bytes per sample (3 = L24, 2 = L16),
    //   u16 frames per packet, u16 latency ms (the cushion the Player
    //   keeps, 0 = its default);
    //   v2: u8 direction (EMUNET_DIR_*; 0 = OUT, as v1). One stream per
    //   direction: an OPEN replaces that direction's stream, the other
    //   plays on.
    //   then u8 flags (EMUNET_OPEN_*; absent = 0).
    EMUNET_MSG_OPEN        = 5,
    // Player -> client: u8 result (EMUNET_OK / EMUNET_E_*), str message,
    //   u32 device rate, u32 latency frames (at the stream rate: the
    //   cushion plus the device's own buffer);
    //   v2: u8 direction, u8 mode (EMUNET_MODE_*), u8 device format
    //   (one EMUNET_FMT_*: what the device was opened with);
    //   then u8 flags: the EMUNET_OPEN_* the Player HONOURS (absent = 0,
    //   an older Player: none).
    EMUNET_MSG_OPEN_ACK    = 6,
    // Player -> client: u32 probe id, u16 datagram bytes received.
    // The answer to a UDP probe packet (EMUNET_PT_PROBE).
    EMUNET_MSG_PROBE_ACK   = 7,
    // client -> Player: empty. Doubles as the keep-alive.
    EMUNET_MSG_STATUS_REQ  = 8,
    // Player -> client: u8 state (EMUNET_ST_*), u32 packets, u32 lost,
    //   u32 late, u32 underruns, u32 overruns, u32 backlog frames,
    //   i32 servo ppm, u32 latency frames (all of the OUT stream);
    //   v2: the IN stream - u8 state, u32 packets sent, u32 glitches (the
    //   device lost captured audio), u32 frames sent
    EMUNET_MSG_STATUS      = 9,
    // client -> Player: empty. The Player stops and closes the session.
    EMUNET_MSG_CLOSE       = 10,
    // Player -> client: u16 code (EMUNET_E_*), str message. The session
    // stays open unless the Player closes it.
    EMUNET_MSG_ERROR       = 11,
    // v2, client -> Player: u8 direction. That direction's stream stops;
    // the session and the other direction go on.
    EMUNET_MSG_STOP        = 12
};

// OPEN flags (the redesign's step 3, 2026-12-05). PACED, on an OUT stream:
// the client follows the Player's device clock - it sends at the pace the
// Player's STATUS backlog says the device consumes - so the Player plays
// the frames as they come, no servo and no converter: bit-exact. The
// Player answers in OPEN_ACK's flags whether it does; one that does not
// (an older one) runs its servo, and the client sends as it would anyway.
#define EMUNET_OPEN_PACED  0x01

// Directions (LIST, OPEN, STOP). OUT = the client plays to the Player's
// device; IN = the Player sends what its device captures.
enum {
    EMUNET_DIR_OUT = 1,
    EMUNET_DIR_IN  = 2
};

// How an endpoint is opened (LIST, OPEN_ACK). SHARED: other programs keep
// sounding and the system converts rate and format - not bit-exact.
// EXCLUSIVE: the device alone, at a rate and format it takes as they are -
// the system converts nothing, and other programs on that device are
// silent meanwhile.
enum {
    EMUNET_MODE_SHARED    = 1,
    EMUNET_MODE_EXCLUSIVE = 2,
    EMUNET_MODE_DRIVER    = 3    // ASIO: the driver's own, always alone
};

// Sample formats a device takes (LIST, a mask) or was opened with
// (OPEN_ACK, one). On the wire the audio stays L24 / L16; these say what
// the Player writes to, or reads from, the device.
#define EMUNET_FMT_S16     0x01     // 16-bit integer
#define EMUNET_FMT_S24     0x02     // 24-bit integer in 3 bytes
#define EMUNET_FMT_S24_32  0x04     // 24-bit integer in a 32-bit container
#define EMUNET_FMT_S32     0x08     // 32-bit integer
#define EMUNET_FMT_F32     0x10     // 32-bit float

// The most rates one LIST entry carries.
#define EMUNET_MAX_RATES   16

// The Player closes a session that has sent nothing for this long. The
// client sends STATUS_REQ about once a second.
#define EMUNET_SESSION_TIMEOUT_MS  5000

// Endpoint API (LIST). One Player can offer several.
enum {
    EMUNET_API_WASAPI    = 1,   // Windows audio (Vista and later)
    EMUNET_API_ASIO      = 2,
    EMUNET_API_WAVEOUT   = 3,   // Windows audio on Windows 98
    EMUNET_API_PIPEWIRE  = 4,
    EMUNET_API_COREAUDIO = 5,
    // A listening Vaux of an emusbk hub (docs/vaux-plan.md, item 8): the
    // "device" is that hub's routing matrix - the Vaux's row and column.
    EMUNET_API_VAUX      = 6
};

// Endpoint flags (LIST).
#define EMUNET_EPF_DEFAULT  0x01    // the system's default for its direction
#define EMUNET_EPF_ANY_RATE 0x02    // v2: any rate is taken (the system converts)

// Results and error codes (OPEN_ACK, ERROR).
enum {
    EMUNET_OK            = 0,
    EMUNET_E_VERSION     = 1,   // protocol version not supported
    EMUNET_E_BUSY        = 2,   // another client holds the Player
    EMUNET_E_NO_ENDPOINT = 3,   // the id names no endpoint
    EMUNET_E_FORMAT      = 4,   // rate / channels / sample size refused
    EMUNET_E_DEVICE      = 5,   // the endpoint failed to open
    EMUNET_E_PROTOCOL    = 6,   // a message out of order or malformed
    // The client's address is not on the Player's allowed list (owner,
    // 2026-12-06). Sent as the answer to the HELLO, then the Player closes;
    // nothing else is served - not even the endpoint list. An older client
    // sees an ERROR it logs, or just the connection closing.
    EMUNET_E_NOT_ALLOWED = 7
};

// Player state (STATUS).
enum {
    EMUNET_ST_IDLE      = 0,    // no stream open
    EMUNET_ST_BUFFERING = 1,    // open, filling the cushion
    EMUNET_ST_PLAYING   = 2,
    // Received and running, but NOTHING THERE LISTENS (owner, 2026-12-07):
    // a hub's listening Vaux whose row goes nowhere on that computer. The
    // client's Router greys the cell - audio is not flowing anywhere. A
    // Netplay never sends it (its output IS the listener). An older client
    // reads "not playing" - grey too - and words it as its fallback.
    EMUNET_ST_UNHEARD   = 3
};

// ---- audio (UDP, RTP) ------------------------------------------------
//
// RTP header (12 bytes): V=2, P=0, X=0, CC=0; M set on a stream's first
// packet; PT below; sequence number; timestamp in sample frames; SSRC =
// the session token from HELLO_ACK. The payload is interleaved PCM,
// big-endian, the standard RTP L24 / L16 payloads.
#define EMUNET_RTP_HDR_BYTES   12
#define EMUNET_PT_L24          96    // dynamic payload types, fixed by OPEN
#define EMUNET_PT_L16          97
// The jumbo probe: payload = u32 probe id, then padding to the size
// being tested. The Player answers each one it receives with PROBE_ACK
// on the TCP session. Never played.
#define EMUNET_PT_PROBE        127
// v2, client -> Player: "here I am" for the IN stream, no payload. The
// Player sends the IN stream's RTP to the address and port the latest of
// these came from (the session's peer, the session's token). The client
// sends one after opening IN and about once a second after, from the
// socket it receives on: the reply is then traffic to a flow the client
// began, which a firewall on its side lets in without a rule.
#define EMUNET_PT_HERE         126
// The IN stream's RTP (Player -> client): the same L24 / L16 payload
// types, the session's token as SSRC, M on its first packet.

// Audio bytes per packet. Standard frames: 1400 bytes of samples leave
// room under a 1500-byte MTU for IP, UDP and RTP and some for a tunnel.
// Jumbo frames: 9000 - IP 20 - UDP 8 - RTP 12.
#define EMUNET_AUDIO_MAX_STD    1400
#define EMUNET_AUDIO_MAX_JUMBO  8960
#define EMUNET_UDP_MAX          (EMUNET_RTP_HDR_BYTES + EMUNET_AUDIO_MAX_JUMBO)

// A packet's length is the latency choice and the MTU only caps it.
#define EMUNET_PACKET_MS        1

#endif /* EMUSBK_NET_PROTO_H */
