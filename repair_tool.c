/* repair_tool.c - SchwaRepair.exe: standalone "scan everything, remove and
 * repair every driver leftover" tool.
 *
 * The overlay maps a driver into the kernel, extracts a payload folder and
 * sometimes leaves copies in %TEMP%. After a crash, a failed map or an
 * interrupted update those leftovers make the next start fail or run an old
 * build. This tool is meant to be double-clicked: it scans on start, shows
 * what it found and repairs it.
 *
 * What it does, in order:
 *   1. stops our own processes (and the temp "masquerade" copies they made)
 *   2. reports whether the mapped driver is still resident (needs reboot)
 *   3. removes the stale HKLM\SYSTEM\WmPort session key
 *   4. removes service entries that point at our payload or temp files
 *   5. verifies payload/driver images: zero byte, non-PE, known-bad hash,
 *      stale copies that differ from the shipped original
 *   6. deletes the masquerade copies left in %TEMP%
 *   7. drops stale address caches and unreadable settings
 *   8. reports dangerous opt-in variables and folders that cannot be written
 *
 * Nothing here touches the game. Only our own file names and our own keys are
 * considered, so it is safe to run with the tool sitting in any folder.
 *
 * Command line (for support): --scan, --repair, --full, --quiet. With one of
 * the first two the window is skipped and the report file is written instead.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <tlhelp32.h>
#include <bcrypt.h>
#include <shellapi.h>
#include <wctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <commctrl.h>
#include <stdarg.h>
#include <string.h>

#include "schwa_version.h"

#define PAYLOAD_DIR_NAME L"payload"
#define OVERLAY_EXE      L"RobRunPort.exe"
#define MAPPER_EXE       L"kd2.exe"
#define DRIVER_IMAGE     L"kernel-mode.sys"
#define WV2_LOADER       L"WebView2Loader.dll"
#define ITEM_AGENT       L"rr_item_agent.dll"
#define SETTINGS_FILE    L"CoreRR.cfg"
#define REPORT_FILE      L"SchwaRepair_report.txt"

/* The image identified in the 2026-11-07 crash dump (same constant as
 * 1_run\MAP-DRIVER.bat). It must never be mapped again. */
#define BAD_DRIVER_SHA "ec3a09682c300747dc3029c4baca5728b01403b20e2193a802bf80dbb14166aa"

/* Every build since the kick fix carries this marker. A payload without it is
 * an old build that hooks the game and gets players kicked. */
#define SAFE_MODE_MARKER "injection_disabled_safe_mode"

#define IDC_EDIT     1001
#define IDC_FULL     1002
#define IDC_SCAN     1003
#define IDC_REPAIR   1004
#define IDC_REPORT   1005
#define IDC_CLOSE    1006
#define IDC_STATUS   1007
#define IDC_NOTE     1008
#define WM_APP_RUN   (WM_APP + 1)

static HINSTANCE g_inst;
static HWND      g_edit;
static HWND      g_full;
static HWND      g_status;
static FILE*     g_rep;
static wchar_t   g_report_path[MAX_PATH * 2];
static int       g_problems;
static int       g_fixed;
static int       g_warn;

/* ------------------------------------------------------------- reporting --- */

static void say(const wchar_t* fmt, ...) {
    wchar_t line[2048];
    va_list ap;
    va_start(ap, fmt);
    _vsnwprintf_s(line, _countof(line), _TRUNCATE, fmt, ap);
    va_end(ap);

    if (g_rep) {
        fwprintf(g_rep, L"%s\n", line);
        fflush(g_rep);
    }
    if (g_edit) {
        /* Always append at the end and scroll, so the user watches the scan. */
        int end = GetWindowTextLengthW(g_edit);
        SendMessageW(g_edit, EM_SETSEL, (WPARAM)end, (LPARAM)end);
        SendMessageW(g_edit, EM_REPLACESEL, FALSE, (LPARAM)L"\r\n");
        SendMessageW(g_edit, EM_REPLACESEL, FALSE, (LPARAM)line);
        SendMessageW(g_edit, EM_SCROLLCARET, 0, 0);
    }
}

static void pump_messages(void) {
    MSG m;
    while (PeekMessageW(&m, NULL, 0, 0, PM_REMOVE)) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
}

static void section(const wchar_t* title) {
    say(L"");
    say(L"------------------------------------------------------------");
    say(L"%s", title);
    say(L"------------------------------------------------------------");
    pump_messages();
}

/* All of them take a printf-style message so call sites stay short. */
static void emit(int* counter, const wchar_t* tag, const wchar_t* fmt, va_list ap) {
    wchar_t buf[1900];
    _vsnwprintf_s(buf, _countof(buf), _TRUNCATE, fmt, ap);
    if (counter) ++*counter;
    say(L"  [%s] %s", tag, buf);
}

static void problem(const wchar_t* fmt, ...) {
    va_list ap; va_start(ap, fmt); emit(&g_problems, L"PROBLEM ", fmt, ap); va_end(ap);
}

static void warnx(const wchar_t* fmt, ...) {
    va_list ap; va_start(ap, fmt); emit(&g_warn, L"DIKKAT  ", fmt, ap); va_end(ap);
}

static void good(const wchar_t* fmt, ...) {
    va_list ap; va_start(ap, fmt); emit(NULL, L"TEMIZ   ", fmt, ap); va_end(ap);
}

static void info(const wchar_t* fmt, ...) {
    va_list ap; va_start(ap, fmt); emit(NULL, L"BILGI   ", fmt, ap); va_end(ap);
}

/* ------------------------------------------------------------- file utils --- */

static void exe_dir(wchar_t* out, size_t cap) {
    wchar_t exe[MAX_PATH * 2];
    out[0] = 0;
    if (!GetModuleFileNameW(NULL, exe, _countof(exe))) return;
    wchar_t* slash = wcsrchr(exe, L'\\');
    if (!slash) return;
    *slash = 0;
    _snwprintf_s(out, cap, _TRUNCATE, L"%s", exe);
}

static void path_join(const wchar_t* dir, const wchar_t* name,
                      wchar_t* out, size_t cap) {
    size_t n = wcslen(dir);
    if (n && dir[n - 1] == L'\\') _snwprintf_s(out, cap, _TRUNCATE, L"%s%s", dir, name);
    else                          _snwprintf_s(out, cap, _TRUNCATE, L"%s\\%s", dir, name);
}

