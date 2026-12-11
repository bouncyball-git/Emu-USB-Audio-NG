// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// emusbk_settings_file.c - engine/emusbk_settings.h as one file, for Linux
// and the Mac (it was linux/os/emusbk_settings_linux.c until 2026-11-29).
//
// The store is ONE FILE, INI-shaped:
//
//     Linux  $XDG_CONFIG_HOME/emusbk/settings.ini (so ~/.config/emusbk/settings.ini)
//     Mac    ~/Library/Application Support/emusbk/settings.ini
//
// WHY A FILE ON THE MAC TOO, not CFPreferences (the first Mac store,
// emusbk_settings_mac.c, retired): emusbk-hubd runs as a LaunchDaemon with
// the user's UserName - its Mach service must be in the system namespace for
// Core Audio's driver helper to see it - and a process outside the login
// session reaches the user's preferences through a DIFFERENT cfprefsd than
// the user's own apps do. Measured 2026-11-29: a value the user wrote reached
// the plist on disk within a second and the daemon never saw it; and two
// cfprefsd instances writing one plist can each overwrite the other's
// changes. A file with rename() and flock has no per-session server between
// its writers.
//
// The format:
//
//     [Routing/Vasio1]
//     hw_1234 = 1
//     [VirtualSlots/3]
//     Name = "Vasio1"
//     Kind = 0
//
// A section is a Windows key path with the "Software\\emusbk\\" prefix
// stripped and '\\' -> '/', the same mapping the Mac's preferences
// domain uses, so the key contract in CLAUDE2.md holds on all three. A
// number is a DWORD; a quoted string (backslash-escaped) is a string,
// which is what lets EnumValue say which it saw. Both scopes land in
// the one file: there is no installer-written machine table here.
//
// Every operation parses the file (it is a few KB; a parse at the
// supervisor's 2 Hz is nothing) and a write puts the whole file back
// through a temp file and rename(), so a reader never sees half a
// store. Read-modify-write is serialised across processes with flock on
// a lock file beside it (the daemon and the app both write).
//
// A key EXISTS when its section is present, values or not, exactly as a
// registry key does: EnsureKey writes an empty section, DeleteKey
// removes the section and every one under it.
//
// The watch: on Linux inotify on the directory (rename() delivers
// IN_MOVED_TO for the file, a real notification); on the Mac the file's
// identity - inode, size, modification time to the nanosecond - checked on
// each poll (the hub polls at 2 Hz, the daemon at 1 Hz).

#if defined(__linux__) || defined(__APPLE__)

#include "emusbk_settings.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <pthread.h>
#include <sys/file.h>
#include <sys/stat.h>
#if defined(__linux__)
#include <sys/inotify.h>
#define EMU_ST_MTIM(sb) ((sb).st_mtim)
#else
#include <pwd.h>
#define EMU_ST_MTIM(sb) ((sb).st_mtimespec)
#endif
#include <unistd.h>
#include <wchar.h>

#define EMU_INI_MAX_ENTRIES 4096
#define EMU_INI_KEY_MAX     512
// A string value's longest: the Windows registry takes far more, and the
// panel's RecentNotices (20 notices, a line each) needs ~8 KB.
#define EMU_INI_VAL_MAX     16384

