/* Experimental selective take from the active player-loot dialog.
 * All game RVAs are pinned by rr_item_agent.c's GameAssembly SHA-256 gate.
 * The server may still reject a take before its reveal timer completes. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "rr_fast_loot_agent.h"
#include "third_party/minhook/include/MinHook.h"

#define RR_TAKE_ALL_UPDATE_RVA 0xA6BFF0u

typedef void* (__fastcall *RR_DOMAIN_GET)(void);
typedef void* (__fastcall *RR_OBJECT_GET_CLASS)(void*);
typedef const char* (__fastcall *RR_CLASS_GET_NAME)(void*);
typedef const void* (__fastcall *RR_CLASS_GET_METHOD)(void*, const char*, int);
typedef void* (__fastcall *RR_RUNTIME_INVOKE)(const void*, void*, void**, void**);
typedef void* (__fastcall *RR_OBJECT_NEW)(void*);
typedef void* (__fastcall *RR_VALUE_BOX)(void*, void*);
typedef const void** (__fastcall *RR_DOMAIN_ASSEMBLIES)(void*, size_t*);
typedef void* (__fastcall *RR_ASSEMBLY_IMAGE)(const void*);
typedef void* (__fastcall *RR_CLASS_FROM_NAME)(void*, const char*, const char*);
typedef void (__fastcall *RR_TAKE_ALL_UPDATE)(void*, const void*);

static RR_TAKE_ALL_UPDATE g_original_update;
static void* g_hook_target;
static volatile LONG g_hook_state;   /* 0 = not installed, 1 = installed, -1 = failed */
static volatile LONG g_categories, g_rarities, g_flags, g_delay_ms;
static volatile LONG64 g_battle;
static void* g_last_dialog;
static int g_last_entity;
static int g_attempts;
static int g_full_rejects;
static DWORD g_last_try;
static DWORD g_last_ctrl;
static DWORD g_ctrl_down_at;
static int g_ctrl_held;
static volatile LONG g_dialog_open;
static RR_OBJECT_GET_CLASS g_object_get_class;
static RR_CLASS_GET_NAME g_class_get_name;
static RR_CLASS_GET_METHOD g_class_get_method;
static RR_RUNTIME_INVOKE g_invoke;
static RR_OBJECT_NEW g_object_new;
static RR_VALUE_BOX g_value_box;
static RR_DOMAIN_GET g_domain_get;
static RR_DOMAIN_ASSEMBLIES g_domain_assemblies;
static RR_ASSEMBLY_IMAGE g_assembly_image;
static RR_CLASS_FROM_NAME g_class_from_name;
/* Resolving these through every assembly on every dialog update walked the
 * whole IL2CPP domain inside a game frame. Resolve once at hook init. */
static void* g_ctx_class;
static void* g_action_class;
static void* g_reveals_class;

static void rr_fast_log(const char* result, int entity, int count) {
    char enable[8];
    /* Diagnostics are opt-in: a file open on the game thread can itself cause
     * a frame hitch. Set SCHWAPRIV_FASTLOOT_LOG=1 to enable. */
    if (!GetEnvironmentVariableA("SCHWAPRIV_FASTLOOT_LOG", enable, sizeof enable) ||
        (enable[0] != '1' && enable[0] != 't' && enable[0] != 'T')) return;
    static char last_result[64];
    static DWORD last_at;
    DWORD now = GetTickCount();
    if (!strcmp(last_result, result) && now - last_at < 5000) return;
    strncpy_s(last_result, sizeof(last_result), result, _TRUNCATE);
    last_at = now;
    char local[MAX_PATH], path[MAX_PATH];
    DWORD n = GetEnvironmentVariableA("LOCALAPPDATA", local, sizeof local);
    if (!n || n >= sizeof local) return;
    snprintf(path, sizeof path, "%s\\SchwaPrivRobRun", local);
    CreateDirectoryA(path, NULL);
    if (strlen(path) + sizeof("\\fast_loot.log") > sizeof path) return;
    strcat_s(path, sizeof path, "\\fast_loot.log");
    FILE* file = NULL;
    if (fopen_s(&file, path, "a") || !file) return;
    fprintf(file, "%lu entity=%d selected=%d %s\n", GetTickCount(), entity, count, result);
    fclose(file);
}

static void* rr_field(void* object, size_t offset) {
    return object ? *(void**)((char*)object + offset) : NULL;
}

static void* rr_class(const char* space, const char* name) {
    size_t count = 0;
    const void** assemblies = g_domain_assemblies(g_domain_get(), &count);
    if (!assemblies || count > 1024) return NULL;
    for (size_t i = 0; i < count; ++i) {
        void* result = g_class_from_name(g_assembly_image(assemblies[i]), space, name);
        if (result) return result;
    }
    return NULL;
}

