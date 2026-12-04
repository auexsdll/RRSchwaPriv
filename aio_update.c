/* aio_update.c - WinHTTP update check and in-place replacement.
 *
 * Flow
 *   1. schwa_update_check("owner/repo") reads
 *      https://api.github.com/repos/<repo>/releases/latest
 *   2. The tag is reduced to numbers and compared with SCHWA_VERSION.
 *   3. schwa_update_apply() downloads the EXE assets into %TEMP%, writes a
 *      batch file that waits for this process to exit, copies them over the
 *      installed files and starts the new SchwaPriv.exe.
 *
 * Failure is silent by design: an offline machine must still start the tool.
 */
#include <windows.h>
#include <winhttp.h>
#include <stdio.h>
#include <wchar.h>
#include <string.h>

#include "aio_update.h"
#include "schwa_version.h"

#pragma comment(lib, "winhttp.lib")

void schwa_http_free(char* p) {
    if (p) HeapFree(GetProcessHeap(), 0, p);
}

static void crack_url(const wchar_t* url, wchar_t* host, size_t host_cap,
                      wchar_t* path, size_t path_cap, INTERNET_PORT* port,
                      int* https) {
    host[0] = path[0] = 0;
    *port = 0;
    *https = 1;
    const wchar_t* p = url;
    if (!wcsncmp(p, L"https://", 8)) { p += 8; *https = 1; *port = INTERNET_DEFAULT_HTTPS_PORT; }
    else if (!wcsncmp(p, L"http://", 7)) { p += 7; *https = 0; *port = INTERNET_DEFAULT_HTTP_PORT; }
    const wchar_t* slash = wcschr(p, L'/');
    if (!slash) {
        wcsncpy_s(host, host_cap, p, _TRUNCATE);
        wcsncpy_s(path, path_cap, L"/", _TRUNCATE);
        return;
    }
    size_t n = (size_t)(slash - p);
    if (n >= host_cap) n = host_cap - 1;
    wmemcpy(host, p, n);
    host[n] = 0;
    wcsncpy_s(path, path_cap, slash, _TRUNCATE);
}

/* One request. Returns 1 for a 200 body, 2 for a redirect (location filled),
 * 0 for anything else. */
static int http_once(const wchar_t* url, char** out, DWORD* out_len,
                     wchar_t* loc, size_t loc_cap) {
    wchar_t host[256], path[1024];
    INTERNET_PORT port;
    int https;
    crack_url(url, host, _countof(host), path, _countof(path), &port, &https);
    if (!host[0]) return 0;

    HINTERNET ses = WinHttpOpen(L"SchwaPriv-Updater/1.0",
                                WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!ses) return 0;
    WinHttpSetTimeouts(ses, SCHWA_UPDATE_TIMEOUT_MS, SCHWA_UPDATE_TIMEOUT_MS,
                       SCHWA_UPDATE_TIMEOUT_MS, SCHWA_UPDATE_TIMEOUT_MS);

    int result = 0;
    HINTERNET con = WinHttpConnect(ses, host, port, 0);
    if (con) {
        HINTERNET req = WinHttpOpenRequest(con, L"GET", path, NULL,
                                           WINHTTP_NO_REFERER,
                                           WINHTTP_DEFAULT_ACCEPT_TYPES,
                                           https ? WINHTTP_FLAG_SECURE : 0);
        if (req) {
            /* GitHub requires a User-Agent; the API also likes the JSON accept. */
            WinHttpAddRequestHeaders(req,
                L"Accept: application/vnd.github+json\r\n"
                L"X-GitHub-Api-Version: 2022-11-28\r\n",
                (DWORD)-1L, WINHTTP_ADDREQ_FLAG_ADD);
            if (WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                                   WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
                WinHttpReceiveResponse(req, NULL)) {
                DWORD code = 0, cb = sizeof(code);
                WinHttpQueryHeaders(req,
                    WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                    WINHTTP_HEADER_NAME_BY_INDEX, &code, &cb, WINHTTP_NO_HEADER_INDEX);
                if (code == 200) {
                    DWORD cap = 1 << 16, used = 0;
                    char* buf = (char*)HeapAlloc(GetProcessHeap(), 0, cap + 1);
                    if (buf) {
                        for (;;) {
                            DWORD got = 0;
                            if (!WinHttpReadData(req, buf + used, cap - used, &got)) break;
                            if (got == 0) break;
                            used += got;
                            if (used >= cap) {
                                DWORD ncap = cap * 2;
                                char* nb = (char*)HeapReAlloc(GetProcessHeap(), 0, buf, ncap + 1);
                                if (!nb) break;
                                buf = nb;
                                cap = ncap;
                                if (cap > (8u << 20)) break;   /* 8 MB guard */
                            }
                        }
                        buf[used] = 0;
                        if (used > 0) {
                            if (out) *out = buf;
                            if (out_len) *out_len = used;
                            result = 1;
                        }
                        if (!result) HeapFree(GetProcessHeap(), 0, buf);
                    }
                } else if (code >= 301 && code <= 308) {
                    /* Release assets redirect to objects.githubusercontent.com;
                     * WinHTTP does not follow that on its own. */
                    DWORD n = (DWORD)(loc_cap * sizeof(wchar_t));
                    if (loc && loc_cap &&
                        WinHttpQueryHeaders(req, WINHTTP_QUERY_LOCATION,
                                            WINHTTP_HEADER_NAME_BY_INDEX,
                                            loc, &n, WINHTTP_NO_HEADER_INDEX) &&
                        loc[0])
                        result = 2;
                }
            }
            WinHttpCloseHandle(req);
        }
        WinHttpCloseHandle(con);
    }
    WinHttpCloseHandle(ses);
    return result;
}

