#ifndef EXPERIMENTAL_MENU_H
#define EXPERIMENTAL_MENU_H

/* Pilot-owned text backing for the native menu backend. */
const char *experimental_menu_title(void);
const char *experimental_menu_page_title(void);
const char *experimental_menu_value_label(uint32_t value);
void experimental_menu_reset_input(void);
int experimental_menu_confirm(void);

#endif
