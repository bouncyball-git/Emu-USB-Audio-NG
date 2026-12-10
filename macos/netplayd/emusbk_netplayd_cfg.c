// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_netplayd_cfg.c — the Netplay's configuration on the Mac (owner,
// 2026-12-06, ported from windows/netplayd/emusbk_netplayd_cfg.c): its
// port, its allowed list and its two strips in its own file, "Start at
// login" as a LaunchAgent, and the one-per-port lock. Read and written by
// the app (macos/netplay/) only; the hub reads the port and the lock
// (net/emusbk_netplay_id.h).
//
// The file, ~/Library/Application Support/emusbk Netplay/netplay.ini:
//
//     Port = 47000
//     Allowed = 192.168.1.20, 192.168.1.0/24
//     OutGain = -600
//     ...
//
// The names are the Windows registry values' (the list in one line, the
// hub's listening Vauxes' form, net/emusbk_netallow.h). Every write puts
// the whole file back through a temp file and rename(): a reader never
// sees half of it. Only the app writes it.
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#include <wchar.h>

#include "emusbk_netplayd_app.h"
#include "../../hub/emusbk_strips.h"       // EMUSBK_STRIP_*, EMUSBK_MONO_*

#define NP_CFG_LINES    64
#define NP_CFG_LINE_MAX 1024

// ---- addresses -----------------------------------------------------------------
// The rules are net/emusbk_netallow.h's, ONE copy with the hub's listening
// Vauxes. Addresses are ASCII: UTF-8 and wchar_t agree on them.

static void Widen(const char* s, wchar_t* out, size_t cch) {
    size_t i;
    for (i = 0; i + 1 < cch && s[i]; i++) out[i] = (wchar_t)(unsigned char)s[i];
    out[i] = L'\0';
}

static void Narrow(const wchar_t* s, char* out, size_t cap) {
    size_t i;
    for (i = 0; i + 1 < cap && s[i]; i++) out[i] = s[i] < 128 ? (char)s[i] : '?';
    out[i] = '\0';
}

int NpParseNet(const char* s, NpNet* out) {
    wchar_t w[64];
    Widen(s ? s : "", w, sizeof(w) / sizeof(w[0]));
    return EmuNetAllowParse(w, out);
}

void NpFormatIp(EmuNetU32 ip, char* out, size_t cap) {
    NpNet n;
    n.ip   = ip;
    n.mask = 0xFFFFFFFFu;
    NpFormatNet(&n, out, cap);
}

void NpFormatNet(const NpNet* n, char* out, size_t cap) {
    wchar_t w[24];
    EmuNetAllowFormat(n, w, sizeof(w) / sizeof(w[0]));
    Narrow(w, out, cap);
}

// ---- the file -------------------------------------------------------------------

const char* NpCfgDir(void) {
    static char dir[1024];
    if (!dir[0]) {
        char parent[1024];
        snprintf(parent, sizeof(parent), "%s/Library/Application Support", EmuNetplayHome());
        mkdir(parent, 0755);
        snprintf(dir, sizeof(dir), "%s/%s", EmuNetplayHome(), EMUNET_NETPLAY_DIR_MAC);
        mkdir(dir, 0755);
    }
    return dir;
}

static void CfgPath(char* out, size_t cap) {
    snprintf(out, cap, "%s/%s", NpCfgDir(), EMUNET_NETPLAY_CFG_MAC);
}

typedef struct {
    int  n;
    char line[NP_CFG_LINES][NP_CFG_LINE_MAX];
} NpCfgFile;

static void CfgRead(NpCfgFile* f) {
    char path[1100];
    FILE* fp;
    f->n = 0;
    CfgPath(path, sizeof(path));
    fp = fopen(path, "r");
    if (!fp) return;
    while (f->n < NP_CFG_LINES && fgets(f->line[f->n], NP_CFG_LINE_MAX, fp)) {
        char* e = f->line[f->n] + strlen(f->line[f->n]);
        while (e > f->line[f->n] && (e[-1] == '\n' || e[-1] == '\r')) *--e = '\0';
        f->n++;
    }
    fclose(fp);
}

// The line "name = value": its value, or NULL.
static const char* CfgFind(const NpCfgFile* f, const char* name) {
    const size_t len = strlen(name);
    int i;
    for (i = 0; i < f->n; i++) {
        const char* p = f->line[i];
        while (*p == ' ' || *p == '\t') p++;
        if (strncmp(p, name, len) != 0) continue;
        p += len;
        while (*p == ' ' || *p == '\t') p++;
        if (*p != '=') continue;
        p++;
        while (*p == ' ' || *p == '\t') p++;
        return p;
    }
    return NULL;
}

