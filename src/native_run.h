/* Native-UI bring-up (-DNATIVE_UI): the on-device renderer on this board's glass.
 *
 * Instead of fetching a rendered frame, the firmware draws a scene document
 * itself with the tesserae-native renderer (LVGL), takes taps, and prints what
 * changed with the panel's partial refresh. This build shows a built-in scene
 * and reaches no network: it is there to judge the picture, the touch and the
 * refresh on a unit. It needs a board with touch, a partial refresh and a 2bpp
 * grey frame (the reTerminal Sticky).
 */
#pragma once

/* Runs the UI on the calling task. Never returns. */
void native_run(void);
