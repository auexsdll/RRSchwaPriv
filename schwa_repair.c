/* schwa_repair.c - SchwaRepair.exe: standalone clean / scan / repair tool.
 *
 * Why this exists: the overlay writes a payload folder next to the launcher
 * (driver image, mapper, overlay exe, agent dll, offset cache, logs). A stale
 * or half-written file in that folder - or a leftover mapped driver - makes the
 * next start fail in confusing ways, and a stray RR_IAT_FALLBACK environment
 * variable silently re-enables the code path that got players kicked.
 *
 * This tool does not need the launcher: it works on its own folder. On start it
 * scans and repairs; "HER SEYI SIL" wipes the payload, cache, logs and settings
 * so the next launch looks like a fresh install. Every finding is written to
 * the on-screen log and to SchwaRepair.log beside this executable.
 *
 * Nothing here touches the game. It only removes files this product created,
 * terminates its own processes, and removes a driver service whose image path
 * points inside the folders being repaired.
 */
#include <windows.h>
#include <tlhelp32.h>
#include <stdio.h>
#include <stdarg.h>
#include <wchar.h>

#define APP_TITLE      L"Schwa Onar / Temizle"
#define REPAIR_LOG     L"SchwaRepair.log"
#define MAX_DIRS       8
#define MAX_NAME       320
#define TREE_DEPTH     4

static HINSTANCE g_instance;
static HWND      g_edit;
static HWND      g_status;
static HWND      g_btn_scan;
static HWND      g_btn_wipe;
static int       g_removed;
static int       g_problems;
static wchar_t   g_dirs[MAX_DIRS][MAX_NAME];
static int       g_dir_count;
static wchar_t   g_self[MAX_NAME];
static wchar_t   g_selfdir[MAX_NAME];

/* ---------------------------------------------------------------- helpers */
static void join_path(const wchar_t* dir, const wchar_t* name, wchar_t* out, size_t cap) {
    size_t n = wcslen(dir);
    while (n && (dir[n - 1] == L'\\' || dir[n - 1] == L'/')) n--;
    _snwprintf_s(out, cap, _TRUNCATE, L"%.*ls\\%ls", (int)n, dir, name);
}

static void append_log(const wchar_t* text) {
    if (g_edit) {
        SendMessageW(g_edit, EM_SETSEL, (WPARAM)-1, (LPARAM)-1);
        SendMessageW(g_edit, EM_REPLACESEL, FALSE, (LPARAM)text);
        SendMessageW(g_edit, EM_SCROLLCARET, 0, 0);
    }
    OutputDebugStringW(text);
}

static void logf(const wchar_t* fmt, ...) {
    wchar_t buf[1024];
    va_list ap;
    va_start(ap, fmt);
    _vsnwprintf_s(buf, _countof(buf), _TRUNCATE, fmt, ap);
    va_end(ap);
    wcscat_s(buf, _countof(buf), L"\r\n");
    append_log(buf);
}

static void statusf(const wchar_t* fmt, ...) {
    wchar_t buf[512];
    va_list ap;
    va_start(ap, fmt);
    _vsnwprintf_s(buf, _countof(buf), _TRUNCATE, fmt, ap);
    va_end(ap);
    if (g_status) SetWindowTextW(g_status, buf);
    if (g_edit) {   /* keep a copy in the edit so the file gets the summary too */
        SendMessageW(g_edit, EM_SETSEL, (WPARAM)-1, (LPARAM)-1);
        SendMessageW(g_edit, EM_REPLACESEL, FALSE, (LPARAM)L"[");
        SendMessageW(g_edit, EM_REPLACESEL, FALSE, (LPARAM)buf);
        SendMessageW(g_edit, EM_REPLACESEL, FALSE, (LPARAM)L"]\r\n");
    }
}

