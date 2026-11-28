#ifndef NATIVE_MENU_QUERY_H
#define NATIVE_MENU_QUERY_H

#include <stddef.h>
#include "a7c2_201_menu.h"

typedef enum {
    A7C2_MENU_QUERY_OK = 0,
    A7C2_MENU_QUERY_E_CONTEXT = 1
} a7c2_menu_query_status;

a7c2_menu_query_status a7c2_menu_query_read(a7c2_menu_query_snapshot *out,
                                             size_t size);

#endif