// ---- paths ----------------------------------------------------------------
static const char* ConfigDir(char* out, size_t cap) {
#if defined(__linux__)
    const char* x = getenv("XDG_CONFIG_HOME");
    const char* h = getenv("HOME");
    if (x && x[0]) snprintf(out, cap, "%s/emusbk", x);
    else if (h && h[0]) snprintf(out, cap, "%s/.config/emusbk", h);
    else snprintf(out, cap, "/tmp/emusbk");
#else
    // The home of the user this process RUNS AS, from the password database:
    // a LaunchDaemon with UserName need not have $HOME, and the store must be
    // the same file the user's own apps use.
    const struct passwd* pw = getpwuid(getuid());
    const char* h = (pw && pw->pw_dir && pw->pw_dir[0]) ? pw->pw_dir : getenv("HOME");
    snprintf(out, cap, "%s/Library/Application Support/emusbk", (h && h[0]) ? h : "/tmp");
#endif
    return out;
}
static void EnsureDir(const char* dir) {
    char parent[1024];
    const char* slash = strrchr(dir, '/');
    if (slash && slash != dir) {
        size_t n = (size_t)(slash - dir);
        if (n < sizeof(parent)) { memcpy(parent, dir, n); parent[n] = 0; mkdir(parent, 0700); }
    }
    mkdir(dir, 0700);
}
static const char* StorePath(char* out, size_t cap) {
    char dir[1024];
    ConfigDir(dir, sizeof(dir));
    snprintf(out, cap, "%s/settings.ini", dir);
    return out;
}

// ---- key mapping ------------------------------------------------------
static void MapSection(const wchar_t* key, char* out, size_t cap) {
    static const char* prefixes[] = { "Software/emusbk/", "Software/emusbk" };
    char kb[EMU_INI_KEY_MAX];
    size_t i, o = 0, skip = 0;
    EmuWideToUtf8(key ? key : L"", kb, sizeof(kb));
    for (i = 0; kb[i]; i++) if (kb[i] == '\\') kb[i] = '/';
    for (i = 0; i < 2; i++) {
        size_t n = strlen(prefixes[i]);
        if (strncasecmp(kb, prefixes[i], n) == 0) { skip = n; break; }
    }
    for (i = skip; kb[i] && o + 1 < cap; i++) out[o++] = kb[i];
    while (o > 0 && out[o - 1] == '/') o--;      // no trailing slash
    out[o] = 0;
}

// ---- the parsed store -------------------------------------------------
typedef struct {
    char section[EMU_INI_KEY_MAX];
    char name[EMU_INI_KEY_MAX];      // empty = the section marker itself
    int  is_dword;
    DWORD dword;
    char* str;                       // malloc'd when !is_dword && name[0]
} Entry;

typedef struct {
    Entry* e;
    int    n;
} Store;

static void StoreFree(Store* st) {
    int i;
    for (i = 0; i < st->n; i++) free(st->e[i].str);
    free(st->e);
    st->e = NULL; st->n = 0;
}

static Entry* StoreAdd(Store* st) {
    Entry* e;
    if (st->n >= EMU_INI_MAX_ENTRIES) return NULL;
    e = (Entry*)realloc(st->e, (size_t)(st->n + 1) * sizeof(Entry));
    if (!e) return NULL;
    st->e = e;
    e = &st->e[st->n++];
    memset(e, 0, sizeof(*e));
    return e;
}

// A value's escapes (PutQuoted): \" \\ and \n \r \t - a line break inside
// a value would otherwise end its line in the file. Any other \x is x.
static void Unquote(const char* in, char* out, size_t cap) {
    size_t o = 0;
    const char* p = in + 1;                      // past the opening quote
    while (*p && *p != '"' && o + 1 < cap) {
        char c = *p++;
        if (c == '\\' && *p) {
            c = *p++;
            if (c == 'n') c = '\n';
            else if (c == 'r') c = '\r';
            else if (c == 't') c = '\t';
        }
        out[o++] = c;
    }
    out[o] = 0;
}