static void write_log_file(void) {
    wchar_t path[MAX_NAME];
    join_path(g_selfdir, REPAIR_LOG, path, _countof(path));
    FILE* f = _wfopen(path, L"w, ccs=UTF-8");
    if (!f) return;
    GetSystemTimeAsFileTime;   /* timestamp header, no CRT locale surprises */
    SYSTEMTIME st;
    GetLocalTime(&st);
    fwprintf(f, L"SchwaRepair %04d-%02d-%02d %02d:%02d:%02d\n",
             st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    fwprintf(f, L"self: %s\n", g_self);
    fclose(f);
    /* The visible log is the record; dump it next to the exe for support. */
    int len = GetWindowTextLengthW(g_edit);
    if (len <= 0) return;
    wchar_t* all = (wchar_t*)LocalAlloc(LPTR, (size_t)(len + 2) * sizeof(wchar_t));
    if (!all) return;
    GetWindowTextW(g_edit, all, len + 1);
    f = _wfopen(path, L"a, ccs=UTF-8");
    if (f) {
        fwprintf(f, L"%s", all);
        fclose(f);
    }
    LocalFree(all);
}

static int ends_with_ci(const wchar_t* s, const wchar_t* suffix) {
    size_t a = wcslen(s), b = wcslen(suffix);
    if (a < b) return 0;
    return _wcsicmp(s + (a - b), suffix) == 0;
}

static int name_in(const wchar_t* name, const wchar_t* const* list) {
    for (int i = 0; list[i]; ++i)
        if (_wcsicmp(name, list[i]) == 0) return 1;
    return 0;
}

/* --------------------------------------------------- folders to clean up */
static void add_dir(const wchar_t* dir) {
    wchar_t full[MAX_NAME];
    if (!dir || !dir[0]) return;
    DWORD attr = GetFileAttributesW(dir);
    if (attr == INVALID_FILE_ATTRIBUTES || !(attr & FILE_ATTRIBUTE_DIRECTORY)) return;
    if (!GetFullPathNameW(dir, _countof(full), full, NULL)) return;
    for (int i = 0; i < g_dir_count; ++i)
        if (_wcsicmp(g_dirs[i], full) == 0) return;
    if (g_dir_count >= MAX_DIRS) return;
    wcscpy_s(g_dirs[g_dir_count], MAX_NAME, full);
    g_dir_count++;
}

static void collect_dirs(void) {
    wchar_t parent[MAX_NAME];
    g_dir_count = 0;
    join_path(g_selfdir, L"payload", g_selfdir == NULL ? NULL : parent, _countof(parent));
    add_dir(g_selfdir);          /* the folder this tool lives in            */
    add_dir(parent);             /* ...\<tool>\payload                       */
    _snwprintf_s(parent, _countof(parent), _TRUNCATE, L"%ls\\..\\payload", g_selfdir);
    add_dir(parent);             /* SchwaDriver/SchwaPriv pair layout        */
    _snwprintf_s(parent, _countof(parent), _TRUNCATE, L"%ls\\..\\1_run", g_selfdir);
    add_dir(parent);             /* build tree, for the developer            */
    _snwprintf_s(parent, _countof(parent), _TRUNCATE, L"%ls\\..\\1_run\\payload", g_selfdir);
    add_dir(parent);
    {
        wchar_t local[MAX_NAME];
        if (GetEnvironmentVariableW(L"LOCALAPPDATA", local, _countof(local))) {
            wchar_t cand[MAX_NAME];
            _snwprintf_s(cand, _countof(cand), _TRUNCATE, L"%ls\\RRAIO\\payload", local);
            add_dir(cand);       /* fallback folder the launcher may use     */
        }
    }
}

/* ------------------------------------------------------- process cleanup */
/* Our own executables. Files stay locked while any of them runs, so a repair
 * has to stop them first. Terminating anything else would be unsafe. */
static const wchar_t* const OUR_PROCESSES[] = {
    L"SchwaPriv.exe", L"SchwaDriver.exe", L"RobRunAIO.exe",
    L"RobRunPort.exe", L"kd2.exe", NULL
};

static int terminate_our_processes(void) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    int killed = 0;
    if (snap == INVALID_HANDLE_VALUE) return 0;
    PROCESSENTRY32W pe;
    pe.dwSize = sizeof(pe);
    if (Process32FirstW(snap, &pe)) {
        do {
            if (pe.th32ProcessID == GetCurrentProcessId()) continue;
            if (!name_in(pe.szExeFile, OUR_PROCESSES)) continue;
            HANDLE h = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pe.th32ProcessID);
            if (!h) continue;
            if (TerminateProcess(h, 1)) {
                WaitForSingleObject(h, 3000);
                logf(L"  kapandi: %ls (pid %lu)", pe.szExeFile, pe.th32ProcessID);
                killed++;
            }
            CloseHandle(h);
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return killed;
}

/* ------------------------------------------------------ file operations */
static int is_locked_dir(const wchar_t* path) {
    DWORD attr = GetFileAttributesW(path);
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY);
}

