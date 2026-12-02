/* Native-UI bring-up (-DNATIVE_UI): the on-device renderer on this board's glass.
 *
 * Instead of fetching a rendered frame, the firmware draws a scene document
 * itself with the tesserae-native renderer (LVGL), takes taps, and prints what
 * changed with the panel's partial refresh. A paired device gets its scene and
 * its values from its server (native_net.h); one without a server shows a
 * built-in scene. It needs a board with touch, a partial refresh and a 2bpp
 * grey frame (the reTerminal Sticky).
 */
#pragma once

/* Runs the UI on the calling task, after wifi_manager_init() and
 * rest_config_load(). Never returns. */
void native_run(void);