/* Blocking GET with a hard timeout. Returns 1 and a NUL-terminated buffer.
 * Redirects are followed because GitHub serves assets that way. */
int schwa_http_get(const wchar_t* url, char** out, DWORD* out_len) {
    if (out) *out = NULL;
    if (out_len) *out_len = 0;
    if (!url || !*url) return 0;

    wchar_t current[1024];
    wcsncpy_s(current, _countof(current), url, _TRUNCATE);
    for (int hop = 0; hop < 5; ++hop) {
        wchar_t next[1024] = L"";
        int r = http_once(current, out, out_len, next, _countof(next));
        if (r == 1) return 1;
        if (r != 2) return 0;
        /* Relative Location headers are not used by GitHub; absolute only. */
        wcsncpy_s(current, _countof(current), next, _TRUNCATE);
    }
    return 0;
}

/* Blocking POST of a JSON body. Returns the HTTP status code (0 on transport
 * failure). The response body is returned even for 4xx so the caller can read
 * the deny reason. */
int schwa_http_post(const wchar_t* url, const char* body, char** out, DWORD* out_len) {
    if (out) *out = NULL;
    if (out_len) *out_len = 0;
    if (!url || !*url || !body) return 0;

    wchar_t host[256], path[1024];
    INTERNET_PORT port;
    int https;
    crack_url(url, host, _countof(host), path, _countof(path), &port, &https);
    if (!host[0]) return 0;

    HINTERNET ses = WinHttpOpen(L"SchwaPriv-Platform/1.0",
                                WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!ses) return 0;
    WinHttpSetTimeouts(ses, SCHWA_UPDATE_TIMEOUT_MS, SCHWA_UPDATE_TIMEOUT_MS,
                       SCHWA_UPDATE_TIMEOUT_MS, SCHWA_UPDATE_TIMEOUT_MS);

    DWORD code = 0;
    HINTERNET con = WinHttpConnect(ses, host, port, 0);
    if (con) {
        HINTERNET req = WinHttpOpenRequest(con, L"POST", path, NULL,
                                           WINHTTP_NO_REFERER,
                                           WINHTTP_DEFAULT_ACCEPT_TYPES,
                                           https ? WINHTTP_FLAG_SECURE : 0);
        if (req) {
            DWORD blen = (DWORD)strlen(body);
            WinHttpAddRequestHeaders(req, L"Content-Type: application/json\r\n",
                                     (DWORD)-1L, WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);
            if (WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                                   (LPVOID)body, blen, blen, 0) &&
                WinHttpReceiveResponse(req, NULL)) {
                DWORD cb = sizeof(code);
                WinHttpQueryHeaders(req,
                    WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                    WINHTTP_HEADER_NAME_BY_INDEX, &code, &cb, WINHTTP_NO_HEADER_INDEX);

                DWORD cap = 8192, used = 0;
                char* buf = (char*)HeapAlloc(GetProcessHeap(), 0, cap + 1);
                if (buf) {
                    for (;;) {
                        DWORD got = 0;
                        if (!WinHttpReadData(req, buf + used, cap - used, &got)) break;
                        if (got == 0) break;
                        used += got;
                        if (used >= cap) break;
                    }
                    buf[used] = 0;
                    if (out) *out = buf; else HeapFree(GetProcessHeap(), 0, buf);
                    if (out_len) *out_len = used;
                }
            }
            WinHttpCloseHandle(req);
        }
        WinHttpCloseHandle(con);
    }
    WinHttpCloseHandle(ses);
    return (int)code;
}

