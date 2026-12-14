# LILYGO T5 4.7" E-Paper S3 V2.4 bring-up, 2026-12

Unit: T5 4.7" E-Paper S3, PCB `Screen-4.7-S3 V2.4 2024-12-03` (SKU H578),
ESP32-S3-WROOM-1-N16R8. Header `boards/lilygo_t5s3_epd47.h`, envs
`lilygo-t5s3-epd47` and `lilygo-t5s3-epd47-selftest`, kind
`lilygo_t5s3_epd47`.

## Why the Pro build does not drive it

This is the third row of the table in
`notes/lilygo-t5s3-pro-bringup-2026-10-28.md`: the EPD47 family's S3 board.
It has no TPS65185 and no PCA9535. The Pro build on it fetched its frame and
then failed in `par_port_init()`:

```
E (2809) epd_par: PCA9535 at 0x20 did not answer
E (2809) epd_par: panel power I/O: ESP_ERR_NOT_FOUND
```

and, before the fix in this branch, panicked and restarted every sleep
interval. epdiy's `lilygo_board_s3` is not this board either: it is the Pro's
PCA9555 + TPS65185 path.

## Pin map

Every pin appears in two independent sources that agree: LilyGo's own
[LilyGo-EPD47](https://github.com/Xinyuan-LilyGO/LilyGo-EPD47/tree/esp32s3),
branch `esp32s3` (`src/ed047tc1.h`, `src/i2s_data_bus.c`, `src/utilities.h`),
and Tactility's port of this exact board,
[TactilityProject/Tactility#668](https://github.com/TactilityProject/Tactility/pull/668)
(`t5s3_epd.cpp`, the board's `.dts`).

| Signal | GPIO |
|---|---|
| 74HCT4094 data / clock / strobe | 13 / 12 / 0 |
| CKV | 38 |
| STH (i80 D/C line) | 40 |
| CKH (i80 WR, pixel clock) | 41 |
| D0..D7 | 8, 1, 2, 3, 4, 5, 6, 7 |
| Battery (ADC2 ch 3, 1:2 divider) | 14 |
| I2C: GT911 0x5D, PCF8563 0x51 | SDA 18 / SCL 17, touch INT 47 |
| microSD (SPI) | CS 42, MOSI 15, MISO 16, SCLK 11 |
| Button | 21 |

4094 outputs in push order: OE, MODE, scan direction (always 1), SPV, -V
enable, +V enable, power disable, LE.

Both sources give the i80 peripheral `{D6,D7,D4,D5,D2,D3,D0,D1}` and pack a
row's first pixel into the low bits of each byte. That is the same wiring as
`parallel_epd_gray`'s convention (bus bit i -> Di, leftmost pixel on D7:D6)
with the pins listed D0..D7, so the row packing is unchanged.

## Driver

`parallel_epd_gray` gains a third control path, `EPD_PAR_CTRL_HCT4094`:
LE and SPV become register pushes, the supply sequence is LilyGo's
`epd_poweron/epd_poweroff`, the frame start and end are Tactility's (MODE and
OE are raised and dropped per pass), and the last row is latched and driven
at the end of each pass, as both references do. CKV stays a GPIO.

The register push, power on/off and frame start/end closely follow
Tactility's `push_register`, `t5s3_epd_power_on/off` and
`start_frame`/`end_frame` (`Drivers/lilygo-t5s3-epd-module/source/t5s3_epd.cpp`,
LGPL-3.0-or-later) and LilyGo-EPD47's `src/ed047tc1.c` (GPL-3.0), both
descended from epdiy (LGPL-3.0-or-later). This firmware is
AGPL-3.0-or-later, which both licences allow; the driver's header comment
credits them.
`EPD_PAR_STH_ON_DC` puts STH on the i80 D/C line with a command phase, as
both references do. `lcd_cmd_bits = 10` on an 8-bit bus rounds up to two
bytes, so the phase is two bus cycles (two CL clocks with STH high), not ten. Bus clock 10 MHz (LilyGo's) to start.

## Result

1. `lilygo-t5s3-epd47-selftest` (2026-12-08, one V2.4 unit): the panel port
   and supplies come up with no errors, the scrambled sheet is up about 1.5 s
   after start, and the ordered sheet 45 s later shows the 16 bars black to
   white, left to right. No `row DMA never completed`.
2. Production build (2026-12-08, same unit), built with
   `-DTESSERAE_DEVICE_KIND=\"lilygo_t5s3_pro\"` because the bench server does
   not know `lilygo_t5s3_epd47` yet, flashed over the Pro build without erasing
   NVS: joins Wi-Fi, fetches the 259200-byte frame, paints it in about 1.3 s
   (`paint done in 1266 ms`), stores the ETag and answers later wakes with 304
   and no paint. `battery=4220 mV (100%)` on USB: the ADC2 read works with Wi-Fi
   up. Plugged into a USB host, the board restarts every 10 s instead of deep
   sleeping, as every build does on USB.

If the greys are uneven, raise the row hold first (`EPD_PAR_PASS_SETTLE_US`,
`EPD_PAR_LAST_ROW_US`, the bus clock) before retuning the matrix.

3. Same unit against a server carrying `hardware/lilygo/t5s3_epd47.json`
   (2026-12-08): the build with its own kind reports `lilygo_t5s3_epd47`. A
   board that first registered under another kind keeps that kind on the
   server (it is stored at registration); switching the device record's
   `kind` to `lilygo_t5s3_epd47` kept its id and token, and the board went on
   fetching (304) and reporting status (200) with no re-registration.

4. Keys (2026-12-08, same unit): the board has RST, STR_IO0 and SENSOR_VN.
   SENSOR_VN is the user key on GPIO21 (`BOARD_BTN_RIGHT_PIN`). With a
   `-DDEV_FORCE_SLEEP` build on USB the board deep-sleeps 60 s on the timer
   (`wakeup_cause=4`); a press on SENSOR_VN while asleep wakes it on ext1
   (`wakeup_cause=3`), logs `woke on 'right' button`, the server answers the
   event with 200 and the board fetches and paints the new frame. STR_IO0 is
   BOOT on GPIO0, the 74HCT4094 strobe, so it is not mapped.

   With SENSOR_VN mapped as `right`, the board has no `refresh` key, so the
   hold for BLE maintenance or a factory reset (`BOARD_BTN_REFRESH_PIN`) is not
   available on it. Wi-Fi or server changes go through serial setup or a
   reflash with an erase.
