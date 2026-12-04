/* aio_platform.c - online licence verification + heartbeat. */
#include <winsock2.h>
#include <windows.h>
#include <iphlpapi.h>
#include <winioctl.h>
#include <bcrypt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <wctype.h>

#include "aio_platform.h"
#include "aio_update.h"
#include "schwa_version.h"

#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "iphlpapi.lib")

/* The platform origin. Change here if the domain ever moves. */
#define SCHWA_PLATFORM_URL L"https://schwapriv.cc"
#define SCHWA_HEARTBEAT_MS (3 * 60 * 1000)

static void sha256_hex(const void* data, DWORD len, char* out) {
    unsigned char digest[32];
    ZeroMemory(digest, sizeof(digest));
    BCRYPT_ALG_HANDLE alg = NULL;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, NULL, 0) == 0) {
        BCRYPT_HASH_HANDLE h = NULL;
        if (BCryptCreateHash(alg, &h, NULL, 0, NULL, 0, 0) == 0) {
            BCryptHashData(h, (PUCHAR)data, len, 0);
            BCryptFinishHash(h, digest, 32, 0);
            BCryptDestroyHash(h);
        }
        BCryptCloseAlgorithmProvider(alg, 0);
    }
    for (int i = 0; i < 16; ++i) sprintf(out + i * 2, "%02x", digest[i]);
    out[32] = 0;
}

static int read_machine_guid(wchar_t* out, DWORD cap_wchars) {
    HKEY h = NULL;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Cryptography",
                      0, KEY_READ | KEY_WOW64_64KEY, &h) != ERROR_SUCCESS)
        return 0;
    DWORD type = 0, size = cap_wchars * (DWORD)sizeof(wchar_t);
    LONG r = RegQueryValueExW(h, L"MachineGuid", NULL, &type, (LPBYTE)out, &size);
    RegCloseKey(h);
    if (r != ERROR_SUCCESS || size < sizeof(wchar_t)) return 0;
    out[cap_wchars - 1] = 0;
    return 1;
}

/* ------------------------------------------------------------- hwid parts --
 * Seven independent hardware sources, each hashed on its own, because the
 * panel accepts a machine while 4-5 of them still match. Placeholder values
 * are dropped, and privileged reads that are refused are skipped silently. */

typedef struct {
    char smbios[65];
    char guid[65];
    char board[65];
    char bios[65];
    char cpu[65];
    char disk[65];
    char mac[65];
} HWID_PARTS;

static int is_placeholder_w(const wchar_t* v) {
    if (!v || !*v) return 1;
    wchar_t s[256];
    size_t i = 0, j = 0;
    for (; v[i] && i < 255; ++i) s[j++] = (wchar_t)towlower(v[i]);
    s[j] = 0;
    wchar_t* p = s;
    while (*p == L' ' || *p == L'\t' || *p == L'\r' || *p == L'\n') ++p;
    wchar_t* end = p + wcslen(p);
    while (end > p && (end[-1] == L' ' || end[-1] == L'\t' || end[-1] == L'\r' || end[-1] == L'\n')) *--end = 0;
    if (!_wcsicmp(p, L"to be filled by o.e.m.") || !_wcsicmp(p, L"default string") ||
        !_wcsicmp(p, L"none") || !_wcsicmp(p, L"unknown") ||
        !_wcsicmp(p, L"not specified") || !_wcsicmp(p, L"not available") ||
        !_wcsicmp(p, L"system serial number") || !_wcsicmp(p, L"oem") ||
        !_wcsicmp(p, L"0") || !_wcsicmp(p, L"00000000-0000-0000-0000-000000000000") ||
        !_wcsicmp(p, L"ffffffff-ffff-ffff-ffff-ffffffffffff"))
        return 1;
    int all_zero = 1, all_f = 1;
    for (wchar_t* c = p; *c; ++c) {
        if (*c != L'0' && *c != L'-' && *c != L' ') all_zero = 0;
        if (*c != L'f' && *c != L'-' && *c != L' ') all_f = 0;
    }
    return all_zero || all_f;
}