// Parse the file into st. A missing file is an empty store.
static int StoreParse(Store* st, const char* path) {
    char line[EMU_INI_KEY_MAX + EMU_INI_VAL_MAX + 8];
    char cur[EMU_INI_KEY_MAX] = "";
    int in_sec = 0;                              // a header seen: "[]" is the root's, values and all
    FILE* f;
    st->e = NULL; st->n = 0;
    f = fopen(path, "rb");
    if (!f) return 1;
    while (fgets(line, sizeof(line), f)) {
        char* p = line;
        char* end;
        const size_t got = strlen(line);
        if (got == sizeof(line) - 1 && line[got - 1] != '\n') {
            // Longer than any key and value the writer makes: skipped whole,
            // never read as a head and a tail line of its own (audit 3 S3).
            int c;
            while ((c = fgetc(f)) != EOF && c != '\n') {}
            continue;
        }
        while (*p == ' ' || *p == '\t') p++;
        end = p + strlen(p);
        while (end > p && (end[-1] == '\n' || end[-1] == '\r' || end[-1] == ' ' || end[-1] == '\t')) *--end = 0;
        if (!*p || *p == '#' || *p == ';') continue;
        if (*p == '[') {
            char* close = strchr(p, ']');
            Entry* e;
            if (!close) continue;
            *close = 0;
            snprintf(cur, sizeof(cur), "%s", p + 1);
            in_sec = 1;
            e = StoreAdd(st);
            if (!e) break;
            snprintf(e->section, sizeof(e->section), "%s", cur);
        } else {
            char* eq = strchr(p, '=');
            char* v;
            Entry* e;
            if (!eq || !in_sec) continue;
            *eq = 0;
            end = eq;
            while (end > p && (end[-1] == ' ' || end[-1] == '\t')) *--end = 0;
            v = eq + 1;
            while (*v == ' ' || *v == '\t') v++;
            e = StoreAdd(st);
            if (!e) break;
            snprintf(e->section, sizeof(e->section), "%s", cur);
            snprintf(e->name, sizeof(e->name), "%s", p);
            if (*v == '"') {
                char buf[EMU_INI_VAL_MAX];
                Unquote(v, buf, sizeof(buf));
                e->str = strdup(buf);
            } else {
                e->is_dword = 1;
                e->dword = (DWORD)strtoul(v, NULL, 0);
            }
        }
    }
    fclose(f);
    return 1;
}

// The parsed store is CACHED against the file's identity (mtime, size,
// inode): the hub reads dozens of values per tick, and each read would
// otherwise parse the file again. A read copies the cache; a write goes
// through the cache too, so the copy is always of the latest state.
static pthread_mutex_t g_cache_m = PTHREAD_MUTEX_INITIALIZER;
static Store   g_cache;
static int     g_cache_valid;
static struct stat g_cache_st;

static void StoreCopy(Store* dst, const Store* src) {
    int i;
    dst->e = src->n ? (Entry*)calloc((size_t)src->n, sizeof(Entry)) : NULL;
    dst->n = dst->e ? src->n : 0;
    for (i = 0; i < dst->n; i++) {
        dst->e[i] = src->e[i];
        dst->e[i].str = src->e[i].str ? strdup(src->e[i].str) : NULL;
    }
}

// The cache, parsed again if the file changed. Under g_cache_m.
static void CacheFreshLocked(void) {
    char path[1200];
    struct stat sb;
    StorePath(path, sizeof(path));
    if (stat(path, &sb) != 0) memset(&sb, 0, sizeof(sb));
    if (!g_cache_valid || EMU_ST_MTIM(sb).tv_sec != EMU_ST_MTIM(g_cache_st).tv_sec ||
        EMU_ST_MTIM(sb).tv_nsec != EMU_ST_MTIM(g_cache_st).tv_nsec ||
        sb.st_size != g_cache_st.st_size || sb.st_ino != g_cache_st.st_ino) {
        StoreFree(&g_cache);
        StoreParse(&g_cache, path);
        g_cache_st    = sb;
        g_cache_valid = 1;
    }
}

static int StoreLoad(Store* st) {
    pthread_mutex_lock(&g_cache_m);
    CacheFreshLocked();
    StoreCopy(st, &g_cache);
    pthread_mutex_unlock(&g_cache_m);
    return 1;
}

