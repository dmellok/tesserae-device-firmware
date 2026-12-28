# Touch-v3 icon font (pinned Phosphor bold 2.1.2, MIT). Embedding it under
# PlatformIO needs BOTH halves, and they must be enabled together per env:
#   platformio.ini `board_build.embed_files`      GENERATES the assembly stub
#   this EMBED_FILES entry                        LINKS it
# With only the first the symbols come out undefined; with only the second the
# build dies looking for a .S nothing produced -- which is why this is gated
# rather than unconditional: boards that do not render icons neither generate
# the stub nor should pay the ~484 KB for it. The E1003 env turns it on via
# `board_build.cmake_extra_args = ... -D TESSERAE_ICON_FONT=1`.
set(TESSERAE_EMBED_FILES "")
if(TESSERAE_ICON_FONT)
    list(APPEND TESSERAE_EMBED_FILES "fonts/Phosphor-Bold.ttf")
endif()

# The native-UI bring-up (native_run.c) and the renderer component it draws
# with, only where an env asks (-D TESSERAE_NATIVE=1 with TESSERAE_NATIVE_DIR).
set(TESSERAE_NATIVE_SRCS "")
set(TESSERAE_NATIVE_REQUIRES "")
if(TESSERAE_NATIVE)
    list(APPEND TESSERAE_NATIVE_SRCS "native_run.c" "native_run_lit.c" "native_it8951_ink.c" "scene_trim.c" "native_net.c" "native_store.c")
    list(APPEND TESSERAE_NATIVE_REQUIRES tesserae_native)
endif()

idf_component_register(
    SRCS
        "main.c"
        ${TESSERAE_NATIVE_SRCS}
        "epd_driver.c"
        "panel/registry.c"
        "panel/drivers/waveshare_1085g_dual.c"
        "panel/drivers/spectra6_spi_dual.c"
        "panel/drivers/spectra6_t133a01_dual.c"
        "panel/drivers/huessen_epf1301_dual.c"
        "panel/drivers/spectra6_spi_single.c"
        "panel/drivers/mono_spi.c"
        "panel/drivers/jd79676_bwry.c"
        "panel/drivers/it8951_gray.c"
        "panel/drivers/ssd1677_gray.c"
        "panel/drivers/ssd1683_dual.c"
        "panel/drivers/parallel_epd_gray.c"
        "panel/drivers/st7305_rlcd.c"
        "panel/drivers/st7789_lcd.c"
        "panel/drivers/st7701_rgb.c"
        "panel/drivers/jd9365_dsi.c"
        "touch_xpt2046.c"
        "panel/busy_sleep.c"
        "s6_lut.c"
        "s6_probe.c"
        "waveform.c"
        "waveform_run.c"
        "rtc_pcf8563.c"
        "time_ready.c"
        "clock_floor.c"
        "sy6974.c"
        "led.c"
        "battery.c"
        "pmic.c"
        "bq27220.c"
        "max17048.c"
        "m5ioe1.c"
        "m5pm1.c"
        "sht4x.c"
        "shtc3.c"
        "sht3x.c"
        "i2c_bus.c"
        "io_expander.c"
        "touch_coords.c"
        "touch_gt911.c"
        "touch_ft6336.c"
        "touch_queue.c"
        "touch_wakestub.c"
        "wifi_manager.c"
        "ble_setup_protocol.c"
        "ble_setup.c"
        "ble_photo.c"
        "ble_photo_deflate.c"
        "ble_photo_mode.c"
        "provisioning.c"
        "setup_fields.c"
        "serial_setup.c"
        "panel_bench.c"
        "button_report.c"
        "buzzer.c"
        "net_rest.c"
        "log_ring.c"
        "log_capture.c"
        "diag.c"
        "diag_run.c"
        "wake_align.c"
        "relay.c"
        "relay_crypto.c"
        "relay_wire.c"
        "rest_config.c"
        "image_fetcher.c"
        "image_decoder.c"
        "ota_verify.c"
        "ota_manifest.c"
        "ota_install.c"
        "ota_boot.c"
        "ota_report.c"
        "overlay.c"
        "overlay_run.c"
        "proto2.c"
        "proto2_run.c"
        "touch3.c"
        "touch3_run.c"
        "touch3_icons.c"
        "sse_client.c"
        "deck.c"
        "frame_collection.c"
        "deck_digest.c"
        "deck_cache.c"
        "collection_cache.c"
        "deck_run.c"
        "collection_run.c"
        "sdcard.c"
        "sdcard_lenient.c"
        "splash.c"
        "vendor/qrcodegen.c"
    INCLUDE_DIRS
        "."
        "panel"
        "../boards"
        "../include"
    EMBED_FILES
        ${TESSERAE_EMBED_FILES}
    REQUIRES
        driver
        esp_lcd
        bt
        app_update
        esp_adc
        esp_driver_i2c
        esp_driver_usb_serial_jtag
        esp_driver_uart
        esp_driver_jpeg
        esp_driver_ppa
        vfs
        esp_event
        esp_http_client
        esp_http_server
        esp_netif
        esp_timer
        esp_wifi
        esp-tls
        fatfs
        json
        nvs_flash
        mbedtls
        lwip
        mdns
        ${TESSERAE_NATIVE_REQUIRES}
)

# -D TESSERAE_NATIVE=1 is the one switch: it brings the sources above and says
# so to the code (NATIVE_UI), so an env that extends a native one and sets its
# own build_flags cannot end up with half of it.
if(TESSERAE_NATIVE)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE NATIVE_UI)
endif()

# Firmware #34: let SD cards that refuse CMD59 or time out on the SD status
# read still mount. The wrapped functions live in sdcard_lenient.c (see the
# comment there). Applied to every env: on a board without an SD slot nothing
# calls sdmmc_card_init, so the wraps are never pulled into the link.
target_link_libraries(${COMPONENT_LIB} INTERFACE
    "-Wl,--wrap=sdmmc_init_spi_crc"
    "-Wl,--wrap=sdmmc_init_sd_ssr")
