/* aio_license.c - offline licence keys and a remote revocation list.
 *
 * The key is checked entirely on the client: a 16-byte token whose last seven
 * bytes are an HMAC-SHA256 tag over the first nine. No server is needed to
 * start the tool, and an expired key stops working without any network.
 *
 * Key layout (hex, grouped as SP-XXXX-... eight groups of four):
 *   [0]      format version (1)
 *   [1..4]   key id, little endian
 *   [5..6]   issue day, little endian  (days since 2020-01-01)
 *   [7..8]   expiry day, 0xFFFF = lifetime
 *   [9..15]  HMAC-SHA256(secret, bytes[0..8]) truncated to 7 bytes
 *
 * Revocation: the owner publishes revoked.txt to the repository; the client
 * caches it under %LOCALAPPDATA%\SchwaPriv and refuses a listed key id. A
 * machine that never reaches the network keeps its cached list, so revocation
 * takes effect on the next launch that can download it.
 */
#include <windows.h>
#include <bcrypt.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <wchar.h>

#include "aio_license.h"
#include "aio_platform.h"
#include "aio_update.h"
#include "schwa_version.h"
#include "license_secret.h"
#include "revoked_builtin.h"

#pragma comment(lib, "bcrypt.lib")

/* Shared with tools/keygen.ps1 through license_secret.h. Changing the value
 * invalidates every issued key. */
#define LICENSE_PREFIX L"SP-"
#define LICENSE_EPOCH_DAYS 18262          /* 2020-01-01 in Unix days */
#define LICENSE_REFRESH_SECONDS (30 * 60)

static int hmackey(const unsigned char* data, DWORD len, unsigned char out[32]) {
    BCRYPT_ALG_HANDLE alg = NULL;
    BCRYPT_HASH_HANDLE hash = NULL;
    int ok = 0;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, NULL,
                                    BCRYPT_ALG_HANDLE_HMAC_FLAG) == 0) {
        if (BCryptCreateHash(alg, &hash, NULL, 0,
                             (PUCHAR)LICENSE_SECRET,
                             (ULONG)(sizeof(LICENSE_SECRET) - 1), 0) == 0) {
            if (BCryptHashData(hash, (PUCHAR)data, len, 0) == 0 &&
                BCryptFinishHash(hash, out, 32, 0) == 0)
                ok = 1;
            BCryptDestroyHash(hash);
        }
        BCryptCloseAlgorithmProvider(alg, 0);
    }
    return ok;
}

static int today_day(void) {
    FILETIME ft;
    ULARGE_INTEGER u;
    GetSystemTimeAsFileTime(&ft);
    u.LowPart = ft.dwLowDateTime;
    u.HighPart = ft.dwHighDateTime;
    /* FILETIME epoch (1601-01-01) to 2020-01-01. */
    return (int)((u.QuadPart - 132223104000000000ULL) / 864000000000ULL);
}

static int hexval(wchar_t c) {
    if (c >= L'0' && c <= L'9') return c - L'0';
    if (c >= L'a' && c <= L'f') return c - L'a' + 10;
    if (c >= L'A' && c <= L'F') return c - L'A' + 10;
    return -1;
}

