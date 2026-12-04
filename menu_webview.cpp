/* menu_webview.cpp - WebView2 host for the embedded HTML settings menu.
 *
 * A dedicated window thread hosts the page compiled into app.rc. BR_Config
 * provides settings shared with the overlay. Messages are strings:
 *   HTML -> host: set:<key>:<int>, col:<index>:r,g,b, act:save|load,
 *                 copy:<text>, drag:<x>,<y>,<dx>,<dy>, dragend:, close:, hello:
 *   host -> HTML: state:<json>, telem:<json>, items:<json>, toast:<text>
 * See msg_cb() for commands and build_state_json() for the returned fields.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#include <wincrypt.h>
#include <cstdio>
#include <cstring>
#include <string>
#include <cstdlib>

#include "menu_bridge.h"
#include "app_resources.h"
#include "wv2_cb.h"
#include "rr_game.h"
#include "rr_mem.h"
#include "rr_unity.h"
#include "rr_spawn.h"
#include "rr_inject.h"
#include "rr_item_catalog.h"
#include "rr_models.h"
#include "inventory_payload.h"
#include "robrun_offsets.h"

/* Include the COM declarations before the WebView2 SDK header. */
#include <objbase.h>
#include <rpc.h>
#include <rpcndr.h>
#include <combaseapi.h>
#include "WebView2.h"
#include "wv2_cb_impl.h"
#pragma comment(lib, "WebView2Loader.dll.lib")
#pragma comment(lib, "Crypt32.lib")

#ifndef WDA_EXCLUDEFROMCAPTURE
#define WDA_EXCLUDEFROMCAPTURE 0x00000011
#endif

/* Menu window state. */
static HWND              g_hwnd   = NULL;
static int               g_capture_hidden = -1;
static ICoreWebView2Environment*         g_env  = nullptr;
static ICoreWebView2*                   g_wv   = nullptr;
static ICoreWebView2Controller*          g_ctl  = nullptr;

static HANDLE  g_thread     = NULL;
static DWORD   g_thread_id  = 0;
static volatile LONG g_quit = 0;
static volatile LONG g_visible = 1;
static bool    g_dragging   = false;
static bool    g_page_ready = false;
static HRESULT g_start_error = S_OK;
static HWND    g_prev_fg = NULL;
static POINT   g_drag_origin= {0,0};   /* Window position at the start of a drag. */

/* Keep the menu out of recordings, screenshots and Discord screen share while
 * it remains visible on the local screen. WDA_EXCLUDEFROMCAPTURE is preferred;
 * WDA_MONITOR is the fallback on older Windows builds. */
static void apply_capture_visibility(int hidden) {
    g_capture_hidden = hidden;
    if (!g_hwnd) return;
    if (!SetWindowDisplayAffinity(g_hwnd, hidden ? WDA_EXCLUDEFROMCAPTURE : WDA_NONE))
        SetWindowDisplayAffinity(g_hwnd, hidden ? WDA_MONITOR : WDA_NONE);
}

static const int WIN_W = 976;
static const int WIN_H = 640;

static void menu_log(const char* stage, HRESULT hr) {
    if (FILE* f = fopen("wv2_error.log", "a")) {
        fprintf(f, "%lu Port menu: %s (0x%08lX)\n",
                GetTickCount(), stage, static_cast<unsigned long>(hr));
        fclose(f);
    }
}

/* The agent-injection error repeats on every 3 s sync when the game process
 * denies user-mode access. Log a repeated error once instead of growing
 * wv2_error.log by a line every few seconds. */
static void menu_log_error_once(const char* stage) {
    static char last[320];
    static DWORD last_at = 0;
    DWORD now = GetTickCount();
    if (!strcmp(last, stage) && now - last_at < 30000) return;
    strncpy_s(last, sizeof(last), stage, _TRUNCATE);
    last_at = now;
    menu_log(stage, E_FAIL);
}

/* A failed injection is cached per game PID (see menu_ensure_agent). Retrying
 * an access-denied injection every few seconds cannot recover and repeatedly
 * stalls the menu thread with module snapshots and pipe timeouts. */
static volatile LONG g_item_worker_busy = 0;

#define WM_APP_ITEM_RESULT (WM_APP + 0x101)
#define ITEM_REQUEST_TIMEOUT_MS 8000u

static void menu_failed(const char* stage, HRESULT hr) {
    g_start_error = FAILED(hr) ? hr : E_FAIL;
    menu_log(stage, g_start_error);
    InvalidateRect(g_hwnd, NULL, TRUE);
}

static std::wstring menu_item_icons(HMODULE module) {
    static const wchar_t* const names[] = {
#define X(name, path) L"" #name,
#include "hud_icons.inc"
#undef X
    };
    std::wstring icons = L"items:[";
    constexpr DWORD flags = CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF;
    static_assert(sizeof(names) / sizeof(names[0]) == RR_ITEM_DEF_COUNT,
                  "Item resources and catalog must match");
    for (size_t i = 0; i < RR_ITEM_DEF_COUNT; ++i) {
        const wchar_t* name = names[i];
        HRSRC resource = FindResourceW(module, name, MAKEINTRESOURCEW(10));
        if (!resource) continue;
        const DWORD size = SizeofResource(module, resource);
        const auto* bytes = static_cast<const BYTE*>(LockResource(LoadResource(module, resource)));
        DWORD count = 0;
        if (!bytes || !size || !CryptBinaryToStringW(bytes, size, flags, nullptr, &count))
            continue;
        std::wstring encoded(count, L'\0');
        if (!CryptBinaryToStringW(bytes, size, flags, &encoded[0], &count))
            continue;
        encoded.resize(count);
        if (icons.back() != L'[') icons += L',';
        icons += L"[\"";
        icons += name;
        icons += L"\",\"";
        for (const char* p = rr_item_defs[i].id; *p; ++p) icons += (wchar_t)*p;
        icons += L"\",\"data:image/png;base64,";
        icons += encoded;
        icons += L"\"]";
    }
    icons += L']';
    return icons;
}

