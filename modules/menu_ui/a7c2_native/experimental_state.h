#ifndef EXPERIMENTAL_STATE_H
#define EXPERIMENTAL_STATE_H

#include <stdint.h>

/* Pilot-owned scalar shown in the native info screen. */
uint32_t experimental_state_value(void);
uint32_t experimental_state_transitions(void);
void pilot_native_menu_set_value(uint32_t value);

#endif