static void* rr_call(void* klass, const char* name, int argc, void* self,
                     void** args, int* failed) {
    void* exception = NULL;
    const void* method = klass ? g_class_get_method(klass, name, argc) : NULL;
    if (!method) { *failed = 1; return NULL; }
    void* result = g_invoke(method, self, args, &exception);
    if (exception) *failed = 1;
    return result;
}

static int rr_item_selected(void* item, unsigned categories, unsigned rarities, int all) {
    unsigned type = *(unsigned char*)((char*)item + 0x20);
    unsigned rarity = *(unsigned int*)((char*)item + 0x30);
    if (all) return 1; /* auto-loot: every slot, no filter */
    if (type == 15) return (categories & 4u) != 0; /* Cash */
    if (rarity > 6 || !(rarities & (1u << rarity))) return 0;
    if (type == 3 || type == 6 || type == 13 || type == 14)
        return (categories & 2u) != 0; /* rifles, handguns, shotguns, SMGs */
    return (categories & 1u) != 0;
}

/* Return values: 1 queued, 0 nothing selected, -1 the game rejected the move
 * (the usual signal for a full player inventory). */
static int rr_attempt_take(void* updater, unsigned categories, unsigned rarities, int all) {
    int failed = 0, entity = *(int*)((char*)updater + 0x20);
    void* inventory = rr_field(updater, 0x28);
    void* move = rr_field(updater, 0x38);
    void* player = rr_field(updater, 0x58);
    void* list = rr_field(updater, 0x70);
    void* intention = rr_field(player, 0x1B0);
    void* desc = rr_field(inventory, 0x10);
    void* slots = rr_field(inventory, 0x18);
    if (!inventory || !move || !intention || !list || !desc || !slots) return 0;

    int width = *(int*)((char*)desc + 0x20);
    int lines = *(int*)((char*)desc + 0x24);
    if (width < 1 || width > 16 || lines < 1 || lines > 24 || width * lines > 256) return 0;
    /* Resolve once, on first use, in case the domain was not ready at inject
     * time. Later dialog updates reuse the cached pointers. */
    if (!g_ctx_class || !g_action_class || !g_reveals_class) {
        g_ctx_class = rr_class("Game.Battle.Inventory", "ExternalItemMoveContext");
        g_action_class = rr_class("Game.Battle.Inventory", "TakeItemAction");
        g_reveals_class = rr_class("Game.Global.Inventory.Reveal.Models", "InventoryRevealModels");
    }
    void* ctx_class = g_ctx_class;
    void* action_class = g_action_class;
    void* dummy = rr_call(g_reveals_class, "get_Dummy", 0, NULL, NULL, &failed);
    void* list_class = g_object_get_class(list);
    void* slots_class = g_object_get_class(slots);
    if (failed || !dummy || !ctx_class || !action_class || !list_class || !slots_class) return 0;
    rr_call(list_class, "Clear", 0, list, NULL, &failed);
    if (failed) return 0;

    int selected = 0;
    for (int index = 0; index < width * lines; ++index) {
        void* slot_args[] = { &index };
        int slot_failed = 0;
        void* slot = rr_call(slots_class, "get_Item", 1, slots, slot_args, &slot_failed);
        if (slot_failed || !slot) continue;
        void* model = rr_field(slot, 0x18);
        if (!model) continue;
        void* item = rr_call(g_object_get_class(model), "get_Value", 0, model, NULL, &slot_failed);
        if (slot_failed || !item || !rr_item_selected(item, categories, rarities, all)) continue;
        void* ctx = g_object_new(ctx_class);
        if (!ctx) { failed = 1; break; }
        void* ctor_args[] = { &entity, dummy, inventory, slot };
        rr_call(ctx_class, ".ctor", 4, ctx, ctor_args, &failed);
        if (failed) break;
        void* add_args[] = { ctx };
        rr_call(list_class, "Add", 1, list, add_args, &failed);
        if (failed) break;
        ++selected;
    }
    if (failed || !selected) {
        rr_fast_log(failed ? "selection_failed" : "no_matching_items", entity, selected);
        return 0;
    }

    /* TakeItemAction is a 24-byte value type. The game normally boxes it and
     * assigns it to ItemMoveModel.NewInput after TakeItems succeeds. */
    unsigned char action[24] = {0};
    int error = 0;
    void* take_args[] = { list, action, &error };
    void* ok = rr_call(g_object_get_class(intention), "TakeItems", 3,
                       intention, take_args, &failed);
    if (failed || !ok || !*(unsigned char*)((char*)ok + 0x10)) {
        /* A rejected TakeItems with a non-empty list is how the client
         * reports a full player inventory. The caller stops after a couple
         * of these instead of retrying forever. */
        rr_fast_log("take_rejected_locally", entity, selected);
        return -1;
    }
    void* boxed = g_value_box(action_class, action);
    if (!boxed) return 0;
    void* set_args[] = { boxed };
    rr_call(g_object_get_class(move), "set_NewInput", 1, move, set_args, &failed);
    rr_fast_log(failed ? "queue_failed" : "queued_for_server", entity, selected);
    return !failed;
}