static int dir_exists(const wchar_t* p) {
    DWORD a = GetFileAttributesW(p);
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

static int file_exists(const wchar_t* p) {
    DWORD a = GetFileAttributesW(p);
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

static unsigned long long file_size_b(const wchar_t* p) {
    WIN32_FILE_ATTRIBUTE_DATA fa;
    if (!GetFileAttributesExW(p, GetFileExInfoStandard, &fa)) return 0;
    if (fa.nFileSizeHigh == 0 && fa.nFileSizeLow == 0) return 0;
    return ((unsigned long long)fa.nFileSizeHigh << 32) | fa.nFileSizeLow;
}

/* Deletes after clearing a read-only bit; retries once because a process that
 * is still closing its handles returns a sharing violation for a moment. */
static int delete_file(const wchar_t* p) {
    DWORD a = GetFileAttributesW(p);
    if (a == INVALID_FILE_ATTRIBUTES) return 0;
    if (a & FILE_ATTRIBUTE_READONLY) SetFileAttributesW(p, FILE_ATTRIBUTE_NORMAL);
    if (DeleteFileW(p)) return 1;
    Sleep(250);
    if (DeleteFileW(p)) return 1;
    return 0;
}

static int is_pe_file(const wchar_t* p) {
    HANDLE h = CreateFileW(p, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    BYTE hdr[2] = { 0, 0 };
    DWORD got = 0;
    BOOL ok = ReadFile(h, hdr, 2, &got, NULL);
    CloseHandle(h);
    return ok && got == 2 && hdr[0] == 'M' && hdr[1] == 'Z';
}

static int sha256_file(const wchar_t* path, char outhex[65]) {
    outhex[0] = 0;
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    LARGE_INTEGER sz;
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart <= 0 || sz.QuadPart > 8 * 1024 * 1024) {
        CloseHandle(h);
        return 0;
    }
    DWORD len = (DWORD)sz.QuadPart;
    BYTE* buf = (BYTE*)HeapAlloc(GetProcessHeap(), 0, len);
    DWORD read = 0;
    BOOL ok = buf && ReadFile(h, buf, len, &read, NULL);
    CloseHandle(h);
    if (!ok || read != len) {
        if (buf) HeapFree(GetProcessHeap(), 0, buf);
        return 0;
    }
    BCRYPT_ALG_HANDLE alg = NULL;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, NULL, 0) < 0) {
        HeapFree(GetProcessHeap(), 0, buf);
        return 0;
    }
    UCHAR digest[32];
    NTSTATUS st = BCryptHash(alg, NULL, 0, buf, len, digest, sizeof(digest));
    BCryptCloseAlgorithmProvider(alg, 0);
    HeapFree(GetProcessHeap(), 0, buf);
    if (st < 0) return 0;
    static const char hex[] = "0123456789abcdef";
    for (int i = 0; i < 32; ++i) {
        outhex[i * 2]     = hex[digest[i] >> 4];
        outhex[i * 2 + 1] = hex[digest[i] & 15];
    }
    outhex[64] = 0;
    return 1;
}

/* Streaming byte search. Chunks overlap by the needle length so a match that
 * straddles a chunk boundary is still found. */
static int file_contains_bytes(const wchar_t* path, const void* needle, size_t nlen) {
    if (!needle || !nlen) return 0;
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE |
                           FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    const DWORD CHUNK = 1u << 20;
    BYTE* buf = (BYTE*)HeapAlloc(GetProcessHeap(), 0, CHUNK + 64);
    int found = 0;
    if (buf) {
        DWORD carry = 0;
        for (;;) {
            DWORD want = CHUNK;
            DWORD got = 0;
            if (!ReadFile(h, buf + carry, want, &got, NULL) || got == 0) break;
            DWORD total = carry + got;
            const BYTE* p = buf;
            const BYTE* stop = buf + total;
            for (const BYTE* c = p; c + nlen <= stop; ++c) {
                if (!memcmp(c, needle, nlen)) { found = 1; break; }
            }
            if (found) break;
            carry = (DWORD)(nlen - 1 < total ? nlen - 1 : total);
            memmove(buf, buf + total - carry, carry);
            if (got < want) break;
        }
        HeapFree(GetProcessHeap(), 0, buf);
    }
    CloseHandle(h);
    return found;
}

/* Converts the wide version literal in schwa_version.h to a byte needle. */
static void wide_to_ascii(const wchar_t* in, char* out, size_t cap) {
    size_t i = 0;
    for (; in[i] && i + 1 < cap; ++i) out[i] = (char)in[i];
    out[i] = 0;
}

static int file_contains_text(const wchar_t* path, const char* ascii) {
    return file_contains_bytes(path, ascii, strlen(ascii));
}

static int file_contains_wide(const wchar_t* path, const wchar_t* text) {
    size_t chars = wcslen(text);
    if (!chars) return 0;
    size_t nlen = chars * sizeof(wchar_t);
    char* buf = (char*)HeapAlloc(GetProcessHeap(), 0, nlen);
    if (!buf) return 0;
    memcpy(buf, text, nlen);
    int found = file_contains_bytes(path, buf, nlen);
    HeapFree(GetProcessHeap(), 0, buf);
    return found;
}

