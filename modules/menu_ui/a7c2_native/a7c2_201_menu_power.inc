/* Power-probe hooks are not used by Pilot's menu backend. */
static int menu_power_probes_prepare(void) { return 0; }
static void menu_power_probes_release(void) {}