const wchar_t* schwa_appdata_dir(void) {
    static wchar_t dir[MAX_PATH];
    static int ready = 0;
    if (ready) return dir;
    ready = 1;
    wchar_t base[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", base, _countof(base));
    if (n == 0 || n >= _countof(base)) {
        wcsncpy_s(base, _countof(base), L".", _TRUNCATE);
    }
    _snwprintf_s(dir, _countof(dir), _TRUNCATE, L"%s\\SchwaPriv", base);
    CreateDirectoryW(dir, NULL);
    return dir;
}

static void file_in_appdata(const wchar_t* name, wchar_t* out, size_t cap) {
    _snwprintf_s(out, cap, _TRUNCATE, L"%s\\%s", schwa_appdata_dir(), name);
}

/* Product-scoped key file: "<slug without -/_/space>_license_key"
   (e.g. robrunexternal_license_key) so keys never leak between products. */
static void license_file_name(wchar_t* out, size_t cap) {
    wchar_t norm[96];
    size_t j = 0;
    for (const wchar_t* p = SCHWA_PRODUCT_SLUG; p && *p && j < 95; ++p) {
        wchar_t c = *p;
        if (c == L'-' || c == L'_' || c == L' ') continue;
        if (c >= L'A' && c <= L'Z') c = (wchar_t)(c - L'A' + L'a');
        norm[j++] = c;
    }
    norm[j] = 0;
    _snwprintf_s(out, cap, _TRUNCATE, L"%s_license_key", norm);
}

int schwa_license_parse(const wchar_t* text, SCHWA_LICENSE* out) {
    if (!out) return 0;
    ZeroMemory(out, sizeof(*out));
    if (!text) return 0;

    /* Collect hex digits after the optional SP- prefix. */
    const wchar_t* p = text;
    while (*p == L' ' || *p == L'\t' || *p == L'\r' || *p == L'\n') ++p;
    if ((p[0] == L'S' || p[0] == L's') && (p[1] == L'P' || p[1] == L'p') &&
        p[2] == L'-')
        p += 3;
    unsigned char raw[16];
    int have = 0;
    while (*p) {
        if (*p == L'-' || *p == L' ' || *p == L'\r' || *p == L'\n' ||
            *p == L'\t') {
            ++p;
            continue;
        }
        int hi = hexval(*p++);
        if (hi < 0) return 0;
        while (*p == L'-' || *p == L' ') ++p;
        int lo = hexval(*p);
        if (lo < 0) return 0;
        ++p;
        if (have >= 16) return 0;
        raw[have++] = (unsigned char)((hi << 4) | lo);
    }
    if (have != 16) return 0;
    if (raw[0] != 1) return 0;

    unsigned char mac[32];
    if (!hmackey(raw, 9, mac)) return 0;
    for (int i = 0; i < 7; ++i) {
        if (raw[9 + i] != mac[i]) return 0;
    }

    out->valid      = 1;
    out->key_id     = (DWORD)raw[1] | ((DWORD)raw[2] << 8) |
                      ((DWORD)raw[3] << 16) | ((DWORD)raw[4] << 24);
    out->issue_day  = (int)raw[5] | ((int)raw[6] << 8);
    out->expiry_day = (int)raw[7] | ((int)raw[8] << 8);
    out->expired    = (out->expiry_day != 0xFFFF) &&
                      (today_day() > out->expiry_day);
    return 1;
}

int schwa_license_save(const wchar_t* text) {
    wchar_t path[MAX_PATH], tmp[MAX_PATH], name[128];
    license_file_name(name, _countof(name));
    file_in_appdata(name, path, _countof(path));
    _snwprintf_s(tmp, _countof(tmp), _TRUNCATE, L"%s.tmp", path);
    HANDLE h = CreateFileW(tmp, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    const wchar_t* p = text;
    while (*p == L' ' || *p == L'\r' || *p == L'\n' || *p == L'\t') ++p;
    char utf8[256];
    int n = WideCharToMultiByte(CP_UTF8, 0, p, -1, utf8, sizeof(utf8), NULL, NULL);
    int ok = 0;
    if (n > 1) {
        DWORD written = 0;
        ok = WriteFile(h, utf8, (DWORD)(n - 1), &written, NULL) &&
             written == (DWORD)(n - 1);
    }
    CloseHandle(h);
    if (!ok) {
        DeleteFileW(tmp);
        return 0;
    }
    MoveFileExW(tmp, path, MOVEFILE_REPLACE_EXISTING);
    return 1;
}

int schwa_license_load(wchar_t* out, size_t cap) {
    if (!out || cap == 0) return 0;
    out[0] = 0;
    wchar_t path[MAX_PATH], name[128];
    license_file_name(name, _countof(name));
    file_in_appdata(name, path, _countof(path));
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    char buf[256];
    DWORD got = 0;
    int ok = 0;
    if (ReadFile(h, buf, sizeof(buf) - 1, &got, NULL) && got > 0) {
        buf[got] = 0;
        wchar_t wide[256];
        if (MultiByteToWideChar(CP_UTF8, 0, buf, -1, wide,
                                _countof(wide)) > 0) {
            wcsncpy_s(out, cap, wide, _TRUNCATE);
            ok = 1;
        }
    }
    CloseHandle(h);
    return ok;
}

/* ------------------------------------------------------- revocation list --- */

static int file_age_seconds(const wchar_t* path) {
    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (!GetFileAttributesExW(path, GetFileExInfoStandard, &fad)) return -1;
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    ULARGE_INTEGER a, b;
    a.LowPart = now.dwLowDateTime;  a.HighPart = now.dwHighDateTime;
    b.LowPart = fad.ftLastWriteTime.dwLowDateTime;
    b.HighPart = fad.ftLastWriteTime.dwHighDateTime;
    if (a.QuadPart <= b.QuadPart) return 0;
    return (int)((a.QuadPart - b.QuadPart) / 10000000ULL);
}

int schwa_license_refresh(const wchar_t* repo) {
    if (!repo || !*repo) return 0;
    wchar_t cache[MAX_PATH];
    file_in_appdata(L"revoked.txt", cache, _countof(cache));
    int age = file_age_seconds(cache);
    if (age >= 0 && age < LICENSE_REFRESH_SECONDS) return 1;

    static const wchar_t* branches[] = { L"main" };
    char* body = NULL;
    DWORD len = 0;
    int ok = 0;
    for (int i = 0; i < 1 && !ok; ++i) {
        wchar_t url[512];
        _snwprintf_s(url, _countof(url), _TRUNCATE,
                     L"https://raw.githubusercontent.com/%s/%s/revoked.txt",
                     repo, branches[i]);
        body = NULL;
        len = 0;
        if (schwa_http_get(url, &body, &len) && body && len > 0) {
            /* A 404 body is plain text, not a list. */
            if (!strstr(body, "404: Not Found")) {
                HANDLE h = CreateFileW(cache, GENERIC_WRITE, 0, NULL,
                                       CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL,
                                       NULL);
                if (h != INVALID_HANDLE_VALUE) {
                    DWORD written = 0;
                    WriteFile(h, body, len, &written, NULL);
                    CloseHandle(h);
                    ok = (written == len);
                }
            }
            schwa_http_free(body);
        }
    }
    return ok;
}

int schwa_license_is_revoked(DWORD key_id) {
    /* Build aninda gomulmus liste: onbellek silinse/indirilemese de
     * bilinen iptaller gecerli kalir. */
    for (size_t i = 0; i < SCHWA_REVOKED_BUILTIN_COUNT; ++i) {
        if (schwa_revoked_builtin[i] == key_id) return 1;
    }

    wchar_t path[MAX_PATH];
    file_in_appdata(L"revoked.txt", path, _countof(path));
    FILE* f = _wfopen(path, L"r, ccs=UTF-8");
    if (!f) return -1;
    wchar_t line[256];
    int found = 0;
    while (!found && fgetws(line, _countof(line), f)) {
        wchar_t* s = line;
        while (*s == L' ' || *s == L'\t') ++s;
        if (*s == 0 || *s == L'#' || *s == L';' || *s == L'\r' || *s == L'\n')
            continue;
        wchar_t* end = NULL;
        unsigned long v = wcstoul(s, &end, 16);
        if (end == s) continue;
        while (*end == L' ' || *end == L'\t' || *end == L'\r' || *end == L'\n')
            ++end;
        if (*end != 0 && *end != L'#') continue;
        if ((DWORD)v == key_id) found = 1;
    }
    fclose(f);
    return found;
}

/* --------------------------------------------------------------- prompt --- */

typedef struct {
    const wchar_t* product;
    wchar_t key[128];
    int ok;
    HWND wnd;
    HWND edit;
    HFONT font, font_small, font_brand;
} GATE;

static GATE g_gate;

static void format_day(int day, wchar_t* out, size_t cap) {
    if (day == 0xFFFF) {
        wcsncpy_s(out, cap, L"lifetime", _TRUNCATE);
        return;
    }
    /* civil_from_days, days relative to 1970-01-01. */
    long long z = (long long)day + LICENSE_EPOCH_DAYS + 719468LL;
    long long era = (z >= 0 ? z : z - 146096) / 146097;
    unsigned doe = (unsigned)(z - era * 146097);
    unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    long long y = (long long)yoe + era * 400;
    unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    unsigned mp = (5 * doy + 2) / 153;
    unsigned d = doy - (153 * mp + 2) / 5 + 1;
    unsigned m = mp + (mp < 10 ? 3 : -9);
    y += (m <= 2);
    _snwprintf_s(out, cap, _TRUNCATE, L"%04lld-%02u-%02u", y, m, d);
}

static int license_ok_dialog(HWND owner, const wchar_t* title, const wchar_t* fmt, ...) {
    wchar_t buf[1024];
    va_list ap;
    va_start(ap, fmt);
    _vsnwprintf_s(buf, _countof(buf), _TRUNCATE, fmt, ap);
    va_end(ap);
    return MessageBoxW(owner, buf, title, MB_ICONWARNING | MB_OK | MB_SETFOREGROUND);
}

/* The warning a user sees when the platform refuses a key because it is bound
 * to another machine. Deliberately loud: the same event is pushed to the
 * admin "Critical" inbox, so the owner knows who tried it. */
static void show_watch_screen(HWND owner) {
    MessageBoxW(owner,
        L"Schwa is watching you !\n\n"
        L"This licence key is locked to a different computer.\n"
        L"A key can only be used on the machine that activated it first.\n\n"
        L"If you changed PC, or believe this is a mistake,\n"
        L"contact " SCHWA_DISCORD L" on Discord.\n\n"
        L"This attempt has been logged.",
        L"Schwa is watching you !",
        MB_ICONHAND | MB_OK | MB_SETFOREGROUND);
}

/* Ask the platform. Returns 1 when the key may run here, 0 when refused.
 * A transport failure is treated as "offline": the signed offline key still
 * works, so an outage never locks paying users out. */
static int platform_allows(HWND owner, const wchar_t* key) {
    wchar_t reason[64];
    int st = schwa_platform_verify(key, SCHWA_PRODUCT_SLUG, reason, _countof(reason));
    if (st == SCHWA_PLATFORM_DENIED) {
        if (_wcsicmp(reason, L"hwid_mismatch") == 0) {
            schwa_platform_report_watch(key, SCHWA_PRODUCT_SLUG);
            show_watch_screen(owner);
        } else if (_wcsicmp(reason, L"product_updating") == 0) {
            license_ok_dialog(owner,
                L"\u26a0\ufe0f \u00dcr\u00fcn Ge\u00e7ici Olarak Bak\u0131mda (Updating)",
                L"\u00dcr\u00fcn \u015fu anda bir g\u00fcvenlik/stabilite g\u00fcncellemesinden ge\u00e7iyor ve "
                L"tekrar Undetected yap\u0131lmaya \u00e7al\u0131\u015f\u0131l\u0131yor. Giri\u015fler ge\u00e7ici "
                L"olarak kapat\u0131ld\u0131 ve t\u00fcm lisans anahtarlar\u0131 duraklat\u0131ld\u0131; kalan "
                L"s\u00fcreniz donduruldu ve \u00fcr\u00fcn Undetected oldu\u011funda kald\u0131\u011f\u0131 yerden "
                L"devam edecek. G\u00fcncelleme bitince l\u00fctfen tekrar giri\u015f yap\u0131n. Tahmini s\u00fcre "
                L"i\u00e7in Discord ve web sitemizi takip edin.\n\n"
                L"The product is receiving a security/stability update and is being made Undetected again. "
                L"Entries are temporarily disabled and all licence keys are paused; your remaining time is "
                L"frozen and will resume automatically once the product is Undetected. Please sign in again "
                L"when the update is finished. Follow Discord and our website for the ETA.");
        } else if (_wcsicmp(reason, L"product_detected") == 0) {
            license_ok_dialog(owner,
                L"\U0001F6A8 \u00dcr\u00fcn \u015eu Anda Tespit Edildi (Detected)",
                L"G\u00fcvenli\u011finiz i\u00e7in giri\u015fler devre d\u0131\u015f\u0131 b\u0131rak\u0131ld\u0131 "
                L"ve t\u00fcm aktif anahtarlar otomatik olarak duraklat\u0131ld\u0131. L\u00fctfen giri\u015f "
                L"yapmay\u0131 denemeyin; ban riskinden ka\u00e7\u0131nmak i\u00e7in oyunu ve arac\u0131 "
                L"kapat\u0131n. Ekibimiz bypass \u00fczerinde \u00e7al\u0131\u015f\u0131yor. Geli\u015fmeler "
                L"i\u00e7in Discord ve web sitemizi takip edin.\n\n"
                L"For your safety entries are disabled and every active key has been paused automatically. "
                L"Do not try to log in; close the game and the tool to avoid a ban. Our team is working on a "
                L"bypass. Follow Discord and our website for updates.");
        } else if (reason[0]) {
            license_ok_dialog(owner, L"SchwaPriv",
                L"The licence server refused this key.\n\nReason: %ls", reason);
        } else {
            license_ok_dialog(owner, L"SchwaPriv",
                L"The licence server refused this key.\n\n"
                L"Contact %s on Discord if you think this is a mistake.", SCHWA_DISCORD);
        }
        return 0;
    }
    /* OK or OFFLINE: let it run. The heartbeat will retry when back online. */
    return 1;
}

static void gate_activate(HWND h) {
    wchar_t text[128];
    GetWindowTextW(g_gate.edit, text, _countof(text));
    SCHWA_LICENSE lic;
    if (!schwa_license_parse(text, &lic)) {
        license_ok_dialog(h, L"SchwaPriv",
            L"That key is not valid.\n\n"
            L"Check that it was copied completely, including every group.\n"
            L"Key format:  SP-XXXX-XXXX-XXXX-XXXX-XXXX-XXXX-XXXX-XXXX");
        return;
    }
    if (lic.expired) {
        wchar_t when[32];
        format_day(lic.expiry_day, when, _countof(when));
        license_ok_dialog(h, L"SchwaPriv",
            L"This key expired on %s.\n\n"
            L"Ask %s on Discord for a new key.", when, SCHWA_DISCORD);
        return;
    }
    if (schwa_license_is_revoked(lic.key_id) == 1) {
        license_ok_dialog(h, L"SchwaPriv",
            L"This key has been revoked and can no longer be used.\n\n"
            L"If you believe this is a mistake, contact %s on Discord.",
            SCHWA_DISCORD);
        return;
    }
    /* Server-side step: HWID lock, revocation and expiry as the platform knows
     * them. Offline keys are still honoured when the network is down. */
    if (!platform_allows(h, text)) return;

    if (!schwa_license_save(text)) {
        license_ok_dialog(h, L"SchwaPriv",
            L"The key was accepted but could not be saved under\n%s",
            schwa_appdata_dir());
        return;
    }
    schwa_platform_start_heartbeat(text, SCHWA_PRODUCT_SLUG);
    g_gate.ok = 1;
    DestroyWindow(h);
}

static void draw_button(const DRAWITEMSTRUCT* di) {
    int primary = (di->CtlID == 1001);
    COLORREF fill = primary ? RGB(165, 255, 54) : RGB(28, 31, 42);
    COLORREF line = primary ? RGB(165, 255, 54) : RGB(48, 53, 68);
    COLORREF ink  = primary ? RGB(10, 12, 16) : RGB(212, 217, 228);
    HBRUSH br = CreateSolidBrush(fill);
    HPEN pen = CreatePen(PS_SOLID, 1, line);
    HGDIOBJ ob = SelectObject(di->hDC, br);
    HGDIOBJ op = SelectObject(di->hDC, pen);
    RoundRect(di->hDC, di->rcItem.left, di->rcItem.top,
              di->rcItem.right, di->rcItem.bottom, 10, 10);
    SelectObject(di->hDC, op);
    SelectObject(di->hDC, ob);
    DeleteObject(pen);
    DeleteObject(br);

    wchar_t text[64];
    GetWindowTextW(di->hwndItem, text, _countof(text));
    SetBkMode(di->hDC, TRANSPARENT);
    SetTextColor(di->hDC, ink);
    HFONT old = (HFONT)SelectObject(di->hDC, g_gate.font);
    RECT rc = di->rcItem;
    DrawTextW(di->hDC, text, -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    SelectObject(di->hDC, old);
}

static LRESULT CALLBACK gate_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CREATE: {
        g_gate.wnd = h;
        g_gate.font = CreateFontW(-15, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0,
                                  DEFAULT_CHARSET, OUT_TT_PRECIS,
                                  CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                  DEFAULT_PITCH, L"Segoe UI");
        g_gate.font_small = CreateFontW(-12, 0, 0, 0, FW_NORMAL, 0, 0, 0,
                                        DEFAULT_CHARSET, OUT_TT_PRECIS,
                                        CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                        DEFAULT_PITCH, L"Segoe UI");
        g_gate.font_brand = CreateFontW(-30, 0, 0, 0, FW_BOLD, 0, 0, 0,
                                        DEFAULT_CHARSET, OUT_TT_PRECIS,
                                        CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                        DEFAULT_PITCH, L"Segoe UI");
        g_gate.edit = CreateWindowExW(0, L"EDIT", L"",
            WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL | ES_CENTER | WS_TABSTOP,
            40, 158, 540, 34, h, (HMENU)1003, NULL, NULL);
        SendMessageW(g_gate.edit, WM_SETFONT, (WPARAM)g_gate.font_small, TRUE);
        SendMessageW(g_gate.edit, EM_SETLIMITTEXT, 64, 0);
        CreateWindowExW(0, L"BUTTON", L"Exit",
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
            340, 286, 110, 38, h, (HMENU)1002, NULL, NULL);
        CreateWindowExW(0, L"BUTTON", L"Activate",
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW | BS_DEFPUSHBUTTON,
            460, 286, 120, 38, h, (HMENU)1001, NULL, NULL);
        SetFocus(g_gate.edit);
        return 0;
    }
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        RECT rc;
        GetClientRect(h, &rc);
        TRIVERTEX tv[2];
        GRADIENT_RECT gr;
        tv[0].x = 0; tv[0].y = 0;
        tv[0].Red = 0x0d00; tv[0].Green = 0x0e00; tv[0].Blue = 0x1500; tv[0].Alpha = 0;
        tv[1].x = rc.right; tv[1].y = rc.bottom;
        tv[1].Red = 0x0500; tv[1].Green = 0x0600; tv[1].Blue = 0x0a00; tv[1].Alpha = 0;
        gr.UpperLeft = 0; gr.LowerRight = 1;
        GradientFill(dc, tv, 2, &gr, 1, GRADIENT_FILL_RECT_V);

        SetBkMode(dc, TRANSPARENT);
        HFONT old = (HFONT)SelectObject(dc, g_gate.font_brand);
        SetTextColor(dc, RGB(244, 245, 248));
        TextOutW(dc, 40, 34, L"Activate SchwaPriv",
                 lstrlenW(L"Activate SchwaPriv"));
        SelectObject(dc, g_gate.font_small);
        SetTextColor(dc, RGB(139, 146, 162));
        TextOutW(dc, 40, 78, L"Paste your licence key to continue.",
                 lstrlenW(L"Paste your licence key to continue."));

        SetTextColor(dc, RGB(165, 255, 54));
        SelectObject(dc, g_gate.font);
        TextOutW(dc, 40, 128, L"LICENCE KEY", lstrlenW(L"LICENCE KEY"));

        /* Field border. */
        HPEN pen = CreatePen(PS_SOLID, 1, RGB(48, 53, 68));
        HGDIOBJ op = SelectObject(dc, pen);
        HGDIOBJ ob = SelectObject(dc, GetStockObject(NULL_BRUSH));
        RoundRect(dc, 38, 156, 582, 194, 8, 8);
        SelectObject(dc, ob);
        SelectObject(dc, op);
        DeleteObject(pen);

        SelectObject(dc, g_gate.font_small);
        SetTextColor(dc, RGB(139, 146, 162));
        TextOutW(dc, 40, 210,
                 L"Time-limited and lifetime keys are both accepted. "
                 L"Expired keys stop working.",
                 lstrlenW(L"Time-limited and lifetime keys are both accepted. "
                          L"Expired keys stop working."));
        TextOutW(dc, 40, 232,
                 L"Need a key or a revocation? Discord: " SCHWA_DISCORD,
                 lstrlenW(L"Need a key or a revocation? Discord: " SCHWA_DISCORD));
        SelectObject(dc, old);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_CTLCOLOREDIT: {
        HDC dc = (HDC)wp;
        SetTextColor(dc, RGB(244, 245, 248));
        SetBkColor(dc, RGB(20, 23, 31));
        static HBRUSH br = NULL;
        if (!br) br = CreateSolidBrush(RGB(20, 23, 31));
        return (LRESULT)br;
    }
    case WM_DRAWITEM:
        draw_button((const DRAWITEMSTRUCT*)lp);
        return TRUE;
    case WM_COMMAND:
        if (LOWORD(wp) == 1001) { gate_activate(h); return 0; }
        if (LOWORD(wp) == 1002) { DestroyWindow(h); return 0; }
        return 0;
    case WM_CLOSE:
        DestroyWindow(h);
        return 0;
    case WM_DESTROY:
        if (g_gate.font) DeleteObject(g_gate.font);
        if (g_gate.font_small) DeleteObject(g_gate.font_small);
        if (g_gate.font_brand) DeleteObject(g_gate.font_brand);
        g_gate.font = g_gate.font_small = g_gate.font_brand = NULL;
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

static void gate_dark_title(HWND h) {
    typedef HRESULT (WINAPI* PFN_DWM)(HWND, DWORD, LPCVOID, DWORD);
    HMODULE m = LoadLibraryW(L"dwmapi.dll");
    if (!m) return;
    PFN_DWM f = (PFN_DWM)GetProcAddress(m, "DwmSetWindowAttribute");
    if (f) {
        BOOL on = TRUE;
        if (FAILED(f(h, 20, &on, sizeof(on))))
            f(h, 19, &on, sizeof(on));
    }
    FreeLibrary(m);
}

static int run_gate_window(HWND owner, const wchar_t* product) {
    static int registered = 0;
    HINSTANCE inst = GetModuleHandleW(NULL);
    if (!registered) {        WNDCLASSW wc;
        ZeroMemory(&wc, sizeof(wc));
        wc.lpfnWndProc = gate_proc;
        wc.hInstance = inst;
        wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
        wc.lpszClassName = L"SchwaLicenseGate";
        wc.hbrBackground = NULL;
        RegisterClassW(&wc);
        registered = 1;
    }
    ZeroMemory(g_gate.key, sizeof(g_gate.key));
    g_gate.ok = 0;
    g_gate.product = product;

    int w = 620, h = 380;
    int x = (GetSystemMetrics(SM_CXSCREEN) - w) / 2;
    int y = (GetSystemMetrics(SM_CYSCREEN) - h) / 2;
    HWND win = CreateWindowExW(WS_EX_DLGMODALFRAME | WS_EX_APPWINDOW,
                               L"SchwaLicenseGate", L"SchwaPriv",
                               WS_POPUP | WS_CAPTION | WS_SYSMENU,
                               x, y, w, h, owner, NULL, inst, NULL);
    if (!win) return 0;
    gate_dark_title(win);
    ShowWindow(win, SW_SHOWNORMAL);
    UpdateWindow(win);
    if (owner) EnableWindow(owner, FALSE);

    MSG m;
    while (IsWindow(win) && GetMessageW(&m, NULL, 0, 0) > 0) {
        if (m.message == WM_KEYDOWN) {
            if (m.wParam == VK_RETURN) {
                SendMessageW(win, WM_COMMAND, 1001, 0);
                continue;
            }
            if (m.wParam == VK_ESCAPE) {
                DestroyWindow(win);
                continue;
            }
        }
        if (!IsDialogMessageW(win, &m)) {
            TranslateMessage(&m);
            DispatchMessageW(&m);
        }
    }
    if (owner) {
        EnableWindow(owner, TRUE);
        SetForegroundWindow(owner);
    }
    return g_gate.ok;
}

int schwa_license_gate(HWND owner, const wchar_t* product) {
    wchar_t saved[128];
    SCHWA_LICENSE lic;
    int have = schwa_license_load(saved, _countof(saved)) &&
               schwa_license_parse(saved, &lic);

    /* Only ask the network when the cached list is old. This keeps an offline
     * start fast while still picking up a revocation soon after it is posted. */
    const wchar_t* repo = schwa_update_repo();
    if (repo && *repo) schwa_license_refresh(repo);

    if (have && lic.valid && !lic.expired &&
        schwa_license_is_revoked(lic.key_id) != 1) {
        /* The saved key still has to satisfy the platform's HWID lock. */
        if (platform_allows(owner, saved)) {
            schwa_platform_start_heartbeat(saved, SCHWA_PRODUCT_SLUG);
            return 1;
        }
        /* Refused: fall through and let the user paste another key. */
    }
    if (have && lic.valid && lic.expired) {
        wchar_t when[32];
        format_day(lic.expiry_day, when, _countof(when));
        license_ok_dialog(owner, L"SchwaPriv",
            L"Your saved key expired on %s.\n\n"
            L"Enter a new key, or contact %s on Discord.", when, SCHWA_DISCORD);
    }
    if (have && lic.valid && schwa_license_is_revoked(lic.key_id) == 1) {
        license_ok_dialog(owner, L"SchwaPriv",
            L"Your saved key has been revoked.\n\n"
            L"Contact %s on Discord if you need a new one.", SCHWA_DISCORD);
    }

    for (;;) {
        if (!run_gate_window(owner, product)) return 0;
        /* run_gate_window only closes when the key parsed, so accept it. */
        return 1;
    }
}
