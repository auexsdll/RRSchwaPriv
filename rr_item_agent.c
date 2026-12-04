/* In-process item bridge for the pinned ROB RUN IL2CPP build. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <wincrypt.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "rr_item_catalog.h"
#include "rr_fast_loot_agent.h"

#define RR_GAME_SHA256 "2DC3326915EB1E62E86DEE32D9FD64F8020623F6220DE747272CD7ADE767B5CF"
#define RR_ADD_ITEM_RVA 0x4A5C700UL
#define RR_FIND_ITEM_RVA 0x4A5C8F0UL
#define RR_ITEM_MESSAGE (WM_APP + 0x39A)

typedef void* (__fastcall *RR_DOMAIN_GET)(void);
typedef void* (__fastcall *RR_THREAD_ATTACH)(void*);
typedef void* (__fastcall *RR_ITEM_GETTER)(const void*);
typedef unsigned char (__fastcall *RR_ADD_ITEM)(void*, void*, int, int, int, int, const void*);
typedef unsigned char (__fastcall *RR_FIND_ITEM)(void*, void*, void**, const void*);

/* IL2CPP reflection used by the optional runtime FPS booster. The setters are
 * static Unity APIs, so they must be invoked on the game's main thread - the
 * same WM_GETMESSAGE hook already used for inventory requests. */
typedef void* (__fastcall *RR_IA_CLASS_METHOD)(void*, const char*, int);
typedef void* (__fastcall *RR_IA_INVOKE)(const void*, void*, void**, void**);
typedef const void** (__fastcall *RR_IA_ASSEMBLIES)(void*, size_t*);
typedef void* (__fastcall *RR_IA_IMAGE)(const void*);
typedef void* (__fastcall *RR_IA_CLASS)(void*, const char*, const char*);

static RR_IA_CLASS_METHOD g_ia_method;
static RR_IA_INVOKE g_ia_invoke;
static RR_IA_ASSEMBLIES g_ia_assemblies;
static RR_IA_IMAGE g_ia_image;
static RR_IA_CLASS g_ia_class;
static HMODULE g_ia_module;
static int g_fps_saved;
static int g_fps_vsync, g_fps_target, g_fps_quality = -1;

static HINSTANCE g_instance;
static HHOOK g_game_hook;
static DWORD g_game_thread;
static HANDLE g_request_done;
static volatile LONG g_request_state;
static HMODULE g_game_module;
static char g_request[128];
static char g_response[128];

static int rr_matches_game(HMODULE module) {
    wchar_t path[MAX_PATH];
    BYTE data[65536], digest[32];
    DWORD read_count, digest_size = sizeof(digest);
    HCRYPTPROV provider = 0;
    HCRYPTHASH hash = 0;
    HANDLE file = INVALID_HANDLE_VALUE;
    char hex[65];
    int ok = 0;
    static const char digits[] = "0123456789ABCDEF";

    if (!GetModuleFileNameW(module, path, MAX_PATH)) return 0;
    file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                       NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return 0;
    if (!CryptAcquireContextW(&provider, NULL, NULL, PROV_RSA_AES, CRYPT_VERIFYCONTEXT) ||
        !CryptCreateHash(provider, CALG_SHA_256, 0, 0, &hash)) goto done;
    for (;;) {
        if (!ReadFile(file, data, sizeof(data), &read_count, NULL)) goto done;
        if (!read_count) break;
        if (!CryptHashData(hash, data, read_count, 0)) goto done;
    }
    if (!CryptGetHashParam(hash, HP_HASHVAL, digest, &digest_size, 0) || digest_size != 32) goto done;
    for (int i = 0; i < 32; ++i) {
        hex[i * 2] = digits[digest[i] >> 4];
        hex[i * 2 + 1] = digits[digest[i] & 15];
    }
    hex[64] = 0;
    ok = strcmp(hex, RR_GAME_SHA256) == 0;
done:
    if (hash) CryptDestroyHash(hash);
    if (provider) CryptReleaseContext(provider, 0);
    CloseHandle(file);
    return ok;
}