/* Direct pointer/buffer inventory dispatch without DLL injection, LoadLibraryA,
 * remote threads, or IAT hooks. */
static std::string menu_add_item(const std::string& resource, int quantity) {
    const RR_ITEM_DEF* item = nullptr;
    for (const RR_ITEM_DEF& candidate : rr_item_defs) {
        if (resource == candidate.resource) { item = &candidate; break; }
    }
    if (!item) return "error:unknown_item";
    if (!g_rr_pid || !rr_drv_ready()) return "error:game_unavailable";

    const uint64_t player = rr_local_player();
    if (!player || player < 0x10000ULL) return "error:local_player_unavailable";
    const uint64_t private_model = rr_u64(player + RR_OFF_CHAR_PRIVATE);
    if (!private_model || private_model < 0x10000ULL ||
        !u_is(private_model, "BattleCharacterPrivateModel"))
        return "error:player_model_unavailable";
    const uint64_t inventory = rr_u64(private_model + RR_OFF_PRIV_INVENTORY);
    if (!inventory || inventory < 0x10000ULL)
        return "error:inventory_unavailable";
    const uint64_t slots = rr_u64(inventory + RR_OFF_INV_SLOTS);
    if (!slots || slots < 0x10000ULL)
        return "error:inventory_unavailable";

    InventoryItemPayload payload = {0};
    size_t len = strlen(item->resource);
    if (len >= INVENTORY_ITEM_ID_MAX) return "error:unknown_item";
    memcpy(payload.item_id, item->resource, len);
    payload.item_id[len] = '\0';
    payload.quantity = quantity;
    payload.inventory_base = inventory;
    payload.inventory_offset = RR_OFF_PRIV_INVENTORY;
    payload.slots_base = slots;
    payload.slots_offset = RR_OFF_INV_SLOTS;
    payload.slot_item_offset = RR_OFF_SLOT_ITEM_MODEL;
    payload.slot_stack_offset = RR_OFF_SLOT_STACK_MODEL;
    if (!dispatch_inventory_to_target(inventory_payload_target_slot(), &payload))
        return "error:inventory_unavailable";
    return "ok:" + std::string(item->id);
}
static void menu_add_item_into_buf(const char* resource, int quantity,
                                   char* out, size_t out_cap) {
    std::string result = menu_add_item(resource ? resource : "", quantity);
    snprintf(out, out_cap, "%s", result.c_str());
}

static void menu_add_item_seh(const char* resource, int quantity,
                              char* out, size_t out_cap) {
    if (!out || !out_cap) return;
    out[0] = 0;
    __try {
        menu_add_item_into_buf(resource, quantity, out, out_cap);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        unsigned long code = (unsigned long)GetExceptionCode();
        char detail[160];
        snprintf(detail, sizeof detail,
                 "item operation exception 0x%08lX (caught safely)", code);
        menu_log_error_once(detail);
        snprintf(out, out_cap, "error:agent_injection_failed");
    }
}

struct ItemWorkerArgs {
    char resource[INVENTORY_ITEM_ID_MAX];
    int quantity;
    char result[160];
    volatile LONG timed_out;
};

static DWORD WINAPI item_exec_worker(LPVOID param) {
    ItemWorkerArgs* args = (ItemWorkerArgs*)param;
    menu_add_item_seh(args->resource, args->quantity, args->result, sizeof(args->result));
    return 0;
}

static DWORD WINAPI item_timeout_supervisor(LPVOID param) {
    ItemWorkerArgs* args = (ItemWorkerArgs*)param;
    HANDLE exec_thread = CreateThread(nullptr, 0, item_exec_worker, args, 0, nullptr);
    if (!exec_thread) {
        menu_log_error_once("item worker thread creation failed");
        if (g_hwnd) PostMessageW(g_hwnd, WM_APP_ITEM_RESULT, 0, (LPARAM)_strdup("error:item_bridge_unavailable"));
        InterlockedExchange(&g_item_worker_busy, 0);
        free(args);
        return 1;
    }
    DWORD wait = WaitForSingleObject(exec_thread, ITEM_REQUEST_TIMEOUT_MS);
    if (wait == WAIT_OBJECT_0) {
        if (g_hwnd) {
            const char* msg = args->result[0] ? args->result : "error:item_bridge_unavailable";
            PostMessageW(g_hwnd, WM_APP_ITEM_RESULT, 0, (LPARAM)_strdup(msg));
        }
        CloseHandle(exec_thread);
        InterlockedExchange(&g_item_worker_busy, 0);
        free(args);
        return 0;
    }
    InterlockedExchange(&args->timed_out, 1);
    menu_log_error_once("item request timed out; returning UI to ready state");
    if (g_hwnd) {
        PostMessageW(g_hwnd, WM_APP_ITEM_RESULT, 0, (LPARAM)_strdup("error:item_bridge_timeout"));
    }
    InterlockedExchange(&g_item_worker_busy, 0);
    WaitForSingleObject(exec_thread, INFINITE);
    CloseHandle(exec_thread);
    free(args);
    return 0;
}

/* Bounded message-mode pipe round trip. The game-side worker can be busy in a
 * game-thread call, so never let a sync block the WebView thread for seconds. */
