/*
 * Board selector. platformio.ini defines exactly one -DTESSERAE_BOARD_*
 * per [env:...]; this header includes the matching board definition,
 * which supplies the pin map, panel geometry/palette, MCU tier, and the
 * PANEL_DRIVER_* macro that registry.c uses to bind the concrete driver.
 *
 * app_config.h includes this header, so every translation unit that pulls
 * in app_config.h sees the board's EPD_* macros -- exactly as before the
 * multi-board refactor, when those lived directly in app_config.h.
 */
#pragma once

#if defined(TESSERAE_BOARD_WAVESHARE_133E6)
#  include "waveshare_133e6.h"
#elif defined(TESSERAE_BOARD_WAVESHARE_1085G)
#  include "waveshare_1085g.h"
#elif defined(TESSERAE_BOARD_SEEED_E1004)
#  include "seeed_reterminal_e1004.h"
#elif defined(TESSERAE_BOARD_SEEED_E1002)
#  include "seeed_reterminal_e1002.h"
#elif defined(TESSERAE_BOARD_SEEED_E1001)
#  include "seeed_reterminal_e1001.h"
#elif defined(TESSERAE_BOARD_SEEED_E1001_GRAY_LEGACY)
#  include "seeed_reterminal_e1001_gray_legacy.h"
#elif defined(TESSERAE_BOARD_SEEED_E1001_GRAY)
#  include "seeed_reterminal_e1001_gray.h"
#elif defined(TESSERAE_BOARD_SEEED_STICKY)
#  include "seeed_reterminal_sticky.h"
#elif defined(TESSERAE_BOARD_SEEED_E1003)
#  include "seeed_reterminal_e1003.h"
#elif defined(TESSERAE_BOARD_WAVESHARE_PHOTOPAINTER_73)
#  include "waveshare_photopainter_73.h"
#elif defined(TESSERAE_BOARD_SEEED_EE02) || defined(TESSERAE_BOARD_SEEED_EE02_709)
#  include "seeed_ee02.h"
#elif defined(TESSERAE_BOARD_GOODDISPLAY_ESP32_133C02)
#  include "gooddisplay_esp32_133c02.h"
#elif defined(TESSERAE_BOARD_SOLDERED_INKPLATE_13SPECTRA)
#  include "soldered_inkplate_13spectra.h"
#elif defined(TESSERAE_BOARD_HUESSEN_EPF1301)
#  include "huessen_epf1301.h"
#elif defined(TESSERAE_BOARD_XIAO_EPAPER_75)
#  include "seeed_xiao_epaper_75.h"
#elif defined(TESSERAE_BOARD_XIAO_EPAPER_75_C3)
#  include "seeed_xiao_epaper_75_c3.h"
#elif defined(TESSERAE_BOARD_XIAO_EPAPER_75_BWR)
#  include "seeed_xiao_epaper_75_bwr.h"
#elif defined(TESSERAE_BOARD_SEEED_EE04_75)
#  include "seeed_ee04_75.h"
#elif defined(TESSERAE_BOARD_SEEED_EE04_73E6)
#  include "seeed_ee04_73e6.h"
#elif defined(TESSERAE_BOARD_SEEED_EE05)
#  include "seeed_ee05.h"
#elif defined(TESSERAE_BOARD_SEEED_EE05_426)
#  include "seeed_ee05_426.h"
#elif defined(TESSERAE_BOARD_SEEED_EE03)
#  include "seeed_ee03.h"
#elif defined(TESSERAE_BOARD_M5STACK_PAPERS3)
#  include "m5stack_papers3.h"
#elif defined(TESSERAE_BOARD_LILYGO_T5S3_PRO)
#  include "lilygo_t5s3_pro.h"
#elif defined(TESSERAE_BOARD_LILYGO_T5S3_EPD47)
#  include "lilygo_t5s3_epd47.h"
#elif defined(TESSERAE_BOARD_M5STACK_PAPERDIY)
#  include "m5stack_paperdiy.h"
#elif defined(TESSERAE_BOARD_M5STACK_M5PAPER)
#  include "m5stack_m5paper.h"
#elif defined(TESSERAE_BOARD_M5STACK_PAPERMONO)
#  include "m5stack_papermono.h"
#elif defined(TESSERAE_BOARD_XTEINK_X4)
#  include "xteink_x4.h"
#elif defined(TESSERAE_BOARD_WAVESHARE_ESP32_DRIVER_75)
#  include "waveshare_esp32_driver_75.h"
#elif defined(TESSERAE_BOARD_WAVESHARE_ESP32S3_HAT_75)
#  include "waveshare_esp32s3_hat_75.h"
#elif defined(TESSERAE_BOARD_PAPERLESSPAPER_OPENPAPER_7)
#  include "paperlesspaper_openpaper_7.h"
#elif defined(TESSERAE_BOARD_PAPERLESSPAPER_OPENPAPER_L)
#  include "paperlesspaper_openpaper_l.h"
#elif defined(TESSERAE_BOARD_WAVESHARE_EPAPER_73F)
#  include "waveshare_epaper_73f.h"
#elif defined(TESSERAE_BOARD_EPDIY_V7)
#  include "epdiy_v7.h"
#elif defined(TESSERAE_BOARD_ELECROW_CROWPANEL_579)
#  include "elecrow_crowpanel_579.h"
#elif defined(TESSERAE_BOARD_WAVESHARE_RLCD_42)
#  include "waveshare_rlcd_42.h"
#elif defined(TESSERAE_BOARD_ESP32_32E_CYD)
#  include "esp32_32e_cyd.h"
#elif defined(TESSERAE_BOARD_WAVESHARE_ESP32S3_TOUCH_LCD_4)
#  include "waveshare_esp32s3_touch_lcd_4.h"
#elif defined(TESSERAE_BOARD_ELECROW_CROWPANEL_ADVANCE_70)
#  include "elecrow_crowpanel_advance_70.h"
#elif defined(TESSERAE_BOARD_ELECROW_CROWPANEL_70)
#  include "elecrow_crowpanel_70.h"
#elif defined(TESSERAE_BOARD_GUITION_ESP32S3_4848S040)
#  include "guition_esp32s3_4848s040.h"
#elif defined(TESSERAE_BOARD_SEEED_RETERMINAL_D1001)
#  include "seeed_reterminal_d1001.h"
#elif defined(TESSERAE_BOARD_GUITION_JC8012P4A1) || defined(TESSERAE_BOARD_GUITION_JC8012P4A1_V1)
#  include "guition_jc8012p4a1.h"
#else
#  error "No TESSERAE_BOARD_* selected. Set one in platformio.ini build_flags."
#endif
