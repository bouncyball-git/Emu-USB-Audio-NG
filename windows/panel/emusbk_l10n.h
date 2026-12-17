// Emu USB Audio NG Simplified Chinese display layer.
// The catalog is loaded from emusbk_zh_cn.tsv beside the executable.
#ifndef EMUSBK_L10N_H
#define EMUSBK_L10N_H

#include <windows.h>
#include <commctrl.h>
#include <shellapi.h>
#include <wchar.h>

#ifdef __cplusplus
extern "C" {
#endif
const wchar_t* EmuLoc_W(const wchar_t* text);
const char* EmuLoc_A(const char* text);
#ifdef __cplusplus
}
#endif

// Edit and ComboBox text can be model data (preset names, endpoint names,
// typed values), not just labels.  The display layer must never translate it.
static __inline BOOL EmuLoc_IsDataControl(HWND h) {
    wchar_t cls[48];
    if (!h || !GetClassNameW(h, cls, (int)(sizeof(cls) / sizeof(cls[0])))) return FALSE;
    return _wcsicmp(cls, L"Edit") == 0 || _wcsicmp(cls, L"ComboBox") == 0;
}

// Dialog text and window captions.
static __inline BOOL EmuLoc_SetDlgItemTextW(HWND h, int id, LPCWSTR s) {
    HWND item = GetDlgItem(h, id);
    if (EmuLoc_IsDataControl(item)) return SetDlgItemTextW(h, id, s);
    return SetDlgItemTextW(h, id, EmuLoc_W(s));
}
static __inline BOOL EmuLoc_SetDlgItemTextA(HWND h, int id, LPCSTR s) {
    HWND item = GetDlgItem(h, id);
    if (EmuLoc_IsDataControl(item)) return SetDlgItemTextA(h, id, s);
    return SetDlgItemTextA(h, id, EmuLoc_A(s));
}
static __inline BOOL EmuLoc_SetWindowTextW(HWND h, LPCWSTR s) {
    if (EmuLoc_IsDataControl(h)) return SetWindowTextW(h, s);
    return SetWindowTextW(h, EmuLoc_W(s));
}
static __inline BOOL EmuLoc_SetWindowTextA(HWND h, LPCSTR s) {
    if (EmuLoc_IsDataControl(h)) return SetWindowTextA(h, s);
    return SetWindowTextA(h, EmuLoc_A(s));
}
static __inline int EmuLoc_MessageBoxW(HWND h, LPCWSTR text, LPCWSTR cap, UINT type) {
    return MessageBoxW(h, EmuLoc_W(text), EmuLoc_W(cap), type);
}
static __inline int EmuLoc_DrawTextW(HDC dc, LPCWSTR text, int count, LPRECT rc, UINT fmt) {
    if (text && count < 0) {
        const wchar_t* z = EmuLoc_W(text);
        if (z != text) return DrawTextW(dc, z, -1, rc, fmt);
    }
    return DrawTextW(dc, text, count, rc, fmt);
}
static __inline BOOL EmuLoc_TextOutW(HDC dc, int x, int y, LPCWSTR text, int count) {
    if (text && count >= 0) {
        const wchar_t* z = EmuLoc_W(text);
        if (z != text) return TextOutW(dc, x, y, z, (int)wcslen(z));
    }
    return TextOutW(dc, x, y, text, count);
}
static __inline BOOL EmuLoc_ExtTextOutW(HDC dc, int x, int y, UINT opts, const RECT* rc,
                                        LPCWSTR text, UINT count, const INT* dx) {
    if (text && count) {
        const wchar_t* z = EmuLoc_W(text);
        if (z != text) return ExtTextOutW(dc, x, y, opts, rc, z, (UINT)wcslen(z), dx);
    }
    return ExtTextOutW(dc, x, y, opts, rc, text, count, dx);
}
static __inline BOOL EmuLoc_AppendMenuW(HMENU m, UINT flags, UINT_PTR id, LPCWSTR s) {
    return AppendMenuW(m, flags, id, EmuLoc_W(s));
}
static __inline BOOL EmuLoc_InsertMenuW(HMENU m, UINT pos, UINT flags, UINT_PTR id, LPCWSTR s) {
    return InsertMenuW(m, pos, flags, id, EmuLoc_W(s));
}
static __inline BOOL EmuLoc_ModifyMenuW(HMENU m, UINT pos, UINT flags, UINT_PTR id, LPCWSTR s) {
    return ModifyMenuW(m, pos, flags, id, EmuLoc_W(s));
}
static __inline HWND EmuLoc_CreateWindowExW(DWORD ex, LPCWSTR cls, LPCWSTR title, DWORD style,
                                            int x, int y, int w, int h, HWND parent,
                                            HMENU menu, HINSTANCE inst, LPVOID param) {
    if (cls && (_wcsicmp(cls, L"Edit") == 0 || _wcsicmp(cls, L"ComboBox") == 0)) {
        return CreateWindowExW(ex, cls, title, style, x, y, w, h, parent, menu, inst, param);
    }
    return CreateWindowExW(ex, cls, EmuLoc_W(title), style, x, y, w, h, parent, menu, inst, param);
}
static __inline BOOL EmuLoc_SetMenuItemInfoW(HMENU m, UINT id, BOOL bypos, MENUITEMINFOW* info) {
    if (info && (info->fMask & MIIM_STRING) && info->dwTypeData) {
        MENUITEMINFOW copy = *info;
        copy.dwTypeData = (LPWSTR)EmuLoc_W(info->dwTypeData);
        if (info->cch) copy.cch = (UINT)wcslen(copy.dwTypeData);
        return SetMenuItemInfoW(m, id, bypos, &copy);
    }
    return SetMenuItemInfoW(m, id, bypos, info);
}
static __inline BOOL EmuLoc_InsertMenuItemW(HMENU m, UINT id, BOOL bypos, MENUITEMINFOW* info) {
    if (info && (info->fMask & MIIM_STRING) && info->dwTypeData) {
        MENUITEMINFOW copy = *info;
        copy.dwTypeData = (LPWSTR)EmuLoc_W(info->dwTypeData);
        if (info->cch) copy.cch = (UINT)wcslen(copy.dwTypeData);
        return InsertMenuItemW(m, id, bypos, &copy);
    }
    return InsertMenuItemW(m, id, bypos, info);
}

