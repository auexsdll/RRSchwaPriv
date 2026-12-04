#ifndef RR_FAST_LOOT_AGENT_H
#define RR_FAST_LOOT_AGENT_H
#include <windows.h>
#include <stdint.h>

/* Categories: bit 0 items, bit 1 weapons, bit 2 cash. Rarity: bit N = tier N.
 * flags: bit 0 = take every item (ignore category/rarity), bit 1 = send Ctrl
 * once when the player-loot dialog opens. delay_ms is the pause between take
 * attempts; 0 keeps the legacy one-second cadence. */
int rr_fast_loot_agent_init(HMODULE game);
/* Install (1) or remove (0) the inline hook that implements selective take.
 * Nothing is patched until this is called with 1. */
int rr_fast_loot_agent_set_hook(int enable);
int rr_fast_loot_agent_hook_ready(void);
void rr_fast_loot_agent_config(unsigned categories, unsigned rarities,
                               uint64_t battle, unsigned delay_ms, unsigned flags);

#endif
