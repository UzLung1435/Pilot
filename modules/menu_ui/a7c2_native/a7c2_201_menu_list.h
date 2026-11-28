#ifndef A7C2_201_MENU_LIST_H
#define A7C2_201_MENU_LIST_H

#include <stdint.h>
#include "menu_api.h"

struct menu_list_observation {
    uint32_t magic, abi_version, last_status, callback_code, last_error;
    uint32_t generation, count, depth, parent, focused, editing;
    uint32_t actions, in_flight, refreshes, enters, scope_event, prepared;
    uint32_t value;
    uint64_t controller, presenter, controller_dtors, presenter_dtors;
};

extern MENU_API_EXPORT volatile struct menu_list_observation a7c2_menu_list_observation;

/* The implementation is included as a .inc in a7c2_201_menu.c and keeps its
 * helpers file-static; only the observation object crosses translation units. */

#endif