// Common controls commonly receive their visible strings through messages.
static __inline LRESULT EmuLoc_SendMessageW(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    wchar_t cls[48] = L"";
    if (h) GetClassNameW(h, cls, (int)(sizeof(cls) / sizeof(cls[0])));
    if (msg == WM_SETTEXT && lp && !EmuLoc_IsDataControl(h)) {
        return SendMessageW(h, msg, wp, (LPARAM)EmuLoc_W((LPCWSTR)lp));
    }
    if (wcscmp(cls, L"SysTabControl32") == 0 &&
        (msg == TCM_INSERTITEMW || msg == TCM_SETITEMW) && lp) {
        TCITEMW copy = *(const TCITEMW*)lp;
        if ((copy.mask & TCIF_TEXT) && copy.pszText) {
            copy.pszText = (LPWSTR)EmuLoc_W(copy.pszText);
            return SendMessageW(h, msg, wp, (LPARAM)&copy);
        }
    }
    if (wcscmp(cls, L"SysListView32") == 0) {
        if ((msg == LVM_INSERTCOLUMNW || msg == LVM_SETCOLUMNW) && lp) {
            LVCOLUMNW copy = *(const LVCOLUMNW*)lp;
            if ((copy.mask & LVCF_TEXT) && copy.pszText) {
                copy.pszText = (LPWSTR)EmuLoc_W(copy.pszText);
                return SendMessageW(h, msg, wp, (LPARAM)&copy);
            }
        }
        if (msg == LVM_INSERTITEMW && lp) {
            LVITEMW copy = *(const LVITEMW*)lp;
            if ((copy.mask & LVIF_TEXT) && copy.pszText) {
                copy.pszText = (LPWSTR)EmuLoc_W(copy.pszText);
                return SendMessageW(h, msg, wp, (LPARAM)&copy);
            }
        }
        if (msg == LVM_SETITEMTEXTW && lp) {
            LVITEMW copy = *(const LVITEMW*)lp;
            if (copy.pszText) {
                copy.pszText = (LPWSTR)EmuLoc_W(copy.pszText);
                return SendMessageW(h, msg, wp, (LPARAM)&copy);
            }
        }
    }
    if (wcscmp(cls, L"msctls_statusbar32") == 0 &&
        (msg == SB_SETTEXTW || msg == SB_SETTIPTEXTW) && lp) {
        return SendMessageW(h, msg, wp, (LPARAM)EmuLoc_W((LPCWSTR)lp));
    }
    if (wcscmp(cls, L"tooltips_class32") == 0) {
        if ((msg == TTM_ADDTOOLW || msg == TTM_UPDATETIPTEXTW) && lp) {
            TTTOOLINFOW copy = *(const TTTOOLINFOW*)lp;
            if (copy.lpszText && copy.lpszText != LPSTR_TEXTCALLBACKW) {
                copy.lpszText = (LPWSTR)EmuLoc_W(copy.lpszText);
                return SendMessageW(h, msg, wp, (LPARAM)&copy);
            }
        }
    }
    return SendMessageW(h, msg, wp, lp);
}
static __inline LRESULT EmuLoc_SendMessageA(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    wchar_t cls[48] = L"";
    if (h) GetClassNameW(h, cls, (int)(sizeof(cls) / sizeof(cls[0])));
    if (msg == WM_SETTEXT && lp && !EmuLoc_IsDataControl(h)) {
        return SendMessageA(h, msg, wp, (LPARAM)EmuLoc_A((LPCSTR)lp));
    }
    return SendMessageA(h, msg, wp, lp);
}
static __inline LRESULT EmuLoc_SendDlgItemMessageW(HWND h, int id, UINT msg, WPARAM wp, LPARAM lp) {
    return EmuLoc_SendMessageW(GetDlgItem(h, id), msg, wp, lp);
}
static __inline LRESULT EmuLoc_SendDlgItemMessageA(HWND h, int id, UINT msg, WPARAM wp, LPARAM lp) {
    return EmuLoc_SendMessageA(GetDlgItem(h, id), msg, wp, lp);
}

#define SetDlgItemTextW EmuLoc_SetDlgItemTextW
#define SetDlgItemTextA EmuLoc_SetDlgItemTextA
#define SetWindowTextW EmuLoc_SetWindowTextW
#define SetWindowTextA EmuLoc_SetWindowTextA
#define MessageBoxW EmuLoc_MessageBoxW
#define DrawTextW EmuLoc_DrawTextW
#define TextOutW EmuLoc_TextOutW
#define ExtTextOutW EmuLoc_ExtTextOutW
#define AppendMenuW EmuLoc_AppendMenuW
#define InsertMenuW EmuLoc_InsertMenuW
#define ModifyMenuW EmuLoc_ModifyMenuW
#define CreateWindowExW EmuLoc_CreateWindowExW
#define SetMenuItemInfoW EmuLoc_SetMenuItemInfoW
#define InsertMenuItemW EmuLoc_InsertMenuItemW
#define SendMessageW EmuLoc_SendMessageW
#define SendMessageA EmuLoc_SendMessageA
#define SendDlgItemMessageW EmuLoc_SendDlgItemMessageW
#define SendDlgItemMessageA EmuLoc_SendDlgItemMessageA

#endif