static void PutQuoted(FILE* f, const char* s) {
    fputc('"', f);
    for (; *s; s++) {
        if (*s == '\n') { fputs("\\n", f); continue; }
        if (*s == '\r') { fputs("\\r", f); continue; }
        if (*s == '\t') { fputs("\\t", f); continue; }
        if (*s == '"' || *s == '\\') fputc('\\', f);
        fputc(*s, f);
    }
    fputc('"', f);
}

// Write st back: sections in order of first appearance, then rename.
static int StoreSave(const Store* st) {
    char path[1200], tmp[1240], dir[1024];
    FILE* f;
    int i, j, fd;
    ConfigDir(dir, sizeof(dir));
    EnsureDir(dir);
    StorePath(path, sizeof(path));
    snprintf(tmp, sizeof(tmp), "%s.tmp.%d", path, (int)getpid());
    f = fopen(tmp, "wb");
    if (!f) return 0;
    fputs("# emusbk settings - written by the app and the hub daemon; a key path\n"
          "# is a section, a number is a DWORD, a quoted value is a string.\n", f);
    for (i = 0; i < st->n; i++) {
        const Entry* sec = &st->e[i];
        int first = 1;
        if (sec->name[0]) continue;                 // a value: its section came first
        for (j = 0; j < i; j++) if (!st->e[j].name[0] && strcmp(st->e[j].section, sec->section) == 0) first = 0;
        if (!first) continue;                       // a duplicate marker
        fprintf(f, "\n[%s]\n", sec->section);
        for (j = 0; j < st->n; j++) {
            const Entry* e = &st->e[j];
            if (!e->name[0] || strcmp(e->section, sec->section) != 0) continue;
            fprintf(f, "%s = ", e->name);
            if (e->is_dword) fprintf(f, "%lu\n", (unsigned long)e->dword);
            else { PutQuoted(f, e->str ? e->str : ""); fputc('\n', f); }
        }
    }
    fflush(f);
    fd = fileno(f);
    if (fd >= 0) fsync(fd);
    if (fclose(f) != 0) { unlink(tmp); return 0; }
    if (rename(tmp, path) != 0) { unlink(tmp); return 0; }
    return 1;
}

// The cross-process lock around a read-modify-write.
static int LockOpen(void) {
    char dir[1024], path[1100];
    int fd;
    ConfigDir(dir, sizeof(dir));
    EnsureDir(dir);
    snprintf(path, sizeof(path), "%s/settings.lock", dir);
    fd = open(path, O_CREAT | O_RDWR, 0600);
    if (fd < 0) return -1;
    flock(fd, LOCK_EX);
    return fd;
}
static void LockClose(int fd) {
    if (fd >= 0) { flock(fd, LOCK_UN); close(fd); }
}

// The value entry, or NULL.
static Entry* Find(Store* st, const char* section, const char* name) {
    int i;
    for (i = 0; i < st->n; i++) {
        Entry* e = &st->e[i];
        if (e->name[0] && strcmp(e->section, section) == 0 && strcmp(e->name, name) == 0) return e;
    }
    return NULL;
}
static int SectionExists(const Store* st, const char* section) {
    int i;
    size_t n = strlen(section);
    for (i = 0; i < st->n; i++) {
        const char* s = st->e[i].section;
        if (strcmp(s, section) == 0) return 1;
        if (strncmp(s, section, n) == 0 && s[n] == '/') return 1;   // something under it
    }
    return 0;
}
// Make sure the section marker exists.
static void SectionEnsure(Store* st, const char* section) {
    int i;
    Entry* e;
    for (i = 0; i < st->n; i++) if (!st->e[i].name[0] && strcmp(st->e[i].section, section) == 0) return;
    e = StoreAdd(st);
    if (e) snprintf(e->section, sizeof(e->section), "%s", section);
}
static void EntryRemove(Store* st, int i) {
    free(st->e[i].str);
    memmove(&st->e[i], &st->e[i + 1], (size_t)(st->n - i - 1) * sizeof(Entry));
    st->n--;
}