static bool menu_pipe_request(DWORD pid, const char* request, char* out, size_t cap) {
    if (!pid || !request || !out || cap < 2) return false;
    char name[96];
    snprintf(name, sizeof name, "\\\\.\\pipe\\SchwaPriv-RobRun-Items-%lu", (unsigned long)pid);
    if (!WaitNamedPipeA(name, 30)) return false;
    HANDLE pipe = CreateFileA(name, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING,
                              FILE_FLAG_OVERLAPPED, NULL);
    if (pipe == INVALID_HANDLE_VALUE) return false;
    DWORD mode = PIPE_READMODE_MESSAGE;
    SetNamedPipeHandleState(pipe, &mode, NULL, NULL);
    HANDLE event = CreateEventW(NULL, TRUE, FALSE, NULL);
    bool ok = false;
    if (event) {
        OVERLAPPED ov;
        ZeroMemory(&ov, sizeof ov);
        ov.hEvent = event;
        DWORD count = 0;
        BOOL began = WriteFile(pipe, request, (DWORD)strlen(request) + 1, &count, &ov);
        if (!began && GetLastError() == ERROR_IO_PENDING)
            began = WaitForSingleObject(event, 250) == WAIT_OBJECT_0 &&
                    GetOverlappedResult(pipe, &ov, &count, FALSE);
        if (began) {
            ZeroMemory(&ov, sizeof ov);
            ov.hEvent = event;
            ResetEvent(event);
            count = 0;
            began = ReadFile(pipe, out, (DWORD)cap - 1, &count, &ov);
            if (!began && GetLastError() == ERROR_IO_PENDING)
                began = WaitForSingleObject(event, 400) == WAIT_OBJECT_0 &&
                        GetOverlappedResult(pipe, &ov, &count, FALSE);
            if (began) { out[count] = 0; ok = true; }
            else CancelIoEx(pipe, &ov);
        } else {
            CancelIoEx(pipe, &ov);
        }
        CloseHandle(event);
    }
    CloseHandle(pipe);
    return ok;
}

/* Load rr_item_agent.dll through the kernel transport. A failure is cached per
 * game PID: retrying an access-denied injection on every sync only stalls the
 * menu. A new game process clears the cache. */
static DWORD g_agent_tried_pid = 0;
static int g_agent_injected = 0;
static DWORD g_agent_tried_at = 0;
/* A failed injection is retried at most every 20 s for the same process: the
 * first attempt can land while the game is still starting and its loader is
 * busy, and a permanent "do not retry" made the user restart the game. */
#define AGENT_RETRY_MS 20000u
static bool menu_ensure_agent(DWORD pid) {
    if (!pid || !rr_drv_ready()) return false;
    if (g_agent_tried_pid == pid) {
        if (g_agent_injected) return true;
        if (GetTickCount() - g_agent_tried_at < AGENT_RETRY_MS) return false;
    }
    g_agent_tried_pid = pid;
    g_agent_tried_at = GetTickCount();
    g_agent_injected = 0;
    char path[MAX_PATH] = {0};
    if (GetModuleFileNameA(NULL, path, MAX_PATH)) {
        char* slash = strrchr(path, '\\');
        if (slash) {
            size_t room = sizeof path - (size_t)(slash + 1 - path);
            strcpy_s(slash + 1, room, "rr_item_agent.dll");
            char error[160] = {0};
            if (rr_drv_inject_dll(pid, path, error, sizeof error)) g_agent_injected = 1;
            else menu_log_error_once("item agent injection failed");
        }
    }
    return g_agent_injected != 0;
}

static bool g_fps_was_on = false;
static bool g_fast_was_on = false;
static DWORD g_last_fast_sync = 0;

static std::string menu_fast_loot_sync(BR_Config* config) {
    DWORD pid = g_rr_pid;
    if (!pid) return "game_unavailable";
    bool need_fast = config->fast_loot_on != 0 || config->instant_search != 0 || config->auto_loot != 0;
    bool need_fps = config->fps_boost_on != 0;
    char response[128] = {0};
    if ((need_fast || need_fps) &&
        !menu_pipe_request(pid, "PING", response, sizeof response)) {
        if (!menu_ensure_agent(pid)) return "agent_unavailable";
        if (!menu_pipe_request(pid, "PING", response, sizeof response))
            return "agent_unavailable";
    }
    if (need_fast) {
        unsigned categories = (config->fast_loot_items ? 1u : 0u) |
                              (config->fast_loot_weapons ? 2u : 0u) |
                              (config->fast_loot_cash ? 4u : 0u);
        unsigned rarities = (config->fast_loot_tier_none ? 1u : 0u) |
                            (config->fast_loot_tier_common ? 2u : 0u) |
                            (config->fast_loot_tier_uncommon ? 4u : 0u) |
                            (config->fast_loot_tier_rare ? 8u : 0u) |
                            (config->fast_loot_tier_epic ? 16u : 0u) |
                            (config->fast_loot_tier_legendary ? 32u : 0u) |
                            (config->fast_loot_tier_exotic ? 64u : 0u);
        unsigned flags = (config->fast_loot_all ? 1u : 0u) |
                         ((config->fast_loot_ctrl || config->auto_loot) ? 2u : 0u);
        uint64_t battle = 0;
        game_scene_debug(&battle, NULL, NULL);
        char request[128];
        snprintf(request, sizeof request, "FASTCFG:%u:%u:%llx:%d:%u",
                 categories, rarities, (unsigned long long)battle,
                 config->instant_search ? 50 : config->fast_loot_delay, flags);
        if (!menu_pipe_request(pid, request, response, sizeof response) ||
            strcmp(response, "ok") != 0)
            return "fast_loot_unavailable";
        g_fast_was_on = true;
    } else if (g_fast_was_on) {
        /* Remove the inline patch as soon as fast loot is switched off. The
         * game verifies its own code, so a patch left behind is a kick. */
        if (menu_pipe_request(pid, "FASTOFF", response, sizeof response))
            g_fast_was_on = false;
    }
    if (need_fps) {
        char request[96];
        snprintf(request, sizeof request, "FPSBOOST:on:0:%d:%d",
                 config->fps_boost_target, config->fps_boost_quality);
        if (!menu_pipe_request(pid, request, response, sizeof response) ||
            strcmp(response, "ok") != 0)
            return "fps_boost_unavailable";
        g_fps_was_on = true;
    } else if (g_fps_was_on) {
        if (menu_pipe_request(pid, "FPSBOOST:off", response, sizeof response))
            g_fps_was_on = false;
        else return "fps_boost_unavailable";
    }
    return "ok";
}
static void jcat_int(std::string& s, const char* key, int value, bool first = false) {
    char buf[96];
    snprintf(buf, sizeof(buf), "%s\"%s\":%d", first ? "" : ",", key, value);
    s += buf;
}