static int folder_writable(const wchar_t* dir) {
    wchar_t probe[MAX_PATH * 2];
    path_join(dir, L"schwa_write_test.tmp", probe, _countof(probe));
    HANDLE h = CreateFileW(probe, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    CloseHandle(h);
    DeleteFileW(probe);
    return 1;
}

/* --------------------------------------------------------------- scan dir --- */

typedef struct {
    wchar_t path[MAX_PATH * 2];
    int     is_payload;   /* extracted folder: everything in it is rebuilt    */
} SCAN_DIR;

static void dir_add(SCAN_DIR* out, int cap, int* n, const wchar_t* p, int is_payload) {
    if (*n >= cap || !p[0] || !dir_exists(p)) return;
    wchar_t full[MAX_PATH * 2];
    if (!GetFullPathNameW(p, _countof(full), full, NULL)) return;
    for (int i = 0; i < *n; ++i)
        if (!_wcsicmp(out[i].path, full)) return;
    _snwprintf_s(out[*n].path, _countof(out[*n].path), _TRUNCATE, L"%s", full);
    out[*n].is_payload = is_payload;
    ++*n;
}

static int collect_dirs(SCAN_DIR* out, int cap) {
    wchar_t env[MAX_PATH];
    wchar_t exedir[MAX_PATH];
    int n = 0;

    exe_dir(exedir, _countof(exedir));
    dir_add(out, cap, &n, exedir, 0);

    wchar_t cand[MAX_PATH * 2];
    path_join(exedir, PAYLOAD_DIR_NAME, cand, _countof(cand));
    dir_add(out, cap, &n, cand, 1);

    if (GetEnvironmentVariableW(L"LOCALAPPDATA", env, _countof(env))) {
        _snwprintf_s(cand, _countof(cand), _TRUNCATE, L"%s\\RRAIO", env);
        dir_add(out, cap, &n, cand, 0);
        _snwprintf_s(cand, _countof(cand), _TRUNCATE, L"%s\\RRAIO\\%s", env, PAYLOAD_DIR_NAME);
        dir_add(out, cap, &n, cand, 1);
    }
    if (GetTempPathW(_countof(env), env)) {
        _snwprintf_s(cand, _countof(cand), _TRUNCATE, L"%sRRAIO", env);
        dir_add(out, cap, &n, cand, 0);
        _snwprintf_s(cand, _countof(cand), _TRUNCATE, L"%sRRAIO\\%s", env, PAYLOAD_DIR_NAME);
        dir_add(out, cap, &n, cand, 1);
    }
    return n;
}

/* ------------------------------------------------------------ processes ----- */

/* Our executables. The masquerade names are added from the track files so a
 * renamed copy of the overlay is stopped too. Never the game. */
static const wchar_t* const OWN_EXES[] = {
    L"SchwaPriv.exe", L"SchwaDriver.exe", L"RobRunPriv.exe",
    L"RobRunPort.exe", L"RobRunAIO.exe", L"kd2.exe", NULL
};

/* Names the launcher may copy itself to inside %TEMP% (see aio_launcher.c). */
static const wchar_t* const MASQ_NAMES[] = {
    L"dllhost", L"taskhostw", L"RuntimeBroker", L"SearchProtocolHost",
    L"backgroundTaskHost", L"WmiPrvSE", L"smartscreen", L"ctfmon", L"sihost",
    NULL
};

/* The launcher writes the path of a masquerade copy into these track files so
 * the next start can remove it. Read them to learn names we cannot guess. */
static const wchar_t* const MASQ_TRACKS[] = { L"masq.txt", L"masq_overlay.txt", NULL };

/* Appends "<name>.exe" for every tracked masquerade copy. */
static void masq_name_from_file(const wchar_t* track_path, wchar_t* out, size_t cap) {
    out[0] = 0;
    FILE* f = _wfopen(track_path, L"r, ccs=UTF-8");
    if (!f) f = _wfopen(track_path, L"r");
    if (!f) return;
    wchar_t line[MAX_PATH * 2];
    if (fgetws(line, (int)_countof(line), f)) {
        size_t n = wcslen(line);
        while (n && (line[n - 1] == L'\n' || line[n - 1] == L'\r' || line[n - 1] == L' '))
            line[--n] = 0;
        if (n && n < cap) wcscpy_s(out, cap, line);
    }
    fclose(f);
}

static void kill_own_processes(int repair) {
    wchar_t tracked[2][MAX_PATH * 2];
    int tracked_n = 0;
    SCAN_DIR dirs[8];
    int dn = collect_dirs(dirs, 8);
    for (int d = 0; d < dn && tracked_n < 2; ++d) {
        for (int t = 0; MASQ_TRACKS[t]; ++t) {
            wchar_t tp[MAX_PATH * 2];
            path_join(dirs[d].path, MASQ_TRACKS[t], tp, _countof(tp));
            wchar_t target[MAX_PATH * 2];
            masq_name_from_file(tp, target, _countof(target));
            if (!target[0] || !file_exists(target)) continue;
            int dup = 0;
            for (int i = 0; i < tracked_n; ++i)
                if (!_wcsicmp(tracked[i], target)) dup = 1;
            if (!dup) {
                wcscpy_s(tracked[tracked_n], MAX_PATH * 2, target);
                ++tracked_n;
            }
        }
    }

    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) {
        warnx(L"Islem listesi okunamadi (%lu)", GetLastError());
        return;
    }
    PROCESSENTRY32W pe;
    pe.dwSize = sizeof(pe);
    int found = 0;
    if (Process32FirstW(snap, &pe)) {
        do {
            int mine = 0;
            for (int i = 0; OWN_EXES[i]; ++i)
                if (!_wcsicmp(pe.szExeFile, OWN_EXES[i])) mine = 1;
            wchar_t full[MAX_PATH * 2];
            full[0] = 0;
            if (!mine) {
                HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE,
                                        pe.th32ProcessID);
                if (hp) {
                    DWORD cap = _countof(full);
                    if (QueryFullProcessImageNameW(hp, 0, full, &cap)) {
                        for (int i = 0; i < tracked_n; ++i)
                            if (!_wcsicmp(full, tracked[i])) mine = 1;
                    }
                    CloseHandle(hp);
                }
            }
            if (!mine) continue;
            if (pe.th32ProcessID == GetCurrentProcessId()) continue;
            ++found;
            ++g_problems;
            if (!repair) {
                say(L"  [PROBLEM ] calisan islem: %s (pid %lu)",
                    (full[0] ? wcsrchr(full, L'\\') ? wcsrchr(full, L'\\') + 1 : full
                             : pe.szExeFile),
                    (unsigned long)pe.th32ProcessID);
                continue;
            }
            HANDLE hp = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE,
                                    pe.th32ProcessID);
            if (hp) {
                if (TerminateProcess(hp, 0)) {
                    WaitForSingleObject(hp, 3000);
                    say(L"  [ONARILDI] islem kapatildi: %s (pid %lu)",
                        pe.szExeFile, (unsigned long)pe.th32ProcessID);
                    ++g_fixed;
                } else {
                    warnx(L"islem kapatilamadi: %s (pid %lu, hata %lu)",
                          pe.szExeFile, (unsigned long)pe.th32ProcessID, GetLastError());
                }
                CloseHandle(hp);
            } else {
                warnx(L"isleme erisilemedi: %s (pid %lu, hata %lu)",
                      pe.szExeFile, (unsigned long)pe.th32ProcessID, GetLastError());
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    if (!found) good(L"Kapatilmasi gereken Schwa islemi yok");
    if (repair && found) Sleep(400);   /* let the kernel release file handles */
}

/* ---------------------------------------------------------- resident driver -- */

/* A mapped driver cannot be unloaded from user mode: the only fix for a stale
 * or mismatched image is a reboot. Probing the device answers the question
 * "is the old driver still in memory right now?". */
static int resident_driver(void) {
    wchar_t name[64];
    for (int i = 0; i <= 12; ++i) {
        _snwprintf_s(name, _countof(name), _TRUNCATE, L"\\\\.\\WmPort%d", i);
        HANDLE h = CreateFileW(name, GENERIC_READ | GENERIC_WRITE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                               OPEN_EXISTING, 0, NULL);
        if (h != INVALID_HANDLE_VALUE) { CloseHandle(h); return 1; }
    }
    HANDLE h = CreateFileW(L"\\\\.\\WmPort", GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                           OPEN_EXISTING, 0, NULL);
    if (h != INVALID_HANDLE_VALUE) { CloseHandle(h); return 1; }
    return 0;
}

/* ------------------------------------------------------------ registry ----- */

static void check_wmport_key(int repair, int resident) {
    HKEY hk = NULL;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SYSTEM\\WmPort", 0, KEY_READ, &hk)
        != ERROR_SUCCESS) {
        good(L"Kayit defterinde surucu anahtari yok (SYSTEM\\WmPort)");
        return;
    }
    DWORD key = 0, boot = 0, cb = sizeof(DWORD);
    RegQueryValueExW(hk, L"Key", NULL, NULL, (BYTE*)&key, &cb);
    cb = sizeof(DWORD);
    RegQueryValueExW(hk, L"BootState", NULL, NULL, (BYTE*)&boot, &cb);
    RegCloseKey(hk);
    say(L"  [BILGI   ] SYSTEM\\WmPort: Key=0x%08lX BootState=0x%08lX",
        (unsigned long)key, (unsigned long)boot);

    if (resident) {
        good(L"Surucu bu oturumda aktif; anahtar gecerli, birakildi");
        return;
    }
    problem(L"Surucu yuklu degil ama SYSTEM\\WmPort kalmis (yarim birakilmis esleme)");
    if (!repair) { warnx(L"Onarim modunda bu anahtar silinir"); return; }
    LONG r = RegDeleteTreeW(HKEY_LOCAL_MACHINE, L"SYSTEM\\WmPort");
    if (r == ERROR_SUCCESS) {
        say(L"  [ONARILDI] SYSTEM\\WmPort anahtari silindi");
        ++g_fixed;
    } else {
        warnx(L"SYSTEM\\WmPort silinemedi (hata %ld) - yonetici olarak calistirin", (long)r);
    }
}