// ---- reads ----------------------------------------------------------------
// A single value is read IN the cache, under its lock: copying the whole
// store for one lookup (every string duplicated) made a panel refresh -
// hundreds of reads - the panel's main cost (measured on the Mac panel).
int EmuSettingsGetDword(int scope, const wchar_t* key, const wchar_t* name, DWORD* out) {
    char sec[EMU_INI_KEY_MAX], nm[EMU_INI_KEY_MAX];
    Entry* e; int ok = 0;
    (void)scope;
    MapSection(key, sec, sizeof(sec));
    EmuWideToUtf8(name ? name : L"", nm, sizeof(nm));
    pthread_mutex_lock(&g_cache_m);
    CacheFreshLocked();
    e = Find(&g_cache, sec, nm);
    if (e && e->is_dword) { *out = e->dword; ok = 1; }
    pthread_mutex_unlock(&g_cache_m);
    return ok;
}

int EmuSettingsGetString(int scope, const wchar_t* key, const wchar_t* name, wchar_t* out, size_t cch) {
    char sec[EMU_INI_KEY_MAX], nm[EMU_INI_KEY_MAX];
    Entry* e; int ok = 0;
    (void)scope;
    if (!out || cch == 0) return 0;
    out[0] = 0;
    MapSection(key, sec, sizeof(sec));
    EmuWideToUtf8(name ? name : L"", nm, sizeof(nm));
    pthread_mutex_lock(&g_cache_m);
    CacheFreshLocked();
    e = Find(&g_cache, sec, nm);
    if (e && !e->is_dword && e->str) { EmuUtf8ToWide(e->str, out, cch); ok = out[0] != 0; }
    pthread_mutex_unlock(&g_cache_m);
    return ok;
}

// ---- enumeration --------------------------------------------------------
typedef struct {
    Store st;
    char  section[EMU_INI_KEY_MAX];
} EnumImpl;

int EmuSettingsOpen(int scope, const wchar_t* key, EmuSettingsKey* k) {
    EnumImpl* e;
    (void)scope;
    k->impl = NULL;
    e = (EnumImpl*)calloc(1, sizeof(*e));
    if (!e) return 0;
    MapSection(key, e->section, sizeof(e->section));
    StoreLoad(&e->st);
    if (!SectionExists(&e->st, e->section)) { StoreFree(&e->st); free(e); return 0; }
    k->impl = e;
    return 1;
}

int EmuSettingsEnumValue(EmuSettingsKey* k, unsigned idx, wchar_t* name, size_t cch, int* is_dword, DWORD* value) {
    EnumImpl* e = (EnumImpl*)k->impl;
    unsigned seen = 0;
    int i;
    if (!e) return 0;
    for (i = 0; i < e->st.n; i++) {
        const Entry* en = &e->st.e[i];
        if (!en->name[0] || strcmp(en->section, e->section) != 0) continue;
        if (seen++ != idx) continue;
        EmuUtf8ToWide(en->name, name, cch);
        *is_dword = en->is_dword;
        *value    = en->is_dword ? en->dword : 0;
        return 1;
    }
    return 0;
}