int schwa_http_download(const wchar_t* url, const wchar_t* path) {    char* data = NULL;
    DWORD len = 0;
    if (!schwa_http_get(url, &data, &len) || !data || !len) return 0;
    HANDLE h = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, NULL);
    int ok = 0;
    if (h != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        ok = WriteFile(h, data, len, &written, NULL) && written == len;
        CloseHandle(h);
    }
    schwa_http_free(data);
    return ok;
}

/* ------------------------------------------------------------ json ---- */

/* Copy a JSON string value starting at p (just after the opening quote) into
 * out. Handles the escapes GitHub actually emits. */
static void json_str(const char* p, const char* end, wchar_t* out, size_t cap) {
    size_t n = 0;
    while (p < end && *p && *p != '"' && n + 1 < cap) {
        if (*p == '\\' && p + 1 < end) {
            ++p;
            switch (*p) {
            case 'n': out[n++] = L'\n'; break;
            case 'r': out[n++] = L'\r'; break;
            case 't': out[n++] = L'\t'; break;
            case 'u': {
                /* Minimal \uXXXX: only BMP values, no surrogate pairs. */
                if (p + 4 < end) {
                    int v = 0;
                    for (int i = 1; i <= 4; ++i) {
                        char c = p[i];
                        v <<= 4;
                        if (c >= '0' && c <= '9') v |= c - '0';
                        else if (c >= 'a' && c <= 'f') v |= c - 'a' + 10;
                        else if (c >= 'A' && c <= 'F') v |= c - 'A' + 10;
                    }
                    p += 4;
                    out[n++] = (wchar_t)v;
                }
                break;
            }
            default: if (n + 1 < cap) out[n++] = (wchar_t)*p; break;
            }
        } else {
            /* UTF-8 pass-through for the ASCII subset plus raw bytes. */
            unsigned char c = (unsigned char)*p;
            if (c < 0x80) out[n++] = (wchar_t)c;
            else {
                int extra = (c >= 0xF0) ? 3 : (c >= 0xE0) ? 2 : 1;
                unsigned cp = c & ((extra == 3) ? 0x07 : (extra == 2) ? 0x0F : 0x1F);
                for (int i = 0; i < extra && p + 1 < end; ++i) {
                    ++p;
                    cp = (cp << 6) | ((unsigned char)*p & 0x3F);
                }
                out[n++] = (wchar_t)cp;
            }
        }
        ++p;
    }
    out[n] = 0;
}

static int find_field(const char* hay, const char* key, wchar_t* out, size_t cap) {
    char pat[64];
    _snprintf_s(pat, sizeof(pat), _TRUNCATE, "\"%s\":\"", key);
    const char* p = strstr(hay, pat);
    if (!p) return 0;
    p += strlen(pat);
    json_str(p, hay + strlen(hay), out, cap);
    return 1;
}

/* Version compare: split into up to four integers, ignore a leading 'v'. */
static int version_cmp(const wchar_t* a, const wchar_t* b) {
    for (int part = 0; part < 4; ++part) {
        while (*a == L'v' || *a == L'V' || *a == L' ' || *a == L'-') ++a;
        while (*b == L'v' || *b == L'V' || *b == L' ' || *b == L'-') ++b;
        long va = 0, vb = 0;
        while (*a >= L'0' && *a <= L'9') va = va * 10 + (*a++ - L'0');
        while (*b >= L'0' && *b <= L'9') vb = vb * 10 + (*b++ - L'0');
        if (va != vb) return va > vb ? 1 : -1;
        while (*a && *a != L'.' && *a != L'-') ++a;
        while (*b && *b != L'.' && *b != L'-') ++b;
        if (*a == L'.') ++a;
        if (*b == L'.') ++b;
        if (!*a && !*b) return 0;
    }
    return 0;
}