// Set (value non-NULL) or remove one name, in place or at the end.
static void CfgPut(NpCfgFile* f, const char* name, const char* value) {
    const size_t len = strlen(name);
    int i, k;
    for (i = 0; i < f->n; i++) {
        const char* p = f->line[i];
        while (*p == ' ' || *p == '\t') p++;
        if (strncmp(p, name, len) != 0) continue;
        p += len;
        while (*p == ' ' || *p == '\t') p++;
        if (*p != '=') continue;
        if (value) {
            snprintf(f->line[i], NP_CFG_LINE_MAX, "%s = %s", name, value);
        } else {
            for (k = i; k + 1 < f->n; k++) memcpy(f->line[k], f->line[k + 1], NP_CFG_LINE_MAX);
            f->n--;
        }
        return;
    }
    if (value && f->n < NP_CFG_LINES) snprintf(f->line[f->n++], NP_CFG_LINE_MAX, "%s = %s", name, value);
}

// The whole file back, through a temp file and rename(). 1 = written.
static int CfgWrite(const NpCfgFile* f) {
    char path[1100], tmp[1120];
    FILE* fp;
    int i, ok;
    CfgPath(path, sizeof(path));
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    fp = fopen(tmp, "w");
    if (!fp) return 0;
    for (i = 0; i < f->n; i++) fprintf(fp, "%s\n", f->line[i]);
    ok = fflush(fp) == 0 && fsync(fileno(fp)) == 0;
    ok = fclose(fp) == 0 && ok;
    if (!ok || rename(tmp, path) != 0) {
        unlink(tmp);
        return 0;
    }
    return 1;
}

static int CfgSet(const char* name, const char* value) {
    NpCfgFile* f = (NpCfgFile*)malloc(sizeof(NpCfgFile));
    int ok;
    if (!f) return 0;
    CfgRead(f);
    CfgPut(f, name, value);
    ok = CfgWrite(f);
    free(f);
    return ok;
}

// ---- the port and the allowed list -------------------------------------------------

unsigned NpCfgPort(void) {
    return EmuNetplayStoredPort();          // the hub's reading, one copy
}

int NpCfgSetPort(unsigned port) {
    char v[16];
    snprintf(v, sizeof(v), "%u", port);
    return CfgSet("Port", port == EMUNET_DEFAULT_PORT ? NULL : v);
}

int NpCfgLoadAllowed(NpNet* list, int max) {
    NpCfgFile* f = (NpCfgFile*)malloc(sizeof(NpCfgFile));
    const char* v;
    int n = 0;
    if (!f) return 0;
    CfgRead(f);
    v = CfgFind(f, "Allowed");
    if (v) {
        wchar_t w[NP_CFG_LINE_MAX];
        Widen(v, w, NP_CFG_LINE_MAX);
        n = EmuNetAllowParseList(w, list, max);   // what is not an entry is skipped
    }
    free(f);
    return n;
}

int NpCfgSaveAllowed(const NpNet* list, int n) {
    wchar_t w[EMUNET_ALLOWED_MAX * 22];
    char v[EMUNET_ALLOWED_MAX * 22];
    EmuNetAllowFormatList(list, n, w, sizeof(w) / sizeof(w[0]));
    Narrow(w, v, sizeof(v));
    return CfgSet("Allowed", v);            // "" = this computer only
}

// ---- the strips -------------------------------------------------------------

static const char* const kStripField[7] = {
    "Gain", "Pan", "Mute", "Dim", "DimPrev", "Mono", "MonoSrc"
};

static long Clamp(long v, long lo, long hi) {
    return v < lo ? lo : v > hi ? hi : v;
}

void NpCfgStrip(int which, NpStripCfg* c) {
    long* const fld[7] = { &c->gain_cdb, &c->pan, &c->mute, &c->dim, &c->dim_prev_cdb,
                           &c->mono, &c->mono_src };
    NpCfgFile* f = (NpCfgFile*)malloc(sizeof(NpCfgFile));
    int i;
    memset(c, 0, sizeof(*c));
    c->gain_cdb     = EMUSBK_STRIP_GAIN_UNITY;
    c->dim_prev_cdb = EMUSBK_STRIP_GAIN_UNITY;
    c->mono_src     = EMUSBK_MONO_FOLD;
    if (f) {
        CfgRead(f);
        for (i = 0; i < 7; i++) {
            char name[24];
            const char* v;
            snprintf(name, sizeof(name), "%s%s", which == NP_STRIP_IN ? "In" : "Out", kStripField[i]);
            v = CfgFind(f, name);
            if (v && v[0]) *fld[i] = strtol(v, NULL, 10);
        }
        free(f);
    }
    // Anyone could have written these.
    c->gain_cdb     = Clamp(c->gain_cdb, EMUSBK_STRIP_GAIN_MIN, EMUSBK_STRIP_GAIN_MAX);
    c->dim_prev_cdb = Clamp(c->dim_prev_cdb, EMUSBK_STRIP_GAIN_MIN, EMUSBK_STRIP_GAIN_MAX);
    c->pan          = Clamp(c->pan, EMUSBK_STRIP_PAN_MIN, EMUSBK_STRIP_PAN_MAX);
    c->mute         = c->mute != 0;
    c->dim          = c->dim != 0;
    c->mono         = c->mono != 0;
    c->mono_src     = Clamp(c->mono_src, EMUSBK_MONO_FOLD, EMUSBK_MONO_RIGHT);
}