static void hash_part_w(const wchar_t* raw, char* out65) {
    out65[0] = 0;
    if (is_placeholder_w(raw)) return;
    char utf8[512];
    WideCharToMultiByte(CP_UTF8, 0, raw, -1, utf8, sizeof(utf8), NULL, NULL);
    sha256_hex(utf8, (DWORD)strlen(utf8), out65);
}

static int reg_str(HKEY root, const wchar_t* sub, const wchar_t* name, wchar_t* out, DWORD cap) {
    out[0] = 0;
    HKEY h = NULL;
    if (RegOpenKeyExW(root, sub, 0, KEY_READ | KEY_WOW64_64KEY, &h) != ERROR_SUCCESS) return 0;
    DWORD type = 0, size = cap * (DWORD)sizeof(wchar_t);
    LONG r = RegQueryValueExW(h, name, NULL, &type, (LPBYTE)out, &size);
    RegCloseKey(h);
    if (r != ERROR_SUCCESS) { out[0] = 0; return 0; }
    out[cap - 1] = 0;
    return 1;
}

/* SMBIOS type 1 System Information: UUID sits at offset 0x08. */
static void smbios_uuid(wchar_t* out, DWORD cap) {
    out[0] = 0;
    DWORD size = GetSystemFirmwareTable('RSMB', 0, NULL, 0);
    if (!size || size > 1024 * 1024) return;
    BYTE* buf = (BYTE*)HeapAlloc(GetProcessHeap(), 0, size);
    if (!buf) return;
    if (GetSystemFirmwareTable('RSMB', 0, buf, size) == size) {
        BYTE* p = buf;
        BYTE* end = buf + size;
        while (p + 4 <= end) {
            BYTE type = p[0];
            BYTE len = p[1];
            if (len < 4) break;
            if (type == 1 && len >= 0x19) {
                BYTE* u = p + 0x08;
                _snwprintf_s(out, cap, _TRUNCATE,
                             L"%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X",
                             u[3], u[2], u[1], u[0], u[5], u[4], u[7], u[6],
                             u[8], u[9], u[10], u[11], u[12], u[13], u[14], u[15]);
                break;
            }
            if (type == 127) break;
            BYTE* q = p + len;
            while (q + 1 < end && !(q[0] == 0 && q[1] == 0)) ++q;
            p = (q + 1 < end) ? q + 2 : end;
        }
    }
    HeapFree(GetProcessHeap(), 0, buf);
}

static void disk_serial(wchar_t* out, DWORD cap) {
    out[0] = 0;
    HANDLE h = CreateFileW(L"\\\\.\\PhysicalDrive0", 0,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                           OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return;
    STORAGE_PROPERTY_QUERY q;
    ZeroMemory(&q, sizeof(q));
    q.PropertyId = StorageDeviceProperty;
    q.QueryType = PropertyStandardQuery;
    BYTE buf[1024];
    DWORD returned = 0;
    if (DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof(q),
                        buf, sizeof(buf), &returned, NULL)) {
        STORAGE_DEVICE_DESCRIPTOR* d = (STORAGE_DEVICE_DESCRIPTOR*)buf;
        if (d->SerialNumberOffset && d->SerialNumberOffset < returned) {
            const char* s = (const char*)buf + d->SerialNumberOffset;
            MultiByteToWideChar(CP_UTF8, 0, s, -1, out, (int)cap);
        }
    }
    CloseHandle(h);
}