static int path_is_ours(const wchar_t* image) {
    static const wchar_t* const marks[] = {
        L"RRAIO", L"kernel-mode.sys", L"kd2.exe", L"RobRun", L"Schwa",
        L"WmPort", L"rr_item_agent", NULL
    };
    wchar_t low[MAX_PATH * 2];
    _snwprintf_s(low, _countof(low), _TRUNCATE, L"%s", image);
    for (wchar_t* p = low; *p; ++p) *p = (wchar_t)towlower(*p);
    for (int i = 0; marks[i]; ++i) {
        wchar_t m[64];
        int j = 0;
        for (; marks[i][j] && j + 1 < (int)_countof(m); ++j) m[j] = (wchar_t)towlower(marks[i][j]);
        m[j] = 0;
        if (wcsstr(low, m)) return 1;
    }
    return 0;
}

/* Removes service entries whose binary lives in our payload or in %TEMP%.
 * A kernel-mapped driver needs no service, so any such entry is leftover. */
static void check_services(int repair) {
    HKEY svcs = NULL;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Services",
                      0, KEY_READ | KEY_ENUMERATE_SUB_KEYS, &svcs) != ERROR_SUCCESS) {
        warnx(L"Servis kaydi okunamadi");
        return;
    }
    wchar_t temp[MAX_PATH];
    if (!GetTempPathW(_countof(temp), temp)) temp[0] = 0;

    WCHAR name[256];
    DWORD count;
    int hits = 0;
    for (DWORD index = 0;; ++index) {
        count = _countof(name);
        if (RegEnumKeyExW(svcs, index, name, &count, NULL, NULL, NULL, NULL)
            != ERROR_SUCCESS) break;

        HKEY hk = NULL;
        if (RegOpenKeyExW(svcs, name, 0, KEY_READ, &hk) != ERROR_SUCCESS) continue;
        wchar_t image[MAX_PATH * 2];
        image[0] = 0;
        DWORD type = 0, cb = sizeof(image);
        RegQueryValueExW(hk, L"ImagePath", NULL, &type, (BYTE*)image, &cb);
        RegCloseKey(hk);
        if (!image[0]) continue;

        wchar_t expanded[MAX_PATH * 2];
        expanded[0] = 0;
        ExpandEnvironmentStringsW(image, expanded, _countof(expanded));
        const wchar_t* target = expanded[0] ? expanded : image;

        int ours = path_is_ours(target);
        /* A service that points into %TEMP% at a file that no longer exists is
         * also leftover, but only when the name is one of ours. */
        if (!ours && temp[0] && wcsstr(target, temp) && !file_exists(target)) {
            const wchar_t* base = wcsrchr(target, L'\\');
            base = base ? base + 1 : target;
            for (int i = 0; OWN_EXES[i]; ++i)
                if (!_wcsicmp(base, OWN_EXES[i])) ours = 1;
        }
        if (!ours) continue;

        ++hits;
        problem(L"Artik servis girisi: %s -> %s", name, target);
        if (!repair) continue;
        SC_HANDLE scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_ALL_ACCESS);
        if (!scm) { warnx(L"Servis veritabanina erisilemedi (%lu)", GetLastError()); continue; }
        SC_HANDLE svc = OpenServiceW(scm, name, SERVICE_ALL_ACCESS);
        if (!svc) {
            warnx(L"Servis acilamadi: %s (%lu)", name, GetLastError());
            CloseServiceHandle(scm);
            continue;
        }
        SERVICE_STATUS st;
        ControlService(svc, SERVICE_CONTROL_STOP, &st);
        if (DeleteService(svc)) {
            say(L"  [ONARILDI] servis kaldirildi: %s", name);
            ++g_fixed;
        } else {
            warnx(L"Servis kaldirilamadi: %s (%lu)", name, GetLastError());
        }
        CloseServiceHandle(svc);
        CloseServiceHandle(scm);
    }
    RegCloseKey(svcs);
    if (!hits) good(L"Kalinti surucu servisi yok");
}

/* ------------------------------------------------------------- disk files --- */

/* Runtime artefacts: always safe to remove, recreated on the next start. */
static const wchar_t* const CACHE_FILES[] = {
    L"robrun_runtime.txt", L"robrun_runtime.bak", L"robrun_chain.txt",
    L"iattest.log", L"robrun_bridge.txt", NULL
};

/* Log files: kept unless they are huge or a full reset was requested. */
static const wchar_t* const LOG_FILES[] = {
    L"aio.log", L"status.log", L"discovery.log", L"hotkeys.log", L"freecam.log",
    L"noclip.log", L"inject.log", L"wv2_error.log", L"aim.log", L"chain.log",
    L"loot.log", L"esp.log", NULL
};

/* The payload copies SchwaPriv.exe extracts on every start. Deleting them is a
 * repair: the launcher writes the embedded, current version again. */