int EmuSettingsEnumSubkey(EmuSettingsKey* k, unsigned idx, wchar_t* name, size_t cch) {
    EnumImpl* e = (EnumImpl*)k->impl;
    unsigned seen = 0;
    int i, j;
    size_t plen;
    // The distinct names so far: as many as the store has entries, so a
    // duplicate is never returned however many subkeys there are (audit 3
    // S2: a fixed 64 let one through past 64).
    char (*found)[128];
    int r = 0;
    if (!e || e->st.n <= 0) return 0;
    found = (char (*)[128])malloc((size_t)e->st.n * sizeof(*found));
    if (!found) return 0;
    plen = strlen(e->section);
    for (i = 0; i < e->st.n; i++) {
        const char* s = e->st.e[i].section;
        const char* rest;
        const char* slash;
        char seg[128];
        int dup = 0;
        if (plen) {
            if (strncmp(s, e->section, plen) != 0 || s[plen] != '/') continue;
            rest = s + plen + 1;
        } else {
            rest = s;
        }
        slash = strchr(rest, '/');
        {
            size_t sl = slash ? (size_t)(slash - rest) : strlen(rest);
            if (sl == 0) continue;
            if (sl >= sizeof(seg)) sl = sizeof(seg) - 1;
            memcpy(seg, rest, sl); seg[sl] = 0;
        }
        for (j = 0; j < (int)seen; j++) if (strcmp(found[j], seg) == 0) { dup = 1; break; }
        if (dup) continue;
        snprintf(found[seen], sizeof(found[0]), "%s", seg);    // seen <= i < st.n
        if (seen++ != idx) continue;
        EmuUtf8ToWide(seg, name, cch);
        r = 1;
        break;
    }
    free(found);
    return r;
}

void EmuSettingsClose(EmuSettingsKey* k) {
    EnumImpl* e = (EnumImpl*)k->impl;
    if (!e) return;
    StoreFree(&e->st);
    free(e);
    k->impl = NULL;
}

// ---- writes ---------------------------------------------------------------
int EmuSettingsEnsureKey(int scope, const wchar_t* key) {
    Store st; char sec[EMU_INI_KEY_MAX];
    int fd, ok;
    (void)scope;
    MapSection(key, sec, sizeof(sec));
    fd = LockOpen();
    StoreLoad(&st);
    SectionEnsure(&st, sec);
    ok = StoreSave(&st);
    StoreFree(&st);
    LockClose(fd);
    return ok;
}

static int SetEntry(const wchar_t* key, const wchar_t* name, int is_dword, DWORD d, const wchar_t* s) {
    Store st; char sec[EMU_INI_KEY_MAX], nm[EMU_INI_KEY_MAX], val[EMU_INI_VAL_MAX];
    Entry* e; int fd, ok;
    MapSection(key, sec, sizeof(sec));
    EmuWideToUtf8(name ? name : L"", nm, sizeof(nm));
    if (!is_dword) EmuWideToUtf8(s ? s : L"", val, sizeof(val));
    fd = LockOpen();
    StoreLoad(&st);
    SectionEnsure(&st, sec);
    e = Find(&st, sec, nm);
    if (!e) {
        e = StoreAdd(&st);
        if (!e) { StoreFree(&st); LockClose(fd); return 0; }
        snprintf(e->section, sizeof(e->section), "%s", sec);
        snprintf(e->name, sizeof(e->name), "%s", nm);
    }
    free(e->str); e->str = NULL;
    e->is_dword = is_dword;
    e->dword = is_dword ? d : 0;
    if (!is_dword) e->str = strdup(val);
    ok = StoreSave(&st);
    StoreFree(&st);
    LockClose(fd);
    return ok;
}

int EmuSettingsSetDword(int scope, const wchar_t* key, const wchar_t* name, DWORD v) {
    (void)scope;
    return SetEntry(key, name, 1, v, NULL);
}
int EmuSettingsSetString(int scope, const wchar_t* key, const wchar_t* name, const wchar_t* v) {
    (void)scope;
    return SetEntry(key, name, 0, 0, v);
}

int EmuSettingsDeleteValue(int scope, const wchar_t* key, const wchar_t* name) {
    Store st; char sec[EMU_INI_KEY_MAX], nm[EMU_INI_KEY_MAX];
    int fd, ok = 1, i;
    (void)scope;
    MapSection(key, sec, sizeof(sec));
    EmuWideToUtf8(name ? name : L"", nm, sizeof(nm));
    fd = LockOpen();
    StoreLoad(&st);
    for (i = 0; i < st.n; i++) {
        if (st.e[i].name[0] && strcmp(st.e[i].section, sec) == 0 && strcmp(st.e[i].name, nm) == 0) {
            EntryRemove(&st, i);
            ok = StoreSave(&st);
            break;
        }
    }
    StoreFree(&st);
    LockClose(fd);
    return ok;                                   // absent counts as gone
}