int NpCfgSetStrip(int which, const NpStripCfg* c) {
    const long v[7] = { c->gain_cdb, c->pan, c->mute, c->dim, c->dim_prev_cdb, c->mono,
                        c->mono_src };
    NpCfgFile* f = (NpCfgFile*)malloc(sizeof(NpCfgFile));
    int i, ok;
    if (!f) return 0;
    CfgRead(f);
    for (i = 0; i < 7; i++) {
        char name[24], val[24];
        snprintf(name, sizeof(name), "%s%s", which == NP_STRIP_IN ? "In" : "Out", kStripField[i]);
        snprintf(val, sizeof(val), "%ld", v[i]);
        CfgPut(f, name, val);
    }
    ok = CfgWrite(f);
    free(f);
    return ok;
}

// ---- start at login --------------------------------------------------------------
// A LaunchAgent in the user's own LaunchAgents: launchd starts it at the
// next login, as Windows reads the Run value at the next logon. It is not
// loaded now - this copy runs already.

static void AgentPath(char* out, size_t cap) {
    snprintf(out, cap, "%s/%s", EmuNetplayHome(), EMUNET_NETPLAY_AGENT_MAC);
}

int NpCfgRunAtLogon(void) {
    char path[1100];
    struct stat st;
    AgentPath(path, sizeof(path));
    return stat(path, &st) == 0;
}

// XML-escaped, for the one string the agent holds.
static void XmlEscape(const char* s, char* out, size_t cap) {
    size_t o = 0;
    for (; *s && o + 7 < cap; s++) {
        const char* e = *s == '&' ? "&amp;" : *s == '<' ? "&lt;" : *s == '>' ? "&gt;" : NULL;
        if (e) {
            memcpy(out + o, e, strlen(e));
            o += strlen(e);
        } else {
            out[o++] = *s;
        }
    }
    out[o] = '\0';
}

int NpCfgSetRunAtLogon(int on, const char* exe) {
    char path[1100], tmp[1120], dir[1100], esc[2200];
    FILE* fp;
    int ok;
    AgentPath(path, sizeof(path));
    if (!on) return unlink(path) == 0 || errno == ENOENT;
    if (!exe || !exe[0]) return 0;
    snprintf(dir, sizeof(dir), "%s/Library/LaunchAgents", EmuNetplayHome());
    mkdir(dir, 0755);
    XmlEscape(exe, esc, sizeof(esc));
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    fp = fopen(tmp, "w");
    if (!fp) return 0;
    // This copy of the program, by its full path; no arguments - the port
    // comes from the configuration. Not kept alive: Quit means quit until
    // the next login, as on Windows.
    fprintf(fp,
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
            "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
            "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
            "<!-- emusbk Netplay: Start at login, from its menu. -->\n"
            "<plist version=\"1.0\">\n<dict>\n"
            "\t<key>Label</key>\n\t<string>%s</string>\n"
            "\t<key>ProgramArguments</key>\n\t<array>\n\t\t<string>%s</string>\n\t</array>\n"
            "\t<key>RunAtLoad</key>\n\t<true/>\n"
            "\t<key>LimitLoadToSessionType</key>\n\t<string>Aqua</string>\n"
            "\t<key>ProcessType</key>\n\t<string>Interactive</string>\n"
            "</dict>\n</plist>\n",
            EMUNET_NETPLAY_AGENT_LABEL, esc);
    ok = fclose(fp) == 0;
    if (!ok || rename(tmp, path) != 0) {
        unlink(tmp);
        return 0;
    }
    return 1;
}

int NpCfgRunAtLogonIs(const char* exe) {
    char path[1100], esc[2200], want[2300], buf[8192];
    FILE* fp;
    size_t n;
    AgentPath(path, sizeof(path));
    fp = fopen(path, "r");
    if (!fp) return 0;
    n = fread(buf, 1, sizeof(buf) - 1, fp);
    fclose(fp);
    buf[n] = '\0';
    XmlEscape(exe ? exe : "", esc, sizeof(esc));
    snprintf(want, sizeof(want), "<string>%s</string>", esc);
    return strstr(buf, want) != NULL;
}

// ---- one Netplay per port ------------------------------------------------------------

int NpPortLock(unsigned port, int* fd) {
    char path[1100], name[32];
    int f, tries;
    *fd = -1;
    snprintf(name, sizeof(name), EMUNET_NETPLAY_LOCK_FMT_MAC, port);
    snprintf(path, sizeof(path), "%s/%s", NpCfgDir(), name);
    f = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (f < 0) return 1;                    // no lock to take: nothing says another holds it
    // A few tries: the hub's look (EmuNetplayHolds) holds a shared lock for
    // an instant.
    for (tries = 0; tries < 5; tries++) {
        if (flock(f, LOCK_EX | LOCK_NB) == 0) {
            *fd = f;
            return 1;
        }
        if (errno != EWOULDBLOCK) break;
        usleep(20 * 1000);
    }
    close(f);
    return 0;
}

void NpPortUnlock(int fd) {
    if (fd < 0) return;
    flock(fd, LOCK_UN);
    close(fd);
}