static const wchar_t* const PAYLOAD_FILES[] = {
    OVERLAY_EXE, MAPPER_EXE, DRIVER_IMAGE, WV2_LOADER, ITEM_AGENT, NULL
};

/* True when the runtime cache holds addresses of a process that is gone. */
static int cache_is_stale(const wchar_t* path) {
    FILE* f = _wfopen(path, L"r, ccs=UTF-8");
    if (!f) f = _wfopen(path, L"r");
    if (!f) return 0;
    wchar_t line[256];
    unsigned long pid = 0;
    while (fgetws(line, (int)_countof(line), f)) {
        if (!_wcsnicmp(line, L"pid=", 4)) { pid = wcstoul(line + 4, NULL, 10); break; }
    }
    fclose(f);
    if (!pid) return 1;                        /* no pid: nothing to re-derive */
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)pid);
    if (h) { CloseHandle(h); return 0; }
    return 1;
}

/* The kick fix ships one marker and one version literal. The overlay carries
 * only the marker (its version literal is not compiled in), and SchwaDriver.exe
 * never contains the injector at all, so `check_version` is opt-in per file. */
static void check_build_markers(const wchar_t* path, const char* ver_needle,
                                const wchar_t* ver_wide, int check_version) {
    if (!file_contains_text(path, SAFE_MODE_MARKER)) {
        problem(L"%s eski bir derleme: guvenli mod damgasi yok "
                L"(bu surum enjeksiyonla oyundan atiyor)", path);
        warnx(L"Bu dosya silinip guncel surumle degistirilmeli");
        return;
    }
    if (check_version && ver_needle && ver_needle[0] &&
        !file_contains_text(path, ver_needle) &&
        !file_contains_wide(path, ver_wide)) {
        warnx(L"%s icinde surum damgasi (%hs) bulunamadi; dosya eski olabilir",
              path, ver_needle);
        return;
    }
    say(L"  [TEMIZ   ] guncel surum damgasi dogrulandi: %s", path);
}