// The section and everything under it; with keep_self, the marker stays
// (ClearKey: a watcher may be looking at the key).
static int DeleteUnder(const wchar_t* key, int keep_self) {
    Store st; char sec[EMU_INI_KEY_MAX];
    int fd, ok = 1, i, any = 0;
    size_t n;
    MapSection(key, sec, sizeof(sec));
    n = strlen(sec);
    fd = LockOpen();
    StoreLoad(&st);
    for (i = st.n - 1; i >= 0; i--) {
        const char* s = st.e[i].section;
        int self  = strcmp(s, sec) == 0;
        int under = strncmp(s, sec, n) == 0 && s[n] == '/';
        if (!self && !under) continue;
        if (self && keep_self && !st.e[i].name[0]) continue;
        EntryRemove(&st, i);
        any = 1;
    }
    if (any) ok = StoreSave(&st);
    StoreFree(&st);
    LockClose(fd);
    return ok;
}
int EmuSettingsDeleteKey(int scope, const wchar_t* key) { (void)scope; return DeleteUnder(key, 0); }
int EmuSettingsClearKey(int scope, const wchar_t* key)  { (void)scope; return DeleteUnder(key, 1); }

int EmuSettingsCopyKey(int scope, const wchar_t* from, const wchar_t* to) {
    Store st; char f[EMU_INI_KEY_MAX], t[EMU_INI_KEY_MAX];
    int fd, ok, i, n0, any = 0;
    size_t fl;
    (void)scope;
    MapSection(from, f, sizeof(f));
    MapSection(to,   t, sizeof(t));
    // Onto itself: nothing copied - 0, because the callers delete the source
    // after a copy that succeeded, and here that is the key itself. (Below,
    // the destination entry would be the source's own: audit 3 S1.)
    if (strcmp(f, t) == 0) return 0;
    fl = strlen(f);
    fd = LockOpen();
    StoreLoad(&st);
    n0 = st.n;
    for (i = 0; i < n0; i++) {
        // A copy of the source: StoreAdd may move the array, and the
        // strings it points at are not moved (they are separately owned).
        const Entry src = st.e[i];
        char dst[EMU_INI_KEY_MAX];
        Entry* e;
        const char* rest;
        if (strcmp(src.section, f) == 0) rest = "";
        else if (strncmp(src.section, f, fl) == 0 && src.section[fl] == '/') rest = src.section + fl;
        else continue;
        snprintf(dst, sizeof(dst), "%s%s", t, rest);
        if (src.name[0]) {
            e = Find(&st, dst, src.name);
            if (!e) {
                e = StoreAdd(&st);
                if (!e) break;
                snprintf(e->section, sizeof(e->section), "%s", dst);
                snprintf(e->name, sizeof(e->name), "%s", src.name);
            }
            {
                // The copy first, then the old string: never a free of what
                // is about to be copied.
                char* s = src.is_dword ? NULL : strdup(src.str ? src.str : "");
                free(e->str);
                e->str      = s;
                e->is_dword = src.is_dword;
                e->dword    = src.dword;
            }
        } else {
            SectionEnsure(&st, dst);
        }
        any = 1;
    }
    ok = any ? StoreSave(&st) : 0;               // nothing to copy: the source is absent
    StoreFree(&st);
    LockClose(fd);
    return ok;
}

#if defined(__linux__)
// ---- change notification ---------------------------------------------------
typedef struct {
    int fd;                    // inotify
    int wd;
} WatchImpl;

