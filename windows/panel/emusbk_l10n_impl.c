// Included once at the end of emusbk_panel.c after emusbk_l10n.h.
// This is the shared Simplified Chinese catalog and Win32 display wrappers.
#include <stdlib.h>
#undef SetDlgItemTextW
#undef SetDlgItemTextA
#undef SetWindowTextW
#undef SetWindowTextA
#undef MessageBoxW
#undef DrawTextW
#undef TextOutW
#undef ExtTextOutW
#undef AppendMenuW
#undef InsertMenuW
#undef ModifyMenuW
#undef CreateWindowExW
#undef SetMenuItemInfoW
#undef InsertMenuItemW
#undef SendMessageW
#undef SendMessageA
#undef SendDlgItemMessageW
#undef SendDlgItemMessageA

#define EMU_L10N_MAX_FILE (2u * 1024u * 1024u)
#define EMU_L10N_MAX_BUF  8192

typedef struct EmuLocEntry {
    wchar_t* en;
    wchar_t* zh;
} EmuLocEntry;

static INIT_ONCE g_loc_once = INIT_ONCE_STATIC_INIT;
static EmuLocEntry* g_loc_exact = NULL;
static SIZE_T g_loc_exact_count = 0;
static EmuLocEntry* g_loc_phrases = NULL;
static SIZE_T g_loc_phrase_count = 0;

static __declspec(thread) wchar_t  g_loc_wbuf[4][EMU_L10N_MAX_BUF];
static __declspec(thread) unsigned g_loc_wi = 0;
static __declspec(thread) char     g_loc_abuf[4][EMU_L10N_MAX_BUF];
static __declspec(thread) unsigned g_loc_ai = 0;

static int EmuLoc_Hex(wchar_t c) {
    if (c >= L'0' && c <= L'9') return (int)(c - L'0');
    if (c >= L'a' && c <= L'f') return (int)(c - L'a') + 10;
    if (c >= L'A' && c <= L'F') return (int)(c - L'A') + 10;
    return -1;
}

static void EmuLoc_Decode(wchar_t* s) {
    wchar_t* r = s;
    wchar_t* w = s;
    while (*r) {
        if (*r != L'\\' || !r[1]) { *w++ = *r++; continue; }
        wchar_t c = r[1];
        if (c == L'n')       { *w++ = L'\n'; r += 2; }
        else if (c == L'r')  { *w++ = L'\r'; r += 2; }
        else if (c == L't')  { *w++ = L'\t'; r += 2; }
        else if (c == L'\\') { *w++ = L'\\'; r += 2; }
        else if (c == L'x' && EmuLoc_Hex(r[2]) >= 0 && EmuLoc_Hex(r[3]) >= 0 &&
                 EmuLoc_Hex(r[4]) >= 0 && EmuLoc_Hex(r[5]) >= 0) {
            *w++ = (wchar_t)((EmuLoc_Hex(r[2]) << 12) | (EmuLoc_Hex(r[3]) << 8) |
                             (EmuLoc_Hex(r[4]) << 4) | EmuLoc_Hex(r[5]));
            r += 6;
        }
        else { *w++ = *r++; }
    }
    *w = 0;
}

static void EmuLoc_Push(EmuLocEntry** list, SIZE_T* count, SIZE_T* cap,
                        wchar_t* en, wchar_t* zh) {
    if (*count == *cap) {
        SIZE_T next = *cap ? *cap * 2 : 128;
        EmuLocEntry* p = (EmuLocEntry*)realloc(*list, next * sizeof(EmuLocEntry));
        if (!p) return;
        *list = p;
        *cap = next;
    }
    (*list)[*count].en = en;
    (*list)[*count].zh = zh;
    (*count)++;
}

static void EmuLoc_Trim(wchar_t* s) {
    size_t n = wcslen(s);
    while (n && (s[n - 1] == L'\r' || s[n - 1] == L'\n' || s[n - 1] == L' ' || s[n - 1] == L'\t'))
        s[--n] = 0;
}

