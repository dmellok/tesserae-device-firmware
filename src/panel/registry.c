/*
 * Build-time panel-driver selection.
 *
 * The active board header (pulled in via app_config.h -> boards/board.h)
 * defines exactly one PANEL_DRIVER_* macro. We bind epd_active_driver() to
 * the matching vtable here. Adding a family = one more #elif + drivers/*.c.
 */
#include "panel/epd_panel.h"
#include "app_config.h"   /* -> boards/board.h -> PANEL_DRIVER_* */

#if defined(PANEL_DRIVER_SPECTRA6_SPI_DUAL)
#  include "drivers/spectra6_spi_dual.h"
const epd_driver_t *epd_active_driver(void) { return &spectra6_spi_dual_driver; }
#elif defined(PANEL_DRIVER_SPECTRA6_T133A01_DUAL)
#  include "drivers/spectra6_t133a01_dual.h"
const epd_driver_t *epd_active_driver(void) { return &spectra6_t133a01_dual_driver; }
#elif defined(PANEL_DRIVER_SPECTRA6_SPI_SINGLE)
#  include "drivers/spectra6_spi_single.h"
const epd_driver_t *epd_active_driver(void) { return &spectra6_spi_single_driver; }
#elif defined(PANEL_DRIVER_MONO_SPI)
#  include "drivers/mono_spi.h"
const epd_driver_t *epd_active_driver(void) { return &mono_spi_driver; }
#elif defined(PANEL_DRIVER_JD79676_BWRY)
#  include "drivers/jd79676_bwry.h"
const epd_driver_t *epd_active_driver(void) { return &jd79676_bwry_driver; }
#elif defined(PANEL_DRIVER_IT8951_GRAY)
#  include "drivers/it8951_gray.h"
const epd_driver_t *epd_active_driver(void) { return &it8951_gray_driver; }
#elif defined(PANEL_DRIVER_SSD1677_GRAY)
#  include "drivers/ssd1677_gray.h"
const epd_driver_t *epd_active_driver(void) { return &ssd1677_gray_driver; }
#elif defined(PANEL_DRIVER_PARALLEL_EPD_GRAY)
#  include "drivers/parallel_epd_gray.h"
const epd_driver_t *epd_active_driver(void) { return &parallel_epd_gray_driver; }
#elif defined(PANEL_DRIVER_WAVESHARE_1085G_DUAL)
#  include "drivers/waveshare_1085g_dual.h"
const epd_driver_t *epd_active_driver(void) { return &waveshare_1085g_dual_driver; }
#elif defined(PANEL_DRIVER_SSD1683_DUAL)
#  include "drivers/ssd1683_dual.h"
const epd_driver_t *epd_active_driver(void) { return &ssd1683_dual_driver; }
#elif defined(PANEL_DRIVER_HUESSEN_EPF1301_DUAL)
#  include "drivers/huessen_epf1301_dual.h"
const epd_driver_t *epd_active_driver(void) { return &huessen_epf1301_dual_driver; }
#elif defined(PANEL_DRIVER_ST7789_LCD)
#  include "drivers/st7789_lcd.h"
const epd_driver_t *epd_active_driver(void) { return &st7789_lcd_driver; }
#elif defined(PANEL_DRIVER_ST7701_RGB)
#  include "drivers/st7701_rgb.h"
const epd_driver_t *epd_active_driver(void) { return &st7701_rgb_driver; }
#elif defined(PANEL_DRIVER_JD9365_DSI)
#  include "drivers/jd9365_dsi.h"
const epd_driver_t *epd_active_driver(void) { return &jd9365_dsi_driver; }
#elif defined(PANEL_DRIVER_ST7305_RLCD)
#  include "drivers/st7305_rlcd.h"
const epd_driver_t *epd_active_driver(void) { return &st7305_rlcd_driver; }
#else
#  error "No PANEL_DRIVER_* selected by the board header."
#endif