static void check_payload_dir(const SCAN_DIR* d, int repair, int full,
                              const char* ver_needle, const wchar_t* ver_wide) {
    wchar_t parent[MAX_PATH * 2];
    _snwprintf_s(parent, _countof(parent), _TRUNCATE, L"%s", d->path);
    wchar_t* slash = wcsrchr(parent, L'\\');
    if (slash && !_wcsicmp(slash + 1, PAYLOAD_DIR_NAME)) *slash = 0;
    else parent[0] = 0;

    for (int i = 0; PAYLOAD_FILES[i]; ++i) {
        wchar_t p[MAX_PATH * 2];
        path_join(d->path, PAYLOAD_FILES[i], p, _countof(p));
        if (!file_exists(p)) {
            if (d->is_payload)
                say(L"  [BILGI   ] %s yok - ilk aclista gomulu kopyadan cikarilir",
                    PAYLOAD_FILES[i]);
            continue;
        }
        unsigned long long sz = file_size_b(p);
        wchar_t msg[MAX_PATH * 2 + 96];

        if (sz == 0) {
            _snwprintf_s(msg, _countof(msg), _TRUNCATE, L"%s bos (0 bayt) - bozuk", p);
            problem(msg);
            if (repair && delete_file(p)) { say(L"  [ONARILDI] silindi"); ++g_fixed; }
            continue;
        }
        const wchar_t* ext = wcsrchr(PAYLOAD_FILES[i], L'.');
        int pe_expected = ext && (!_wcsicmp(ext, L".exe") || !_wcsicmp(ext, L".dll") ||
                                  !_wcsicmp(ext, L".sys"));
        if (pe_expected && !is_pe_file(p)) {
            _snwprintf_s(msg, _countof(msg), _TRUNCATE,
                         L"%s gecerli bir Windows dosyasi degil (yarim yazilmis)", p);
            problem(msg);
            if (repair && delete_file(p)) { say(L"  [ONARILDI] silindi"); ++g_fixed; }
            continue;
        }

        /* Same name in the parent folder: the payload copy must be identical. */
        if (parent[0]) {
            wchar_t src[MAX_PATH * 2];
            path_join(parent, PAYLOAD_FILES[i], src, _countof(src));
            if (file_exists(src)) {
                unsigned long long ssz = file_size_b(src);
                int differs = ssz != sz;
                if (!differs && ssz <= 8ull * 1024 * 1024) {
                    char ha[65], hb[65];
                    if (sha256_file(src, ha) && sha256_file(p, hb))
                        differs = _stricmp(ha, hb) != 0;
                }
                if (differs) {
                    _snwprintf_s(msg, _countof(msg), _TRUNCATE,
                                 L"%s eski (%llu bayt) - ana dosya %llu bayt",
                                 p, sz, ssz);
                    problem(msg);
                    if (repair && delete_file(p)) {
                        say(L"  [ONARILDI] eski kopya silindi, aclista yenilenir");
                        ++g_fixed;
                    }
                    continue;
                }
            }
        }

        if (!_wcsicmp(PAYLOAD_FILES[i], DRIVER_IMAGE)) {
            char hex[65];
            if (sha256_file(p, hex) && !_stricmp(hex, BAD_DRIVER_SHA)) {
                _snwprintf_s(msg, _countof(msg), _TRUNCATE,
                             L"%s coktuk surucu imaji (bilinen kotu hash)", p);
                problem(msg);
                if (repair && delete_file(p)) { say(L"  [ONARILDI] imha edildi"); ++g_fixed; }
                continue;
            }
        }

        if (!_wcsicmp(PAYLOAD_FILES[i], OVERLAY_EXE))
            check_build_markers(p, ver_needle, ver_wide, 0);

        if (full && d->is_payload && repair && delete_file(p)) {
            say(L"  [SILINDI ] %s (tam sifirlama)", p);
            ++g_fixed;
            continue;
        }
        say(L"  [TEMIZ   ] %s (%llu bayt)", p, sz);
    }

    /* The launchers themselves, when they sit in this folder: an old
     * SchwaPriv.exe re-enables the injection that gets players kicked.
     * SchwaDriver.exe only maps the driver, so it is not checked here. */
    if (!d->is_payload) {
        static const wchar_t* const LAUNCHERS[] = {
            L"SchwaPriv.exe", L"RobRunAIO.exe", NULL
        };
        for (int i = 0; LAUNCHERS[i]; ++i) {
            wchar_t lp_[MAX_PATH * 2];
            path_join(d->path, LAUNCHERS[i], lp_, _countof(lp_));
            if (file_exists(lp_)) check_build_markers(lp_, ver_needle, ver_wide, 1);
        }
    }

    /* driver.sys is the pre-rename image the manual flow copies to
     * kernel-mode.sys. Payload folders only: the dev folder keeps it. */
    if (d->is_payload) {
        wchar_t p[MAX_PATH * 2];
        path_join(d->path, L"driver.sys", p, _countof(p));
        if (file_exists(p)) {
            wchar_t msg[MAX_PATH * 2 + 96];
            _snwprintf_s(msg, _countof(msg), _TRUNCATE, L"%s eski surucu kopyasi", p);
            problem(msg);
            if (repair && delete_file(p)) { say(L"  [ONARILDI] silindi"); ++g_fixed; }
        }
    }

    /* *.orig backups made by older patchers. */
    wchar_t pat[MAX_PATH * 2];
    WIN32_FIND_DATAW fd;
    path_join(d->path, L"*.orig", pat, _countof(pat));
    HANDLE h = FindFirstFileW(pat, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            wchar_t p[MAX_PATH * 2];
            path_join(d->path, fd.cFileName, p, _countof(p));
            wchar_t msg[MAX_PATH * 2 + 96];
            _snwprintf_s(msg, _countof(msg), _TRUNCATE, L"%s yedek/artik dosya", p);
            problem(msg);
            if (repair && delete_file(p)) { say(L"  [ONARILDI] silindi"); ++g_fixed; }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
}

static void check_caches_and_logs(const SCAN_DIR* d, int repair, int full) {
    wchar_t p[MAX_PATH * 2];
    for (int i = 0; CACHE_FILES[i]; ++i) {
        path_join(d->path, CACHE_FILES[i], p, _countof(p));
        if (!file_exists(p)) continue;
        /* A cache written by the running game is still valid: dropping it would
         * only force a full rescan, so it survives unless a full reset was asked
         * for. Anything pointing at a dead pid is a problem. */
        int live = wcsstr(CACHE_FILES[i], L"runtime") ? cache_is_stale(p) == 0 : 0;
        if (live) {
            info(L"%s guncel (oyun calisiyor) - korunuyor", p);
            if (full && repair && delete_file(p)) {
                say(L"  [SILINDI ] tam sifirlama");
                ++g_fixed;
            }
            continue;
        }
        problem(L"%s bayat on bellek (oyun adi veya adresleri gecersiz)", p);
        if (repair && delete_file(p)) { say(L"  [ONARILDI] silindi, tarama yenilenecek"); ++g_fixed; }
    }

    path_join(d->path, SETTINGS_FILE, p, _countof(p));
    if (file_exists(p)) {
        unsigned long long sz = file_size_b(p);
        if (sz == 0 || sz > 1024ull * 1024ull) {
            wchar_t msg[MAX_PATH * 2 + 96];
            _snwprintf_s(msg, _countof(msg), _TRUNCATE,
                         L"%s okunamaz boyutta (%llu bayt) - varsayilanlar kullanilacak",
                         p, sz);
            problem(msg);
            if (repair && delete_file(p)) { say(L"  [ONARILDI] silindi"); ++g_fixed; }
        } else {
            say(L"  [BILGI   ] ayar dosyasi korunuyor: %s", p);
            if (full && repair && delete_file(p)) {
                say(L"  [SILINDI ] ayarlar sifirlandi (tam sifirlama)");
                ++g_fixed;
            }
        }
    }

    for (int i = 0; LOG_FILES[i]; ++i) {
        path_join(d->path, LOG_FILES[i], p, _countof(p));
        if (!file_exists(p)) continue;
        unsigned long long sz = file_size_b(p);
        if (sz > 8ull * 1024 * 1024) {
            wchar_t msg[MAX_PATH * 2 + 96];
            _snwprintf_s(msg, _countof(msg), _TRUNCATE,
                         L"%s buyumus (%llu MB) - yeni log icin siliniyor",
                         p, sz / (1024ull * 1024ull));
            problem(msg);
            if (repair && delete_file(p)) { say(L"  [ONARILDI] silindi"); ++g_fixed; }
        } else if (full && repair && delete_file(p)) {
            say(L"  [SILINDI ] %s (tam sifirlama)", p);
            ++g_fixed;
        }
    }
}

static void check_masq_leftovers(int repair) {
    wchar_t temp[MAX_PATH];
    if (!GetTempPathW(_countof(temp), temp)) { warnx(L"Temp yolu bulunamadi"); return; }
    size_t tlen = wcslen(temp);
    int hits = 0;
    wchar_t listed[16][MAX_PATH * 2];
    int listed_n = 0;

    for (int i = 0; MASQ_NAMES[i]; ++i) {
        wchar_t p[MAX_PATH * 2];
        path_join(temp, MASQ_NAMES[i], p, _countof(p));
        wcscat_s(p, _countof(p), L".exe");
        if (!file_exists(p)) continue;
        ++hits;
        if (listed_n < (int)_countof(listed))
            wcscpy_s(listed[listed_n++], MAX_PATH * 2, p);
        problem(L"%s - surucunun Temp'e biraktigi maske kopyasi", p);
        if (repair && delete_file(p)) { say(L"  [ONARILDI] silindi"); ++g_fixed; }
    }

    /* Track files that point anywhere inside Temp (renamed copies). */
    SCAN_DIR dirs[8];
    int dn = collect_dirs(dirs, 8);
    for (int d = 0; d < dn; ++d) {
        for (int t = 0; MASQ_TRACKS[t]; ++t) {
            wchar_t tp[MAX_PATH * 2];
            path_join(dirs[d].path, MASQ_TRACKS[t], tp, _countof(tp));
            if (!file_exists(tp)) continue;
            wchar_t target[MAX_PATH * 2];
            masq_name_from_file(tp, target, _countof(target));
            int in_temp = target[0] && tlen && !_wcsnicmp(target, temp, tlen);
            if (in_temp && file_exists(target)) {
                int already = 0;
                for (int i = 0; i < listed_n; ++i)
                    if (!_wcsicmp(listed[i], target)) already = 1;
                if (!already) {
                    ++hits;
                    problem(L"%s - maske kopyasi (iz dosyasi %s)", target, MASQ_TRACKS[t]);
                    if (repair && delete_file(target)) {
                        say(L"  [ONARILDI] silindi");
                        ++g_fixed;
                    }
                }
            }
            /* The track file itself is always leftover, even when its target
             * was already handled above. */
            if (repair && delete_file(tp)) {
                say(L"  [ONARILDI] iz dosyasi silindi: %s", MASQ_TRACKS[t]);
                ++g_fixed;
            }
        }
    }
    if (!hits) good(L"Temp'te birakilan kopya yok");
}

static void check_env_and_write(SCAN_DIR* dirs, int dn, int repair) {
    static const wchar_t* const DANGER[] = { L"RR_IAT_FALLBACK",
                                             L"RR_ALLOW_REMOTE_THREAD", NULL };
    int hits = 0;
    for (int i = 0; DANGER[i]; ++i) {
        wchar_t v[16];
        if (!GetEnvironmentVariableW(DANGER[i], v, _countof(v))) continue;
        ++hits;
        wchar_t msg[256];
        _snwprintf_s(msg, _countof(msg), _TRUNCATE,
                     L"%s=%s - tehlikeli enjeksiyon yolu acik (oyundan atar)",
                     DANGER[i], v);
        problem(msg);
        if (!repair) continue;
        HKEY hk = NULL;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Environment", 0, KEY_SET_VALUE, &hk)
            == ERROR_SUCCESS) {
            RegDeleteValueW(hk, DANGER[i]);
            RegCloseKey(hk);
        }
        SetEnvironmentVariableW(DANGER[i], NULL);
        say(L"  [ONARILDI] degisken kaldirildi (yeni acilan islemlere etki eder)");
        ++g_fixed;
    }
    if (!hits) good(L"Tehlikeli enjeksiyon degiskeni ayarli degil");

    for (int d = 0; d < dn; ++d) {
        if (folder_writable(dirs[d].path)) continue;
        wchar_t msg[MAX_PATH * 2 + 96];
        _snwprintf_s(msg, _countof(msg), _TRUNCATE,
                     L"%s icine yazilamiyor - payload guncelenemez", dirs[d].path);
        problem(msg);
        warnx(L"Klasoru yonetici olarak acin veya antivurus istisnasi ekleyin");
    }
}