static int rr_game_focused(void) {
    HWND foreground = GetForegroundWindow();
    DWORD pid = 0;
    if (!foreground) return 0;
    GetWindowThreadProcessId(foreground, &pid);
    return pid == GetCurrentProcessId();
}

/* Unity's Input.GetKeyDown samples the key once per frame, so a down+up pair
 * inside a single update can be missed. Hold the key for a few ticks and
 * release it on a later update; always release when the dialog closes. */
static void rr_key_event(unsigned vk, int up) {
    INPUT in;
    memset(&in, 0, sizeof in);
    in.type = INPUT_KEYBOARD;
    in.ki.wVk = (WORD)vk;
    in.ki.dwFlags = up ? KEYEVENTF_KEYUP : 0;
    SendInput(1, &in, sizeof(INPUT));
}

static void rr_ctrl_release_if_held(void) {
    if (!g_ctrl_held) return;
    rr_key_event(VK_CONTROL, 1);
    g_ctrl_held = 0;
}

static void __fastcall rr_take_all_update(void* updater, const void* method) {
    g_original_update(updater, method);
    unsigned categories = (unsigned)InterlockedCompareExchange(&g_categories, 0, 0);
    unsigned rarities = (unsigned)InterlockedCompareExchange(&g_rarities, 0, 0);
    unsigned flags = (unsigned)InterlockedCompareExchange(&g_flags, 0, 0);
    unsigned delay = (unsigned)InterlockedCompareExchange(&g_delay_ms, 0, 0);
    uint64_t battle = (uint64_t)InterlockedCompareExchange64(&g_battle, 0, 0);
    int take_all = (flags & 1u) != 0;
    if ((!categories && !take_all) ||
        (!rarities && !(categories & 4u) && !take_all) || !battle || !updater) {
        rr_ctrl_release_if_held();
        InterlockedExchange(&g_dialog_open, 0);
        return;
    }
    __try {
        void* dialog = rr_field((void*)(uintptr_t)battle, 0x178);
        void* current = rr_field(dialog, 0x18);
        if (!current || strcmp(g_class_get_name(g_object_get_class(current)), "Loot") != 0) {
            g_last_dialog = NULL;
            rr_ctrl_release_if_held();
            InterlockedExchange(&g_dialog_open, 0);
            return;
        }
        if (rr_field(current, 0x30) != rr_field(updater, 0x28) ||
            *(int*)((char*)current + 0x20) != *(int*)((char*)updater + 0x20)) return;
        int entity = *(int*)((char*)current + 0x20);
        int fresh = current != g_last_dialog || entity != g_last_entity;
        if (fresh) {
            g_last_dialog = current;
            g_last_entity = entity;
            g_attempts = 0;
            g_full_rejects = 0;
            g_last_try = 0;
        }
        InterlockedExchange(&g_dialog_open, 1);
        DWORD now = GetTickCount();
        /* Ctrl is the player-loot "take all" shortcut. Unity samples keys once
         * per frame, so press and hold it for ~2-3 ticks before releasing.
         * Retry at most every 1.5 s in case the first press arrived before the
         * screen was ready. */
        if ((flags & 2u) && rr_game_focused()) {
            if (!g_ctrl_held && (fresh || now - g_last_ctrl > 1500u)) {
                rr_key_event(VK_CONTROL, 0);
                g_ctrl_held = 1;
                g_ctrl_down_at = now;
                g_last_ctrl = now;
            } else if (g_ctrl_held && now - g_ctrl_down_at >= 60u) {
                rr_key_event(VK_CONTROL, 1);
                g_ctrl_held = 0;
            }
        } else {
            rr_ctrl_release_if_held();
        }
        /* A full inventory rejects TakeItems; two rejects end this dialog. */
        if (g_attempts >= 3 || g_full_rejects >= 2) return;
        DWORD wait = delay ? delay : 1000u;
        if (g_last_try && now - g_last_try < wait) return;
        ++g_attempts;
        g_last_try = now;
        int result = rr_attempt_take(updater, categories, rarities, take_all);
        if (result > 0) g_attempts = 3;
        else if (result < 0) ++g_full_rejects;
    } __except (EXCEPTION_EXECUTE_HANDLER) { /* game state can disappear mid-frame */ }
}