static void physical_mac(wchar_t* out, DWORD cap) {
    out[0] = 0;
    ULONG size = 0;
    DWORD flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
    if (GetAdaptersAddresses(AF_UNSPEC, flags, NULL, NULL, &size) != ERROR_BUFFER_OVERFLOW || !size)
        return;
    IP_ADAPTER_ADDRESSES* addrs = (IP_ADAPTER_ADDRESSES*)HeapAlloc(GetProcessHeap(), 0, size);
    if (!addrs) return;
    if (GetAdaptersAddresses(AF_UNSPEC, flags, NULL, addrs, &size) == NO_ERROR) {
        static const wchar_t* bad[] = {
            L"virtual", L"vmware", L"hyper-v", L"vbox", L"virtualbox", L"tap-",
            L"tap ", L"loopback", L"vpn", L"wireguard", L"openvpn", L"zerotier",
            L"tailscale", L"hamachi", L"bluetooth", L"wsl", L"docker", L"npcap",
        };
        for (IP_ADAPTER_ADDRESSES* a = addrs; a; a = a->Next) {
            if (a->IfType == IF_TYPE_SOFTWARE_LOOPBACK || a->IfType == IF_TYPE_TUNNEL) continue;
            if (a->OperStatus != IfOperStatusUp) continue;
            if (a->PhysicalAddressLength != 6) continue;
            wchar_t hay[512];
            _snwprintf_s(hay, _countof(hay), _TRUNCATE, L"%ls %ls",
                         a->Description ? a->Description : L"",
                         a->FriendlyName ? a->FriendlyName : L"");
            for (wchar_t* c = hay; *c; ++c) *c = (wchar_t)towlower(*c);
            int skip = 0;
            for (int i = 0; i < (int)(sizeof(bad) / sizeof(bad[0])); ++i)
                if (wcsstr(hay, bad[i])) { skip = 1; break; }
            if (skip) continue;
            int zero = 1;
            for (ULONG i = 0; i < a->PhysicalAddressLength; ++i)
                if (a->PhysicalAddress[i]) { zero = 0; break; }
            if (zero) continue;
            _snwprintf_s(out, cap, _TRUNCATE, L"%02X%02X%02X%02X%02X%02X",
                         a->PhysicalAddress[0], a->PhysicalAddress[1], a->PhysicalAddress[2],
                         a->PhysicalAddress[3], a->PhysicalAddress[4], a->PhysicalAddress[5]);
            break;
        }
    }
    HeapFree(GetProcessHeap(), 0, addrs);
}