static int ia_resolve(HMODULE game) {
    if (!game) return 0;
    if (g_ia_module == game && g_ia_method) return 1;
    g_ia_method = (RR_IA_CLASS_METHOD)GetProcAddress(game, "il2cpp_class_get_method_from_name");
    g_ia_invoke = (RR_IA_INVOKE)GetProcAddress(game, "il2cpp_runtime_invoke");
    g_ia_assemblies = (RR_IA_ASSEMBLIES)GetProcAddress(game, "il2cpp_domain_get_assemblies");
    g_ia_image = (RR_IA_IMAGE)GetProcAddress(game, "il2cpp_assembly_get_image");
    g_ia_class = (RR_IA_CLASS)GetProcAddress(game, "il2cpp_class_from_name");
    g_ia_module = game;
    return g_ia_method && g_ia_invoke && g_ia_assemblies && g_ia_image && g_ia_class;
}

static void* ia_find_class(const char* space, const char* name) {
    RR_DOMAIN_GET domain_get = g_ia_module
        ? (RR_DOMAIN_GET)GetProcAddress(g_ia_module, "il2cpp_domain_get") : NULL;
    if (!domain_get) return NULL;
    size_t count = 0;
    const void** assemblies = g_ia_assemblies(domain_get(), &count);
    if (!assemblies || count > 2048) return NULL;
    for (size_t i = 0; i < count; ++i) {
        void* klass = g_ia_class(g_ia_image(assemblies[i]), space, name);
        if (klass) return klass;
    }
    return NULL;
}

static int ia_call(void* klass, const char* name, int argc, void** args, void** result) {
    const void* method = klass ? g_ia_method(klass, name, argc) : NULL;
    void* exception = NULL;
    if (!method) return 0;
    void* value = g_ia_invoke(method, NULL, args, &exception);
    if (exception) return 0;
    if (result) *result = value;
    return 1;
}

static int ia_get_int(void* klass, const char* name, int* out) {
    void* value = NULL;
    if (!out || !ia_call(klass, name, 0, NULL, &value) || !value) return 0;
    *out = *(int*)((char*)value + 0x10); /* runtime_invoke boxes Int32 */
    return 1;
}

static int ia_set_quality(void* klass, int level) {
    int ql = level;
    unsigned char apply = 1;
    void* args2[2] = { &ql, &apply };
    if (ia_call(klass, "SetQualityLevel", 2, args2, NULL)) return 1;
    void* args1[1] = { &ql };
    return ia_call(klass, "SetQualityLevel", 1, args1, NULL);
}

/* Runtime FPS boost. It changes the live Unity quality/vsync/frame-rate
 * settings through IL2CPP; nothing is written to the game's files. The
 * previous values are restored when the toggle is turned off. */
static const char* rr_fps_boost(HMODULE game, const char* spec, char* out, size_t cap) {
    void* quality = NULL;
    void* application = NULL;
    if (!ia_resolve(game) ||
        !(quality = ia_find_class("UnityEngine", "QualitySettings")) ||
        !(application = ia_find_class("UnityEngine", "Application"))) {
        snprintf(out, cap, "fps_unavailable");
        return out;
    }
    if (spec && !strncmp(spec, "on", 2)) {
        int vsync = 0, target = 0, level = -1;
        if (sscanf_s(spec, "on:%d:%d:%d", &vsync, &target, &level) < 1) {
            snprintf(out, cap, "bad_fps_config");
            return out;
        }
        if (!g_fps_saved) {
            g_fps_quality = -1;
            g_fps_vsync = 0;
            g_fps_target = 0;
            if (ia_get_int(quality, "get_vSyncCount", &g_fps_vsync) &&
                ia_get_int(application, "get_targetFrameRate", &g_fps_target))
                (void)ia_get_int(quality, "GetQualityLevel", &g_fps_quality);
            g_fps_saved = 1;
        }
        int v = vsync;
        /* Application.targetFrameRate uses -1 for "platform default" (uncapped
         * on desktop). A zero would be treated as a real 0 fps cap. */
        int t = target > 0 ? target : -1;
        void* args_vsync[1] = { &v };
        void* args_target[1] = { &t };
        (void)ia_call(quality, "set_vSyncCount", 1, args_vsync, NULL);
        (void)ia_call(application, "set_targetFrameRate", 1, args_target, NULL);
        if (level >= 0 && level <= 5) (void)ia_set_quality(quality, level);
        snprintf(out, cap, "ok");
        return out;
    }
    if (g_fps_saved) {
        int v = g_fps_vsync;
        int t = g_fps_target;
        void* args_vsync[1] = { &v };
        void* args_target[1] = { &t };
        (void)ia_call(quality, "set_vSyncCount", 1, args_vsync, NULL);
        (void)ia_call(application, "set_targetFrameRate", 1, args_target, NULL);
        if (g_fps_quality >= 0) (void)ia_set_quality(quality, g_fps_quality);
        g_fps_saved = 0;
    }
    snprintf(out, cap, "ok");
    return out;
}