void rr_fast_loot_agent_config(unsigned categories, unsigned rarities,
                               uint64_t battle, unsigned delay_ms, unsigned flags) {
    InterlockedExchange(&g_categories, (LONG)(categories & 7u));
    InterlockedExchange(&g_rarities, (LONG)(rarities & 0x7fu));
    InterlockedExchange(&g_flags, (LONG)(flags & 3u));
    InterlockedExchange(&g_delay_ms, (LONG)(delay_ms > 5000u ? 5000u : delay_ms));
    InterlockedExchange64(&g_battle, (LONG64)battle);
}

/* Resolve the IL2CPP entry points. Nothing is written to the game here: the
 * code patch is installed by rr_fast_loot_agent_enable_hook() only when the
 * user actually enables fast loot. Merely loading the agent (FPS boost, item
 * requests) must not modify game code, because a protected game verifies its
 * own .text and kicks on the patched bytes. */
int rr_fast_loot_agent_init(HMODULE game) {
    g_object_get_class = (RR_OBJECT_GET_CLASS)GetProcAddress(game, "il2cpp_object_get_class");
    g_class_get_name = (RR_CLASS_GET_NAME)GetProcAddress(game, "il2cpp_class_get_name");
    g_class_get_method = (RR_CLASS_GET_METHOD)GetProcAddress(game, "il2cpp_class_get_method_from_name");
    g_invoke = (RR_RUNTIME_INVOKE)GetProcAddress(game, "il2cpp_runtime_invoke");
    g_object_new = (RR_OBJECT_NEW)GetProcAddress(game, "il2cpp_object_new");
    g_value_box = (RR_VALUE_BOX)GetProcAddress(game, "il2cpp_value_box");
    g_domain_get = (RR_DOMAIN_GET)GetProcAddress(game, "il2cpp_domain_get");
    g_domain_assemblies = (RR_DOMAIN_ASSEMBLIES)GetProcAddress(game, "il2cpp_domain_get_assemblies");
    g_assembly_image = (RR_ASSEMBLY_IMAGE)GetProcAddress(game, "il2cpp_assembly_get_image");
    g_class_from_name = (RR_CLASS_FROM_NAME)GetProcAddress(game, "il2cpp_class_from_name");
    if (!g_object_get_class || !g_class_get_name || !g_class_get_method ||
        !g_invoke || !g_object_new || !g_value_box || !g_domain_get ||
        !g_domain_assemblies || !g_assembly_image || !g_class_from_name) {
        rr_fast_log("il2cpp_api_unavailable", 0, 0);
        return 0;
    }
    /* Best effort: if the domain is still loading, rr_attempt_take() retries
     * the lookup once on first use and caches the result. */
    g_ctx_class = rr_class("Game.Battle.Inventory", "ExternalItemMoveContext");
    g_action_class = rr_class("Game.Battle.Inventory", "TakeItemAction");
    g_reveals_class = rr_class("Game.Global.Inventory.Reveal.Models", "InventoryRevealModels");
    g_hook_target = (char*)game + RR_TAKE_ALL_UPDATE_RVA;
    rr_fast_log("api_ready", 0, 0);
    return 1;
}

/* Install or remove the inline hook. Returns 1 when the wanted state holds. */
int rr_fast_loot_agent_set_hook(int enable) {
    if (!enable) {
        if (InterlockedCompareExchange(&g_hook_state, 0, 1) == 1) {
            MH_DisableHook(g_hook_target);
            MH_RemoveHook(g_hook_target);
            rr_fast_log("hook_removed", 0, 0);
        }
        InterlockedExchange(&g_hook_state, 0);
        return 1;
    }
    LONG state = InterlockedCompareExchange(&g_hook_state, 0, 0);
    if (state == 1) return 1;
    if (state == -1) return 0;
    if (!g_hook_target || !g_invoke) return 0;
    if (MH_Initialize() != MH_OK) {
        InterlockedExchange(&g_hook_state, -1);
        rr_fast_log("hook_initialize_failed", 0, 0);
        return 0;
    }
    if (MH_CreateHook(g_hook_target, rr_take_all_update, (void**)&g_original_update) != MH_OK) {
        InterlockedExchange(&g_hook_state, -1);
        rr_fast_log("hook_create_failed", 0, 0);
        return 0;
    }
    if (MH_EnableHook(g_hook_target) != MH_OK) {
        MH_RemoveHook(g_hook_target);
        InterlockedExchange(&g_hook_state, -1);
        rr_fast_log("hook_enable_failed", 0, 0);
        return 0;
    }
    InterlockedExchange(&g_hook_state, 1);
    rr_fast_log("hook_ready", 0, 0);
    return 1;
}

int rr_fast_loot_agent_hook_ready(void) {
    return InterlockedCompareExchange(&g_hook_state, 0, 0) == 1;
}
