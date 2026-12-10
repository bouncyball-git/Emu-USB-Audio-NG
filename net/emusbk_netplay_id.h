// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_netplay_id.h — the Netplay as the other programs on its computer
// see it, and the port rule that follows (owner, 2026-12-07).
//
// A hub's listening Vauxes and a Netplay default to the SAME port,
// EMUNET_DEFAULT_PORT (47000). On a computer that has both, THE HUB
// YIELDS: its default becomes 47001 while a Netplay holds 47000 here -
// one running on it, or one set to start with Windows on its default
// port - so the ports never swap after a reboot and another computer's
// Vaux keeps reaching the one it was set to. A port set by hand is used
// as it is.
//
// ONE copy: the Netplay names its registry key, its Run value and its
// one-per-port mutex from here (windows/netplayd/emusbk_netplayd_app.h) -
// on the Mac its file, its login item and its port lock
// (macos/netplayd/emusbk_netplayd_app.h); the hub (hub/emusbk_hub_vaux.cpp)
// and the panel read the rule from here.
//
// Plain C, header-only, nothing newer than C89: the Netplay builds it for
// Windows 98 too (EmuNetplayHolds is not called there).
#ifndef EMUSBK_NETPLAY_ID_H
#define EMUSBK_NETPLAY_ID_H

#include "emusbk_net_proto.h"

// HKCU\Software\emusbk Netplay - its own key, apart from the suite's: the
// Netplay is installed on computers without the suite.
#define EMUNET_NETPLAY_REG_KEY_W   L"Software\\emusbk Netplay"
#define EMUNET_NETPLAY_PORT_W      L"Port"      // DWORD; absent or 0 = EMUNET_DEFAULT_PORT
#define EMUNET_NETPLAY_RUN_KEY_W   L"Software\\Microsoft\\Windows\\CurrentVersion\\Run"
#define EMUNET_NETPLAY_RUN_VALUE_W L"emusbk Netplay"
// Owned by the Netplay that listens on the port, from its start.
#define EMUNET_NETPLAY_MUTEX_FMT_W L"Local\\emusbk_netplayd_%u"

// A hub's listening port beside a Netplay that holds the default.
#define EMUNET_HUB_PORT_BESIDE_NETPLAY (EMUNET_DEFAULT_PORT + 1)

#ifdef _WIN32
#include <windows.h>
#include <stdio.h>

// Does a Netplay hold `port` on this computer, for this user? One runs on
// it now, or one starts with Windows on it (its stored port).
static __inline int EmuNetplayHolds(unsigned port) {
    wchar_t name[64];
    HANDLE h;
    DWORD v = 0, cb = sizeof(v);
    _snwprintf_s(name, sizeof(name) / sizeof(name[0]), _TRUNCATE, EMUNET_NETPLAY_MUTEX_FMT_W, port);
    h = OpenMutexW(SYNCHRONIZE, FALSE, name);
    if (h) {
        CloseHandle(h);
        return 1;
    }
    if (RegGetValueW(HKEY_CURRENT_USER, EMUNET_NETPLAY_RUN_KEY_W, EMUNET_NETPLAY_RUN_VALUE_W,
                     RRF_RT_REG_SZ, NULL, NULL, NULL) != ERROR_SUCCESS) {
        return 0;
    }
    if (RegGetValueW(HKEY_CURRENT_USER, EMUNET_NETPLAY_REG_KEY_W, EMUNET_NETPLAY_PORT_W,
                     RRF_RT_REG_DWORD, NULL, &v, &cb) != ERROR_SUCCESS || v == 0 || v > 65535) {
        v = EMUNET_DEFAULT_PORT;
    }
    return v == port;
}
#elif defined(__APPLE__)
#include <errno.h>
#include <fcntl.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