int EmuSettingsWatchArm(EmuSettingsWatch* w, int scope, const wchar_t* key) {
    WatchImpl* wi = (WatchImpl*)w->impl;
    char dir[1024];
    (void)scope; (void)key;                      // one file: every key is watched at once
    if (!wi) {
        wi = (WatchImpl*)calloc(1, sizeof(*wi));
        if (!wi) return 0;
        wi->fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
        wi->wd = -1;
        w->impl = wi;
    }
    if (wi->fd < 0) return 0;
    if (wi->wd < 0) {
        ConfigDir(dir, sizeof(dir));
        EnsureDir(dir);
        wi->wd = inotify_add_watch(wi->fd, dir, IN_MOVED_TO | IN_CLOSE_WRITE | IN_DELETE);
    }
    return wi->wd >= 0;
}

// 1 = the store changed since the last check (the first check after
// arming reports a change, as the Windows side does for a fresh watch).
int EmuSettingsWatchChanged(EmuSettingsWatch* w, int scope, const wchar_t* key) {
    WatchImpl* wi = (WatchImpl*)w->impl;
    char buf[4096];
    ssize_t n;
    int changed = 0;
    if (!wi || wi->wd < 0) {
        EmuSettingsWatchArm(w, scope, key);
        return 1;
    }
    while ((n = read(wi->fd, buf, sizeof(buf))) > 0) {
        ssize_t off = 0;
        while (off < n) {
            const struct inotify_event* ev = (const struct inotify_event*)(buf + off);
            if (ev->len && strncmp(ev->name, "settings.ini", 12) == 0 && ev->name[12] == 0) changed = 1;
            off += (ssize_t)sizeof(*ev) + ev->len;
        }
    }
    return changed;
}

void EmuSettingsWatchClose(EmuSettingsWatch* w) {
    WatchImpl* wi = (WatchImpl*)w->impl;
    if (wi) {
        if (wi->fd >= 0) close(wi->fd);
        free(wi);
        w->impl = NULL;
    }
    EmuEventClose(&w->evt);
}

#else
// ---- change notification ---------------------------------------------------
// The Mac: the store file's identity, compared on each check.
typedef struct {
    int       have;
    dev_t     dev;
    ino_t     ino;
    off_t     size;
    long long mtime_ns;
} WatchImpl;

static void Snapshot(WatchImpl* wi) {
    char path[1100];
    struct stat st;
    StorePath(path, sizeof(path));
    if (stat(path, &st) != 0) { memset(wi, 0, sizeof(*wi)); wi->have = 1; return; }   // absent: all zero
    wi->have = 1;
    wi->dev = st.st_dev;
    wi->ino = st.st_ino;
    wi->size = st.st_size;
    wi->mtime_ns = (long long)EMU_ST_MTIM(st).tv_sec * 1000000000LL + EMU_ST_MTIM(st).tv_nsec;
}

int EmuSettingsWatchArm(EmuSettingsWatch* w, int scope, const wchar_t* key) {
    WatchImpl* wi = (WatchImpl*)w->impl;
    (void)scope; (void)key;                      // one file: every key is watched at once
    if (!wi) {
        wi = (WatchImpl*)calloc(1, sizeof(*wi));
        if (!wi) return 0;
        w->impl = wi;
    }
    Snapshot(wi);
    return 1;
}

// 1 = the store changed since the last check (the first check after
// arming reports a change, as the Windows side does for a fresh watch).
int EmuSettingsWatchChanged(EmuSettingsWatch* w, int scope, const wchar_t* key) {
    WatchImpl* wi = (WatchImpl*)w->impl;
    WatchImpl now;
    if (!wi) {
        EmuSettingsWatchArm(w, scope, key);
        return 1;
    }
    memset(&now, 0, sizeof(now));
    Snapshot(&now);
    if (now.dev != wi->dev || now.ino != wi->ino || now.size != wi->size || now.mtime_ns != wi->mtime_ns) {
        *wi = now;
        return 1;
    }
    return 0;
}

void EmuSettingsWatchClose(EmuSettingsWatch* w) {
    free(w->impl);
    w->impl = NULL;
    EmuEventClose(&w->evt);
}

#endif

#endif /* __linux__ || __APPLE__ */