static HRESULT navigate_menu(ICoreWebView2* wv) {
    if (!wv) return E_POINTER;
    HMODULE mod = GetModuleHandleW(nullptr);
    HRSRC res = FindResourceW(mod, MAKEINTRESOURCEW(IDR_MENU_HTML), MAKEINTRESOURCEW(23));
    if (!res) res = FindResourceW(mod, MAKEINTRESOURCEW(IDR_MENU_HTML), MAKEINTRESOURCEW(10));
    if (!res) return HRESULT_FROM_WIN32(GetLastError());
    DWORD size = SizeofResource(mod, res);
    HGLOBAL loaded = LoadResource(mod, res);
    const char* bytes = loaded ? static_cast<const char*>(LockResource(loaded)) : nullptr;
    if (!bytes || !size) return E_FAIL;
    int wlen = MultiByteToWideChar(CP_UTF8, 0, bytes, (int)size, nullptr, 0);
    if (wlen <= 0) return E_FAIL;
    std::wstring html((size_t)wlen, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, bytes, (int)size, &html[0], wlen);
    return wv->NavigateToString(html.c_str());
}

/* Preview cards for the Models grid; generated by tools/make_thumbs.py. */
#include "menu_thumbs.inc"

static std::string build_state_json(BR_Config* b) {
    std::string s("{");
#define BR_JSON(field, initial, minimum, maximum) jcat_int(s, #field, b->field, s.size() == 1);
    BR_SETTINGS(BR_JSON)
#undef BR_JSON
    s += ",\"colors\":{";
    for (int i = 0; i < BR_COLOR_COUNT; ++i) {
        char rgb[40];
        snprintf(rgb, sizeof(rgb), "%s\"%d\":[%u,%u,%u]", i ? "," : "", i,
                 (unsigned)b->color[i].rgb[0], (unsigned)b->color[i].rgb[1], (unsigned)b->color[i].rgb[2]);
        s += rgb;
    }
    s += "}}";
    return s;
}

/* The model list for the Models tab: [id, label, source]. */
static std::string build_models_json(void) {
    std::string s("models:[");
    int count = rr_models_count();
    for (int i = 1; i <= count; ++i) {
        const RR_MODEL* model = rr_models_get(i);
        if (!model) continue;
        char head[32];
        snprintf(head, sizeof(head), "%s[%d,", s.size() > 8 ? "," : "", i);
        s += head;
        s += '"';
        for (const char* c = model->label; *c; ++c) {
            if (*c == '"' || *c == '\\') s += '\\';
            if ((unsigned char)*c >= 0x20 && (unsigned char)*c < 0x7F) s += *c;
        }
        s += "\",";
        s += std::to_string(model->source);
        s += "]";
    }
    s += "]";
    return s;
}

/* Preview cards for the Models grid: [label, data-url]. Labels match the
 * registry so the list and the gallery stay aligned across rescans. */
static std::string build_thumbs_json(void) {
    std::string s("thumbs:[");
    for (int i = 0; g_model_thumb_labels[i] && g_model_thumb_images[i]; ++i) {
        if (i) s += ",";
        s += "[\"";
        s += g_model_thumb_labels[i];
        s += "\",\"data:image/png;base64,";
        s += g_model_thumb_images[i];
        s += "\"]";
    }
    s += "]";
    return s;
}

static std::string build_telem_json(BR_Config* b) {
    std::string s("{");
    jcat_int(s,"pid",b->telem_game_pid,1);
    jcat_int(s,"targets",b->telem_targets);
    jcat_int(s,"los",b->telem_los_state);
    jcat_int(s,"freecam_write",b->telem_freecam_write);
    jcat_int(s,"freecam_active",game_freecam_active());
    char fc_reason[160]={0};
    game_freecam_error(fc_reason,sizeof fc_reason);
    s += ",\"freecam_error\":\"";
    for (const unsigned char* c=(const unsigned char*)fc_reason;*c;++c) {
        if (*c=='\"' || *c=='\\') s+='\\';
        if (*c>=0x20) s+=(char)*c;
    }
    s += "\"";
    jcat_int(s,"noclip_active",game_noclip_active());
    jcat_int(s,"noclip_fall_mode",game_noclip_fall());
    char nc_reason[160]={0};
    game_noclip_error(nc_reason,sizeof nc_reason);
    s += ",\"noclip_error\":\"";
    for (const unsigned char* c=(const unsigned char*)nc_reason;*c;++c) {
        if (*c=='\"' || *c=='\\') s+='\\';
        if (*c>=0x20) s+=(char)*c;
    }
    s += "\"";
    jcat_int(s,"fov_deg", b->fov_deg);
    jcat_int(s,"potato_ok",b->telem_potato_ok);
    s += "}";
    return s;
}

