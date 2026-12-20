/* The AetherUIDriver control surface, as `import ui` links it.
 *
 * One file, chosen by one C macro, so a build that cannot choose between
 * two source files can still choose the driver: `ae build
 * -DAETHER_UI_WITH_DRIVER` turns the macro on through ui/module.ae's
 * @cflags, aeb's ui_backend adds it from AETHER_UI_WITH_DRIVER in the
 * environment. Without it the no-op control is linked and no socket ships.
 *
 * A build that lists the backend's files itself (build.sh, tools/ui-flags)
 * names aether_ui_test_server.c or aether_ui_no_control.c directly, never
 * this file as well.
 */
#if defined(AETHER_UI_WITH_DRIVER)
#include "aether_ui_test_server.c"
#else
#include "aether_ui_no_control.c"
#endif
