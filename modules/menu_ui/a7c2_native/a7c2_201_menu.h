/* Compatibility declarations for the A7C II native-menu backend.
 * The original upstream project supplied these headers; Pilot only needs the
 * observation structures and the entry points used by pilot_menu_ui_a7c2.c.
 */
#ifndef A7C2_201_MENU_H
#define A7C2_201_MENU_H

#include <stdint.h>
#include "menu_api.h"
#include "menu_native.h"

#ifndef MENU_API_EXPORT
#define MENU_API_EXPORT __attribute__((visibility("default")))
#endif

typedef void (*menu_api_trace_fn)(const char *kind, const char *text);

struct menu_api_observation {
    uint32_t magic, abi_version;
    uint32_t installed, last_error, generation, screen;
    uint32_t primary_rows, value_reads, transitions, value;
    uint32_t confirm_events, refreshes;
    uint64_t appfw_base, presenter, ui_tid;
};

#define A7C2_MENU_QUERY_GROUPS 16u
#define A7C2_MENU_QUERY_PAGES 16u
#define A7C2_MENU_QUERY_ITEMS 16u

typedef struct {
    uint32_t raw, segment;
} a7c2_menu_query_item;

typedef struct {
    uint32_t item_count;
    a7c2_menu_query_item items[A7C2_MENU_QUERY_ITEMS];
} a7c2_menu_query_page;

typedef struct {
    uint32_t page_count;
    a7c2_menu_query_page pages[A7C2_MENU_QUERY_PAGES];
} a7c2_menu_query_group;

typedef struct {
    uint32_t total_display_segments, group_count;
    a7c2_menu_query_group groups[A7C2_MENU_QUERY_GROUPS];
} a7c2_menu_query_snapshot;

extern MENU_API_EXPORT volatile struct menu_api_observation a7c2_menu_observation;

int a7c2_menu_install(unsigned long appfw_base, menu_api_trace_fn log);
void a7c2_menu_screen(unsigned int screen, unsigned long view, unsigned long tid);
void a7c2_menu_input(unsigned int key, unsigned int status, unsigned long tid);
void a7c2_menu_set_open_screen_hook(unsigned long hook);

#endif