static void wv_send(const std::string& msg){
    if(!g_wv) return;
    std::wstring w(msg.begin(), msg.end());
    g_wv->PostWebMessageAsString(w.c_str());
}

/* Integer setting fields are resolved by name through the shared schema. */
/* Messages sent from the HTML page. */
static HRESULT STDMETHODCALLTYPE msg_cb(ICoreWebView2* sender,
    ICoreWebView2WebMessageReceivedEventArgs* args, void* ctx)
{
    (void)sender;(void)ctx;
    if(!args) return S_OK;
    LPWSTR w = nullptr;
    if(FAILED(args->TryGetWebMessageAsString(&w)) || !w) return S_OK;
    std::string msg;
    for(const wchar_t* p=w; *p; ++p){
        if(*p<128) msg+=(char)*p;
    }
    CoTaskMemFree(w);
    BR_Config* b = br_get();

    /* Split the message at the first colon into command and body. */
    size_t c1 = msg.find(':');
    if(c1==std::string::npos) return S_OK;
    std::string cmd = msg.substr(0,c1), body = msg.substr(c1+1);

    if (cmd == "set") {
        size_t c2 = body.find(':');
        if (c2 != std::string::npos) {
            std::string key = body.substr(0, c2);
            int value = atoi(body.substr(c2 + 1).c_str());
            if (key == "noclip_on") {
                int want=value!=0;
                if (want) game_noclip_set_fall(b->noclip_fall);
                int ok=game_noclip_set(want);
                b->noclip_on=game_noclip_active();
                if (!ok) wv_send("toast:Noclip baslatilamadi/geri yuklenemedi. Freecam kapali ve hareket tuslari birakilmis olmali. Ayrinti: noclip.log");
                wv_send("state:" + build_state_json(b));
                return S_OK;
            }
            if (key == "noclip_fall") {
                /* Mod degisikligi bir sonraki noclip acilisinda gecerli olur;
                 * acikken degistirildiyse noclip'i ayni modda yeniden baslat. */
                br_config_set(b, "noclip_fall", value ? 1 : 0);
                game_noclip_set_fall(value ? 1 : 0);
                if (game_noclip_active()) {
                    game_noclip_set(0);
                    Sleep(120);
                    game_noclip_set(1);
                    b->noclip_on = game_noclip_active();
                }
                wv_send("state:" + build_state_json(b));
                return S_OK;
            }
            if (key == "freecam_on") {
                if (value != b->freecam_on) {
                    if (game_freecam_set(value)) {
                        b->freecam_on = value;
                    } else {
                        b->freecam_on = 0;
                        char reason[160];
                        game_freecam_error(reason,sizeof reason);
                        wv_send(std::string("toast:Freecam: ")+reason);
                    }
                }
                wv_send("state:" + build_state_json(b));
                return S_OK;
            }
            if (key == "fov_deg") {
                int val = value;
                if (val < 60) val = 60;
                if (val > 120) val = 120;
                br_config_set(b, "fov_deg", val);
                wv_send("state:" + build_state_json(b));
                return S_OK;
            }
            if (br_config_set(b, key.c_str(), value) && (key == "potato_on" || b->potato_on == 0))
                wv_send("state:" + build_state_json(b));
            /* Fast loot, auto-steal and the FPS booster are pushed to the game
             * by the sync loop; do not wait up to 10 s for the next tick. */
            if (key == "fast_loot_on" || key == "fps_boost_on" ||
                key == "fast_loot_all" || key == "fast_loot_ctrl" ||
                key == "fast_loot_delay" || key == "instant_search" || key == "auto_loot" || key == "fps_boost_quality" ||
                key == "fps_boost_target")
                g_last_fast_sync = 0;
            if ((key == "fast_loot_on" || key == "instant_search" || key == "auto_loot") && value && !b->agent_on)
                wv_send("toast:Instant search / auto loot item ajanini gerektirir; ajan kapali");
        }
    }
    else if (cmd == "col") {
        int index, red, green, blue;
        if (sscanf(body.c_str(), "%d:%d,%d,%d", &index, &red, &green, &blue) == 4 &&
            index >= 0 && index < BR_COLOR_COUNT &&
            (unsigned)red <= 255 && (unsigned)green <= 255 && (unsigned)blue <= 255) {
            b->color[index].rgb[0] = (unsigned char)red;
            b->color[index].rgb[1] = (unsigned char)green;
            b->color[index].rgb[2] = (unsigned char)blue;
        }
    }
    else if (cmd == "act") {
        if (body == "probe_noclip") {
            game_noclip_probe_request();
            wv_send("toast:Fizik tanilamasi istendi; sonuc noclip_probe.log dosyasina yazilacak. Noclip acilmaz.");
        } else if (body == "probe_freecam") {
            wv_send(game_freecam_probe_request()
                ? "toast:Kamera updater taramasi arka planda basladi; sonuc freecam_probe.log dosyasinda."
                : "toast:Kamera updater taramasi zaten calisiyor veya kamera bulunamadi.");
        } else if (body == "model_rescan") {
            char toast[96];
            snprintf(toast, sizeof toast, "toast:%d model hazir (oyun + paket + klasor)", rr_models_scan());
            wv_send(toast);
            wv_send(build_models_json());
            wv_send(build_thumbs_json());
        } else if (body == "model_dir") {
            char folder[MAX_PATH] = {0};
            if (rr_models_dir(folder, (int)sizeof folder)) {
                wchar_t wide[MAX_PATH];
                MultiByteToWideChar(CP_ACP, 0, folder, -1, wide, (int)_countof(wide));
                ShellExecuteW(nullptr, L"open", wide, nullptr, nullptr, SW_SHOWNORMAL);
                wv_send("toast:Model klasoru acildi. .obj dosyalarini buraya birak, sonra Yeniden Tara bas.");
            } else {
                wv_send("toast:Model klasoru olusturulamadi.");
            }
        } else if (body == "save") {
            wv_send(br_config_save() ? "toast:Settings saved" : "toast:Could not save CoreRR.cfg");
        } else if (body == "load") {
            if (br_config_load()) {
                wv_send("state:" + build_state_json(b));
                wv_send("toast:Settings loaded");
            } else {
                wv_send("toast:Could not load CoreRR.cfg");
            }
        }
    }
    else if (cmd == "item") {
        const size_t separator = body.rfind(':');
        std::string resource = separator == std::string::npos ? body : body.substr(0, separator);
        int quantity = 1;
        if (separator != std::string::npos) {
            const std::string count = body.substr(separator + 1);
            char* end = nullptr;
            long parsed = strtol(count.c_str(), &end, 10);
            if (end == count.c_str() || *end || parsed < 1 || parsed > 99) {
                wv_send("item-result:error:invalid_quantity");
                return S_OK;
            }
            quantity = (int)parsed;
        }
        InventoryItemPayload selected = {0};
        if (resource.size() < INVENTORY_ITEM_ID_MAX) {
            memcpy(selected.item_id, resource.data(), resource.size());
            selected.item_id[resource.size()] = '\0';
            selected.quantity = quantity;
            if (!dispatch_inventory_to_target(inventory_payload_target_slot(), &selected)) {
                menu_log_error_once("inventory payload target write failed");
            }
        }
        if (InterlockedCompareExchange(&g_item_worker_busy, 1, 0) != 0) {
            wv_send("item-result:error:item_request_busy");
            return S_OK;
        }
        ItemWorkerArgs* args = (ItemWorkerArgs*)calloc(1, sizeof(ItemWorkerArgs));
        if (!args || resource.size() >= INVENTORY_ITEM_ID_MAX) {
            if (args) free(args);
            InterlockedExchange(&g_item_worker_busy, 0);
            wv_send("item-result:error:unknown_item");
            return S_OK;
        }
        memcpy(args->resource, resource.data(), resource.size());
        args->resource[resource.size()] = '\0';
        args->quantity = quantity;
        HANDLE supervisor = CreateThread(nullptr, 0, item_timeout_supervisor, args, 0, nullptr);
        if (!supervisor) {
            free(args);
            InterlockedExchange(&g_item_worker_busy, 0);
            wv_send("item-result:error:item_bridge_unavailable");
            return S_OK;
        }
        CloseHandle(supervisor);
    }
    else if(cmd=="drag"){
        /* The page sends total displacement from the start of the drag. Apply it
         * to the original window position; adding it to the current position would
         * count earlier movement again.
         */
        int sx=0, sy=0, dx=0, dy=0;
        if(sscanf(body.c_str(),"%d,%d,%d,%d",&sx,&sy,&dx,&dy)==4){
            if(!g_dragging){
                g_dragging=true;
                /* Remember the window position once, when the drag begins. */
                RECT wr; GetWindowRect(g_hwnd,&wr);
                g_drag_origin.x=wr.left; g_drag_origin.y=wr.top;
            }
            SetWindowPos(g_hwnd,NULL,
                         g_drag_origin.x+dx, g_drag_origin.y+dy,
                         0,0, SWP_NOSIZE|SWP_NOZORDER|SWP_NOACTIVATE);
            (void)sx; (void)sy;
        }
    }
    else if(cmd=="dragend"){
        g_dragging=false;
        g_drag_origin.x=g_drag_origin.y=0;
    }
    else if(cmd=="close"){
        br_set_menu_visible(0);
    }
    else if (cmd == "hello") {
        if (!g_page_ready) menu_log("embedded menu ready", S_OK);
        g_page_ready = true;
        g_start_error = S_OK;
        wv_send("state:" + build_state_json(b));
        wv_send("telem:" + build_telem_json(b));
        const auto icons = menu_item_icons(GetModuleHandleW(nullptr));
        g_wv->PostWebMessageAsString(icons.c_str());
        rr_models_scan();
        wv_send(build_models_json());
        wv_send(build_thumbs_json());
    }
    return S_OK;
}