static BOOL CALLBACK EmuLoc_LoadOnce(PINIT_ONCE once, PVOID param, PVOID* context) {
    (void)once; (void)param; (void)context;
    wchar_t path[MAX_PATH * 2];
    DWORD n = GetModuleFileNameW(NULL, path, (DWORD)(sizeof(path) / sizeof(path[0])));
    if (!n || n >= (DWORD)(sizeof(path) / sizeof(path[0]))) return TRUE;
    wchar_t* slash = wcsrchr(path, L'\\');
    if (!slash) return TRUE;
    wcscpy_s(slash + 1, (rsize_t)((sizeof(path) / sizeof(path[0])) - (slash + 1 - path)),
             L"emusbk_zh_cn.tsv");

    HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE) return TRUE;
    LARGE_INTEGER size;
    if (!GetFileSizeEx(f, &size) || size.QuadPart <= 0 || size.QuadPart > (LONGLONG)EMU_L10N_MAX_FILE) {
        CloseHandle(f);
        return TRUE;
    }
    char* bytes = (char*)malloc((size_t)size.QuadPart);
    if (!bytes) { CloseHandle(f); return TRUE; }
    DWORD got = 0;
    if (!ReadFile(f, bytes, (DWORD)size.QuadPart, &got, NULL)) {
        free(bytes); CloseHandle(f); return TRUE;
    }
    CloseHandle(f);
    int off = (got >= 3 && (unsigned char)bytes[0] == 0xEF &&
               (unsigned char)bytes[1] == 0xBB && (unsigned char)bytes[2] == 0xBF) ? 3 : 0;
    int wn = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes + off, (int)got - off, NULL, 0);
    wchar_t* text = wn > 0 ? (wchar_t*)malloc((size_t)(wn + 1) * sizeof(wchar_t)) : NULL;
    if (!text || MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes + off, (int)got - off,
                                     text, wn) != wn) {
        free(text); free(bytes); return TRUE;
    }
    free(bytes);
    text[wn] = 0;

    SIZE_T xcap = 0, pcap = 0;
    int phrases = 0;
    wchar_t* line = text;
    while (line && *line) {
        wchar_t* next = wcschr(line, L'\n');
        if (next) *next++ = 0;
        EmuLoc_Trim(line);
        if (line[0] && line[0] != L'#') {
            if (wcscmp(line, L"[phrases]") == 0) phrases = 1;
            else if (wcscmp(line, L"[exact]") == 0) phrases = 0;
            else {
                wchar_t* tab = wcschr(line, L'\t');
                if (tab) {
                    *tab++ = 0;
                    wchar_t* en = _wcsdup(line);
                    wchar_t* zh = _wcsdup(tab);
                    if (en && zh) {
                        EmuLoc_Decode(en);
                        EmuLoc_Decode(zh);
                        if (phrases) EmuLoc_Push(&g_loc_phrases, &g_loc_phrase_count, &pcap, en, zh);
                        else         EmuLoc_Push(&g_loc_exact, &g_loc_exact_count, &xcap, en, zh);
                    }
                    else { free(en); free(zh); }
                }
            }
        }
        line = next;
    }
    free(text);
    return TRUE;
}

static int EmuLoc_WordChar(wchar_t c) {
    return (c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z') ||
           (c >= L'0' && c <= L'9') || c == L'_';
}

static void EmuLoc_ReplaceAll(wchar_t* buf, const wchar_t* from, const wchar_t* to) {
    if (!from || !to || !*from || !*to) return;
    const size_t fl = wcslen(from);
    const size_t tl = wcslen(to);
    wchar_t* at = buf;
    while ((at = wcsstr(at, from)) != NULL) {
        if ((EmuLoc_WordChar(from[0]) && at > buf && EmuLoc_WordChar(at[-1])) ||
            (EmuLoc_WordChar(from[fl - 1]) && EmuLoc_WordChar(at[fl]))) {
            at++;
            continue;
        }
        const size_t off = (size_t)(at - buf);
        const size_t len = wcslen(buf);
        if (len - fl + tl >= EMU_L10N_MAX_BUF) return;
        wmemmove(buf + off + tl, buf + off + fl, len - off - fl + 1);
        wmemcpy(buf + off, to, tl);
        at = buf + off + tl;
    }
}

const wchar_t* EmuLoc_W(const wchar_t* input) {
    if (!input || !*input) return input;
    InitOnceExecuteOnce(&g_loc_once, EmuLoc_LoadOnce, NULL, NULL);
    for (SIZE_T i = 0; i < g_loc_exact_count; i++) {
        if (wcscmp(input, g_loc_exact[i].en) == 0) return g_loc_exact[i].zh;
    }
    if (!g_loc_phrase_count) return input;
    wchar_t* out = g_loc_wbuf[g_loc_wi++ & 3u];
    if (wcsncpy_s(out, EMU_L10N_MAX_BUF, input, _TRUNCATE) != 0) return input;
    for (SIZE_T i = 0; i < g_loc_phrase_count; i++) {
        EmuLoc_ReplaceAll(out, g_loc_phrases[i].en, g_loc_phrases[i].zh);
    }
    return out;
}

const char* EmuLoc_A(const char* input) {
    if (!input || !*input) return input;
    wchar_t wide[EMU_L10N_MAX_BUF];
    if (!MultiByteToWideChar(CP_UTF8, 0, input, -1, wide, EMU_L10N_MAX_BUF)) return input;
    const wchar_t* z = EmuLoc_W(wide);
    char* out = g_loc_abuf[g_loc_ai++ & 3u];
    int n = WideCharToMultiByte(CP_ACP, 0, z, -1, out, EMU_L10N_MAX_BUF, NULL, NULL);
    return n > 0 ? out : input;
}