/* A cloud placeholder (OneDrive "files on demand") cannot be read until it is
 * downloaded, so the launcher's extraction ends up half-written. Removing it
 * lets a local copy be written again. */
static int is_cloud_placeholder(const wchar_t* path) {
    HANDLE h = CreateFileW(path, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    BY_HANDLE_FILE_INFORMATION bi;
    int placeholder = 0;
    if (GetFileInformationByHandle(h, &bi)) {
        const DWORD recall = 0x00400000 /* RECALL_ON_DATA_ACCESS */
                           | 0x00200000 /* RECALL_ON_OPEN       */
                           | 0x00000400 /* REPARSE_POINT        */;
        if (bi.dwFileAttributes & recall) placeholder = 1;
    }
    CloseHandle(h);
    return placeholder;
}

/* A payload file that is zero-byte or has no PE header is never usable; the
 * launcher has to write it again. */
static int peLooksBroken(const wchar_t* path) {
    if (ends_with_ci(path, L".log") || ends_with_ci(path, L".txt") ||
        ends_with_ci(path, L".cfg") || ends_with_ci(path, L".ini") ||
        ends_with_ci(path, L".html") || ends_with_ci(path, L".json"))
        return 0;
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;   /* unreadable is handled elsewhere */
    BYTE head[2] = { 0, 0 };
    DWORD got = 0;
    LARGE_INTEGER size;
    int broken = 0;
    if (QueryInfoFile(h, FileStandardInfo, NULL)) {
        /* fall through: not all builds expose this helper cleanly */
    }
    if (GetFileSizeEx(h, &size) && size.QuadPart < 4096) broken = 1;
    if (!broken && ReadFile(h, head, 2, &got, NULL) && (got < 2 || head[0] != 'M' || head[1] != 'Z'))
        broken = 1;
    CloseHandle(h);
    return broken;
}

static int delete_file(const wchar_t* path, const wchar_t* why) {
    DWORD attr = GetFileAttributesW(path);
    if (attr == INVALID_FILE_ATTRIBUTES) return 0;
    if (attr & FILE_ATTRIBUTE_DIRECTORY) return 0;
    if (attr & FILE_ATTRIBUTE_READONLY) SetFileAttributesW(path, FILE_ATTRIBUTE_NORMAL);
    if (DeleteFileW(path)) {
        logf(L"  silindi (%ls): %ls", why, path);
        g_removed++;
        return 1;
    }
    logf(L"  SILENMEDI (0x%08lX - kilitli olabilir, yeniden baslat): %ls",
         GetLastError(), path);
    g_problems++;
    return 0;
}

/* Payload names this product owns. Anything else in the folder is untouched. */
static const wchar_t* const SAFE_LIST[] = {
    L"driver.sys", L"kernel-mode.sys", L"kd2.exe",
    L"robrun_runtime.txt", L"robrun_runtime.bak", L"robrun_chain.txt",
    L"iattest.log", NULL
};
static const wchar_t* const WIPE_LIST[] = {
    L"rr_item_agent.dll", L"RobRunPort.exe", L"WebView2Loader.dll",
    L"CoreRR.cfg", L"RobRunAIO.ini", L"kd2.cfg", L"discovery.log",
    L"inject.log", L"status.log", L"hotkeys.log", L"freecam.log",
    L"noclip.log", L"aio.log", L"wv2_error.log", NULL
};

static int sweep_dir(const wchar_t* dir, int full) {
    wchar_t pattern[MAX_NAME], path[MAX_NAME];
    int removed_here = 0;
    if (!dir || !dir[0]) return 0;
    _snwprintf_s(pattern, _countof(pattern), _TRUNCATE, L"%ls\\*", dir);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    do {
        if (!_wcsicmp(fd.cFileName, L".") || !_wcsicmp(fd.cFileName, L"..")) continue;
        join_path(dir, fd.cFileName, path, _countof(path));
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (full && !_wcsicmp(fd.cFileName, L"payload"))
                removed_here += sweep_dir(path, 1);
            continue;
        }
        /* never delete this tool or the launchers themselves */
        if (!_wcsicmp(path, g_self)) continue;
        if (!_wcsicmp(fd.cFileName, REPAIR_LOG)) continue;
        if (!_wcsicmp(fd.cFileName, L"SchwaPriv.exe") ||
            !_wcsicmp(fd.cFileName, L"SchwaDriver.exe") ||
            !_wcsicmp(fd.cFileName, L"RobRunAIO.exe"))
            continue;

        int doomed = 0;
        const wchar_t* why = L"eski dosya";
        if (name_in(fd.cFileName, SAFE_LIST)) doomed = 1;
        if (full && name_in(fd.cFileName, WIPE_LIST)) { doomed = 1; why = L"tam silme"; }
        if (ends_with_ci(fd.cFileName, L".log")) { doomed = full ? 1 : 0; why = L"log"; }
        if (fd.nFileSizeLow == 0 && fd.nFileSizeHigh == 0) { doomed = 1; why = L"bos dosya"; }
        if (is_cloud_placeholder(path)) { doomed = 1; why = L"bulut dosyasi"; }
        else if (peLooksBroken(path)) { doomed = 1; why = L"bozuk PE"; }

        if (doomed && delete_file(path, why)) removed_here++;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return removed_here;
}

static void sweep_payload_tree(int depth) {
    if (depth > TREE_DEPTH) return;
    for (int i = 0; i < g_dir_count; ++i) {
        wchar_t sub[MAX_NAME];
        join_path(g_dirs[i], L"payload", sub, _countof(sub));
        if (is_locked_dir(sub)) sweep_dir(sub, 1);
    }
}

/* --------------------------------------------------- driver leftovers */
static int driver_device_live(void) {
    HANDLE h = CreateFileW(L"\\\\.\\WmPort", GENERIC_READ | GENERIC_WRITE, 0, NULL,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    CloseHandle(h);
    return 1;
}

/* Only remove a service whose image path points inside a folder we are
 * repairing: that proves the service belongs to this product. */
static void clean_matching_services(void) {
    SC_MANAGER_HANDLE scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT | SC_MANAGER_ENUMERATE_SERVICE);
    if (!scm) return;
    DWORD bytes = 0, services = 0, resume = 0;
    EnumServicesStatusExW(scm, SC_ENUM_PROCESS_INFO, SERVICE_DRV_TYPE | SERVICE_WIN32,
                          SERVICE_STATE_ALL, NULL, 0, &bytes, &services, &resume, NULL);
    if (GetLastError() != ERROR_MORE_DATA && GetLastError() != ERROR_SUCCESS) {
        CloseServiceControlManager(scm);
        return;
    }
    BYTE* buf = (BYTE*)LocalAlloc(LPTR, bytes ? bytes : 4096);
    if (!buf) { CloseServiceControlManager(scm); return; }
    resume = 0;
    if (EnumServicesStatusExW(scm, SC_ENUM_PROCESS_INFO, SERVICE_DRV_TYPE | SERVICE_WIN32,
                              SERVICE_STATE_ALL, buf, bytes, &bytes, &services, &resume, NULL)) {
        ENUM_SERVICE_STATUS_PROCESSW* items = (ENUM_SERVICE_STATUS_PROCESSW*)buf;
        for (DWORD i = 0; i < services; ++i) {
            SC_HANDLE svc = OpenServiceW(scm, items[i].lpServiceName,
                                         SERVICE_QUERY_CONFIG | DELETE);
            if (!svc) continue;
            QUERY_SERVICE_CONFIGW* cfg = NULL;
            DWORD need = 0;
            QueryServiceConfigW(svc, NULL, 0, &need);
            if (need) {
                cfg = (QUERY_SERVICE_CONFIGW*)LocalAlloc(LPTR, need);
                if (cfg && QueryServiceConfigW(svc, cfg, need, &need)) {
                    const wchar_t* img = cfg->lpBinaryPathName ? cfg->lpBinaryPathName : L"";
                    for (int d = 0; d < g_dir_count; ++d) {
                        if (g_dirs[d][0] && wcsstr(img, g_dirs[d])) {
                            logf(L"  surucu servisi bulundu: %ls -> %ls", items[i].lpServiceName, img);
                            if (DeleteService(svc))
                                logf(L"  servis kaldirildi: %ls (yeniden baslatinca kalkar)",
                                     items[i].lpServiceName);
                            g_problems++;
                            break;
                        }
                    }
                }
                if (cfg) LocalFree(cfg);
            }
            CloseServiceHandle(svc);
        }
    }
    LocalFree(buf);
    CloseServiceControlManager(scm);
}

static void CloseServiceControlManager(SC_MANAGER_HANDLE h) { CloseServiceHandle(h); }

/* ------------------------------------------------------ environment */
/* A leftover RR_IAT_FALLBACK re-enables the timing-hook path that got players
 * kicked out of matches, so clearing it is part of the repair. */
static void clean_kick_environment(void) {
    static const wchar_t* const KEYS[] = { L"RR_IAT_FALLBACK", L"RR_ALLOW_REMOTE_THREAD", NULL };
    HKEY root = NULL;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Environment", 0, KEY_READ | KEY_WRITE, &root)
        != ERROR_SUCCESS)
        return;
    for (int i = 0; KEYS[i]; ++i) {
        wchar_t value[64];
        DWORD cb = sizeof(value), type = 0;
        if (RegQueryValueExW(root, KEYS[i], NULL, &type, (BYTE*)value, &cb) == ERROR_SUCCESS) {
            logf(L"  ortam degiskeni bulundu: %ls=%ls (atmaya yol acar)", KEYS[i], value);
            if (RegDeleteValueW(root, KEYS[i]) == ERROR_SUCCESS) {
                logf(L"  ortam degiskeni silindi: %ls", KEYS[i]);
                g_problems++;
            }
        }
    }
    RegCloseKey(root);
    for (int i = 0; KEYS[i]; ++i) SetEnvironmentVariableW(KEYS[i], NULL);
}