/* The WebView2 event handler above applies page commands to shared settings. */

/* Window messages and dragging. */
static LRESULT WINAPI wnd_proc(HWND h, UINT m, WPARAM w, LPARAM l){
    switch(m){
    case WM_APP_ITEM_RESULT: {
        char* result = (char*)l;
        if (result) {
            wv_send(std::string("item-result:") + result);
            free(result);
        }
        return 0;
    }
    case WM_DESTROY: PostQuitMessage(0); break;
    case WM_PAINT: {
        PAINTSTRUCT paint;
        HDC dc = BeginPaint(h, &paint);
        if (!g_page_ready) {
            RECT rect;
            GetClientRect(h, &rect);
            FillRect(dc, &rect, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
            SetTextColor(dc, RGB(241, 235, 251));
            SetBkMode(dc, TRANSPARENT);
            const wchar_t* text = FAILED(g_start_error)
                ? L"SchwaPriv could not open WebView2. See wv2_error.log. Press F1 to close."
                : L"Loading SchwaPriv...";
            DrawTextW(dc, text, -1, &rect, DT_SINGLELINE | DT_CENTER | DT_VCENTER);
        }
        EndPaint(h, &paint);
        return 0;
    }
    }
    return DefWindowProcW(h,m,w,l);
}

static HRESULT controller_ready(HRESULT hr, ICoreWebView2Controller* controller) {
    if (FAILED(hr) || !controller) {
        menu_failed("create browser controller", hr);
        return S_OK;
    }
    g_ctl = controller;
    g_ctl->AddRef();
    RECT bounds;
    GetClientRect(g_hwnd, &bounds);
    g_ctl->put_Bounds(bounds);
    g_ctl->put_IsVisible(IsWindowVisible(g_hwnd));

    hr = g_ctl->get_CoreWebView2(&g_wv);
    if (SUCCEEDED(hr) && g_wv) {
        auto handler = MakeMsgCb([](ICoreWebView2* sender, ICoreWebView2WebMessageReceivedEventArgs* args) {
            return msg_cb(sender, args, nullptr);
        });
        EventRegistrationToken token{};
        hr = g_wv->add_WebMessageReceived(handler, &token);
        handler->Release();
        if (SUCCEEDED(hr)) hr = navigate_menu(g_wv);
    } else if (SUCCEEDED(hr)) {
        hr = E_FAIL;
    }
    if (FAILED(hr)) {
        g_ctl->put_IsVisible(FALSE);
        menu_failed("open embedded menu", hr);
    }
    return S_OK;
}

static void start_webview(const wchar_t* data_dir, bool allow_retry);

static void browser_start_failed(HRESULT hr, bool allow_retry) {
    wchar_t fallback[MAX_PATH];
    DWORD length = GetTempPathW(_countof(fallback), fallback);
    if (allow_retry && length && length < _countof(fallback) &&
        swprintf_s(fallback + length, _countof(fallback) - length,
                   L"RRToolPortWebView2_%lu", GetCurrentProcessId()) >= 0) {
        menu_log("retry browser with a separate profile", hr);
        start_webview(fallback, false);
        return;
    }
    menu_failed("create browser environment", hr);
}

static void start_webview(const wchar_t* data_dir, bool allow_retry) {
    auto handler = MakeEnvCb([allow_retry](HRESULT hr, ICoreWebView2Environment* env) -> HRESULT {
        if (FAILED(hr) || !env) {
            browser_start_failed(FAILED(hr) ? hr : E_FAIL, allow_retry);
            return S_OK;
        }
        g_env = env;
        g_env->AddRef();
        auto controller = MakeCtlCb(controller_ready);
        hr = env->CreateCoreWebView2Controller(g_hwnd, controller);
        controller->Release();
        if (FAILED(hr)) menu_failed("request browser controller", hr);
        return S_OK;
    });
    HRESULT hr = CreateCoreWebView2EnvironmentWithOptions(nullptr, data_dir, nullptr, handler);
    handler->Release();
    if (FAILED(hr)) browser_start_failed(hr, allow_retry);
}

/* Menu window thread. */
static DWORD WINAPI menu_thread(LPVOID){
    /* Initialize COM on this thread before creating WebView2. A failed COM
     * initialization can leave the host window visible with no rendered page.
     */
    HRESULT com = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    if (FAILED(com)) { menu_log("initialize COM", com); return 1; }
    WNDCLASSEXW wc={0};
    wc.cbSize=sizeof(wc); wc.style=CS_CLASSDC;
    wc.lpfnWndProc=wnd_proc; wc.hInstance=GetModuleHandleW(NULL);
    wc.lpszClassName=L"mrzvCoreWebMenu";
    wc.hCursor=LoadCursorW(NULL,(LPCWSTR)IDC_ARROW);
    RegisterClassExW(&wc);

    int sw=GetSystemMetrics(SM_CXSCREEN), sh=GetSystemMetrics(SM_CYSCREEN);
    g_hwnd=CreateWindowExW(
        WS_EX_TOPMOST|WS_EX_TOOLWINDOW,
        wc.lpszClassName, L"mrzvCore",
        WS_POPUP,
        sw/2-WIN_W/2, 80, WIN_W, WIN_H,
        NULL,NULL,wc.hInstance,NULL);
    if(!g_hwnd) {
        menu_log("create menu window", HRESULT_FROM_WIN32(GetLastError()));
        UnregisterClassW(wc.lpszClassName, wc.hInstance);
        CoUninitialize();
        return 1;
    }
    apply_capture_visibility(br_get()->streamer_on);

    wchar_t data_dir[MAX_PATH];
    DWORD length = GetEnvironmentVariableW(L"LOCALAPPDATA", data_dir, _countof(data_dir));
    if (!length || length >= _countof(data_dir))
        length = GetTempPathW(_countof(data_dir), data_dir);
    if (!length || length >= _countof(data_dir) ||
        wcscat_s(data_dir, L"\\RRToolPortWebView2") != 0) {
        menu_failed("resolve browser profile directory", E_FAIL);
    } else {
        start_webview(data_dir, true);
    }

    BR_Config* b = br_get();
    DWORD last_telem=0;
    DWORD shown_at = 0;
    std::string last_sync_error;

    MSG msg; ZeroMemory(&msg,sizeof(msg));
    while(msg.message!=WM_QUIT && !g_quit){
        if(PeekMessageW(&msg,NULL,0,0,PM_REMOVE)){
            TranslateMessage(&msg); DispatchMessageW(&msg); continue;
        }
        DWORD sync_now = GetTickCount();
        /* 10 s is enough for a settings change; the old 3 s cadence repeated
         * driver walks and remote-thread attempts that stalled the menu thread. */
        if ((b->fast_loot_on || b->instant_search || b->auto_loot || g_fast_was_on || b->fps_boost_on || g_fps_was_on) &&
            sync_now - g_last_fast_sync > 10000) {
            g_last_fast_sync = sync_now;
            std::string result = menu_fast_loot_sync(b);
            if (result == "ok") {
                last_sync_error.clear();
            } else if (result != last_sync_error) {
                /* Report a state change once instead of every sync cycle. */
                last_sync_error = result;
                std::string text = "toast:";
                if (result == "agent_unavailable")
                    text += "Fast loot / FPS icin ajan gerekli, ama enjeksiyon guvenli modda kapali (oyundan atmamak icin).";
                else if (result == "fast_loot_unavailable")
                    text += "Fast loot hazir degil; oyun thread'i mesgul olabilir.";
                else if (result == "fps_boost_unavailable")
                    text += "FPS boost uygulanamadi: ajan enjeksiyonu guvenli modda kapali (oyundan atmamak icin).";
                else text += "Senkronizasyon basarisiz: " + result;
                wv_send(text);
            }
        }
        if (!InterlockedCompareExchange(&g_visible, 0, 0)) {
            if (IsWindowVisible(g_hwnd)) {
                if (g_ctl) g_ctl->put_IsVisible(FALSE);
                ShowWindow(g_hwnd, SW_HIDE);
                if (g_prev_fg && IsWindow(g_prev_fg)) SetForegroundWindow(g_prev_fg);
                g_prev_fg = NULL;
            }
            MsgWaitForMultipleObjectsEx(0, NULL, 250, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
            continue;
        }
        if (!IsWindowVisible(g_hwnd)) {
            shown_at = GetTickCount();
            g_prev_fg = GetForegroundWindow();
            SetWindowPos(g_hwnd, HWND_TOPMOST, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW | SWP_NOOWNERZORDER);
            if (g_ctl && SUCCEEDED(g_start_error)) g_ctl->put_IsVisible(TRUE);
        }

        DWORD now=GetTickCount();
        if (!g_page_ready && SUCCEEDED(g_start_error) && now - shown_at > 15000) {
            if (g_ctl) g_ctl->put_IsVisible(FALSE);
            menu_failed("wait for embedded menu", HRESULT_FROM_WIN32(ERROR_TIMEOUT));
        }
        if(g_wv && now-last_telem>500){
            last_telem=now;
            wv_send("telem:"+build_telem_json(b));
        }
        /* Keep the WebView host responsive without spinning its message pump.
           Visible UI is capped at 20 Hz; hidden/passive mode can sleep longer. */
        DWORD pump_wait = b->menu_open ? 50u : 200u;
        MsgWaitForMultipleObjectsEx(0, NULL, pump_wait, QS_ALLINPUT,
                                    MWMO_INPUTAVAILABLE);
    }

    if(g_ctl){ g_ctl->Close(); g_ctl->Release(); g_ctl=nullptr; }
    if(g_wv){ g_wv->Release(); g_wv=nullptr; }
    if(g_env){ g_env->Release(); g_env=nullptr; }
    DestroyWindow(g_hwnd);
    g_hwnd = NULL;
    UnregisterClassW(L"mrzvCoreWebMenu",GetModuleHandleW(NULL));
    CoUninitialize();
    return 0;
}

/* Public menu bridge. */
static BR_Config g_br_inst;
static volatile LONG g_br_inited = 0;

BR_Config* br_get(void){
    if(InterlockedCompareExchange(&g_br_inited,1,0)==0){
        ZeroMemory(&g_br_inst,sizeof(g_br_inst));
        g_br_inst.magic=BR_MAGIC; g_br_inst.version=BR_VERSION;
#define BR_DEFAULT(field, initial, minimum, maximum) g_br_inst.field = initial;
        BR_SETTINGS(BR_DEFAULT)
#undef BR_DEFAULT
        g_br_inst.menu_open = 1;
        static const unsigned char pal[BR_COLOR_COUNT][3] = {
            { 86,168,255},{255, 86, 86},{120,255,140},{ 86,255,246},
            {158,158,158},{255,255,255},{255,255,255},{255,255,255},
            {255,255,255},{255,255,255},{255,255,255},{120,255,140},
            {255,176, 66},{139, 92,246},{220,220,220},
        };
        for(int i=0;i<BR_COLOR_COUNT;i++){
            g_br_inst.color[i].rgb[0]=pal[i][0];
            g_br_inst.color[i].rgb[1]=pal[i][1];
            g_br_inst.color[i].rgb[2]=pal[i][2];
        }
    }
    return &g_br_inst;
}

int br_start_menu(void){
    if(g_thread) return 0;
    g_quit=0;
    g_thread=CreateThread(NULL,0,menu_thread,NULL,0,&g_thread_id);
    return g_thread?0:1;
}
void br_stop_menu(void){
    if(!g_thread) return;
    g_quit=1;
    if(g_hwnd) PostMessageW(g_hwnd,WM_NULL,0,0);
    WaitForSingleObject(g_thread,3000);
    CloseHandle(g_thread); g_thread=NULL;
}
void br_request_toggle(void){
    br_set_menu_visible(!InterlockedCompareExchange(&g_visible, 0, 0));
}

void br_set_menu_visible(int visible) {
    br_get()->menu_open = visible != 0;
    InterlockedExchange(&g_visible, visible != 0);
    if (g_hwnd) PostMessageW(g_hwnd, WM_NULL, 0, 0);
}

void br_apply_capture_visibility(int hidden) {
    apply_capture_visibility(hidden != 0);
}
