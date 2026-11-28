#ifndef APPFW_MENU_NATIVE_API_H
#define APPFW_MENU_NATIVE_API_H
#include "menu_api.h"

/* Source-linked native adapter for exactly the validated firmware/UI context.
 * On success, use the normal menu_api_register/query/unregister calls on *model,
 * then leave. The model is borrowed, never copy/reset/free it. Callback recursion
 * and cross-thread calls are rejected. No Sony object or ELF address is exposed. */
menu_api_status a7c2_native_menu_enter(menu_api **model);
menu_api_status a7c2_native_menu_leave(void);
/* Original cached serial display, REV u32 / uppercase hexadecimal min-width7.
 * Same original UI owner and model lock are required; >=9 writable bytes.
 * E_STATE before native install, E_CONTEXT for a wrong owner/unreadable source.
 * On failure out is unchanged. The cache is not proof of physical serial validity. */
menu_api_status a7c2_native_menu_serial_text(char *out, size_t capacity);

typedef enum { MENU_NATIVE_UNCHANGED=0, MENU_NATIVE_RENDER_SUBMITTED, MENU_NATIVE_REBUILD_QUEUED } menu_native_update;
typedef struct { menu_native_update update; uint32_t generation; } menu_native_refresh;
/* Call after leaving the model context. Same-membership values submit the real
 * original presenter update. Membership changes queue original scene rebuild;
 * queued is not completion. The old generation remains pinned until unbind.
 * No active native page is E_STATE, and a pending transition is E_BUSY. */
menu_api_status a7c2_native_menu_refresh(menu_native_refresh *result);
#endif