int schwa_update_check(const wchar_t* repo, SCHWA_UPDATE* out) {
    if (!out) return 0;
    ZeroMemory(out, sizeof(*out));
    if (!repo || !*repo) return 0;

    wchar_t url[512];
    _snwprintf_s(url, _countof(url), _TRUNCATE,
                 L"https://api.github.com/repos/%s/releases/latest", repo);

    char* body = NULL;
    DWORD len = 0;
    if (!schwa_http_get(url, &body, &len) || !body) return 0;

    wchar_t tag[64] = L"";
    if (!find_field(body, "tag_name", tag, _countof(tag)) || !tag[0]) {
        schwa_http_free(body);
        return 0;
    }
    wcsncpy_s(out->tag, _countof(out->tag), tag, _TRUNCATE);

    wchar_t notes[4096] = L"";
    find_field(body, "body", notes, _countof(notes));
    wcsncpy_s(out->notes, _countof(out->notes), notes, _TRUNCATE);

    /* Assets: each object has "name" before "browser_download_url". Walk the
     * assets array and pair them up. */
    const char* assets = strstr(body, "\"assets\"");
    const char* scan = assets ? assets : body;
    for (int guard = 0; guard < 64 && scan; ++guard) {
        const char* nm = strstr(scan, "\"name\":\"");
        if (!nm) break;
        const char* urlp = strstr(nm, "\"browser_download_url\":\"");
        if (!urlp) break;
        wchar_t name[64] = L"", link[1024] = L"";
        json_str(nm + 8, body + len, name, _countof(name));
        /* "\"browser_download_url\":\"" is 24 bytes long. */
        json_str(urlp + 24, body + len, link, _countof(link));

        for (int slot = 0; slot < SCHWA_UPDATE_MAX_ASSETS; ++slot) {
            const wchar_t* want = (slot == 0) ? L"SchwaDriver.exe"
                                 : (slot == 1) ? L"SchwaPriv.exe"
                                               : L"SchwaRepair.exe";
            if (!_wcsicmp(name, want) && !out->url[slot][0]) {
                wcsncpy_s(out->name[slot], _countof(out->name[slot]), name, _TRUNCATE);
                wcsncpy_s(out->url[slot], _countof(out->url[slot]), link, _TRUNCATE);
            }
        }
        scan = urlp + 24;
    }
    schwa_http_free(body);

    out->available = version_cmp(out->tag, SCHWA_VERSION) > 0;
    return 1;
}

int schwa_update_apply(const wchar_t* exe_dir, const SCHWA_UPDATE* up) {
    if (!exe_dir || !up) return 0;

    wchar_t tmp[MAX_PATH];
    DWORD n = GetTempPathW(_countof(tmp), tmp);
    if (n == 0) return 0;
    wchar_t dir[MAX_PATH];
    _snwprintf_s(dir, _countof(dir), _TRUNCATE, L"%sSchwaPriv-update", tmp);
    CreateDirectoryW(dir, NULL);

    wchar_t dest[3][MAX_PATH];
    int have[3] = { 0, 0 };
    for (int i = 0; i < SCHWA_UPDATE_MAX_ASSETS; ++i) {
        if (!up->url[i][0]) continue;
        _snwprintf_s(dest[i], _countof(dest[i]), _TRUNCATE,
                     L"%s\\%s", dir, up->name[i]);
        DeleteFileW(dest[i]);
        if (!schwa_http_download(up->url[i], dest[i])) return 0;
        have[i] = 1;
    }
    if (!have[0] && !have[1] && !have[2]) return 0;

    /* The batch waits for this process, copies only the files that were
     * downloaded, restarts SchwaPriv and removes itself and the temp folder. */
    wchar_t bat[MAX_PATH];
    _snwprintf_s(bat, _countof(bat), _TRUNCATE, L"%s\\apply.bat", dir);
    FILE* f = _wfopen(bat, L"w");
    if (!f) return 0;
    fwprintf(f, L"@echo off\r\n");
    fwprintf(f, L"setlocal\r\n");
    fwprintf(f, L"set \"PID=%lu\"\r\n", (unsigned long)GetCurrentProcessId());
    fwprintf(f, L":wait\r\n");
    fwprintf(f, L"tasklist /FI \"PID eq %%PID%%\" 2>nul | find \"%%PID%%\" >nul || goto go\r\n");
    fwprintf(f, L"ping -n 2 127.0.0.1 >nul\r\n");
    fwprintf(f, L"goto wait\r\n");
    fwprintf(f, L":go\r\n");
    if (have[0])
        fwprintf(f, L"copy /Y \"%s\" \"%s\\SchwaDriver.exe\" >nul\r\n", dest[0], exe_dir);
    if (have[1])
        fwprintf(f, L"copy /Y \"%s\" \"%s\\SchwaPriv.exe\" >nul\r\n", dest[1], exe_dir);
    if (have[2])
        fwprintf(f, L"copy /Y \"%s\" \"%s\\SchwaRepair.exe\" >nul\r\n", dest[2], exe_dir);
    fwprintf(f, L"start \"\" \"%s\\SchwaPriv.exe\"\r\n", exe_dir);
    fwprintf(f, L"del /q \"%s\\*.exe\" 2>nul\r\n", dir);
    fwprintf(f, L"del /q \"%%~f0\"\r\n");
    fclose(f);

    wchar_t cmd[MAX_PATH * 2];
    _snwprintf_s(cmd, _countof(cmd), _TRUNCATE, L"cmd.exe /c \"\"%s\"\"", bat);
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    ZeroMemory(&si, sizeof(si));
    si.cb = sizeof(si);
    ZeroMemory(&pi, sizeof(pi));
    if (!CreateProcessW(NULL, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW,
                        NULL, dir, &si, &pi))
        return 0;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return 1;
}