// THE MAC'S NAMES (macos/netplayd/emusbk_netplayd_app.h), under the home
// of the user the process runs as - the Netplay's, and hubd's too (a
// LaunchDaemon with the user's UserName):
//   its directory, its own apart from the suite's settings.ini;
//   its configuration there, "Name = value" lines (the registry's names);
//   one lock file per port, flock'ed while a Netplay listens on it - the
//     Windows mutex;
//   "Start at login", a LaunchAgent - the Windows Run value.
#define EMUNET_NETPLAY_DIR_MAC      "Library/Application Support/emusbk Netplay"
#define EMUNET_NETPLAY_CFG_MAC      "netplay.ini"
#define EMUNET_NETPLAY_LOCK_FMT_MAC "port-%u.lock"
#define EMUNET_NETPLAY_AGENT_LABEL  "com.emusbk.netplay"
#define EMUNET_NETPLAY_AGENT_MAC    "Library/LaunchAgents/" EMUNET_NETPLAY_AGENT_LABEL ".plist"

// The home of the user this process runs as: the password database's, a
// daemon may have no HOME.
static __inline const char* EmuNetplayHome(void) {
    const struct passwd* pw = getpwuid(getuid());
    const char* h = pw && pw->pw_dir && pw->pw_dir[0] ? pw->pw_dir : getenv("HOME");
    return h && h[0] ? h : "/tmp";
}

// The stored port ("Port = N" in the configuration), or the default.
static __inline unsigned EmuNetplayStoredPort(void) {
    char path[1024], line[256];
    unsigned v = 0;
    FILE* f;
    snprintf(path, sizeof(path), "%s/%s/%s", EmuNetplayHome(), EMUNET_NETPLAY_DIR_MAC,
             EMUNET_NETPLAY_CFG_MAC);
    f = fopen(path, "r");
    if (f) {
        while (fgets(line, sizeof(line), f)) {
            const char* p = line;
            while (*p == ' ' || *p == '\t') p++;
            if (strncmp(p, "Port", 4) != 0) continue;
            p += 4;
            while (*p == ' ' || *p == '\t') p++;
            if (*p++ != '=') continue;
            v = (unsigned)strtoul(p, NULL, 10);
        }
        fclose(f);
    }
    return v && v <= 65535 ? v : EMUNET_DEFAULT_PORT;
}

// Does a Netplay hold `port` on this computer, for this user? One runs on
// it now (its lock file is locked), or one starts at login on it (its
// stored port).
static __inline int EmuNetplayHolds(unsigned port) {
    char path[1024], name[32];
    struct stat st;
    int fd;
    snprintf(name, sizeof(name), EMUNET_NETPLAY_LOCK_FMT_MAC, port);
    snprintf(path, sizeof(path), "%s/%s/%s", EmuNetplayHome(), EMUNET_NETPLAY_DIR_MAC, name);
    fd = open(path, O_RDONLY | O_CLOEXEC);      // never made here: absent = none runs
    if (fd >= 0) {
        int held = 0;
        if (flock(fd, LOCK_SH | LOCK_NB) != 0) held = errno == EWOULDBLOCK;
        else flock(fd, LOCK_UN);
        close(fd);
        if (held) return 1;
    }
    snprintf(path, sizeof(path), "%s/%s", EmuNetplayHome(), EMUNET_NETPLAY_AGENT_MAC);
    if (stat(path, &st) != 0) return 0;
    return EmuNetplayStoredPort() == port;
}
#else
static __inline int EmuNetplayHolds(unsigned port) {
    (void)port;
    return 0;                                   // Linux: no Netplay yet
}
#endif

// THE HUB'S DEFAULT LISTENING PORT (no ListenPort set): 47000, or 47001
// beside a Netplay that holds 47000.
static __inline unsigned EmuNetHubDefaultPort(void) {
    return EmuNetplayHolds(EMUNET_DEFAULT_PORT) ? EMUNET_HUB_PORT_BESIDE_NETPLAY
                                                : EMUNET_DEFAULT_PORT;
}

#endif /* EMUSBK_NETPLAY_ID_H */
