/* Target-pointer inventory payload writer with VirtualProtect + SEH safety. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdlib.h>
#include <string.h>

#include "inventory_payload.h"

struct InventoryPayloadBuffer {
    CRITICAL_SECTION lock;
    InventoryItemPayload* target_data;
    InventoryItemPayload current;
    unsigned long generation;
    int has_value;
};

static InventoryItemPayload g_target_slot = {0};

static size_t item_id_length(const char item_id[INVENTORY_ITEM_ID_MAX]) {
    size_t length = 0;
    while (length < INVENTORY_ITEM_ID_MAX && item_id[length]) ++length;
    return length;
}

InventoryItemPayload* inventory_payload_target_slot(void) {
    return &g_target_slot;
}

InventoryPayloadBuffer* inventory_payload_buffer_create(void) {
    InventoryPayloadBuffer* buffer = (InventoryPayloadBuffer*)calloc(1, sizeof(*buffer));
    if (!buffer) return NULL;
    InitializeCriticalSection(&buffer->lock);
    return buffer;
}

void inventory_payload_buffer_destroy(InventoryPayloadBuffer* buffer) {
    if (!buffer) return;
    DeleteCriticalSection(&buffer->lock);
    free(buffer);
}

void inventory_payload_buffer_set_target(InventoryPayloadBuffer* buffer,
                                         InventoryItemPayload* target_data) {
    if (!buffer) return;
    EnterCriticalSection(&buffer->lock);
    buffer->target_data = target_data;
    LeaveCriticalSection(&buffer->lock);
}

int dispatch_inventory_to_target(InventoryItemPayload* target_data,
                                 const InventoryItemPayload* selected_item) {
    InventoryItemPayload sanitized = {0};
    DWORD old_protect = 0;
    DWORD restore_protect = 0;
    int valid_input = 0;
    int written = 0;

    if (!target_data || !selected_item) return 0;

    __try {
        size_t length = item_id_length(selected_item->item_id);
        int quantity = selected_item->quantity;
        if (length > 0 && length < INVENTORY_ITEM_ID_MAX &&
            quantity >= 1 && quantity <= 99) {
            memcpy(sanitized.item_id, selected_item->item_id, length);
            sanitized.item_id[length] = '\0';
            sanitized.quantity = quantity;
            sanitized.inventory_base = selected_item->inventory_base;
            sanitized.inventory_offset = selected_item->inventory_offset
                ? selected_item->inventory_offset
                : RR_OFF_PRIV_INVENTORY;
            sanitized.slots_base = selected_item->slots_base;
            sanitized.slots_offset = selected_item->slots_offset
                ? selected_item->slots_offset
                : RR_OFF_INV_SLOTS;
            sanitized.slot_item_offset = selected_item->slot_item_offset
                ? selected_item->slot_item_offset
                : RR_OFF_SLOT_ITEM_MODEL;
            sanitized.slot_stack_offset = selected_item->slot_stack_offset
                ? selected_item->slot_stack_offset
                : RR_OFF_SLOT_STACK_MODEL;
            valid_input = 1;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        valid_input = 0;
    }

    if (!valid_input) return 0;

    if (!VirtualProtect(target_data, sizeof(*target_data),
                        PAGE_EXECUTE_READWRITE, &old_protect)) {
        return 0;
    }

    __try {
        memset(target_data->item_id, 0, sizeof(target_data->item_id));
        memcpy(target_data->item_id, sanitized.item_id,
               item_id_length(sanitized.item_id));
        target_data->quantity = sanitized.quantity;
        target_data->inventory_base = sanitized.inventory_base;
        target_data->inventory_offset = sanitized.inventory_offset;
        target_data->slots_base = sanitized.slots_base;
        target_data->slots_offset = sanitized.slots_offset;
        target_data->slot_item_offset = sanitized.slot_item_offset;
        target_data->slot_stack_offset = sanitized.slot_stack_offset;
        written = 1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        written = 0;
    }

    VirtualProtect(target_data, sizeof(*target_data),
                   old_protect, &restore_protect);
    return written;
}

int dispatch_inventory_request(InventoryPayloadBuffer* buffer,
                               const InventoryItemPayload* selected_item) {
    int accepted = 0;
    if (!buffer || !selected_item) return 0;

    __try {
        EnterCriticalSection(&buffer->lock);
        __try {
            InventoryItemPayload* destination =
                buffer->target_data ? buffer->target_data : &buffer->current;
            if (dispatch_inventory_to_target(destination, selected_item)) {
                if (destination != &buffer->current) {
                    buffer->current = *destination;
                }
                buffer->generation++;
                buffer->has_value = 1;
                accepted = 1;
            }
        } __finally {
            LeaveCriticalSection(&buffer->lock);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        accepted = 0;
    }
    return accepted;
}

int inventory_payload_buffer_peek(InventoryPayloadBuffer* buffer,
                                  InventoryItemPayload* out_item,
                                  unsigned long* out_generation) {
    int available = 0;
    if (!buffer || !out_item) return 0;
    __try {
        EnterCriticalSection(&buffer->lock);
        __try {
            if (buffer->has_value) {
                *out_item = buffer->current;
                if (out_generation) *out_generation = buffer->generation;
                available = 1;
            }
        } __finally {
            LeaveCriticalSection(&buffer->lock);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        available = 0;
    }
    return available;
}