/* ----------------------------------------------------------- background --- */

static wchar_t g_repo[256];
static volatile LONG g_upd_state = 0;   /* 0 idle, 1 running, 2 finished */
static SCHWA_UPDATE g_upd_result;

void schwa_update_set_repo(const wchar_t* repo) {
    if (!repo) { g_repo[0] = 0; return; }
    wcsncpy_s(g_repo, _countof(g_repo), repo, _TRUNCATE);
    /* Trim stray whitespace copied from an ini line. */
    size_t n = wcslen(g_repo);
    while (n && (g_repo[n - 1] == L' ' || g_repo[n - 1] == L'\r' ||
                 g_repo[n - 1] == L'\n' || g_repo[n - 1] == L'\t'))
        g_repo[--n] = 0;
}

const wchar_t* schwa_update_repo(void) {
    return g_repo[0] ? g_repo : SCHWA_UPDATE_REPO;
}

static DWORD WINAPI upd_thread(LPVOID unused) {
    (void)unused;
    SCHWA_UPDATE result;
    ZeroMemory(&result, sizeof(result));
    schwa_update_check(schwa_update_repo(), &result);
    g_upd_result = result;
    InterlockedExchange(&g_upd_state, 2);
    return 0;
}

void schwa_update_start_check(const wchar_t* repo) {
    if (repo && *repo) schwa_update_set_repo(repo);
    const wchar_t* r = schwa_update_repo();
    if (!r || !*r) return;
    if (InterlockedCompareExchange(&g_upd_state, 1, 0) != 0) return;
    HANDLE t = CreateThread(NULL, 0, upd_thread, NULL, 0, NULL);
    if (t) CloseHandle(t);
    else InterlockedExchange(&g_upd_state, 0);
}

int schwa_update_poll(SCHWA_UPDATE* out) {
    if (InterlockedCompareExchange(&g_upd_state, 2, 2) != 2) return 0;
    if (out) *out = g_upd_result;
    return 1;
}

int schwa_update_autoapply(void) {
    const wchar_t* repo = schwa_update_repo();
    if (!repo || !*repo) return 0;

    SCHWA_UPDATE up;
    ZeroMemory(&up, sizeof(up));
    if (!schwa_update_check(repo, &up)) return 0;
    if (!up.available) return 0;

    wchar_t self[MAX_PATH * 2];
    DWORD n = GetModuleFileNameW(NULL, self, _countof(self));
    if (!n || n >= _countof(self)) return 0;
    wchar_t* slash = wcsrchr(self, L'\\');
    if (!slash) return 0;
    *slash = 0;
    return schwa_update_apply(self, &up);
}