/* True when the token is actually elevated. Checking for the Administrators
 * group is not enough: a filtered (non-elevated) admin token still carries the
 * group, which made an unelevated run report itself as admin. */
static int is_admin(void) {
    HANDLE tok = NULL;
    TOKEN_ELEVATION elev;
    DWORD len = 0;
    int elevated = 0;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) {
        if (GetTokenInformation(tok, TokenElevation, &elev, sizeof(elev), &len))
            elevated = elev.TokenIsElevated != 0;
        CloseHandle(tok);
    }
    return elevated;
}

/* --------------------------------------------------------------- the scan --- */

static void run_scan(int repair, int full) {
    char ver_needle[32];
    wide_to_ascii(SCHWA_VERSION, ver_needle, sizeof(ver_needle));

    g_problems = g_fixed = g_warn = 0;
    SYSTEMTIME t;
    GetLocalTime(&t);

    say(L"============================================================");
    say(L" SCHWA ONAR  -  surucu ve dosya temizligi / onarimi");
    say(L" Surum: %s   Tarih: %04d-%02d-%02d %02d:%02d",
        SCHWA_VERSION, t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute);
    say(L" Mod: %s", repair ? (full ? L"TARA ve ONAR (tam sifirlama)" : L"TARA ve ONAR")
                            : L"SALDIRGAN OLMAYAN TARAMA");
    say(L" Yonetici yetkisi: %s", is_admin() ? L"var" : L"YOK - bazi kayitlar temizlenemez");
    say(L"============================================================");

    SCAN_DIR dirs[8];
    int dn = collect_dirs(dirs, 8);

    section(L"[1/8] Calisan islemler");
    kill_own_processes(repair);

    section(L"[2/8] Bellekteki surucu (WmPort)");
    int resident = resident_driver();
    if (resident) {
        warnx(L"Surucu bu Windows oturumunda hala yuklu");
        warnx(L"Kullanici modundan kaldirilamaz: yeniden baslatin");
    } else {
        good(L"Bellekte surucu yok (WmPort acilmiyor)");
    }

    section(L"[3/8] Kayit defteri surucu artiklari");
    check_wmport_key(repair, resident);

    section(L"[4/8] Surucu servisleri");
    check_services(repair);

    section(L"[5/8] Payload, surucu imaji ve surum dogrulama");
    if (!dn) warnx(L"Taranacak klasor bulunamadi");
    for (int d = 0; d < dn; ++d) {
        say(L"  Klasor: %s%s", dirs[d].path,
            dirs[d].is_payload ? L"  (cikarilmis payload)" : L"");
        pump_messages();
        check_payload_dir(&dirs[d], repair, full, ver_needle, SCHWA_VERSION);
    }

    section(L"[6/8] Temp klasorune birakilan kopyalar");
    check_masq_leftovers(repair);

    section(L"[7/8] On bellek, ayar ve log dosyalari");
    for (int d = 0; d < dn; ++d) {
        pump_messages();
        check_caches_and_logs(&dirs[d], repair, full);
    }

    section(L"[8/8] Ortam degiskenleri ve yazilabilirlik");
    check_env_and_write(dirs, dn, repair);

    section(L"OZET");
    say(L"  Problem: %d   Onarilan: %d   Uyari: %d", g_problems, g_fixed, g_warn);
    if (!repair && g_problems)
        say(L"  Bu bir deneme taramasiydi; 'Tara ve Onar' ile uygulayin.");
    if (resident)
        say(L"  ONEMLI: surucu bellekte duruyor - yeniden baslatmadan temizlenmez.");
    if (g_rep) {
        say(L"");
        say(L"Rapor dosyasi: %s", g_report_path);
    }
    if (g_status) {
        wchar_t s[160];
        _snwprintf_s(s, _countof(s), _TRUNCATE,
                     L"Problem: %d    Onarilan: %d    Uyari: %d    Rapor: %s",
                     g_problems, g_fixed, g_warn, g_report_path);
        SetWindowTextW(g_status, s);
    }
}

/* ------------------------------------------------------------------ GUI ----- */

static void open_report_file(void) {
    wchar_t dir[MAX_PATH];
    exe_dir(dir, _countof(dir));
    if (!dir[0]) GetTempPathW(_countof(dir), dir);
    path_join(dir, REPORT_FILE, g_report_path, _countof(g_report_path));
    if (g_rep) fclose(g_rep);
    g_rep = _wfopen(g_report_path, L"w, ccs=UTF-8");
    if (!g_rep) {
        wchar_t tmp[MAX_PATH * 2];
        GetTempPathW(_countof(tmp), tmp);
        wcscat_s(tmp, _countof(tmp), REPORT_FILE);
        _snwprintf_s(g_report_path, _countof(g_report_path), _TRUNCATE, L"%s", tmp);
        g_rep = _wfopen(g_report_path, L"w, ccs=UTF-8");
    }
}

static void do_run(int repair) {
    int full = g_full && SendMessageW(g_full, BM_GETCHECK, 0, 0) == BST_CHECKED;
    open_report_file();
    SetWindowTextW(g_status, L"Tarama yapiyor...");
    pump_messages();
    run_scan(repair, full);
    pump_messages();
}