static const char* rr_add_item(HMODULE game, const char* request) {
    unsigned long long inventory_address = 0;
    char resource[32] = {0};
    int quantity = 1;
    const RR_ITEM_DEF* item = NULL;
    RR_DOMAIN_GET domain_get;
    RR_THREAD_ATTACH thread_attach;
    void* domain;
    void* description = NULL;
    void* slot = NULL;
    int durability = 0;
    unsigned char added = 0, found = 0;

    if (sscanf_s(request, "ADD:%llx:%31[A-Z0-9]:%d", &inventory_address,
                  resource, (unsigned)sizeof(resource), &quantity) != 3 ||
        !inventory_address || quantity < 1 || quantity > 99)
        return "bad_request";
    for (size_t i = 0; i < RR_ITEM_DEF_COUNT; ++i) {
        if (strcmp(resource, rr_item_defs[i].resource) == 0) {
            item = &rr_item_defs[i];
            break;
        }
    }
    if (!item) return "unknown_item";
    domain_get = (RR_DOMAIN_GET)GetProcAddress(game, "il2cpp_domain_get");
    thread_attach = (RR_THREAD_ATTACH)GetProcAddress(game, "il2cpp_thread_attach");
    if (!domain_get || !thread_attach) return "il2cpp_unavailable";
    domain = domain_get();
    if (!domain || !thread_attach(domain)) return "thread_attach_failed";

    __try {
        RR_ITEM_GETTER getter = (RR_ITEM_GETTER)((BYTE*)game + item->rva);
        RR_ADD_ITEM add = (RR_ADD_ITEM)((BYTE*)game + RR_ADD_ITEM_RVA);
        RR_FIND_ITEM find = (RR_FIND_ITEM)((BYTE*)game + RR_FIND_ITEM_RVA);
        description = getter(NULL);
        if (description) {
            if (*((BYTE*)description + 0x94))
                durability = *((int*)((BYTE*)description + 0x90));
            added = add((void*)(uintptr_t)inventory_address, description,
                         quantity, 0, durability, 0, NULL);
            if (added)
                found = find((void*)(uintptr_t)inventory_address, description,
                             &slot, NULL);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return "game_call_failed";
    }
    if (!description) return "description_unavailable";
    if (!added) return "inventory_full_or_rejected";
    return found && slot ? "ok" : "verification_failed";
}

static BOOL CALLBACK rr_find_game_window(HWND window, LPARAM context) {
    DWORD pid = 0;
    DWORD thread = GetWindowThreadProcessId(window, &pid);
    (void)context;
    if (pid == GetCurrentProcessId() && IsWindowVisible(window) &&
        GetWindow(window, GW_OWNER) == NULL) {
        g_game_thread = thread;
        return FALSE;
    }
    return TRUE;
}

static LRESULT CALLBACK rr_game_message_hook(int code, WPARAM removed, LPARAM data) {
    __try {
        MSG* message = (MSG*)data;
        if (code >= 0 && message && message->message == RR_ITEM_MESSAGE &&
            removed == PM_REMOVE) {
            if (InterlockedCompareExchange(&g_request_state, 2, 1) == 1) {
                char fps_result[128];
                const char* result;
                if (!g_game_module) result = "game_unavailable";
                else if (!strncmp(g_request, "FPSBOOST:", 9)) {
                    result = rr_fps_boost(g_game_module, g_request + 9,
                                          fps_result, sizeof fps_result);
                } else result = rr_add_item(g_game_module, g_request);
                strcpy_s(g_response, sizeof(g_response), result ? result : "game_call_failed");
                InterlockedExchange(&g_request_state, 3);
                if (g_request_done) SetEvent(g_request_done);
            }
            message->message = WM_NULL;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        strcpy_s(g_response, sizeof(g_response), "game_call_failed");
        InterlockedExchange(&g_request_state, 3);
        if (g_request_done) SetEvent(g_request_done);
    }
    return CallNextHookEx(g_game_hook, code, removed, data);
}

static const char* rr_dispatch_item(const char* request) {
    DWORD wait;
    if (!g_game_hook || !g_game_thread || !g_request_done)
        return "game_thread_unavailable";
    strcpy_s(g_request, sizeof(g_request), request);
    ResetEvent(g_request_done);
    if (InterlockedCompareExchange(&g_request_state, 1, 0) != 0)
        return "game_call_busy";
    if (!PostThreadMessageW(g_game_thread, RR_ITEM_MESSAGE, 0, 0)) {
        InterlockedExchange(&g_request_state, 0);
        return "game_thread_unavailable";
    }
    wait = WaitForSingleObject(g_request_done, 3000);
    if (wait != WAIT_OBJECT_0) {
        if (InterlockedCompareExchange(&g_request_state, 0, 1) == 1)
            return "game_thread_unavailable";
        return "game_call_timeout";
    }
    InterlockedExchange(&g_request_state, 0);
    return g_response;
}

static DWORD WINAPI rr_pipe_worker(void* unused) {
    HMODULE game = GetModuleHandleW(L"GameAssembly.dll");
    int version_ok = 0;
    int fast_api_ok = 0;
    char pipe_name[96];
    (void)unused;
    __try {
        version_ok = game && rr_matches_game(game);
        fast_api_ok = version_ok && rr_fast_loot_agent_init(game);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        version_ok = 0;
        fast_api_ok = 0;
    }
    g_game_module = game;
    if (version_ok) {
        EnumWindows(rr_find_game_window, 0);
        g_request_done = CreateEventW(NULL, TRUE, FALSE, NULL);
        if (g_game_thread && g_request_done)
            g_game_hook = SetWindowsHookExW(WH_GETMESSAGE, rr_game_message_hook,
                                          g_instance, g_game_thread);
    }
    snprintf(pipe_name, sizeof(pipe_name), "\\\\.\\pipe\\SchwaPriv-RobRun-Items-%lu",
             GetCurrentProcessId());
    for (;;) {
        HANDLE pipe = CreateNamedPipeA(pipe_name, PIPE_ACCESS_DUPLEX,
            PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT,
            1, 128, 128, 0, NULL);
        char request[128] = {0};
        DWORD received = 0, sent = 0;
        const char* response;
        if (pipe == INVALID_HANDLE_VALUE) return 1;
        if (ConnectNamedPipe(pipe, NULL) || GetLastError() == ERROR_PIPE_CONNECTED) {
            if (ReadFile(pipe, request, sizeof(request) - 1, &received, NULL)) {
                request[received] = 0;
                if (!version_ok) response = "game_version_mismatch";
                else if (!strcmp(request, "PING")) response = "ok";
                else if (!strncmp(request, "FASTCFG:", 8)) {
                    unsigned categories = 0, rarities = 0, delay = 350, flags = 0;
                    unsigned long long battle = 0;
                    int fields = sscanf_s(request + 8, "%u:%u:%llx:%u:%u",
                                          &categories, &rarities, &battle, &delay, &flags);
                    if (fields < 3 || categories > 7u || rarities > 127u ||
                             flags > 3u)
                        response = "bad_fast_config";
                    else {
                        /* Nothing in the game is patched until fast loot is
                         * actually switched on; switching it off removes the
                         * patch again. */
                        rr_fast_loot_agent_config(categories, rarities, (uint64_t)battle,
                                                  delay, flags);
                        if (fast_api_ok && rr_fast_loot_agent_set_hook(1))
                            response = "ok";
                        else
                            response = "fast_hook_unavailable";
                    }
                } else if (!strcmp(request, "FASTOFF")) {
                    /* Remove the inline hook so the game's code is original
                     * again while fast loot is off. */
                    if (fast_api_ok && rr_fast_loot_agent_set_hook(0)) response = "ok";
                    else response = "fast_hook_unavailable";
                } else response = rr_dispatch_item(request);
                /* Message-mode pipes complete WriteFile when the client reads;
                 * FlushFileBuffers here added a blocking disk flush per reply. */
                WriteFile(pipe, response, (DWORD)strlen(response) + 1, &sent, NULL);
            }
            DisconnectNamedPipe(pipe);
        }
        CloseHandle(pipe);
    }
}

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID reserved) {
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH) {
        HANDLE worker;
        g_instance = instance;
        DisableThreadLibraryCalls(instance);
        worker = CreateThread(NULL, 0, rr_pipe_worker, NULL, 0, NULL);
        if (worker) CloseHandle(worker);
    }
    return TRUE;
}