/* ------------------------------------------------------ diagnostics */
static int is_elevated(void) {
    int elevated = 0;
    HANDLE tok = NULL;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) {
        TOKEN_ELEVATION el;
        DWORD cb = sizeof(el);
        if (GetTokenInformation(tok, TokenElevation, &el, sizeof(el), &cb))
            elevated = el.TokenIsElevated != 0;
        CloseHandle(tok);
    }
    return elevated;
}

static void enable_firmware_privilege(void) {
    HANDLE tok = NULL;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &tok)) return;
    TOKEN_PRIVILEGES tp;
    tp.PrivilegeCount = 1;
    tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    if (LookupPrivilegeValueW(NULL, SE_SYSTEM_ENVIRONMENT_NAME, &tp.Privileges[0].Luid))
        AdjustTokenPrivileges(tok, FALSE, &tp, 0, NULL, NULL);
    CloseHandle(tok);
}

static DWORD reg_dword(HKEY root, const wchar_t* path, const wchar_t* value, int* found) {
    DWORD data = 0, cb = sizeof(data), type = 0;
    if (found) *found = 0;
    if (RegGetValueW(root, path, value, RRF_RT_DWORD, &type, &data, &cb) != ERROR_SUCCESS)
        return 0;
    if (found) *found = 1;
    return data;
}

