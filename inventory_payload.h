/* inventory_payload.h - Target-pointer inventory payload writer and buffer.
 *
 * Writes validated item_id and quantity values directly to a target
 * InventoryItemPayload pointer using VirtualProtect page-permission
 * management and SEH (__try/__except) fault protection.
 */
#ifndef INVENTORY_PAYLOAD_H
#define INVENTORY_PAYLOAD_H

#include <stdint.h>
#include "robrun_offsets.h"

#ifdef __cplusplus
extern "C" {
#endif

#define INVENTORY_ITEM_ID_MAX 64
#define INVENTORY_MODEL_OFFSET RR_OFF_PRIV_INVENTORY

typedef struct InventoryItemPayload {
    char item_id[INVENTORY_ITEM_ID_MAX];
    int quantity;
    uint64_t inventory_base;
    uint32_t inventory_offset;
    uint64_t slots_base;
    uint32_t slots_offset;
    uint32_t slot_item_offset;
    uint32_t slot_stack_offset;
} InventoryItemPayload;

typedef struct InventoryPayloadBuffer InventoryPayloadBuffer;

InventoryPayloadBuffer* inventory_payload_buffer_create(void);
void inventory_payload_buffer_destroy(InventoryPayloadBuffer* buffer);

/* Returns the shared process-local target slot for UI-triggered writes. */
InventoryItemPayload* inventory_payload_target_slot(void);

/* Binds an external target InventoryItemPayload pointer to the buffer. */
void inventory_payload_buffer_set_target(InventoryPayloadBuffer* buffer,
                                         InventoryItemPayload* target_data);

/* Writes validated item_id and quantity directly to target_data using
 * VirtualProtect (temporary full access + restore) and SEH protection.
 * Returns 1 on success and 0 on invalid input, protection failure, or SEH fault. */
int dispatch_inventory_to_target(InventoryItemPayload* target_data,
                                 const InventoryItemPayload* selected_item);

/* Validates selected_item and writes it to the bound target pointer (or the
 * buffer's internal slot) via dispatch_inventory_to_target. */
int dispatch_inventory_request(InventoryPayloadBuffer* buffer,
                               const InventoryItemPayload* selected_item);

/* Copies the most recently dispatched selection. Returns 0 when empty or on a
 * handled structured exception. */
int inventory_payload_buffer_peek(InventoryPayloadBuffer* buffer,
                                  InventoryItemPayload* out_item,
                                  unsigned long* out_generation);

#ifdef __cplusplus
}
#endif
#endif
