/* menu_bridge.h - Shared integer settings, limits, colors and menu telemetry.
 * BR_SETTINGS is the schema used for declarations, defaults and validation.
 */
#ifndef MENU_BRIDGE_H
#define MENU_BRIDGE_H

#ifdef __cplusplus
extern "C" {
#endif

#define BR_MAGIC 0x57444D31u
#define BR_VERSION 26u
#define BR_COLOR_COUNT 15

/* Shared schema for the WebView, defaults and on-disk settings.
 * Each entry is a field, default, minimum and maximum. */
#define BR_SETTINGS(X) \
    X(enabled, 1, 0, 1) \
    X(show_box, 1, 0, 1) \
    X(show_skeleton, 1, 0, 1) \
    X(show_name, 1, 0, 1) \
    X(show_armor, 1, 0, 1) \
    X(show_distance, 1, 0, 1) \
    X(show_weapon, 1, 0, 1) \
    X(show_head, 1, 0, 1) \
    X(show_self, 0, 0, 1) \
    X(show_clan, 1, 0, 1) \
    X(show_police, 1, 0, 1) \
    X(cham_on, 0, 0, 1) \
    X(max_distance, 30000, 0, 200000) \
    X(skel_distance, 15000, 0, 200000) \
    X(line_w, 1, 1, 4) \
    X(radar_on, 1, 0, 1) \
    X(radar_range, 150, 25, 500) \
    X(aa_on, 0, 0, 1) \
    X(aa_activation, 0, 0, 2) \
    X(aa_sticky, 1, 0, 1) \
    X(aa_mode, 0, 0, 1) \
    X(tb_on, 0, 0, 1) \
    X(tb_key, 5, 1, 254) \
    X(tb_radius, 8, 3, 30) \
    X(tb_delay, 40, 3, 200) \
    X(tb_mode, 0, 0, 1) \
    X(tb_aim_target, 0, 0, 1) \
    X(aa_show_fov, 1, 0, 1) \
    X(aa_fov_px, 150, 30, 600) \
    X(aa_key, 0x12, 1, 254) \
    X(aa_smooth, 6, 0, 50) \
    X(aa_aim_cal, 100, 10, 2000) \
    X(aa_dist, 0, 0, 1000) \
    X(aa_target_clan, 0, 0, 1) \
    X(aa_target_police, 0, 0, 1) \
    X(aa_bone, 0, 0, 9) \
    X(aa_los_on, 0, 0, 1) \
    X(aa_closest_first, 0, 0, 1) \
    X(aa_skip_civilian, 0, 0, 1) \
    X(show_loot, 0, 0, 1) \
    X(show_loot_nodes, 0, 0, 1) \
    X(loot_tier_none, 1, 0, 1) \
    X(loot_tier_common, 1, 0, 1) \
    X(loot_tier_uncommon, 1, 0, 1) \
    X(loot_tier_rare, 1, 0, 1) \
    X(loot_tier_epic, 1, 0, 1) \
    X(loot_tier_legendary, 1, 0, 1) \
    X(loot_tier_exotic, 1, 0, 1) \
    X(fast_loot_on, 0, 0, 1) \
    X(fast_loot_items, 1, 0, 1) \
    X(fast_loot_weapons, 1, 0, 1) \
    X(fast_loot_cash, 1, 0, 1) \
    X(fast_loot_tier_none, 0, 0, 1) \
    X(fast_loot_tier_common, 0, 0, 1) \
    X(fast_loot_tier_uncommon, 0, 0, 1) \
    X(fast_loot_tier_rare, 0, 0, 1) \
    X(fast_loot_tier_epic, 0, 0, 1) \
    X(fast_loot_tier_legendary, 1, 0, 1) \
    X(fast_loot_tier_exotic, 0, 0, 1) \
    X(fast_loot_all, 0, 0, 1) \
    X(fast_loot_ctrl, 1, 0, 1) \
    X(fast_loot_delay, 350, 50, 5000) \
    X(instant_search, 0, 0, 1) \
    X(auto_loot, 0, 0, 1) \
    X(auto_steal_on, 0, 0, 1) \
    X(auto_steal_dist, 3, 1, 15) \
    X(auto_steal_key, 0x45, 1, 254) \
    X(fps_boost_on, 0, 0, 1) \
    X(fps_boost_quality, 2, 0, 5) \
    X(fps_boost_target, 0, 0, 480) \
    X(vehicle_chams, 0, 0, 1) \
    X(show_containers, 0, 0, 1) \
    X(show_doors, 0, 0, 1) \
    X(show_dropped_loot, 0, 0, 1) \
    X(show_vehicle_loot, 0, 0, 1) \
    X(radar_world, 0, 0, 1) \
    X(show_crouch, 0, 0, 1) \
    X(show_health, 0, 0, 1) \
    X(show_vehicle_markers, 0, 0, 1) \
    X(show_vehicle_occupants, 0, 0, 1) \
    X(show_houses, 1, 0, 1) \
    X(show_house_money, 1, 0, 1) \
    X(show_house_security, 1, 0, 1) \
    X(menu_key, 112, 1, 254) \
    X(overlay_key, 45, 1, 254) \
    X(exit_key, 35, 1, 254) \
    X(freecam_key, 117, 1, 254) \
    X(noclip_key, 118, 1, 254) \
    X(freecam_on, 0, 0, 1) \
    X(streamer_on, 0, 0, 1) \
    X(potato_on, 0, 0, 1) \
    X(agent_on, 1, 0, 1) \
    X(noclip_on, 0, 0, 1) \
    X(noclip_fall, 0, 0, 1) \
    X(noclip_speed, 4, 1, 100) \
    X(models_on, 0, 0, 1) \
    X(models_id, 0, 0, 64) \
    X(models_target, 0, 0, 2) \
    X(models_scale, 100, 25, 400) \
    X(models_alpha, 120, 20, 255) \
    X(models_yaw, 0, 0, 359) \
    X(models_lift, 0, -150, 300) \
    X(fov_deg, 60, 30, 120)

typedef struct BR_Config {
    unsigned int magic, version;
#define BR_DECLARE(field, initial, minimum, maximum) int field;
    BR_SETTINGS(BR_DECLARE)
#undef BR_DECLARE
    struct { unsigned char rgb[3]; } color[BR_COLOR_COUNT];

    int menu_open;
    int telem_targets;
    int telem_game_pid;
    int telem_cham_n;
    int telem_los_state; /* 0 off, 1 loading/stale, 2 ready */
    int telem_freecam_write;
    int telem_potato_ok;

#ifdef RR_PORT_DIAGNOSTICS
    int show_vehicles;
#endif
} BR_Config;

/* Unrecognized values use the same no-rarity bucket as the loot renderer. */
static int br_loot_rarity_visible(const BR_Config* config, int rarity) {
    switch (rarity) {
        case 1: return config->loot_tier_common;
        case 2: return config->loot_tier_uncommon;
        case 3: return config->loot_tier_rare;
        case 4: return config->loot_tier_epic;
        case 5: return config->loot_tier_legendary;
        case 6: return config->loot_tier_exotic;
        default: return config->loot_tier_none;
    }
}

BR_Config* br_get(void);
int br_config_set(BR_Config* config, const char* key, int value);
/* Temporary overlay-only performance profile; never changes game graphics. */
void br_potato_set(BR_Config* config, int enabled);
int br_config_save(void);
int br_config_load(void);

int br_start_menu(void);
void br_stop_menu(void);
void br_set_menu_visible(int visible);
void br_request_toggle(void);
/* Hide the WebView window from screen capture, screenshots and Discord. */
void br_apply_capture_visibility(int hidden);

#ifdef __cplusplus
}
#endif
#endif