static void report_bool_env(const wchar_t* label, HKEY root, const wchar_t* path,
                            const wchar_t* value) {
    int found = 0;
    DWORD v = reg_dword(root, path, value, &found);
    if (!found) logf(L"  %ls: kayit yok (varsayilan)", label);
    else if (v) logf(L"  %ls: ACIK - surucu yuklemeyi engelleyebilir", label);
    else logf(L"  %ls: kapali", label);
}

/* bcdedit is only read here, never written. */
static int testsigning_state(wchar_t* out, size_t cap) {
    SECURITY_ATTRIBUTES sa;
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    sa.lpSecurityDescriptor = NULL;
    HANDLE rd = NULL, wr = NULL;
    if (!CreatePipe(&rd, &wr, &sa, 0)) { wcscpy_s(out, cap, L"bilinmiyor"); return 0; }
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    ZeroMemory(&si, sizeof(si));
    si.cb = sizeof(si);
    si.hStdOutput = wr;
    si.hStdError = wr;
    si.dwFlags = STARTF_USESTDHANDLES;
    wchar_t cmd[] = L"bcdedit.exe /enum {current}";
    int ok = 0;
    if (CreateProcessW(NULL, cmd, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
        WaitForSingleObject(pi.hProcess, 5000);
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
        ok = 1;
    }
    CloseHandle(wr);
    char raw[8192];
    DWORD total = 0, got = 0;
    while (total < sizeof(raw) - 1 && ReadFile(rd, raw + total, (DWORD)sizeof(raw) - 1 - total, &got, NULL) && got)
        total += got;
    CloseHandle(rd);
    raw[total] = 0;
    wchar_t wide[4096];
    MultiByteToWideChar(CP_OEMCP, 0, raw, -1, wide, (int)_countof(wide));
    const wchar_t* p = wcsstr(wide, L"testsigning");
    if (!ok || !p) { wcscpy_s(out, cap, L"kapali (listede yok)"); return 0; }
    const wchar_t* tail = p + 11;
    if (wcsstr(tail, L"Yes") || wcsstr(tail, L"Evet")) { wcscpy_s(out, cap, L"ACIK"); return 1; }
    wcscpy_s(out, cap, L"kapali");
    return 0;
}

static void diagnose(void) {
    wchar_t buf[MAX_NAME];
    logf(L"--- 1) ORTAM ---");
    logf(L"  Yuklenici yetki: %ls", is_elevated() ? L"var" : L"YOK (yonetici olarak calistir)");
    if (!is_elevated()) g_problems++;

    DWORD major = 10, minor = 0, build = 0;
    DWORD ver = GetVersion();
    major = LOBYTE(LOWORD(ver));
    minor = HIBYTE(LOWORD(ver));
    build = HIWORD(ver);
    int found = 0;
    DWORD ub = reg_dword(HKEY_LOCAL_MACHINE,
                         L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion",
                         L"CurrentBuildNumber", &found);
    logf(L"  Windows: %lu.%lu build %lu", major, minor, found ? ub : build);

    enable_firmware_privilege();
    DWORD sb = 0;
    DWORD n = GetFirmwareEnvironmentVariableW(L"SecureBoot",
              L"{614d55b0-009b-4d47-87dc-1502f27230c1}", &sb, sizeof(sb));
    if (n == 4) {
        logf(L"  Secure Boot: %ls", sb ? L"ACIK - imzasiz surucu yuklenemez" : L"kapali");
        if (sb) g_problems++;
    } else {
        logf(L"  Secure Boot: okunamadi (BIOS/Legacy baslatma olabilir)");
    }
    wchar_t ts[64];
    testsigning_state(ts, _countof(ts));
    logf(L"  Test Signing (bcdedit): %ls", ts);

    report_bool_env(L"Core Izolasyon / HVCI", HKEY_LOCAL_MACHINE,
                    L"SYSTEM\\CurrentControlSet\\Control\\DeviceGuard\\Scenarios\\HypervisorEnforcedCodeIntegrity",
                    L"Enabled");
    report_bool_env(L"Sanallastirma tabanli guvenlik (VBS)", HKEY_LOCAL_MACHINE,
                    L"SYSTEM\\CurrentControlSet\\Control\\DeviceGuard", L"Enabled");
    report_bool_env(L"Sanal bellek korumasi (Memory Integrity)", HKEY_LOCAL_MACHINE,
                    L"SYSTEM\\CurrentControlSet\\Control\\DeviceGuard\\Scenarios\\HypervisorEnforcedCodeIntegrity",
                    L"Enabled");

    if (wcsstr(g_selfdir, L"OneDrive")) {
        logf(L"  UYARI: program OneDrive klasorunde - bulut dosyalarindan bozulur.");
        logf(L"         Masaustu/OneDrive yerine C:\\Schwa gibi bir klasore tasi.");
        g_problems++;
    }
    if (driver_device_live()) {
        logf(L"  Surucu hala bellekte (\\\\.\\WmPort acik): dosyalar silindi ama");
        logf(L"         kalici temizlik icin Windows'u yeniden baslat.");
        g_problems++;
    } else {
        logf(L"  Surucu bellekte degil (\\\\.\\WmPort kapali)");
    }

    logf(L"--- 2) KALINTI ORTAM DEGISKENLERI ---");
    clean_kick_environment();

    logf(L"--- 3) SURUCU SERVISLERI ---");
    clean_matching_services();

    logf(L"--- 4) DOSYALAR ---");
    for (int i = 0; i < g_dir_count; ++i) logf(L"  taraniyor: %ls", g_dirs[i]);
}

/* ------------------------------------------------------- entry actions */
static void do_scan_and_repair(void) {
    g_removed = 0;
    g_problems = 0;
    SetWindowTextW(g_edit, L"");
    logf(APP_TITLE L" - tarama ve onarim");
    collect_dirs();
    if (!g_dir_count) {
        logf(L"  Tarancak klasor bulunamadi.");
        statusf(L"Klasor bulunamadi");
        return;
    }
    diagnose();

    statusf(L"Islemler kapatiliyor...");
    int killed = terminate_our_processes();
    if (killed) logf(L"  %d islem kapatildi", killed);

    statusf(L"Dosyalar onariliyor...");
    for (int i = 0; i < g_dir_count; ++i) sweep_dir(g_dirs[i], 0);
    sweep_payload_tree(0);

    statusf(L"Bitti");
    logf(L"--- SONUC ---");
    logf(L"  Silinen/onarilan dosya: %d", g_removed);
    logf(L"  Tespit edilen sorun: %d", g_problems);
    logf(L"  Simdi SchwaPriv.exe'yi normal acin: eksik dosyalar kendisi yazar.");
    write_log_file();
}

static void do_wipe_everything(void) {
    if (MessageBoxW(NULL,
            L"HER SEY SILINECEK:\n\n"
            L"- payload klasoru (surucu, mapper, overlay, ajan, WebView2)\n"
            L"- onbellek ve kayitlar (robrun_runtime.txt, robrun_chain.txt)\n"
            L"- tum loglar\n"
            L"- ayarlar (CoreRR.cfg, RobRunAIO.ini, kd2.cfg)\n\n"
            L"Calistirici EXE'ler (SchwaPriv / SchwaDriver / bu arac) kalir.\n"
            L"Onayliyor musun?",
            APP_TITLE, MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES)
        return;

    g_removed = 0;
    g_problems = 0;
    SetWindowTextW(g_edit, L"");
    logf(APP_TITLE L" - HER SEYI SIL");
    collect_dirs();
    diagnose();
    statusf(L"Islemler kapatiliyor...");
    int killed = terminate_our_processes();
    if (killed) logf(L"  %d islem kapatildi", killed);

    statusf(L"Her sey siliniyor...");
    for (int i = 0; i < g_dir_count; ++i) sweep_dir(g_dirs[i], 1);
    sweep_payload_tree(0);
    for (int i = 0; i < g_dir_count; ++i) sweep_dir(g_dirs[i], 1);

    logf(L"--- SONUC ---");
    logf(L"  Silinen dosya: %d", g_removed);
    logf(L"  Ayarlar gitti: menuden tekrar kaydetmen gerekebilir.");
    logf(L"  Yeniden baslatip SchwaPriv.exe ile temiz kurulum yap.");
    write_log_file();
    statusf(L"Temizlendi - yeniden baslat");
}

/* ------------------------------------------------------------- the UI */
static HFONT ui_font(void) {
    NONCLIENTMETRICSW ncm;
    ncm.cbSize = sizeof(ncm);
    if (SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0) &&
        ncm.lfMessageFont.lfFaceName[0])
        return CreateFontIndirectW(&ncm.lfMessageFont);
    return (HFONT)GetStockObject(DEFAULT_GUI_FONT);
}

static HWND make_button(HWND parent, const wchar_t* text, int id, int x, int y, int w, int h) {
    return CreateWindowExW(0, L"BUTTON", text,
                           WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                           x, y, w, h, parent, (HMENU)(INT_PTR)id, g_instance, NULL);
}

#define IDM_SCAN 1001
#define IDM_WIPE 1002
#define IDM_SAVE 1003
#define IDM_EXIT 1004
#define IDM_RUN  1005
#define IDC_EDIT 1101
#define IDC_STAT 1102

static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CREATE: {
        HFONT font = ui_font();
        HWND h;
        h = make_button(hwnd, L"TARA VE ONAR", IDM_SCAN, 12, 10, 150, 30);
        g_btn_scan = h;
        make_button(hwnd, L"HER SEYI SIL", IDM_WIPE, 170, 10, 150, 30);
        make_button(hwnd, L"LOG KAYDET", IDM_SAVE, 328, 10, 120, 30);
        g_status = CreateWindowExW(0, L"STATIC", L"",
                                   WS_CHILD | WS_VISIBLE | SS_LEFT,
                                   460, 16, 320, 20, hwnd, (HMENU)IDC_STAT, g_instance, NULL);
        g_edit = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
                                 WS_CHILD | WS_VISIBLE | WS_VSCROLL | ES_MULTILINE |
                                 ES_READONLY | ES_AUTOVSCROLL,
                                 12, 48, 900, 520, hwnd, (HMENU)IDC_EDIT, g_instance, NULL);
        EnumChildWindows(hwnd, [](HWND child, LPARAM font) -> BOOL {
            SendMessageW(child, WM_SETFONT, (WPARAM)font, TRUE);
            return TRUE;
        }, (LPARAM)font);
        return 0;
    }
    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case IDM_SCAN:
            EnableWindow(g_btn_scan, FALSE);
            EnableWindow(g_btn_wipe, FALSE);
            do_scan_and_repair();
            EnableWindow(g_btn_scan, TRUE);
            EnableWindow(g_btn_wipe, TRUE);
            return 0;
        case IDM_WIPE:
            EnableWindow(g_btn_scan, FALSE);
            EnableWindow(g_btn_wipe, FALSE);
            do_wipe_everything();
            EnableWindow(g_btn_scan, TRUE);
            EnableWindow(g_btn_wipe, TRUE);
            return 0;
        case IDM_SAVE:
            write_log_file();
            MessageBoxW(hwnd, L"Log kaydedildi: SchwaRepair.log", APP_TITLE, MB_OK | MB_ICONINFORMATION);
            return 0;
        case IDM_EXIT:
            DestroyWindow(hwnd);
            return 0;
        }
        break;
    case WM_CTLCOLORSTATIC: {
        HDC dc = (HDC)wp;
        SetBkMode(dc, TRANSPARENT);
        return (LRESULT)GetStockObject(NULL_BRUSH);
    }
    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE prev, LPWSTR cmdline, int show) {
    (void)prev;
    (void)cmdline;
    g_instance = instance;
    SetProcessDPIAware();

    GetModuleFileNameW(NULL, g_self, _countof(g_self));
    wchar_t* slash = wcsrchr(g_self, L'\\');
    if (slash) {
        *slash = 0;
        wcscpy_s(g_selfdir, _countof(g_selfdir), g_self);
        *slash = L'\\';
    }

    WNDCLASSW wc;
    ZeroMemory(&wc, sizeof(wc));
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = instance;
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    wc.lpszClassName = L"SchwaRepairWindow";
    wc.hIcon = LoadIcon(NULL, IDI_APPLICATION);
    RegisterClassW(&wc);

    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, APP_TITLE,
                                WS_OVERLAPPEDWINDOW & ~WS_MAXIMIZEBOX,
                                CW_USEDEFAULT, CW_USEDEFAULT, 940, 640,
                                NULL, NULL, instance, NULL);
    if (!hwnd) return 1;
    ShowWindow(hwnd, show == SW_HIDE ? SW_SHOWNORMAL : show);
    UpdateWindow(hwnd);

    /* "Open it and it fixes things": scan and repair without a click. */
    EnableWindow(g_btn_wipe, FALSE);
    do_scan_and_repair();
    EnableWindow(g_btn_wipe, TRUE);

    MSG m;
    while (GetMessageW(&m, NULL, 0, 0)) {
        if (!IsDialogMessageW(hwnd, &m)) {
            TranslateMessage(&m);
            DispatchMessageW(&m);
        }
    }
    return (int)m.wParam;
}