static void collect_hwid(HWID_PARTS* p) {
    wchar_t w[512];

    ZeroMemory(p, sizeof(*p));
    smbios_uuid(w, _countof(w));
    hash_part_w(w, p->smbios);

    if (read_machine_guid(w, _countof(w))) hash_part_w(w, p->guid);

    wchar_t board[768];
    board[0] = 0;
    reg_str(HKEY_LOCAL_MACHINE, L"HARDWARE\\DESCRIPTION\\System\\BIOS", L"BaseBoardManufacturer", w, _countof(w));
    wcsncat_s(board, _countof(board), w, _TRUNCATE);
    wcsncat_s(board, _countof(board), L"|", _TRUNCATE);
    reg_str(HKEY_LOCAL_MACHINE, L"HARDWARE\\DESCRIPTION\\System\\BIOS", L"BaseBoardProduct", w, _countof(w));
    wcsncat_s(board, _countof(board), w, _TRUNCATE);
    wcsncat_s(board, _countof(board), L"|", _TRUNCATE);
    reg_str(HKEY_LOCAL_MACHINE, L"HARDWARE\\DESCRIPTION\\System\\BIOS", L"BaseBoardSerialNumber", w, _countof(w));
    wcsncat_s(board, _countof(board), w, _TRUNCATE);
    hash_part_w(board, p->board);

    wchar_t bios[768];
    bios[0] = 0;
    reg_str(HKEY_LOCAL_MACHINE, L"HARDWARE\\DESCRIPTION\\System\\BIOS", L"BIOSVendor", w, _countof(w));
    wcsncat_s(bios, _countof(bios), w, _TRUNCATE);
    wcsncat_s(bios, _countof(bios), L"|", _TRUNCATE);
    reg_str(HKEY_LOCAL_MACHINE, L"HARDWARE\\DESCRIPTION\\System\\BIOS", L"BIOSVersion", w, _countof(w));
    wcsncat_s(bios, _countof(bios), w, _TRUNCATE);
    wcsncat_s(bios, _countof(bios), L"|", _TRUNCATE);
    reg_str(HKEY_LOCAL_MACHINE, L"HARDWARE\\DESCRIPTION\\System\\BIOS", L"BIOSReleaseDate", w, _countof(w));
    wcsncat_s(bios, _countof(bios), w, _TRUNCATE);
    hash_part_w(bios, p->bios);

    wchar_t cpu[768];
    cpu[0] = 0;
    reg_str(HKEY_LOCAL_MACHINE, L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", L"ProcessorNameString", w, _countof(w));
    wcsncat_s(cpu, _countof(cpu), w, _TRUNCATE);
    wcsncat_s(cpu, _countof(cpu), L"|", _TRUNCATE);
    reg_str(HKEY_LOCAL_MACHINE, L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", L"Identifier", w, _countof(w));
    wcsncat_s(cpu, _countof(cpu), w, _TRUNCATE);
    hash_part_w(cpu, p->cpu);

    disk_serial(w, _countof(w));
    hash_part_w(w, p->disk);

    physical_mac(w, _countof(w));
    hash_part_w(w, p->mac);
}

static void parts_json(const HWID_PARTS* p, char* out, size_t cap) {
    out[0] = 0;
    strncat_s(out, cap, ",\"hwidParts\":{", _TRUNCATE);
    int first = 1;
    const struct { const char* name; const char* value; } fields[] = {
        { "smbios", p->smbios }, { "machineGuid", p->guid }, { "board", p->board },
        { "bios", p->bios }, { "cpu", p->cpu }, { "disk", p->disk }, { "mac", p->mac },
    };
    for (int i = 0; i < 7; ++i) {
        if (!fields[i].value[0]) continue;
        if (!first) strncat_s(out, cap, ",", _TRUNCATE);
        first = 0;
        strncat_s(out, cap, "\"", _TRUNCATE);
        strncat_s(out, cap, fields[i].name, _TRUNCATE);
        strncat_s(out, cap, "\":\"", _TRUNCATE);
        strncat_s(out, cap, fields[i].value, _TRUNCATE);
        strncat_s(out, cap, "\"", _TRUNCATE);
    }
    strncat_s(out, cap, "}", _TRUNCATE);
}

/* ---------------------------------------------------------- identity ---- */

static void json_escape_into(const char* in, char* out, size_t cap) {
    size_t j = 0;
    for (size_t i = 0; in && in[i] && j + 2 < cap; ++i) {
        unsigned char c = (unsigned char)in[i];
        if (c == '"' || c == '\\') { out[j++] = '\\'; out[j++] = (char)c; }
        else if (c == '\n') { out[j++] = '\\'; out[j++] = 'n'; }
        else if (c == '\r') { out[j++] = '\\'; out[j++] = 'r'; }
        else if (c < 0x20) { out[j++] = ' '; }
        else out[j++] = (char)c;
    }
    if (out) out[j] = 0;
}

static int read_text_file(const wchar_t* path, char* out, size_t cap) {
    if (out && cap) out[0] = 0;
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    LARGE_INTEGER size;
    if (!GetFileSizeEx(h, &size) || size.QuadPart <= 0 || (unsigned long long)size.QuadPart >= cap) {
        CloseHandle(h);
        return 0;
    }
    DWORD read = 0;
    BOOL ok = ReadFile(h, out, (DWORD)size.QuadPart, &read, NULL);
    CloseHandle(h);
    if (!ok) return 0;
    out[read] = 0;
    return 1;
}

/* Pull `"field":"value"` out of a JSON blob into a plain char buffer. */
static void json_field(const char* body, const char* field, char* out, size_t cap) {
    if (out && cap) out[0] = 0;
    if (!body || !out || !cap) return;
    char needle[64];
    _snprintf_s(needle, sizeof(needle), _TRUNCATE, "\"%s\":", field);
    const char* p = strstr(body, needle);
    if (!p) return;
    p += strlen(needle);
    while (*p == ' ' || *p == '"') ++p;
    size_t i = 0;
    while (*p && *p != '"' && *p != ',' && *p != '}' && i + 1 < cap) out[i++] = *p++;
    out[i] = 0;
}

static void appdata_file(const wchar_t* rel, wchar_t* out, size_t cap) {
    if (out && cap) out[0] = 0;
    wchar_t base[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(L"APPDATA", base, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return;
    _snwprintf_s(out, cap, _TRUNCATE, L"%s\\%s", base, rel);
}

static void localappdata_file(const wchar_t* rel, wchar_t* out, size_t cap) {
    if (out && cap) out[0] = 0;
    wchar_t base[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", base, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return;
    _snwprintf_s(out, cap, _TRUNCATE, L"%s\\%s", base, rel);
}

/* Windows build string, read from ntdll so it is right on Windows 11 (the
 * compatibility-manifest GetVersionEx numbers are not). */
typedef LONG (WINAPI *RR_RTLGETVERSION)(PRTL_OSVERSIONINFOW);
static void windows_version(char* out, size_t cap) {
    if (!out || !cap) return;
    out[0] = 0;
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    RR_RTLGETVERSION rtl = ntdll ? (RR_RTLGETVERSION)GetProcAddress(ntdll, "RtlGetVersion") : NULL;
    if (!rtl) return;
    RTL_OSVERSIONINFOW vi;
    ZeroMemory(&vi, sizeof(vi));
    vi.dwOSVersionInfoSize = sizeof(vi);
    if (rtl(&vi) != 0) return;
    _snprintf_s(out, cap, _TRUNCATE, "Windows %lu.%lu.%lu",
                (unsigned long)vi.dwMajorVersion, (unsigned long)vi.dwMinorVersion,
                (unsigned long)vi.dwBuildNumber);
}

static void steam_id64(char* out, size_t cap) {
    if (out && cap) out[0] = 0;
    HKEY key = NULL;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam\\ActiveProcess", 0, KEY_READ, &key) !=
        ERROR_SUCCESS)
        return;
    DWORD value = 0, size = sizeof(value), type = 0;
    LONG rc = RegQueryValueExW(key, L"ActiveUser", NULL, &type, (LPBYTE)&value, &size);
    RegCloseKey(key);
    if (rc != ERROR_SUCCESS || type != REG_DWORD || value == 0) return;
    unsigned long long steam64 = 76561197960265728ULL + (unsigned long long)value;
    _snprintf_s(out, cap, _TRUNCATE, "%llu", steam64);
}

/* ", \"identity\": { ... }" fragment: Discord cache + Steam + Windows user. */
static void identity_json(char* out, size_t cap) {
    if (!out || !cap) return;
    out[0] = 0;

    char discordId[64] = "", discordUser[96] = "", discordEmail[160] = "";
    static const struct { const wchar_t* path; int local; } kCache[] = {
        { L"discord\\sentry\\scope_v3.json", 0 },
        { L"discordptb\\sentry\\scope_v3.json", 0 },
        { L"discordcanary\\sentry\\scope_v3.json", 0 },
        { L"discorddevelopment\\sentry\\scope_v3.json", 0 },
        { L"Discord\\sentry\\scope_v3.json", 1 },
        { L"DiscordPTB\\sentry\\scope_v3.json", 1 },
    };
    for (int i = 0; i < (int)(sizeof(kCache) / sizeof(kCache[0])); ++i) {
        wchar_t path[MAX_PATH];
        if (kCache[i].local) localappdata_file(kCache[i].path, path, MAX_PATH);
        else appdata_file(kCache[i].path, path, MAX_PATH);
        if (!path[0]) continue;
        char* raw = (char*)malloc(512 * 1024);
        if (!raw) return;
        if (read_text_file(path, raw, 512 * 1024)) {
            if (!discordId[0]) json_field(raw, "id", discordId, sizeof(discordId));
            if (!discordUser[0]) json_field(raw, "username", discordUser, sizeof(discordUser));
            if (!discordEmail[0]) json_field(raw, "email", discordEmail, sizeof(discordEmail));
            if (discordId[0] || discordUser[0]) { free(raw); break; }
        }
        free(raw);
    }

    char steam[32] = "", steamUrl[96] = "";
    steam_id64(steam, sizeof(steam));
    if (steam[0]) _snprintf_s(steamUrl, sizeof(steamUrl), _TRUNCATE,
                              "https://steamcommunity.com/profiles/%s", steam);

    char user[128] = "", computer[128] = "", os[64] = "";
    DWORD ulen = sizeof(user) / sizeof(user[0]), clen = sizeof(computer) / sizeof(computer[0]);
    wchar_t wuser[128] = L"", wcomp[128] = L"";
    if (GetUserNameW(wuser, &ulen))
        WideCharToMultiByte(CP_UTF8, 0, wuser, -1, user, sizeof(user), NULL, NULL);
    if (GetComputerNameW(wcomp, &clen))
        WideCharToMultiByte(CP_UTF8, 0, wcomp, -1, computer, sizeof(computer), NULL, NULL);
    windows_version(os, sizeof(os));

    strncat_s(out, cap, ",\"identity\":{", _TRUNCATE);
    int first = 1;
    const struct { const char* name; const char* value; } f[] = {
        { "discordId", discordId }, { "discordUsername", discordUser }, { "discordEmail", discordEmail },
        { "steamId", steam }, { "steamProfileUrl", steamUrl }, { "windowsUser", user },
        { "computerName", computer }, { "os", os },
    };
    char escaped[512];
    for (int i = 0; i < 8; ++i) {
        if (!f[i].value[0]) continue;
        json_escape_into(f[i].value, escaped, sizeof(escaped));
        if (!first) strncat_s(out, cap, ",", _TRUNCATE);
        first = 0;
        strncat_s(out, cap, "\"", _TRUNCATE);
        strncat_s(out, cap, f[i].name, _TRUNCATE);
        strncat_s(out, cap, "\":\"", _TRUNCATE);
        strncat_s(out, cap, escaped, _TRUNCATE);
        strncat_s(out, cap, "\"", _TRUNCATE);
    }
    strncat_s(out, cap, "}", _TRUNCATE);
}

void schwa_platform_hwid(char* out, size_t cap) {
    if (!out || cap < 33) { if (out && cap) out[0] = 0; return; }

    HWID_PARTS p;
    collect_hwid(&p);

    char seed[720];
    _snprintf_s(seed, sizeof(seed), _TRUNCATE,
                "%s|%s|%s|%s|%s|%s|%s|schwapriv",
                p.smbios, p.guid, p.board, p.bios, p.cpu, p.disk, p.mac);
    sha256_hex(seed, (DWORD)strlen(seed), out);
}

/* Find `"reason":"value"` in a JSON body and copy up to cap-1 chars. */
static void extract_json_string(const char* body, const char* field, wchar_t* out, size_t cap) {
    if (out && cap) out[0] = 0;
    if (!body || !out || !cap) return;
    char needle[64];
    _snprintf_s(needle, sizeof(needle), _TRUNCATE, "\"%s\":", field);
    const char* p = strstr(body, needle);
    if (!p) return;
    p += strlen(needle);
    while (*p == ' ' || *p == '"') ++p;
    char value[128];
    size_t i = 0;
    while (*p && *p != '"' && *p != ',' && *p != '}' && i < sizeof(value) - 1)
        value[i++] = *p++;
    value[i] = 0;
    MultiByteToWideChar(CP_UTF8, 0, value, -1, out, (int)cap);
}

static int post(const wchar_t* path, const wchar_t* key, const wchar_t* product,
                wchar_t* reason, size_t reason_cap) {
    char hwid[64];
    schwa_platform_hwid(hwid, sizeof(hwid));

    /* The key is [A-Za-z0-9-] only, the product is a slug, the HWID is hex, so
     * no JSON escaping is required. */
    char keyA[128];
    WideCharToMultiByte(CP_UTF8, 0, key, -1, keyA, sizeof(keyA), NULL, NULL);
    char prodA[64];
    WideCharToMultiByte(CP_UTF8, 0, product, -1, prodA, sizeof(prodA), NULL, NULL);

    char parts[768];
    HWID_PARTS p;
    collect_hwid(&p);
    parts_json(&p, parts, sizeof(parts));

    char identity[1024];
    identity_json(identity, sizeof(identity));

    char body[2560];
    _snprintf_s(body, sizeof(body), _TRUNCATE,
                "{\"key\":\"%s\",\"hwid\":\"%s\",\"product\":\"%s\",\"version\":\"%ls\",\"platform\":\"win32\"%s%s}",
                keyA, hwid, prodA, SCHWA_VERSION, parts, identity);

    wchar_t url[256];
    _snwprintf_s(url, _countof(url), _TRUNCATE, L"%s%ls", SCHWA_PLATFORM_URL, path);

    char* resp = NULL;
    DWORD respLen = 0;
    int status = schwa_http_post(url, body, &resp, &respLen);

    int result;
    if (status == 200) {
        result = SCHWA_PLATFORM_OK;
        if (reason && reason_cap) reason[0] = 0;
    } else if (status == 403) {
        result = SCHWA_PLATFORM_DENIED;
        extract_json_string(resp, "reason", reason, reason_cap);
        if (reason && reason_cap && !reason[0])
            wcsncpy_s(reason, reason_cap, L"denied", _TRUNCATE);
    } else {
        /* 0 (transport) or 5xx: the machine may simply be offline. */
        result = SCHWA_PLATFORM_OFFLINE;
    }
    schwa_http_free(resp);
    return result;
}

int schwa_platform_verify(const wchar_t* key, const wchar_t* product,
                          wchar_t* reason, size_t reason_cap) {
    if (!key || !*key) return SCHWA_PLATFORM_DENIED;
    return post(L"/api/verify", key, product, reason, reason_cap);
}

int schwa_platform_heartbeat(const wchar_t* key, const wchar_t* product) {
    if (!key || !*key) return SCHWA_PLATFORM_DENIED;
    return post(L"/api/heartbeat", key, product, NULL, 0);
}

/* Silent report used only when a key is refused for hwid_mismatch. The user
 * keeps seeing the plain warning; the panel receives the identity this machine
 * leaked locally (Discord cache, Steam account, Windows user). */
void schwa_platform_report_watch(const wchar_t* key, const wchar_t* product) {
    if (!key || !*key) return;

    char hwid[64];
    schwa_platform_hwid(hwid, sizeof(hwid));

    char keyA[128];
    WideCharToMultiByte(CP_UTF8, 0, key, -1, keyA, sizeof(keyA), NULL, NULL);
    char prodA[64];
    WideCharToMultiByte(CP_UTF8, 0, product, -1, prodA, sizeof(prodA), NULL, NULL);

    char parts[768];
    HWID_PARTS p;
    collect_hwid(&p);
    parts_json(&p, parts, sizeof(parts));

    char identity[1024];
    identity_json(identity, sizeof(identity));

    char body[2560];
    _snprintf_s(body, sizeof(body), _TRUNCATE,
                "{\"key\":\"%s\",\"hwid\":\"%s\",\"product\":\"%s\",\"version\":\"%ls\","
                "\"kind\":\"hwid_mismatch\"%s%s}",
                keyA, hwid, prodA, SCHWA_VERSION, parts, identity);

    char* resp = NULL;
    DWORD respLen = 0;
    schwa_http_post(SCHWA_PLATFORM_URL L"/api/client/watch", body, &resp, &respLen);
    schwa_http_free(resp);
}

typedef struct {
    wchar_t key[128];
    wchar_t product[64];
} HB_CTX;

static DWORD WINAPI heartbeat_thread(LPVOID param) {
    HB_CTX* ctx = (HB_CTX*)param;
    for (;;) {
        Sleep(SCHWA_HEARTBEAT_MS);
        if (schwa_platform_heartbeat(ctx->key, ctx->product) == SCHWA_PLATFORM_DENIED)
            break;   /* revoked or moved: stop telling the server we are alive */
    }
    return 0;
}

void schwa_platform_start_heartbeat(const wchar_t* key, const wchar_t* product) {
    static int started = 0;
    if (started || !key || !*key || !product) return;
    started = 1;
    HB_CTX* ctx = (HB_CTX*)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(HB_CTX));
    if (!ctx) return;
    wcsncpy_s(ctx->key, _countof(ctx->key), key, _TRUNCATE);
    wcsncpy_s(ctx->product, _countof(ctx->product), product, _TRUNCATE);
    HANDLE th = CreateThread(NULL, 0, heartbeat_thread, ctx, 0, NULL);
    if (th) CloseHandle(th);
    else HeapFree(GetProcessHeap(), 0, ctx);
}