static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CREATE: {
        HFONT mono = CreateFontW(-13, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET,
                                 OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                 DEFAULT_QUALITY, FIXED_PITCH | FF_MODERN, L"Consolas");
        RECT rc;
        GetClientRect(hwnd, &rc);

        CreateWindowExW(0, L"STATIC",
            L"Acilista otomatik taranir: takili islemler, bellekteki surucu, kayit defteri "
            L"artiklari, servisler, eski payload dosyalari, Temp kopyalari ve bozuk ayarlar "
            L"bulunur ve onarilir. Oyun dosyalarina dokunulmaz.",
            WS_CHILD | WS_VISIBLE | SS_LEFT,
            12, 10, rc.right - 400, 46, hwnd, (HMENU)IDC_NOTE, g_inst, NULL);

        HWND chk = CreateWindowExW(0, L"BUTTON",
            L"Tam sifirlama (payload dosyalari, ayarlar ve loglar da silinsin)",
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX,
            rc.right - 380, 10, 366, 22, hwnd, (HMENU)IDC_FULL, g_inst, NULL);
        SendMessageW(chk, BM_SETCHECK, BST_CHECKED, 0);

        struct { int id; const wchar_t* text; int x; } btns[] = {
            { IDC_SCAN,   L"Yeniden Tara",   12 },
            { IDC_REPAIR, L"Tara ve Onar",  122 },
            { IDC_REPORT, L"Raporu Ac",     242 },
            { IDC_CLOSE,  L"Kapat",         342 },
        };
        for (int i = 0; i < 4; ++i)
            CreateWindowExW(0, L"BUTTON", btns[i].text,
                            WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                            btns[i].x, 42, 108, 26, hwnd, (HMENU)(LONG_PTR)btns[i].id,
                            g_inst, NULL);

        HWND ed = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
            WS_CHILD | WS_VISIBLE | WS_VSCROLL | WS_HSCROLL | ES_MULTILINE |
            ES_READONLY | ES_AUTOVSCROLL | ES_AUTOHSCROLL,
            12, 76, rc.right - 24, rc.bottom - 76 - 44, hwnd,
            (HMENU)IDC_EDIT, g_inst, NULL);
        SendMessageW(ed, WM_SETFONT, (WPARAM)mono, TRUE);
        for (int i = 0; i < 4; ++i) {
            HWND b = GetDlgItem(hwnd, btns[i].id);
            if (b) SendMessageW(b, WM_SETFONT, (WPARAM)GetStockObject(DEFAULT_GUI_FONT), TRUE);
        }
        SendMessageW(chk, WM_SETFONT, (WPARAM)GetStockObject(DEFAULT_GUI_FONT), TRUE);

        HWND st = CreateWindowExW(0, L"STATIC", L"Hazir",
            WS_CHILD | WS_VISIBLE | SS_LEFT, 12, rc.bottom - 34, rc.right - 24, 24,
            hwnd, (HMENU)IDC_STATUS, g_inst, NULL);
        SendMessageW(st, WM_SETFONT, (WPARAM)GetStockObject(DEFAULT_GUI_FONT), TRUE);
        return 0;
    }
    case WM_SIZE: {
        RECT rc;
        GetClientRect(hwnd, &rc);
        if (g_edit) MoveWindow(g_edit, 12, 76, rc.right - 24, rc.bottom - 76 - 44, TRUE);
        if (g_status) MoveWindow(g_status, 12, rc.bottom - 34, rc.right - 24, 24, TRUE);
        return 0;
    }
    case WM_CTLCOLORSTATIC: {
        HDC dc = (HDC)wp;
        SetBkColor(dc, RGB(255, 255, 255));
        return (LRESULT)GetStockObject(WHITE_BRUSH);
    }
    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case IDC_SCAN:
            do_run(0);
            return 0;
        case IDC_REPAIR:
            do_run(1);
            return 0;
        case IDC_REPORT:
            if (g_report_path[0] && file_exists(g_report_path))
                ShellExecuteW(hwnd, L"open", g_report_path, NULL, NULL, SW_SHOWNORMAL);
            return 0;
        case IDC_CLOSE:
            DestroyWindow(hwnd);
            return 0;
        }
        break;
    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static int has_flag(const wchar_t* cmd, const wchar_t* flag) {
    return cmd && wcsstr(cmd, flag) != NULL;
}

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE prev, LPWSTR cmdline, int show) {
    (void)prev; (void)cmdline; (void)show;
    g_inst = hInst;
    SetProcessDPIAware();

    const wchar_t* cmd = GetCommandLineW();
    int headless_scan  = has_flag(cmd, L"--scan");
    int headless_fix   = has_flag(cmd, L"--repair") || has_flag(cmd, L"--clean");
    /* --full / --clean reset the payload executables, settings and logs too.
     * Plain --repair keeps everything that is still valid. */
    int full = has_flag(cmd, L"--full") || has_flag(cmd, L"--clean");

    if (headless_scan || headless_fix) {
        open_report_file();
        run_scan(headless_fix, full);
        if (g_rep) fclose(g_rep);
        return g_problems > 0 ? 1 : 0;
    }

    WNDCLASSEXW wc;
    ZeroMemory(&wc, sizeof(wc));
    wc.cbSize        = sizeof(wc);
    wc.style         = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc   = wnd_proc;
    wc.hInstance     = hInst;
    wc.hCursor       = LoadCursor(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    wc.lpszClassName = L"SchwaRepairWindow";
    wc.hIcon         = LoadIcon(NULL, IDI_APPLICATION);
    if (!RegisterClassExW(&wc)) return 1;

    int w = 900, h = 640;
    RECT want = { 0, 0, w, h };
    AdjustWindowRect(&want, WS_OVERLAPPEDWINDOW, FALSE);
    HWND hwnd = CreateWindowExW(0, L"SchwaRepairWindow",
        L"Schwa Onar - surucu kalintilarini bul, kaldir, onar",
        WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
        want.right - want.left, want.bottom - want.top,
        NULL, NULL, hInst, NULL);
    if (!hwnd) return 1;

    g_edit   = GetDlgItem(hwnd, IDC_EDIT);
    g_full   = GetDlgItem(hwnd, IDC_FULL);
    g_status = GetDlgItem(hwnd, IDC_STATUS);
    ShowWindow(hwnd, SW_SHOW);
    UpdateWindow(hwnd);

    /* "open it and everything is cleaned" - scan and repair right away. */
    do_run(1);

    MSG m;
    while (GetMessageW(&m, NULL, 0, 0)) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    if (g_rep) fclose(g_rep);
    return 0;
}
