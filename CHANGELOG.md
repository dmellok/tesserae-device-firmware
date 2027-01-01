# Changelog

All notable changes to this project will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/).

## [Unreleased]

### Added
- The original 10.1-inch Guition JC8012P4A1 V1 can receive signed firmware updates over Wi-Fi. Install the V1 release once over USB, then use **Settings → Firmware** or enable automatic updates for the screen. Check the panel version first. V2 and V3 use different displays.

### Fixed
- Fixed Bluetooth setup and Wi-Fi repair failing to verify a self-hosted HTTPS server when the display started without a valid clock.
- The standard reTerminal Sticky and E1003 firmware now leaves 36,120 more bytes of internal RAM available for Bluetooth setup and maintenance. On Sticky this fixes a failure where the QR code appeared but Companion could not find the display.

## [1.78.0] - 2026-12-30

Control panels can draw a widget's native face: list items placed freely that ease and fade on a lit screen, with cut-out pictures. The reTerminal E1003 draws its Native Screen in 16 solid greys. Use Tesserae server 0.586.0 or later to add native faces.

### Added
- Control panels can place the items of a list freely, by position or by bearing and distance, keep each item by its identity, and on a lit screen ease it to a new place and fade a new one in and an old one out; paper takes each change at once. Pictures can be drawn as cut-outs, and digits can share one width. This is what a widget's native face is drawn with: the renderer is at tesserae-native ac45d2e. All of it is opt-in, and a scene without it is drawn as before. Not yet seen on a glass.

### Changed
- reTerminal E1003: a Native Screen is drawn in 16 solid greys, and a change made by touch settles with the panel's full-quality refresh. The board tells the server how many greys it draws.
- Guition ESP32-S3-4848S040: the backlight is driven at 20 kHz, not 150 Hz. At 150 Hz a camera pointed at a dimmed glass saw a dark band across it (at 6 percent the top two fifths were a quarter darker than the rest); at 20 kHz the glass is even and still dims step by step down to 3 percent. Seen on one unit through a camera. The same unit, read through its serial log and that camera, settled the rest of what the board file had left open: the picture is the right way up, the colours are in the right order, each colour's ramp rises evenly, the touch controller answers, and the board joins Wi-Fi, checks in and draws its scene from flash. Whether a touch lands under the finger has not been tried by hand. The panel's clock stays at 12 MHz (45.6 pictures a second): at 16 MHz the picture was as clean but lists, slides and small animations were slower or less even, because the panel then reads more out of the memory the page is copied through. The board file has the numbers.
- A lit glass says in its log how what is written straight onto its panel went (the sheet, a playing camera, and a page's slide on a board whose panel does not move the slide itself): `straight: N steps onto the glass in M ms (R a second)`, with how many of the panel's readings showed a new step and what a step cost to copy. These steps are no repaint of LVGL's, so the `motion:` and `gesture:` lines counted none of them and a slide could not be measured from the log.

## [1.77.0] - 2026-12-28

The reTerminal Sticky can wake on a button press alone. On the E1003, a dashboard update can now leave unchanged parts of the screen alone. Use Tesserae server 0.582.0 or later for the new device settings.

### Added
- Turn off the status LED on reTerminal E1001–E1004 and PaperMono from the next wake. Default is on. Power and charge lamps are separate (#37).
- reTerminal Sticky can play a short, opt-in Home Assistant buzzer alert on a status check-in (dmellok/tesserae#819).
- reTerminal Sticky can skip the empty SD slot check on each wake. Probing stays enabled by default (#168).
- reTerminal Sticky accepts a button-only wake mode. Touch still works in the button wake window and while awake. The touch controller powers down during sleep (#166).
- Optional `WIFI_TX_POWER_DBM` build setting for panels close to the access point. The default is unchanged. Thanks to Depechie for the diagnosis (#87).

### Fixed
- On the reTerminal E1003, repeated dashboard patches skip pixels already displayed. A volume change can now refresh just the number even if the patch also contains earlier clock or sensor updates. Changes in one patch still share a single refresh.
- Wi-Fi outages on paired panels use shorter connection attempts on timed retries. A phone that automatically joins the recovery portal can no longer keep it awake indefinitely. Logs include the wait per attempt (dmellok/tesserae#270).
- Small dashboard changes spread across a reTerminal Sticky can refresh together without a full flash when the controller has a valid shadow and can draw the changed tones. A missing frame, unsupported greys and periodic cleanup still use full refreshes (dmellok/tesserae#821).

### Experimental features

- **E1002 custom waveforms are off by default.** A custom waveform can permanently damage a panel and void its warranty. The E1002 uses its stock waveform unless a compatible server offers a table and confirms the opt-in for that refresh. The firmware also checks the panel, temperature, refresh budget and table before painting.
- The experimental `seeed-reterminal-e1003-native-ble-photo` build lets a reTerminal E1003 switch between a server-managed Native Screen and manual Bluetooth Photo transfers without reflashing. It retains the 64 KiB data cache. Like other Bluetooth Photo builds, it disables automatic OTA. This manual build is separate from the standard E1003 image in the flasher.

<details>
<summary>E1002 safety checks, bench results and credits</summary>

Custom waveforms on the reTerminal E1002 (experimental, at your own risk): a faster full refresh and a partial refresh, when the server offers a waveform table and its operator has opted the panel in (Tesserae server "Custom waveforms" switch plus the per-display opt-in). A custom waveform can permanently damage an e-paper panel and voids its warranty. Without an offer the firmware paints exactly as before. With one, it reads the controller temperature and the stock waveform set back from the panel, and uses the offered table only when that set is the one the table was built from, the controller is at 20 to 30 C, fewer than 10 custom refreshes have run since the last stock one, the previous custom refresh finished and, for a partial, the frame on the glass is the one it edits. Every table also has to pass a gate on the device (`src/s6_lut.c`): charge balanced per slot, no pattern that hangs the controller, registers equal to the panel's own stock values, no VCOM swing unless it is the panel's own untouched timeline, no live row after a dead one. Anything else, a power loss included, ends in a stock refresh. Measured on one E1002 at about 22 C, judged by eye: 22.4 s against 29.1 s, held pixels clean. Only the timed and button wake path uses it; Stay awake, decks, albums and the relay paint with the stock waveform. Bench builds `seeed-reterminal-e1002-lutprobe` (read only), `-lutprobe-paint`, `-lutprobe-experiment` and `-lutprobe-counter` (a 0 to 30 counter with 0.95 s two-state updates) are not in the CI or release matrices. Format, recipes and safety rules from "E-paper LUT research" by Jonas Niesner (https://github.com/jonasniesner/epaper-lut-research), with findings by Nic Limper; found here: on this controller a row with a zero repeat count ends its block, and the E1002's stock set swings VCOM in one row, without which an empty slot holds its pixels.

</details>

Thanks to @charmmmz for the E1003 refresh improvements and the combined Bluetooth Photo build.

## [1.76.0] - 2026-12-28

### Added
- [Seeed XIAO 7.09" ePaper DIY Kit](https://www.seeedstudio.com/XIAO-ePaper-DIY-Kit-7-09inch-Color-ePaper-Display-p-7074.html) (EE02, GDEB0709E01). Choose `seeed-ee02-709` in the [browser flasher](https://tesserae.ink/flash/?device=seeed-ee02-709) and pair over Wi-Fi with a server that supports `seeed_ee02_709`. The 13.3" EE02 uses a different build. Flashing replaces Seeedash.
- The setup portal and first 1200×1600 Spectra 6 refresh were confirmed on one kit. For further testing, the source includes a separate `seeed-ee02-709-selftest` target for developers to check all six colours without a network.

## [1.75.0] - 2026-12-26

### Changed
- The log now says what touch will do in the sleep that follows. A tap-wake sleep logs `tap sleep: INT=1 before sleep (idle), joins the ext1 wake mask` once the touch line is seen idle (GT911 and FT6336), and a reTerminal Sticky going to sleep with touch off, or in quiet hours, logs `touch disabled: off for this sleep, digitiser rail latched low; no touch wake`. Both paths used to log nothing, so a device log could not tell a sleep with the tap wake armed from one with touch off. Logging only: nothing about the sleep itself changes. Built, not tried on a board.

- reTerminal Sticky with the earlier controller (SSD1677): the short waveforms of the fast partial refresh are put together by a rewritten builder (`fast_lut_build()` in `src/panel/drivers/ssd1677_gray.c`) that works from the register's layout by name. The waveforms it loads are byte for byte the ones loaded before, so nothing changes on the glass.

- Experimental Bluetooth Photo builds for reTerminal E1001, E1003, E1004 and Sticky now request a faster link. Compatible senders can also use lossless compression and keep up to 16 packets in flight. Existing senders keep their original transfer format and acknowledgement behavior.

### Fixed
- An empty card slot is tried once per wake instead of twice. On a board with no card-detect line (the reTerminal Sticky) the firmware cannot tell an empty slot from a slow card without trying, so it makes three attempts, and it did so twice at every wake, once for offline decks and once for offline albums, a bit under half a second each. A mount that fails is now remembered for the rest of that wake: the second caller returns at once and the log says `mount skipped: the earlier attempt this wake failed`. Nothing is kept across deep sleep, so a card put in later is found at the next wake. Built, not tried on a board.

## [1.74.0] - 2026-12-19

### Added
- reTerminal Sticky with the later controller (SSD2677): a control panel drawn by the device is now printed in four greys and updated by partial refresh, as on the earlier controller. Until now it was cut to black and white there, because the controller's own partial waveform has no way to leave a pixel alone and turned the greys of the whole glass dark or pale. The driver now loads a short waveform of its own into the controller's registers, in which an unchanged pixel is not driven at all, and confines the scan to the changed rectangle with the controller's partial window. A changed pixel goes to black or white in 14 frames and a grey is then made from white by a pulse of 2 or 4 frames. Measured with a camera on one unit at 27 C: a black and white change in 190 ms, a grey on white in 86 ms, a row with all four levels in 320 ms (a whole refresh is 1.4 s); all sixteen changes between the four levels land within about 0.07 of the levels a whole refresh gives, taking black as 0 and white as 1, over three partials in a row; and pixels that are not asked to change stay put, inside the rectangle and outside it. The waveform mode does not read the panel's VCOM voltage from the controller's memory, so the controller measures it once per device, which adds 5 seconds to the first whole refresh, and the result is kept in NVS. Seen on one unit, at 27 C and warming from 15 to 26 C: outside 18 to 32 C a partial is a whole refresh instead. `-DEPD_SSD2677_GREY_PARTIAL=0` puts back the black and white behaviour. A frame from the server is printed as before, by whole refreshes. The table layout was worked out on the bench; that the controller takes a table at all is known from the E-paper LUT research project on Spectra 6 panels.
- A serial bench for the Sticky's panel, the env `seeed-reterminal-sticky-bench` (`src/panel_bench.c`): raw commands, register reads, BUSY timing, coded pixel streams, and the real driver's whole and partial refresh, driven by lines on the console. It refuses the commands that program a controller's one-time memory. Outside the CI and release matrices.
- Elecrow CrowPanel 7.0 (the Basic one, DIS08070H), a 7" 800 x 480 lit touch glass on an ESP32-S3 with 4 MB of flash, as the env `elecrow-crowpanel-70` (and `elecrow-crowpanel-70-selftest` for colour bars). Experimental and not seen on a unit: written from Elecrow's schematics and examples for board version 3.0, and it builds. It is not the CrowPanel Advance 7.0, which is wired differently and keeps its own build. It shares the Waveshare ESP32-S3-Touch-LCD-4's driver, with a backlight on a pin. Board version 3.0 added a PCA9557 that holds the touch layer's reset and interrupt lines: the driver finds it by its address and takes the touch layer through Elecrow's reset steps before speaking to it, and carries on without one, as on the older versions, which by their schematics have the picture on the same pins. Four megabytes hold one copy of the firmware and the scene, so there are no updates over the air: a new version goes on by cable. A first unit has to settle whether the picture is steady and its colours right, whether the backlight comes on and dims, and whether a touch lands under the finger. Speaker, card and the GPIO socket are not used. Built and published by each release, so it is offered in the browser flasher (experimental). Needs a server with the `elecrow_crowpanel_70` kind.
- LILYGO T5 4.7" E-Paper S3, PCB "Screen-4.7-S3 V2.4" (the EPD47 family's S3 board), experimental: build `lilygo-t5s3-epd47` (kind `lilygo_t5s3_epd47`). The T5 S3 Pro's glass, but with no PMIC and no I/O expander: LE, SPV, OE, MODE and the panel supplies are outputs of a 74HCT4094 shift register, so `parallel_epd_gray` has a third control path for it (`EPD_PAR_CTRL_HCT4094`), with STH on the bus's D/C line (`EPD_PAR_STH_ON_DC`). Pins agree between LilyGo's own LilyGo-EPD47 (branch esp32s3) and Tactility's port of this board. Battery on ADC2 channel 3 through a 1:2 divider. The register push, the panel power sequence and the frame start and end follow Tactility's driver for this board (LGPL-3.0-or-later) and LilyGo-EPD47 (GPL-3.0), both from epdiy. Verified by the contributor on one unit: the self-test sheet, a production fetch and paint, the battery read with Wi-Fi up and a wake from the key; on a new unit flash `lilygo-t5s3-epd47-selftest` first. Needs a server that knows the kind (`hardware/lilygo/t5s3_epd47.json`).
- LILYGO T5 4.7" E-Paper S3 V2.4: the user key on GPIO21 (silkscreened SENSOR_VN) wakes the board and is reported as `right`, so a deck can turn its pages with it (link the last page's `right` back to the first; the board has no other key). BOOT (STR_IO0, GPIO0) stays the 74HCT4094 strobe. With no `refresh` key there is no hold for maintenance or a factory reset on this board. Verified by the contributor on one unit: a press wakes the board from deep sleep, the server takes the `right` event and a new frame is painted.
- Control panels gain a colour wheel (`"kind": "wheel"` on a `hue`), a spin whose speed follows a level (`"speed_key"`, `"period_at_100"`), a number that follows the finger on a level bar (`"preview"`), a bar that rests while a separate switch is off (`"power_key"`) and elapsed and total times under a playback bar (`"times"`): the renderer is at tesserae-native 2ba78e6. All are opt-in, and a scene without them is drawn as before. A wheel keeps up to 144 KiB while its page is built.
- Xteink X4: all seven buttons are reported, each under its own name. Below the screen, left to right: `back`, `refresh` (Confirm), `left`, `right`; on the side, top to bottom: `up`, `down`; and Power as `power`. The six keys other than Power sit on two resistor ladders and are read by voltage band while the reader is awake, so only Power wakes it from deep sleep: set **Button wake window** to use the others after a wake. Holding Power still does maintenance and factory reset. Tried by its author on one X4 on USB power; waking on battery was not tried. **Power used to be sent as `right` and is now sent as `power`.** A server from 0.579.0 advances the rotation on `power` by default, as before; on an older server add `"power": "rotate_next"` to the device's button map. A map that bound `right` for the Power key should move that to `power`, since `right` is now the front Right key.

### Fixed
- reTerminal Sticky with the later controller (SSD2677): greys are printed at 15 C and below. A whole refresh in the cold chose a waveform that has only two tones on the unit measured, so dark grey came out white and light grey black. The four-grey waveform is now used at every temperature. In the cold its greys are darker than at room temperature (dark 0.10 and light 0.35 at 11 C against 0.31 and 0.65 at 24 C, with black as 0 and white as 1), and all four levels stay apart. Measured with a camera on one unit warming from 11 to 23 C.
- reTerminal Sticky with the earlier controller (SSD1677), control panels drawn by the device: the light grey of a partial refresh could come out almost black. Whatever the short waveform drove in its last frame, the controller went on driving until its voltages came down, so a grey pulse that ended on the last frame was several times too long, by an amount that depended on what the firmware did next. The grey waveform now ends with a frame in which nothing is driven. Measured with a camera on one unit at 27 C, with a whole refresh's black as 0 and white as 1: light grey 0.74 to 0.80 (whole refresh 0.80) where it had been 0.09 to 0.15, dark grey 0.27 to 0.33 (0.37). The step before it runs 32 frames and ends the same way when greys follow (24 left black to white at 0.82 at 15 C; 32 gives 0.91 there and 0.99 at 24 C, for 41 ms), so the dark grey no longer depends on the size of the rectangle, and 12 frames when nothing follows. A dark grey asked for on a pixel that is already black still comes out too dark.
- reTerminal Sticky, both controllers: a partial refresh no longer walks the frame pixel by pixel for every plane it sends. On the earlier controller an update of three quarters of the glass took 1.9 s, of which 0.2 s was the panel; it now takes 0.8 s, and a button 173 ms instead of 198.
- A panel that will not come up no longer restarts the board over and over. Every paint asked for the panel's port with a check that panicked on failure, so a board whose panel power did not answer (a T5 4.7" S3 V2.4 running the T5 S3 Pro build: `PCA9535 at 0x20 did not answer`) fetched its frame, panicked, restarted and did it again each minute. The failure is now logged and reported on `/status` as a paint failure (`init_failed`), the paint is skipped without keeping the frame's ETag, and the board sleeps as usual. The bench self-tests halt with the reason. A board set to draw its own screen (native UI) falls back to the frame cycle for that wake, so the failure reaches the server on `/status` (which can switch the board out of native mode) and the board sleeps the firmware's usual way, with its key and touch wake armed.
- Large photos could be missing from a Native Screen on the reTerminal E1003 or Sticky when there was too little memory for a second copy. The E1003 also leaves about 1.25 MiB more for pictures unless the scene requests a black-and-white A2 preview. If that preview does not fit, the screen uses quick greys.
- Text on a control panel could be left using an icon fallback font that had been freed after its scene was loaded again. The renderer clears the link when a font is reused.

## [1.73.1] - 2026-12-14

### Fixed
- A touch panel drawing a control panel on battery (reTerminal Sticky and E1003) can take a firmware update again. The screen went to sleep 25 seconds after a wake when the server had not been heard in full, and a firmware download, which comes before everything else the panel asks for, takes about a minute: the sleep cut it, at every wake, so the panel stayed on its old firmware and tried again each time. While the download ran the page's pictures were not fetched either, so after 9 seconds the page was printed without them, with a flash of the whole glass. Now neither wait counts down while an update is being downloaded, for up to 10 minutes. Built, not tried on a board.
- Guition ESP32-S3-4848S040: the picture is the right way up. The board was written without a unit and turned the picture half a turn, as ESPHome's model does; a first unit showed it upside down, with touches landing where the right-way-up picture would have them. The picture is no longer turned and touch is left as it was. Reported from one unit; built, not seen again after the change.

## [1.73.0] - 2026-12-14

### Added
- Elecrow CrowPanel Advance 7.0, a 7" 800 x 480 lit touch glass on an ESP32-S3, as the env `elecrow-crowpanel-advance-70` (and `elecrow-crowpanel-advance-70-selftest` for colour bars). Experimental and not seen on a unit: written from Elecrow's examples and schematics, and it builds. It shares the Waveshare ESP32-S3-Touch-LCD-4's driver, which now also drives a panel that needs no set-up commands. The backlight and the touch reset go through the board's helper, found by its address: a PCA9557 on board version 1.0 (light on or off) and a microcontroller from 1.2 on. Versions 1.2 and 1.3 answer alike and take different commands, so the build speaks 1.3's (which 1.4 and 1.5 share) and a 1.2 board needs `-DCROWPANEL_ADVANCE_V12`. Speaker, microphone, card and buzzer are not used. Built and published by each release, so it is offered in the browser flasher (experimental) and takes signed firmware updates over the air. Needs a server with the `elecrow_crowpanel_advance_70` kind.
- Guition ESP32-S3-4848S040, a 4" 480 x 480 lit touch glass on an ESP32-S3 sold as a wall switch, as the env `guition-esp32s3-4848s040` (and `guition-esp32s3-4848s040-selftest` for colour bars). Experimental and not seen on a unit: written from the pins and start-up commands ESPHome publishes for the board, and it builds. It shares the Waveshare ESP32-S3-Touch-LCD-4's driver, with a backlight on a pin, no helper chip and the console on UART0, since the chip's USB pins carry the touch bus and a line of the picture. A first unit has to settle which way up the picture is, whether a touch lands under the finger, the colours, and whether the backlight dims without flicker. The relays are not used. Built and published by each release, so it is offered in the browser flasher (experimental) and takes signed firmware updates over the air. Needs a server with the `guition_esp32s3_4848s040` kind.
- The original Guition panel now has a dedicated ESP-Hosted 3.1.0 host profile for units with C6 firmware 3.1.0. The C6 firmware stays in place. D1001 and Guition V3 keep their existing host library.
- Experimental USB builds for the original Guition JC8012P4A1 display on an ESP32-P4 v1.3. Use `guition-jc8012p4a1-v1-selftest` for colour bars and five touch targets, `guition-jc8012p4a1-v1-linktest` to also check communication with the C6, or `guition-jc8012p4a1-v1` for a native panel with a matching server profile. V2 and V3 panels require different display settings. No automatic updates are offered for V1. Its touch controller can answer late after its firmware is loaded, so the build waits up to about 300 ms for it and resets it once if the first load fails.
- A bar on a control panel can have a thumb (`"thumb"` on a `bar`), lying or standing as a fader: the renderer is at tesserae-native 120a684. A scene without one is drawn as before.
- Guition JC8012P4A1, a 10.1" 800 x 1280 lit touch glass on an ESP32-P4 (revision 3, 32 MB PSRAM, 16 MB flash) with an ESP32-C6 beside it for Wi-Fi, as the env `guition-jc8012p4a1` (and `guition-jc8012p4a1-selftest`). It draws its own page with the renderer, as the reTerminal D1001 does: the JD9365 panel on two MIPI-DSI lanes at 60 Hz, set up with the 200 commands the board ships with, laid on its side (its first corner is the glass's bottom left, so it turns the other way from the D1001's); GSL3680 touch at 0x40, given its firmware at each start; the backlight a PWM pin; Wi-Fi through ESP-Hosted over SDIO. The env must build for revision 3 (`esp32-p4_r3`, `CONFIG_ESP32P4_SELECTS_REV_LESS_V3=n`), and its PSRAM runs at 250 MHz, which only revision 3 takes; at 200 a list flung went at 14.8 pictures a second, at 250 at 16.6. Built by CI; not in a release, the browser flasher or over-the-air updates yet, and the server has no kind for it. Flashed by hand: esptool 5.7 works where PlatformIO's 5.1.2 stub fails on this chip, with the app at 0x20000. Brought up on one sample (V3, P4 v3.2) through its serial log and a webcam; the touch mapping is not yet confirmed by hand.

### Fixed
- A touch panel drawing a control panel (reTerminal Sticky and E1003) keeps **Touch off** in quiet hours. The native screen arms its tap wake whatever the touch setting says, so it woke to a finger all night. The server's check-in reply now carries `touch_quiet` inside such a window, and the panel sleeps with the touch controller parked; a key still wakes it. Needs a server that sends the key. Built, not tried on a board (#157).
- The "Wi-Fi unavailable" screen gives both retry paces ("every 12 minutes, then every 30 after 2 hours"). It is painted once, and went on saying 12 minutes after the retries had slowed (dmellok/tesserae#270).
- Seeed reTerminal D1001: a picture shown in two places of two sizes (a cover in a tile and on the page it opens) is no longer scaled up from the small one. The board kept one size a key was asked at, the last, and the small picture, arriving after the large was asked for, was brought up to the large size and shown blurred in the large place. Now each size a key is asked at is kept, and a picture smaller than its place is fitted to the smallest of its key's places it fits in; a picture the size of one of them is shown as it came.
- The renderer scales a page by its exact share of the glass, where it rounded to a whole percent: on the reTerminal D1001 that was 167 for 166.67, so a page reached a few pixels past the glass, and pictures came to widths the chip's JPEG decoder cannot take and were decoded by the CPU instead. A picture that replaces another now fades in over it rather than over nothing, which showed as a blink each time a still was asked for again. Renderer at tesserae-native 9772f56 (#40).
- A rolling title whose words come from a value goes round at its reading pace again. The renderer set a title's pace after its words, and LVGL keeps the pace a roll started with, so each title went round in the time worked out for the one before; after a restart the first title, which replaced an empty line, went round in 2 seconds. Seen on the D1001 after its update to 1.72.0. Renderer at tesserae-native 5df3815 (#36).
- A wake by a key on a board with touch and keys (reTerminal Sticky and E1003, M5Paper, M5Paper Mono) takes taps again. Only a touch wake started the touch controller, so after a key press no tap registered until the next timed wake. The device also stayed awake for the touch linger and then the button window, one after the other, and turned Wi-Fi off between them, so a second key press in the window could not fetch its page. Now a key wake keeps one window, the button window, in which taps and key presses both work with Wi-Fi up, and a tap starts the countdown again like a press (#138).
- The renderer at tesserae-native d4f5240 (#37, #38, #39). A picture shown in two places of two sizes (a cover in a tile and on the page the tile opens) shows whole in each, where the tile showed the middle of the larger one. A redraw inside a card with rounded corners no longer draws the page under it again. A box can shade with `fill_to_opa`. From #37: another panel opens on its first page; a question asked on one panel goes with it; a key with `do` sends the value it set, and a held key does nothing on a tap; the timer card's start key is always on the card; a key among keys is lit as the finger lifts; a counting number goes through whole numbers; a snapping row moves one child a swipe; a Lock key locks again with one press after the code; cameras under a picture opened to the whole glass stop asking. Found by a shakedown with touches played to a Waveshare ESP32-S3-Touch-LCD-4 and a camera watching it.
- Cameras on one page share the road for pictures by their pace. Pictures were fetched in the order they were asked for, so when the road could carry less than a page asked, every camera had the same share whatever its pace: on the Waveshare ESP32-S3-Touch-LCD-4, with cameras at 30, 15 and 5 frames a second and a printer's at 15 on one page, the one at 30 had 2.8 a second and the one at 5 had as many. Now each picture has one ask waiting (a newer one takes its place), and the next fetched is the one most overdue for its own pace, read from the scene's `live`; a still goes first. Not yet measured on a board.
- A picture is no longer refused because twelve asks were waiting. When one fetch hung, the queue filled with each camera asking again and the log said "picture ... could not be asked for" for every one; now a second ask for a picture at the same size replaces the first. A key asked at two sizes (a cover in a tile and on the page it opens) is two asks, so both places get their own.
- An action whose kept connection the server had closed is sent once more on a new one. The request had not left the board (the write was refused with "connection reset"), so nothing was done and the tap was lost. A failure after the request has gone out is still not tried again.

### Changed
- Guition JC8012P4A1, measured with the smoothness bench (11 Dec 2026): a list flung went from 14.8 to 19.2 pictures a second, dragged from 16.1 to 20.9, a snapping row from 36.6 to 40.6, a spinning icon from about 8 to 11, a live camera in a box with rounded corners from 6.1 to 27, and four cameras on one page from 3.3 to 4.4 each. Slides (about 380 ms) and a graph read along (about 30) did not change. Read off the board's serial log, not looked at by eye.
- On an ESP32-P4 board (the reTerminal D1001 and the Guition) the share of a large change turned onto the glass by the pixel accelerator settles by itself, where it was half. After each turn it goes up a percent if the accelerator finished first and down one if the core waited for it more than 300 µs, between 20 and 80 percent; the log says where it is at each change of 4. On the Guition, at PSRAM 250 MHz, it settled at 72 to 76 percent. Not yet run on the D1001, where the fixed half was measured best.
- On an ESP32-P4 board a picture decoded by the chip's JPEG decoder goes into memory that is not cleared first: the decoder writes all of it, and clearing a megabyte of PSRAM was most of the time. A camera's frame on the Guition went from 21 ms to 7.3 to decode, and a live camera in a rounded box from about 20 to 27 frames a second. Not yet run on the D1001.
- The JD9365 panel's driver counts the panel's readings, so the `motion:` line on the Guition says how many showed a new picture. The `motion:` line also says how much of the copying was moving a scrolled list in the band (the renderer's `glass_moved`).
- The renderer at tesserae-native b47a10b (#41): a camera in a box with rounded corners goes straight to the glass, its corners laid on in the colour behind the box, where it was drawn by LVGL at each frame. It falls back to LVGL when what is behind the box is not one flat colour. Like any camera that goes straight to the glass, it shows an empty box for a moment when its page slides back in.
- Seeed reTerminal D1001: smoother, measured on the board with the smoothness bench (11 Dec 2026). A large change is turned onto the glass by the pixel accelerator and the core together, each about half of its columns, the accelerator in the background; the accelerator reads and writes in bursts of 128 bytes where it was 64. A list dragged went from 12.6 to 15.8 pictures a second and flung from 12.2 to 14.2; the turn of a whole list from 46 ms to about 28. The DSI bridge's underrun flag stayed clear through the bench with the longer bursts. A small change (up to a quarter of the glass) no longer waits for the panel to finish reading a frame before it is copied: the board works out which row the panel is reading from when the last frame ended and how long a frame takes (19.7 ms, measured), and copies at once unless the reading would pass through the change's rows meanwhile, when it waits only until it has. Of 150 small copies about 120 went at once, and the wait fell from about 11 ms to 1: one spinning icon went from 30 to 44 pictures a second. Not yet looked at on the glass for a frame that shows half a change.
- The renderer draws a finger's reading along a graph again only where the reading was and where it goes (tesserae-native #40, 9772f56). On the D1001 a graph read along went from 9.5 to about 25 pictures a second.
- Waveshare ESP32-S3-Touch-LCD-4: a list that scrolls is moved on the panel, not drawn again. At each step the board moves the pixels that stay in view, in its page and in the frame the panel shows, and the renderer draws only what came into view and what lies over the list (the renderer's `glass_moved`, tesserae-native #38). A list flung or dragged went from about 21 to about 40 frames a second. A step too small to be worth it (under a quarter of the glass) is drawn as before, and so is any scroll over a picture or gradient. `_lab_move` (true or false) turns it off for a comparison.
- A `motion:` line in the log after each run of repaints on a lit board: frames a second, how many of the panel's readings showed a new picture, the time between pictures (middle, 95%, worst), and what a picture cost (drawing, waiting for the panel, copying) and how many pixels it changed. `(finger)` marks one a finger moved. The Waveshare 4 counts the panel's readings; a board that cannot says so.
- Waveshare ESP32-S3-Touch-LCD-4: every ordinary allocation lives in PSRAM however small, as on the reTerminal D1001 since 1.72.0. A page's small objects were kept on the chip, and with four cameras playing the chip's own memory held at about 5 KB free, its largest block 4 KB. The 64 KB reserve for what must be on the chip stays. Not yet measured on a board: what it does to the time a page takes to build is to be read off the log.
- The ten-second `glass:` line says "a picture into the page in" for what it said "a picture taken in": the UI's own part, a few milliseconds. It now also says how long a picture took from the renderer's ask to the UI, how much of that it waited for its turn and how much was the fetch.
- XIAO ePaper 7.5" (the TRMNL 7.5 OG DIY kit), black and white and three-colour: the three keys follow the EE02, EE04 and EE05, KEY1 refresh, KEY2 left and KEY3 right, where they were left, right and refresh (#140, from #102). A board on 1.69.0 to 1.72.0 finds its keys doing different things after the update, and the three-second hold for maintenance or factory reset moves from KEY3 to KEY1. Actions set in the server's button map stay with the names left, right and refresh, so they move to the new keys.

## [1.72.0] - 2026-12-10

### Added
- Seeed reTerminal D1001: built and published by each release, so it is offered in the browser flasher (experimental) and takes signed firmware updates over the air like the other release boards. Its TLS buffers are in PSRAM, as the Waveshare 4 inch's had to be before an update could start there. The release's merged image puts the ESP32-P4's bootloader at 0x2000, where that chip reads it. A board flashed by hand before this needs one USB flash of a build from this release or later to start taking updates; its partition table is already the one with two app slots.
- Seeed reTerminal D1001: a page slides by the panel reading its frame from further along, not by the page being written onto the glass at each step. The panel's frame is two frames end to end in PSRAM (4 MB, where it was 2), and a patch to the copy of esp_lcd here lets the DMA that feeds the panel start each frame anywhere along them, taken between two frames, so no frame is half one step and half the next. A slide is then the coming page turned into the other frame once (51 ms) and a new place for each of the panel's frames: about 50 a second for the whole slide, where each step was the whole glass written again (about 18 a second, and steps could tear). Once the glass has been quiet a moment after a slide, the page is moved across to where the next slide the same way wants it; a slide the other way moves it first. Needs the renderer's `slide_begin`, `slide_step` and `slide_end` (tesserae-native #33, in the renderer at 14e0ffa). Seen on one sample, read off its serial log: the webcam does not see this glass, so how it looks has not been checked by eye.
- Every lit screen: a Restart key at the head of the screen's sheet, beside its name. The first tap asks (the key goes red and says to tap again), the second starts the board again a moment later, once "Restarting" is on the glass. The board restarts itself; the server is not asked. Before it starts again the board writes to its log how much memory it had (the whole heap and its least since boot, the chip's own RAM and PSRAM, each with its largest free block), so a restart for a board that ran short also says how short. The same numbers are kept across the restart and sent once on the next status, as `"restart"` (an id, `"asked": "sheet"`, when, and the numbers in bytes), until a status that carries them is accepted. It is not a failure, so it is not `diag`, and a server that does not know it ignores it. The renderer is at tesserae-native 49f7a4d (its feat/sheet-restart branch, which adds the `restart` host hook), on top of its main at b003b0b: that also brings a camera that stops while nobody is looking at the glass, and an opacity past 100 percent drawn as 100.
- The renderer at tesserae-native 14e0ffa, its main with #27 to #33. Besides the Restart key it brings: an opacity past 100 percent is drawn as 100, not about half; a camera stops while nobody is looking at the glass (dark, or resting on a page); and a live camera can ask for up to 30 frames a second, where the most was 15.
- Several cameras on one page play together. Each playing camera has a task of its own (up to four), and while more than one plays they share fairly: each takes a frame for each one the page asks for and is never more than two ahead. Only the camera that has the glass comes to the UI whole as it came; on the reTerminal D1001 the others go to the chip's JPEG decoder, as every picture does there, and elsewhere they are decoded on the network side. With four cameras on one page, each a 960 x 540 sample sending 30 a second: about 8.4 frames a second each on the Waveshare ESP32-S3-Touch-LCD-4 (no repaint longer than 28 ms), and about 5 each on the D1001, where drawing the page is most of the time. The ten-second `glass:` line in the log counts frames by camera when there is more than one.
- Serial setup has a `light` command: `{"tesserae":"setup","cmd":"light","level":20}` caps a lit screen's backlight at that percent of what its page asks for, until it restarts. It is for measuring the glass with a camera that a bright screen would blind. See `docs/serial-setup-protocol.md`.
- Seeed reTerminal D1001: a camera goes onto the glass in one pass of the pixel accelerator, scaled to its place and turned as it is copied, straight into the panel's frame. A 1280 x 720 camera with nothing over it went from 9 frames a second to 29 (99 ms a frame to 27) on a sample sending 30, and reached the glass in about 235 ms where it took 470 (seen through a webcam, which adds its own delay to both). Where something lies over the camera (a title, a card), only the rows under it go the old way, scaled, laid over and turned: with a label over it, 26 frames a second. With see-through cards over most of it, as on a printer's page, it stays at about 10, where laying the cards on is most of the time. Needs the renderer's `tn_glass_bare`.
- Seeed reTerminal D1001: the picture a camera's frame is scaled into is kept from one frame to the next, not made afresh for each (1.8 MB, 21 ms of every frame), and let go when the camera has stopped for 5 s.
- The renderer at tesserae-native ae043d8: on a lit screen a page that slides to the next, and the screen's sheet as it comes and goes, slide as pictures taken once, not as pages drawn again at every step; the sheet's level of light is the level the host is told; and the pull that brings the sheet is read from the finger itself, down in the top sixth of the glass and a tenth of its height down, where it had to begin in the top tenth and was lost over anything that scrolls.
- A lit screen that draws its own page has a sheet of its own, pulled down from the top edge of the glass: its panels to choose from, how bright the glass is, and its network, address, signal and firmware (the renderer draws it; the firmware gives it those words each minute, in the value `_sys`). Needs a server that knows the sheet's two actions for the panel and the level to be kept.
- Seeed reTerminal D1001: a playing camera has a task and a connection of its own, so the next frame is on its way while the last is shown, and a tap no longer waits behind a picture. With the network settings below a full-screen camera went from 5 pictures a second to 6 to 10 on one sample, on frames of 110 KB, and played for six minutes without a fault.
- Seeed reTerminal D1001: a 16 KB TCP window (the stock one is 5.7 KB). It is no larger because the link to the Wi-Fi chip reads each burst into one block of the chip's own memory and stops the board when there is no block that large: at 32 KB a playing camera stopped it inside two minutes. Each packet is copied out to PSRAM as it arrives (`CONFIG_LWIP_L2_TO_L3_COPY`), allocations over 2 KB go to PSRAM, and 64 KB is held back.
- Seeed reTerminal D1001: a camera is decoded and turned by the chip. A frame goes through the ESP32-P4's JPEG decoder (about 25 ms for the whole glass, where the software decoder took 240 when a frame's sides did not divide by 8) and every block of any size is turned into the panel's frame by its pixel accelerator (a whole page in about 40 ms, from 83). The screen also tells the server it can scale a picture (`fit=1` on its ask) and brings a smaller frame up to its place, so a server that knows can send a live camera in fewer bytes. Seen on one sample; the colours of the chip's decoder were not checked by eye.
- A lit native screen can be turned. The scene it is handed says how it hangs (`"_turn"`: 0, 90, 180 or 270, set for the screen on the server), and the page is laid out for the glass as it hangs, with the picture, a camera's rows and the touches turned to match. The panel goes on being addressed as it is made, so every lit board has it.
- Seeed reTerminal D1001: a whole page repaints in about 200 ms, where it took 890. The build had no speed optimisation, and the quarter turn into the panel's frame walked PSRAM against its grain.
- Seeed reTerminal D1001, experimental: build `seeed-reterminal-d1001` for the 8 inch 1280x800 touch terminal on an ESP32-P4, the first board here on that chip. A native control panel only. The panel (JD9365 on MIPI-DSI) is drawn lying down, a quarter turn from how it is made; touch is a GSL3670 through Seeed's driver, which is GPL-2.0-or-later and fetched for this build alone; Wi-Fi is the board's ESP32-C6 through ESP-Hosted 2.12.3; a board with no radio of its own is known by its base address. Seen on one sample (chip revision 1.3): picture, backlight, touch, the Wi-Fi chip, and the setup network. Not used yet: battery, audio, camera, card, clock, motion sensor, Bluetooth setup.
- The renderer at tesserae-native 3ab471e: on a lit screen a picture can open to the whole glass on a tap, the backlight fades between levels where it stepped, the light comes up from dark when another control panel takes over, a new picture fades in, and a question asked from an alert (the key that opens the door, on a door bell) stands over the alert.
- Waveshare ESP32-S3-Touch-LCD-4: a camera's frames are taken no faster than leaves the renderer a quarter of its time. Given 15 a second by the server, the board had its drawing core busy without a break: the watchdog complained every five seconds and touches waited. It now paces itself from what a frame costs it, about 11 a second, and the panel's interrupt and the DMA's run from the chip's own memory, not from PSRAM, which the picture is being read out of.
- A lit native screen plays touches its server sends, for filming a page with no hand in the picture: taps, holds and swipes at set times, each shown by a ring where it lands unless told not to. The server lets it only from the control panel editor's Demo, for an hour at a time. The glass's own touch layer goes on working between them.
- Waveshare ESP32-S3-Touch-LCD-4: a camera on a control panel plays at 10 pictures a second, up from 4, and has room for about 15 when the server sends them. Its frames go to the panel past the drawing everything else has: each is decoded a strip of rows at a time in the chip's own memory, what lies over the camera is laid on, and the strip is written straight into the frame the panel shows. The renderer runs on the second core, and Wi-Fi and the panel's interrupt have the first. The chip's own memory, which was down to 11 KB once Wi-Fi was up, keeps a larger reserve (64 KB, with Wi-Fi's fixed receive buffers halved to 8), so the decoder and an update have room. Needs the renderer's `glass_rows`.
- A lit native screen says what it is doing while it comes up: the Tesserae mark and name top left, and under it a line for each step (firmware, board, glass, the kept scene, memory, Wi-Fi, the server, the scene, the connection), at full light. It lies over the page, which is built beneath it, and goes 0.7 s after the connection is up, or after 12 s without one. Its lines were read off the log of a revision 4 Waveshare ESP32-S3-Touch-LCD-4; the Cheap Yellow Display builds with it and has not been flashed.

### Changed
- A lit native screen with PSRAM (the Waveshare ESP32-S3-Touch-LCD-4) asks for its pictures as JPEG and decodes them on the board, in place of raw pixels: a 480x480 picture is some tens of kilobytes on the wire, not 460. Pictures also come over one connection that is kept between them. This is what lets a camera shown live move, with a server that answers with the camera's newest frame (Tesserae 0.527.0); an older server ignores the word and sends pixels as before, which are still taken. The decoder is TJpgDec from Espressif's `esp_jpeg` component, built from source. Seen on a revision 4 Waveshare board: a 480x480 camera frame of about 29 KB decodes in about 146 ms, with the decoder called directly and writing RGB565 a row at a time (160 ms through esp_jpeg's own wrapper). About 2.7 pictures a second reached the glass from a server that answered in 40 ms. The frame rate with a server that answers at once has not been measured yet.
- reTerminal E1003: a native screen refreshes only the pixels that changed. The renderer can mark an area larger than the strokes that changed in a label, and the whole of it was refreshed; the firmware now compares the old and new greys as it packs the frame, sends the IT8951 the bounds of what changed, and makes no update when nothing did. A volume going from 14% to 16% refreshed 232 x 97 pixels and now refreshes 44 x 32. Measured on an E1003 by the contributor. Thanks to @charmmmz (#122).

### Fixed
- A touch played by Demo lets go where it was made. It was let go wherever a real finger had last been, so a played tap on a slider set the slider to that other place, and a played tap on a key was let go off the key and could act twice. Real touches are unchanged.
- The renderer at tesserae-native 3636c11 (#34, #35): a rolling title goes round at a reading pace, four fifths of its line height a second, where it went round in a fixed 9 seconds and a long title raced across a big glass; and text keeps its size however many panels a screen goes through, where after enough panels with sizes of their own a new size came out a few pixels high until a restart.
- The CYD's lit build (`esp32-32e-cyd-native`) compiles again. Since the D1001's memory change, the line that says who holds the chip's own memory, by task, was defined only on a board with external memory and rows sent straight to the glass, but it is called on every lit screen. It is now defined for all of them, and does nothing unless heap task tracking is on, as before.
- A board that restarts while online no longer crashes on the way down. `esp_restart()` stops Wi-Fi first; the disconnect sent the task that keeps the board online back to connect, which aborted when the driver said it was stopping, so the restart ended as a panic, with a core dump and a failure report to the server. It now gives up quietly then. Any other Wi-Fi start error still restarts the board, as before. Seen on a Waveshare ESP32-S3-Touch-LCD-4 with the sheet's Restart key. Any other restart while online (the serial `restart` command, say) can meet the same race; only this one was seen.
- An alert that was put away on a lit screen stays away when the panel is sent again or the screen turns to another panel with the same alert. Until now each load showed again every alert whose value was still on, so a "Print finished" banner came back all day while the printer went on saying it had finished. A panel without the alert lets it show once more on the way back, so a second finish is not missed, and a restart forgets. The renderer's fix (tesserae-native fix/alert-stays-away).
- A lit screen whose camera sends frames quicker than they are put on the glass no longer shuts everything else out. The screen took every frame that was waiting before it looked at anything else, so a slow camera (a D1001 with cards over its camera) held it for as long as it played: 81 s without a timer or a touch going round. It now takes one frame a round.
- A panel paired with a code keeps its pairing. The token the server hands back was written to flash only at the end of the first cycle, after the first frame had come down and been painted, and the code is spent on the server the moment it is used. The OpenPaper L sleeps with its radio off between fetching a frame and painting it, so it woke from that sleep with no token on every first pairing, sent the spent code again and showed "Pairing code rejected"; any board reset or cut off during its first frame did the same. The token is now written as soon as the server accepts the code. Seen on an OpenPaper L paired with Tesserae Cloud.
- Waveshare ESP32-S3-Touch-LCD-4 and every lit screen with external memory: choosing another panel from the screen's sheet no longer shows the picture torn, with its foot wrapped round to its head. The new scene was written to flash while the old page was still lit, and while flash is written the chip cannot read the external memory its panel is fed from. The screen now keeps the scene itself: when it is another panel, which comes up from dark in any case, the light goes out first and the write is done in the dark. A change to the panel that is up is written as before. The cause is the likely one, not a measured one.
- The renderer at tesserae-native cd3f2ee: a quick pull down from the top edge brings the sheet on a glass that is slow to draw. Such a glass reads a quick pull only twice, down at the edge and lifted further down, and the pull was not seen; the lift is now asked as well, and is then no tap on what the finger came down on.
- Seeed reTerminal D1001: a page that reads several things at once (a camera, a cover, the stream of values) no longer stops the board at start-up, over and over. The link to the Wi-Fi chip takes each burst in one buffer, which ESP-Hosted asks for from the chip's own memory alone and stops the board when no block that long is free (`assert failed: sdio_rx_get_buffer`). A buffer that does not fit there is now given in the external memory, which this chip's SD interface can read into. Seen on one sample: a panel that stopped it a quarter of a second after it reached the server ran for four minutes with its camera playing.
- Seeed reTerminal D1001: a camera shown among other things on a page plays again. The screen told the server it could scale every picture (`fit=1`), but only a camera that has the whole glass is scaled, so a smaller camera was sent frames of another size than it asked for and dropped each one. The word is now said only while a camera has the glass.
- Seeed reTerminal D1001: a large page no longer uses up the chip's own memory. Every small block the screen asked for was kept on the chip, and a page with many parts took 190 KB of the 369 KB there is, leaving under 1 KB once Wi-Fi was up: the Wi-Fi link's buffer had to go to the external memory and the chip's JPEG decoder could not be opened, so pictures were decoded the slow way. Ordinary memory now comes from the external memory whatever its size, which leaves about 200 KB of the chip's own free on the same page; a camera frame is taken in 6 ms where it took 19. A build with `CONFIG_HEAP_TASK_TRACKING` on says in the log which task holds the chip's own memory.
- Seeed reTerminal D1001: a playing camera whose place on the glass is not a round size (1275 x 797, say) no longer stutters and changes size over and over. The frame the chip scaled came a few pixels short of its place, was taken for another picture, and the camera fell back to fetching whole pictures the slow way, about three a second, before starting again. A scaled frame is now given the exact size of its place, set in the middle with black in the few pixels left over, and the camera keeps playing (about six frames a second at that size).
- An upright `bar` follows the finger up and down (tesserae-native, the renderer's fix).
- The serial setup task has 8 KB of stack, up from 6. Answering `hello` took 6.2 KB on the ESP32-S3, and what lay past the end was the console's own lock: the next read hung with the interrupts off and the board started again, over and over. Seen on a Waveshare ESP32-S3-Touch-LCD-4 once the `light` command below was added; with 8 KB about 2 KB is left over.
- The renderer's fixes (tesserae-native #29): a swipe is no longer a tap as well, so a swipe that began on a light's tile no longer turns the light on or off; and a page turned to without a slide is put on the glass whole, with no second full repaint (on the Waveshare ESP32-S3-Touch-LCD-4 a page change went from about 100 to 120 ms to about 66, with no frame after it longer than 19 ms). The renderer is at tesserae-native bbea068 (branch lit/camera-loop-renderer: feat/glass-bare, feat/sheet-restart, fix/alert-stays-away and feat/live-30 merged together), and moves to the renderer's main once those are merged. With feat/live-30 a live camera can ask for up to 30 frames a second where the most was 15; a board that cannot keep up still asks for no more than it shows.
- Waveshare ESP32-S3-Touch-LCD-4: a short tap is seen while the page is busy. The touch layer is read on its own task a hundred times a second and what it saw is kept until the renderer reads it; read only between repaints, a tap that came and went during a long one (a camera playing) was lost.
- The Waveshare ESP32-S3-Touch-LCD-4 could not download a firmware update: the secure connection to the release had no memory to start in (`mbedtls_ssl_setup returned -0x7F00`), because this board's build left TLS buffers in the chip's own RAM, where the largest free block is about 31 KB. They are in PSRAM now, as on the boards built from `sdkconfig.defaults`. With the fix the board was watched taking 1.71.0 over the air: downloaded to `ota_1`, restarted into it and confirmed. The 1.71.0 build itself does not have the fix, so a board on 1.71.0 needs one flash over USB to get a build that can update.

## [1.71.0] - 2026-12-07

### Added
- The Waveshare ESP32-S3-Touch-LCD-4 has a release build, `waveshare-esp32s3-touch-lcd-4`, in place of the bench env `waveshare-esp32s3-touch-lcd-4-native`. A release now builds it, so it is in the browser flasher, and it takes signed firmware updates over the air like the other boards: two app slots, an image confirmed on its first boot once Wi-Fi is up and rolled back if it never gets there. Seen on a revision 4 board: it boots from the new layout and draws its scene. Nobody has yet watched it take an update over the air. A board flashed with the bench build already has the same partition table. Building it needs the renderer submodule: `git submodule update --init --recursive external/tesserae-native`.

## [1.70.0] - 2026-12-07

### Added
- A build for the Waveshare ESP32-S3-Touch-LCD-4, a 4 inch square colour touch screen (480x480, ESP32-S3 with 8 MB of PSRAM), experimental: `waveshare-esp32s3-touch-lcd-4-native`. It draws its own screen with the native renderer, as the 240x320 touch display does. Seen working on a revision 4 board (CH32V003 helper chip, dimmable backlight). The driver asks the board which helper chip it carries, so the same build is meant for revisions 2 and 3 (TCA9554, backlight on or off), which nobody has tried. Revision 1 is not supported. No update over the air yet.

- Native screens on a lit glass show pictures: an album cover, a camera's still, a dashboard or a widget the server renders. The device asks for each at the size it is drawn and takes it in colour (RGB565). Seen on the Waveshare 4 inch: a 480x480 cover arrived in under half a second. On the 240x320 touch display, which has no PSRAM, a picture is only asked for when there is room for it, and nobody has tried one there.
- The Waveshare ESP32-S3-Touch-LCD-4 names its own kind to the server, `waveshare_esp32s3_touch_lcd_4`, so the server knows the glass is lit and in colour and its editor previews the page as the glass shows it. This needs server 0.524.0: an older server keeps a board it already knows under the generic kind, and refuses a first pairing.

### Changed
- Native screen controls reuse their HTTPS connection during a short series of taps. On USB power, they also keep the connection open while idle so the first tap can reach the server sooner.

### Fixed
- Native screens: the clock showed UTC. The firmware looked for the local hour and minute in the heartbeat, which no server sends; it now reads the offset from UTC the server does send (`tz_offset_seconds`).
- A lit screen showing dashboards stays awake between check-ins and keeps its picture, where it used to sleep or restart and go dark.

## [1.69.0] - 2026-12-06

### Added
- Native screens on the reTerminal Sticky and the reTerminal E1003, experimental: their firmware can draw its own screen instead of showing fetched frames. It draws a scene from its server with the [tesserae-native](https://github.com/dmellok/tesserae-native) renderer (LVGL, in `external/tesserae-native` as a submodule), takes taps, and prints what changed with a partial refresh. It is the same firmware as before, in the release and over the air: the server says which way a device runs (`config.native` on the heartbeat, behind the server's `native_screens` experiment), a device that has never been told shows frames, and a change restarts it into the other. Shown frames print as they did in 1.68.0: the panel's short partials and its faster bus are turned on at run time, only while the device draws its own screen. In native mode it still sends the heartbeat, takes config and the time of day from it and installs a firmware update; it keeps its scene in flash (a `scene` partition in `partitions_native.csv`, or the same stretch of flash claimed by the firmware on a device that came to this build over the air); and it sleeps on the server's interval unless `always_on` is set, waking on a tap or a page key. On a wake it rebuilds the page from what it kept and, when that is what the glass shows, prints nothing until something changes. On the E1003 the same holds for the waveform temperature (24 C against 14) and the pixel clock (20 MHz against 10) the native UI uses; its VCOM is the board's 1500 mV either way. Building `seeed-reterminal-sticky` or `seeed-reterminal-e1003` now needs the submodule: `git submodule update --init --recursive external/tesserae-native`. The `-native` envs of both are gone: the release envs are those builds. The protocol is in the server's `docs/dev/client-protocol.md`, "Native screens".

- Native screens: the device fetches the pictures a scene names (an album cover, a camera's still, a dashboard or a widget rendered by the server) and holds a page's first print a few seconds for them, so a wake still finds the glass as it left it. A scene's `"orientation": "portrait"` stands the page up; the page turns when a scene with the other orientation arrives. The renderer gains parts a card is composed from and free drawing (boxes, lines and arcs with their own colours, faces and placement).

- Native screens: a device that took the native build over the air, and so kept the stock partition table, keeps its scene all the same. The stock table ends where the native table's `scene` partition begins, so the firmware claims that stretch of flash itself when the table has no such partition, after checking that the chip is large enough and that no partition touches it. Such a device no longer asks the server for its page on every wake, and no longer needs a flash over USB for it.

- Native screens: a tap prints once. A key shows a pressed look while a finger is on it, and printing that kept the glass busy for the half second in which the tap's result arrived, so a tap on a key printed twice; nothing is printed now for the first quarter second of a touch. A finger counts as lifted 40 ms after its last report, not 70. On the SSD2677 a partial refresh sends the whole frame, and putting it together now skips the bytes outside the changed rectangle. The panel's own partial refresh takes about 400 ms whatever waveform code or frame rate it is given, so that is the floor on this controller.

- Native screens: the renderer gains graphs as bars or with a second series, a stepper with large keys, a segmented control, keys with a word under the icon, keys and boxes that need a long press, boxes that act as switches, and numbers with a unit in any text.

- Native screens: the renderer follows colours that are values (a page can take the colours of an album's cover), and rings, bars and numbers ease to a value that arrives on a lit glass. Nothing changes on paper.

- SSD1677 (the reTerminal Sticky's first controller), on while a Sticky draws its own screen and opt-in elsewhere with `-DSSD1677_FAST_PARTIAL=1`: a partial refresh from a waveform the driver loads itself, which drives only the pixels that change (16 frames to black or white) and then gives the ones that are to be grey a short pulse. On a unit a card's update took about 320 ms where the panel's own partial waveform took about 890 ms and printed black and white only. Not temperature compensated and not run outside a room; the frame firmware does not use it.

- SSD2677 (later reTerminal Sticky units): the native UI draws in black and white on this controller, where its own partial refresh has no greys to disturb, and turns that partial on at run time (`ssd1677_gray_ui_mode`; `-DEPD_SSD2677_PARTIAL=1` turns it on for good, for the bench). About 550 ms an update against 1.6 s for a full repaint. The frame firmware is unchanged: partials stay off there.

- Native screens: the device's own buttons do what the scene says (`"keys"`: a page to turn to, an action for the server, a change made at once, or nothing). A press goes to the renderer (`tn_key`), for left, right and a short press of refresh, and for the key that woke the device. A button the scene does not name still turns the page. Set under **Screen**, **Buttons** in the server's control panel editor (0.518.0).

- Native screens: holding the refresh button for 3 seconds enters Bluetooth maintenance while the device is drawing its own screen, as it does on a device that shows frames; held on, it runs into the factory reset. Before this a device kept awake had no way there but its reset button. It goes by way of a restart, and when maintenance ends without a change the device goes back to its own screen.

- Native screens: the renderer's alerts take `close` (a tap, a double tap, or only their time) and `bare` (a picture to the edges), which the server uses to show something sent from the Send page over a control panel (0.518.0, 0.519.0). The touch that puts an alert away is the alert's alone: nothing under it answers until the finger has lifted and for a moment after, 2.5 s on paper.

### Changed
- `EPD_SPI_HZ` on the reTerminal Sticky can be set by an env. While a Sticky draws its own screen the panel's bus runs at 16 MHz (`SSD1677_UI_SPI_HZ`); shown frames keep 4 MHz.
- The reTerminal Sticky's and E1003's firmware is built for speed (`sdkconfig.native-speed.defaults`: `-O2` and wider caches), because its pages can now be drawn on the chip. The Sticky's image is about 2.8 MB of its 4 MB slot.

### Fixed
- Offline albums: the first sync of a new album no longer fails with a manifest timeout. The server renders an album's frames the first time its manifest is asked for, and the firmware gave that request 15 seconds; on a reTerminal E1003 a five-photo album took the server longer, so every new album logged `collection manifest fetch failed (8)` and reported `manifest_fetch`, and could only sync on a later wake. The request now has 30 seconds, is sent once more when it gets no response, and a server that answers `503` with `Retry-After` (Tesserae from the release that fixes dmellok/tesserae#247 says "still rendering" this way after about 8 seconds) is waited out and asked again in the same wake. No new attempt starts later than 45 seconds after the first, so a wake spends at most 75 seconds on the manifest, and only when the server is slow; past that the sync is left to the next wake and reported as `manifest_rendering`. A failed request now logs the HTTP status, how long it took, its timeout, the attempt and the total (`collection manifest fetch failed (8): http=0 after 30012 ms (timeout 30000 ms), attempt 1, 30012 ms in total; asking again in 2000 ms`), and every REST transport error logs its duration and timeout. Host-tested and built for the E1003 and E1004; not yet run on hardware. (#88, dmellok/tesserae#247)

- Xteink X4: 4-level grey now works. The 96000-byte grey frame did not fit in RAM next to Wi-Fi on the X4's ESP32-C3, and when both planes did reach the panel the temperature-selected waveform showed only two levels. A grey frame is now streamed into the SSD1677 as it downloads, each row written to both of the controller's RAM planes at its own address, so no frame-sized buffer is needed (the boards from 1.68.0 that take their planes one after the other still keep the second). The X4 refreshes it with its factory 4-level waveform, from the MIT-licensed [FreeInk SDK](https://github.com/Free-Ink/freeink-sdk), and the driver waits for the refresh to finish before the panel is powered down. As before, the panel is refreshed only once the whole frame has arrived; new on every board that streams grey, a row the panel refuses stops the download, and a refresh that fails counts as a failed fetch, so the ETag is not saved and the next poll fetches the frame again. The X4 now also uses the controller's deep-sleep mode 2 after a paint. Run on an X4 by the contributor: four distinct bands, a grey refresh in about 1.1 s. Thanks to @G2Dolphin (#96).

## [1.68.0] - 2026-11-30

### Added
- Wi-Fi diagnostics: a station disconnect now logs the ESP-IDF reason code and a name (`reason=201 (no AP found)`, `reason=2 (auth expired)`, `reason=15 (4-way handshake timeout)`, `reason=211 (no AP within the auth-mode threshold)`, …) instead of a bare `disconnect`, which separates "SSID not on the air" from "AP rejected the key" from "the AP's security does not match" in a field report; the previous single line could not. The setup-portal scan logs the driver's real AP count, and says so when more networks were visible than the 12 it reads, so a network missing from the picker is not mistaken for one that is not on the air. A debug build (`CONFIG_LOG_DEFAULT_LEVEL_DEBUG`) also logs each network found with its channel, RSSI and auth mode; those lines are kept out of release builds so that neighbouring network names never reach the log ring a log upload sends.

- Seeed XIAO ePaper Display Board EE05 with the 4.26-inch mono panel (800×480, SSD1677): new `seeed-ee05-426` env, plus a `-selftest` sibling. It reuses the `ssd1677_gray` driver on its 1bpp path, as the Xteink X4 does with the same controller and resolution, on the EE05 pin map from Seeed_GFX. Hardware-catalog kind `seeed_ee05_426`, the same 48000-byte mono frame as the reTerminal E1001. Not yet run on hardware: flash the selftest first, and if its picture is upside down set `EPD_MIRROR_Y 0` in the board header. BLE setup is off until the board has a hardware code, so Wi-Fi goes through the portal. Built in CI but not in the release matrix yet, so there is no released binary, web-flasher entry or OTA for it.

- Waveshare 7.5-inch mono HAT on an ESP32-S3-DevKitC-1: new `waveshare-esp32s3-hat-75` env (plus a `-selftest` sibling) and an `sdkconfig.s3-4m-nopsram.defaults` base for the 4 MB, no-PSRAM part. Same UC8179 800×480 glass and the same 48000-byte 1bpp wire contract as `waveshare-esp32-driver-75`, so it registers as that kind and the server side is unchanged; what is new is the MCU and a hand-wired pin map (CLK 4, DIN 5, CS 6, DC 7, BUSY 8 active low, RST 9), which is the wiring the ESPHome `waveshare_epaper` component uses for this HAT. That makes the panel a software swap for anyone already running ESPHome on this combination, which is a common and inexpensive way to own this glass. OTA is deliberately not enabled: the reused kind's OTA lineage ships classic-ESP32 (Xtensa LX6) images, and an S3 would not boot one, so the server must not offer an update to this build. Verified end to end on real hardware — registration, frame fetch, and a 4739 ms full refresh. Built from source for now: it is not in the release matrix, so there is no released binary, web-flasher entry or OTA for it.

### Fixed
- 4-level grey on boards with no PSRAM (XIAO 7.5" C3, Waveshare ESP32 Driver Board 7.5"): a grey frame is streamed into the panel as it downloads instead of being held in RAM. The 96000-byte frame did not fit next to a TLS session on the C3: the download stopped at about 80 KB with `fetch: PSRAM realloc(81446) failed`, every poll, and the panel kept its old image. The controller takes a grey frame as two 1-bit planes in turn, so the first plane now goes to the panel row by row while the body arrives and only the second is kept, 48000 bytes, the same as a mono frame. The bytes sent to the panel are unchanged. A mono frame is buffered and painted as before; the choice is made from the response's `Content-Length`. Because fetch and paint are one step for grey on these boards, in always-on mode a grey frame that arrives inside the panel's refresh floor is not held: it is fetched again on a later poll and painted then. Deck, album and cloud-relay downloads still buffer the whole frame. The allocation failure message no longer says "PSRAM" and now reports free heap and the largest free block. Built for both boards; not yet run on hardware.

- Offline albums: frames are written to the SD card when memory is tight. The album cache copies each frame to the card through a 32 KB block of DMA-capable internal RAM and gave up when no block that size was free, which is likely during a sync, with Wi-Fi and TLS up and a frame just downloaded. On a reTerminal E1003 every frame failed this way: the album folder was created and stayed empty, and the sync stopped at the first frame. It now steps down to smaller blocks, as the deck cache has since the PaperMono hit the same failure. A failed write also says which step failed (open, write, close or rename), how many bytes, and the error code. (#88, dmellok/tesserae#247)

- Wi-Fi: `wifi_sta_stop()`, the shared radio-down path, now waits 40 ms between `esp_wifi_disconnect()` and `esp_wifi_stop()` when a station is associated, so the deauthentication frame has time to leave the radio before the driver stops. An AP that never hears the departure keeps the client entry and pairwise key until its own inactivity timeout, and a re-association inside that window can be answered with silence (`reason=2`, auth expired). This is a precaution: it has not been confirmed that the frame is lost without the wait, or that the wait cures the auth-expired loop reported on one bench unit. Nothing is added when no station is associated. The USB dev-loop restart now calls `wifi_sta_stop()` before `esp_restart()` as well.

- Config: a board that carries a compile-time server URL keeps it when an NVS key is absent. `rest_config_load()` seeds `server_url` from `REST_DEFAULT_SERVER_URL` (a board's `secrets.h`) and then lets NVS override it, but it cleared the destination whenever a key was not stored. Other code writes to the `rest` namespace without storing the server key (the saved clock floor, for one), so after a first boot the namespace can exist while the server key does not, and the seeded default was dropped. An absent key now leaves that default in place; a key that is present but empty still wins, which is how the portal unprovisions a device on purpose. Seen on an ESP32-S3 board with `REST_DEFAULT_SERVER_URL` set: `loaded server='(none)'` from the second boot onwards, and normal operation once the default was kept.

- reTerminal Sticky, and the XIAO 7.5" C3 with a MAX17048: the battery reading no longer freezes while Stay awake is on. Both fuel-gauge drivers read the gauge once per boot and reused that sample for every later call. On a panel that deep-sleeps between polls a boot is one wake, so that was one sample per report; a panel held awake never reboots, and every heartbeat repeated the first sample for as long as it ran. One Sticky reported 47 % for 14 hours and read 32 % the moment Stay awake was turned off. The always-on low-battery floor was checked against the same stale number, so it could not trip on these boards. A reading is now reused for 60 seconds and then taken again. A failed read still keeps the last good reading, and a C3 with no gauge fitted is still probed once a boot. The PaperMono's PM1 reading is unchanged: it is also taken once a boot, for a hardware reason, and still freezes while held awake. (#93)

- reTerminal Sticky: the charger is enabled while the panel is awake. The BQ25616's enable line (`EN_BAT_CHGn`, active low) is on GPIO39, which nothing drove; on a running ESP32-S3 the pin reads high, which holds the charger off, and FrameOS measured exactly that on a Sticky (FrameOS/frameos#895). Asleep, the board's own 100 kΩ pull-down enables the charger, which is why a Sticky that sleeps between polls charges normally. The firmware now drives the pin low at boot. Not yet confirmed on a unit running this firmware. (#93)

## [1.67.0] - 2026-11-18

### Added

- Touch controls follow the panel's rotation. On a reTerminal Sticky set to 90° or 270°, switches, sliders and steppers were drawn in the panel's own portrait orientation, so their labels and values read sideways on a landscape dashboard. The frame spec can now carry `"turn": 0 | 90 | 180 | 270` (how far the page was turned clockwise to reach the panel) and the firmware draws each control turned to match, inside the same rect. A slider's direction, a stepper's minus and plus sides and a switch's label side turn with it, so a tap lands on what it shows. The panel reports `touch.turn: true` on its status so the server knows it can send the field. Needs a server that sends `turn`; with an older one nothing changes. (#73)

### Fixed

- reTerminal E1001, four greys on glass with the built-in waveform: the panel is now sent its power setting (PWR `07 07 3F 3F`) before power-on, as every other refresh mode on this glass already does. This one sequence left it out and relied on the panel's stored defaults. Thanks to bablokb for spotting it. (#20)

## [1.66.1] - 2026-11-14

### Fixed

- M5Stack PaperS3 and M5Paper, with Stay awake on: the screen updates sooner after a tap that changes something in Home Assistant. The server re-renders the page a few seconds after such a tap, and the panel only noticed on its next regular poll, up to one poll interval later, and could then hold the new frame for the refresh floor as well. After a tap the panel now checks for the new frame every second for up to 15 s and paints it as soon as it arrives. (#21)

## [1.66.0] - 2026-11-13

### Added

- reTerminal Sticky: support for the SSD2677 display controller. The firmware checks which controller is fitted at boot and drives either, so the same image runs on SSD1677 and SSD2677 units, and the choice is remembered across deep sleep. Before this an SSD2677 unit never painted and logged `BUSY stuck after 10 s`. On the SSD2677 every update is a full four-grey refresh of about 1.3 s. Its partial waveform is meant for black-and-white content and shifts the greys on the rest of the panel, so partial refresh and the local tap echo are off on that controller, and a tap is answered by the next frame from the server. SSD1677 units behave as before. Thanks to pablohc for the testing. (#71)

### Fixed

- Touch: a tap that wakes the panel is now reported as soon as Wi-Fi is up, before the frame request. Its first attempt goes out before the radio is ready and is queued, and the queue was only sent after the wake's frame had been painted, about 6 s later, so that frame could not show the tap's result. (#71)
- reTerminal Sticky: a slot or patch update on a wake from deep sleep can no longer repaint the whole screen from the partial copy of the frame restored from the SD card. When the panel cannot refresh just the changed area, the update is left to the next full frame. (#71)

## [1.65.0] - 2026-11-10

### Fixed

- M5Stack PaperS3: touch now follows the orientation chosen on the device page. Since 1.63.0 taps were mapped onto the 540x960 portrait canvas, so in landscape (or either flipped orientation) every tap landed in the wrong place. Taps are now reported in the panel's fixed 960x540 framebuffer with `touch_space=fb` on the frame request, and the server turns them onto whichever canvas it composed (Tesserae 0.510.0 or later; an older server reads them as landscape, so portrait taps land wrong there until it is updated). (#21)

## [1.64.0] - 2026-11-10

### Added

- OTA logs: a panel sends its own log of each update, without the server asking, and the server files it under OTA logs on the device page (Tesserae 0.509.0 or later; an older server stores it as a routine upload). It goes out when an attempt fails or is refused for battery in the same wake, just before the reboot into the new image (the download, checks and slot switch), and after the first boot reports `confirmed` or `rolled_back` (that boot, plus what the RTC ring kept from the one before). One log per change of attempt, phase and reason, so a panel waiting on its battery logs once, not every wake. A failed send is retried on a later wake and never holds up the update.

### Fixed

- OTA battery gate: an update now waits for 20 percent charge, read through the board's own charge table, instead of a fixed 3600 mV. Since the reTerminals moved to Seeed's per-model tables, 3600 mV meant about 43 percent on the E1001 and E1002 and 50 on the E1004, so an E1004 at 44 percent refused every update with `battery_low`. Updates are A/B, so a low cell mid-download only costs a retry. A board can still set its own voltage floor with `TESSERAE_OTA_MIN_BATTERY_MV` (the OpenPaper 7 and L keep theirs).
- A `battery_low` report now carries a `detail` with the reading and the floor, such as `battery 44% (3566 mV), minimum 20%`, which the device page shows on the OTA pill.

## [1.63.1] - 2026-11-09

### Fixed

- reTerminal Sticky: the setup portal, the setup splash and the "Bluetooth closed" message said to hold Refresh, a button the Sticky doesn't have. On the Sticky that role is the power button, and the text now says Power. Boards name the button through `BOARD_BTN_REFRESH_LABEL`, which defaults to Refresh.

## [1.63.0] - 2026-11-09

### Added

- XIAO 7.5" ePaper panel (ESP32-C3): battery reporting from an optional MAX17048 fuel gauge wired to D4 (SDA) and D5 (SCL) at 0x36. The board probes for it each wake and sends its voltage and charge in the heartbeat. Panels without a gauge report no battery, as before. (#61)

### Changed

- HTTPS: certificates are now checked for their validity dates as well as their chain and hostname, so an expired or not-yet-valid certificate is refused. Before a wake that talks to an https:// server or relay, the clock must be plausible (the board RTC, else one short time sync) and not earlier than the latest time seen from a verified response. Otherwise the panel makes no request and keeps its picture. Panels on a plain http:// server are not gated and set their clock from the server as before. Thanks to BenFong10 (#60).
- The setup portal (Wi-Fi, server, cloud and relay) uses Tesserae's Paper theme and the current logo, matching tesserae.ink and the other Tesserae devices: paper ground, cream cards with hairline edges, red-ink section labels and button, 2 px corners. Layout, fields and behaviour are unchanged.

### Fixed

- Frame fetch: the buffer is sized from the response's Content-Length in one allocation, instead of doubling from 64K. A four-grey 800x480 frame (96000 bytes) on the XIAO 7.5" C3, which has no PSRAM, asked for 128K and failed (#59). When a doubled block doesn't fit, the fetch retries with just what it needs.
- After a power cycle or a RESET press the panel could stay on the Tesserae
  logo until the dashboard changed. The boot dropped the stored frame ETag
  when it painted the logo, but then reloaded its settings from flash, which
  put the ETag back. The server answered 304 and nothing was painted. The
  ETags are now dropped after the settings load, so the first fetch after the
  logo always paints. Deep-sleep wakes still send the ETag (#21).
- M5Stack PaperS3: the device registered its 960x540 buffer as the canvas,
  so the server composed landscape for a panel held portrait. It now
  registers with a 90 degree turn, so dashboards are composed 540x960 and
  turned onto the panel. A PaperS3 that already paired keeps its landscape
  canvas until its orientation is set to Portrait on the
  device page. Touches map onto the 540x960 canvas with no axis swap and
  both axes reversed (#21).
- SD card on the reTerminals, M5Paper and Xteink X4: since 1.56.0 the card didn't mount on a boot that drew the logo, so the first wake after a power cycle ran without its frame cache. The panel was setting up the shared SPI bus before the card, without the card's data line. The card now claims the bus first, as it already did on wakes from deep sleep.

## [1.62.3] - 2026-10-31

### Fixed
- M5Paper on battery: a wake that reset partway through (a panic, a watchdog,
  a brownout or a software restart) switched the board off with no RTC timer
  armed, so it stopped checking in until the power button was pressed. The
  power-latch pin is now held through the whole wake, so a reset no longer
  drops the rail, and each wake arms a 10-minute fallback RTC timer that
  switches the board back on if the rail drops anyway. The normal sleep entry
  replaces it with the real interval, and the setup portal's power-off clears
  it.

## [1.62.2] - 2026-10-30

### Fixed
- Wi-Fi names in Chinese and other non-Latin scripts: the setup portal kept
  only the first three Chinese characters of a typed name, because it cut the
  percent-encoded form value to 32 bytes before decoding it. It now decodes
  first. A name of exactly 32 bytes no longer loses its last byte when
  joining.
- Picking a network from the setup portal's list joins it by the name's exact
  broadcast bytes, so a router that broadcasts its name in GBK rather than
  UTF-8 can be joined. Scanned names with non-ASCII bytes are logged as hex.

## [1.62.1] - 2026-10-29

### Fixed
- The release build now includes the `lilygo-t5s3-pro` target, so the LILYGO
  T5 E-Paper S3 Pro / Pro Lite image reaches the flasher. 1.62.0 added the
  board to the CI matrix but not to the release matrix, so that release
  shipped without it.

## [1.62.0] - 2026-10-29

### Added

- LILYGO T5 E-Paper S3 Pro / Pro Lite (H752-01) support: `lilygo-t5s3-pro` and
  `lilygo-t5s3-pro-selftest` envs, board header `boards/lilygo_t5s3_pro.h`. It is
  the PaperS3's ED047TC1 glass (960x540, 16 greys) on the epdiy v7 pin map with
  the TPS65185 + PCA9535 power path, so it runs on the existing
  `parallel_epd_gray` driver (`EPD_PAR_POWER_TPS65185`, `EPD_PAR_ROW_START_V7`)
  with no driver changes. Pins are from LILYGO's `epd_60fps_probe` example.
  Verified on hardware: the `-selftest` paints the 16 grey bands in order, and
  the production build joins Wi-Fi, registers with a local Tesserae server
  (0.480.0, while still reporting the PaperS3 kind, which has the same wire
  format) and paints server-composed 960x540 dashboards; sleep and wake cycles
  show in the server's telemetry. Not yet measured: battery life and charging.
  Not wired up: touch, buttons, RTC, microSD, partial refresh. It reports its
  own kind, `lilygo_t5s3_pro` (server catalog entry:
  `hardware/lilygo/t5s3_pro.json` in the Tesserae repo), and ships with OTA off
  until OTA has been exercised on the board. See
  `notes/lilygo-t5s3-pro-bringup-2026-10-28.md`.

## [1.61.0] - 2026-10-28

### Added

- M5Stack PaperDIY (Complete / Assembly Kit) support: `m5stack-paperdiy` and
  `m5stack-paperdiy-selftest` envs, kind `m5stack_paperdiy`, BLE hardware code
  13. It is the PaperS3's ED047TC1 panel and bus with the panel rail on the
  M5PM1 PMIC's PY_G2 output (`EPD_PWR_M5PM1_PIN`, new `m5pm1_gpio_output()`),
  PMIC battery telemetry, status LED and two user keys (GPIO4 refresh/prev,
  GPIO3 next) as on the PaperMono. Verified on hardware: the `-selftest` paints
  16 even grey bands on the PM1 rail alone, and the production build registers
  and paints a server-composed 960x540 frame on the glass over the network. Both keys are verified too (GPIO4 left, GPIO3 right, waking from deep
  sleep). Not yet measured: battery sag during a paint.
  No touch, partial refresh or microSD cache.
  A catalog entry (`hardware/m5stack/paperdiy.json`, `auto_select: false`) is
  still needed on the server.

### Changed

- All M5PM1 access is serialised on one mutex, so the LED blink timer cannot
  interleave PMIC transactions with a panel paint. The panel rail write
  retries, the PMIC watchdog is cleared once per boot on boards whose panel
  rail is on the PMIC, and the parallel driver waits 10 ms after raising a
  PMIC-switched rail before enabling the boost.

## [1.60.0] - 2026-10-28

### Added

- Huessen 13.3" WiFi frame (`huessen-epf1301`): the EL133UF1 Spectra 6
  panel on a new `huessen_epf1301_dual` driver, following the stock firmware's
  sequence: CS-framed opcodes with no DC line,
  the display rail cycled from cold around every paint with two resets, and a
  teardown that puts the controllers in reset before the rail drops. Battery
  on ADC1 channel 4 (3.34:1), the GPIO1 key as Refresh, the charger enables
  held on and the display rail held off through sleep. `BOARD_WAKE_DRIVE_LOW_MASK`
  joins `BOARD_WAKE_DRIVE_HIGH_MASK` for active-low enables. It registers with
  `rotation: 0` as kind `huessen_epf1301`, which the server must add to its
  catalog. Checked on hardware: selftest colours on both controller halves,
  the captive portal, registration and server frames. The env joins the CI
  build matrix and the release matrix.

## [1.59.2] - 2026-10-28

### Fixed

- paperlesspaper OpenPaper L: short black dashes no longer appear on painted
  frames. The V2 board's SD NAND powers up in SD-bus mode every time the
  display rail comes on, and in that mode it listens on its command line,
  which is the bus MOSI, and answers on it whenever a passing bit pattern
  looks like a valid command; a frame streamed to the panel is megabytes of
  such patterns. The chip is now moved into SPI mode (CMD0 with its select
  low, retried until it answers idle) after every rail power-up, where it
  stays silent unless selected. The rail state is read from the output
  register rather than the pad, since an output-only pad reads 0 and that
  re-settled the rail on every flash transfer, and a boot-time probe that
  raised the rail drops it again afterwards.

## [1.59.1] - 2026-10-28

### Fixed

- paperlesspaper OpenPaper L: the external flash is found on the V2 board.
  That revision adds an SD NAND chip on the same SPI lines, powered through
  a load switch whose enable is the display rail; with the rail off the
  unpowered chip held MISO low and the flash's JEDEC query read zeros, so
  every frame went through the spare-app-slot fallback. The rail is raised
  before the flash is touched, and every boot logs whether the flash answered.
- paperlesspaper OpenPaper L: writing a frame into the external flash takes
  about 7 s instead of 53 s. The busy poll after each 256-byte page slept a
  fixed 10 ms; it now polls finely and yields only once the part has been busy
  for a while, and the cache is erased in 64 KiB blocks instead of 4 KiB
  sectors. That is radio-on time on a battery frame.

## [1.59.0] - 2026-10-27

### Added

- Serial setup command `bootloader`: the board restarts into the ROM's serial
  download mode, so a host can flash it with esptool and no BOOT button. The
  paperlesspaper frames have no DTR/RTS wiring to EN and BOOT, so this is
  their only button-free way in. ESP32-C6, -S3 and -C3 targets; the classic
  ESP32 has no such bit and answers with an error.

### Changed

- paperlesspaper OpenPaper L: confirmed on hardware. Colour bars, serial
  setup and full server cycles (download into the cache, radio-quiet reboot,
  paint, ETag committed) ran on a bench unit. The cached-paint pass logs the
  frame's CRC-32 as downloaded and as read back, with its count of all-black
  bytes, so a cache fault is distinguishable from a render or panel one.
  Before the external flash is probed, the SD card's chip select (GPIO13, a
  shared-bus neighbour the vendor firmware also parks) is driven high and the
  flash is sent a release-from-power-down. The bench unit still answers its
  JEDEC query with zeros, so it runs on the spare-app-slot cache; the warning
  stays until that is understood.

## [1.58.0] - 2026-10-27

### Added

- Waveshare ESP32-S3-RLCD-4.2: new `waveshare-rlcd-42` target (and
  `-selftest`), the first non-e-paper panel. A 4.2" 400x300 reflective LCD
  behind a Sitronix ST7305, driven by the new `st7305_rlcd` driver: the
  ordinary 1bpp mono frame is transposed into the controller's 2x4 block
  layout, and at sleep the controller is left in its low-power refresh mode
  with the SPI pins held through deep sleep, so the image stays up between
  wakes. Battery sense on GPIO4, the KEY button advances the rotation, the
  SHTC3 reports temperature and humidity, and the microSD slot carries the
  deck cache. Verified on a bench unit: selftest pattern, dashboard frames,
  image held through deep sleep, battery and sensor readings. The PCF85063
  RTC is not driven yet.
- Board headers can name pins to hold HIGH through deep sleep
  (`BOARD_SLEEP_DRIVE_HIGH_MASK`), alongside the existing low mask; the RLCD
  board uses it for the controller's reset and chip select.
- The provisioning splash has a compact layout for 400x300 landscape panels:
  logo, title and QR in a top row, the Wi-Fi, password and URL lines full
  width beneath at a legible size. The two-column layout squeezed its text to
  8-px glyphs and ran off the bottom on this size.

### Fixed

- The SHTC3 driver takes its I2C bus from the shared helper, so a board where
  the sensor is the first I2C part up no longer logs an I2C error on every
  wake.

## [1.57.0] - 2026-10-26

### Added

- M5Stack PaperS3: GT911 touch is enabled, on the same reset-less path as the
  M5Paper. It needs Stay awake on, since GPIO48 cannot wake the board from
  deep sleep. The axis mapping is not yet checked on hardware (#21).

### Fixed

- Seeed reTerminal Sticky: turning touch off now switches the digitiser rail
  off. A sleep with touch on latched TOUCH_EN (GPIO42) and TP_RST high, and
  nothing released them once touch was off, so the GT911 stayed powered in
  its last mode through every later sleep, at about 2.5 mA average in gesture
  mode. With touch off both lines are now held low through sleep (#53).
- Waveshare PhotoPainter 7.3": the AXP2101 charger settings now match their
  intent. The VBUS limit used a reserved code (now 2000 mA), the charge
  current was 300 mA rather than 500 mA, and charge termination was disabled
  (now on at 25 mA). The values are read back and logged at boot.

## [1.56.0] - 2026-10-25

### Added

- Bluetooth diagnostics and authenticated Photo v2 capabilities include
  `battery_mv` and `battery_pct`. Percentages use the same board-specific curve
  or fuel gauge as network status. Unavailable readings are null; battery
  telemetry is excluded from the photo capability digest.
- OpenPaper L: the frame is cached in external flash and painted in a
  radio-quiet boot pass (#42).

### Changed

- M5Stack M5Paper: on battery the board now switches itself OFF between
  wakes instead of deep-sleeping. The firmware programs the BM8563's
  countdown timer, drops the main-rail latch (GPIO2) and the RTC's INT line
  powers the board back on when the timer runs out, the way M5EPD's
  `shutdown(seconds)` does. A power-on whose timer flag is set is treated as
  a timed wake (no logo splash, no reset tap). On USB the latch drop does
  nothing and the same path falls through to the timed deep sleep as before.
  Only the plain server-driven interval powers off; the retry, outage and
  low-battery paths keep state in RTC RAM and still deep-sleep. The wheel
  buttons cannot wake a board that is off; the power button and the RTC can.
  Motivation: a server battery log showed ~20 % a day at a 15-minute
  interval (about 9 mA average), of which the wakes account for perhaps a
  tenth. UNBENCHED: no current figure was taken before or after.

- The cold-boot logo splash paints before the Wi-Fi driver starts instead
  of alongside it, so the panel controller's switch-on no longer coincides
  with the radio's start-up current. Settings mode still skips the splash.
  Found on the M5Paper, where the two together browned the ESP32 out on a
  charger; on that board the controller's inrush from cold can trip the
  brownout detector on a USB port on its own (a reset at the first paint of
  a wake, then a clean paint on the retry), while on the battery the same
  wakes are single check-ins. See the board header for what was tried.

### Fixed

- M5Stack M5Paper: the panel rail enable (GPIO23) is held low through deep
  sleep (`BOARD_EPD_HOLD_RAILS_IN_SLEEP`, as the E1003 since 1.4x), and the
  5 V boost enable (GPIO5) is driven high at boot and low at sleep entry,
  held through the sleep. Before this both enables floated for the whole
  sleep, and the boost ran on the strength of the pad's reset pull-up.
  M5Stack's own libraries switch the boost on before touching the panel,
  so the firmware does the same rather than find out what runs from it.
- M5Stack M5Paper: the IT8951 bring-up no longer pulses the "reset" line
  after powering the controller. On this board reset, enable and power are
  one GPIO (23), so the pulse switched the controller's rail off for 10 ms
  and on again, and the second inrush browned the ESP32 out (3.3 V below
  2.43 V) on every cold-boot splash, seen on the bench on 2026-10-25 on USB.
  On battery a brownout reset drops the GPIO2 latch, so the board was simply
  off until someone pressed the power button, which is the likely cause of
  the "only updates when I press a button" reports. The 500 ms off-window is
  the reset, as in M5GFX. Verified on the bench: the splash and a full frame
  paint through without a reset.
- M5Stack M5Paper: with touch off, the GT911 park no longer tries to drive
  and hold TP_INT (GPIO36, an input-only pad), which failed with a logged
  error on every sleep; it sends the sleep command and logs the level the
  line settles at, which says whether the board's own pull wakes the
  controller again.
- Power latch (M5Paper, Xteink X4): `power_latch_hold()` configures the pin
  high before releasing the hold left by the last sleep, instead of after.
  Releasing first handed the pad back to its reset state for the gap
  between the two calls.
- PCF8563 / BM8563: the boot-time init also disables the countdown timer and
  the timer flag is latched before the flags are cleared.

## [1.55.0] - 2026-10-24

### Changed

- The boot and setup splashes show the new Tesserae mark: an ink tile with a
  red top-right square and a paper bottom-left one. Colour panels draw the
  red in their own red; grayscale panels use a mid grey and 1-bit panels a
  fine checker.

### Fixed

- Correct the BLE hardware registry to match Sticky (8) and EE05 (9), add
  PaperMono (12) and GoodDisplay 13.3-inch (18), and assign PicPak code 20.
  Document the old PicPak/EE03 code 11 conflict and the requirement to update
  both Companion and PicPak firmware to use code 20.

## [1.54.0] - 2026-10-24

### Added

- Experimental Bluetooth Photo v2 advertises optional Write Without Response
  support for connection-sized data chunks, plus ordered status recovery after a
  missing command. Pixel descriptors/digests and reliable-write compatibility stay
  unchanged. Photo sessions request shorter connection intervals and log actual
  link parameters; hardware throughput acceptance is pending.

## [1.53.0] - 2026-10-23

### Added

- Opt-in Bluetooth Photo v2 development envs for Seeed E1004, E1001, Sticky
  and E1003 (1872×1404, 16-level gray, 1,314,144-byte full frame):
  authenticated Maintenance authorizes a persistent manual mode, button wakes
  open bounded encrypted photo sessions, and validated full frames paint after
  BLE shuts down. Manual mode pauses automatic server updates until explicitly
  returned to Automatic. Normal release envs remain unchanged; hardware
  acceptance is pending. See `docs/ble-photo-v2.md`.

### Fixed

- Bluetooth setup from the setup portal failed on boards other than the E1003:
  with the portal up, a Sticky had about 5 KB of internal RAM free, so the BLE
  controller could not initialise and holding Refresh returned to the hotspot
  within a second. The same shortage made the portal splash fail to paint
  (SPI DMA buffer allocation errors). All BLE targets now place Wi-Fi,
  Bluetooth and lwIP static buffers in PSRAM, leaving about 90 KB free with
  the portal running. Verified on a Sticky.
- Bluetooth Photo experimental envs now disable OTA capability, including when
  switched to Automatic, so regular server updates cannot replace a build
  under test. Normal release targets retain OTA.
- Manual photo sleep parks the touch controller without arming touch wake,
  including E1003's permanently powered GT911.
- Manual photo entry instructions now use an atomically consumed one-shot NVS
  flag, preserving retained photos after unexpected resets and battery recovery.
  Explicit Automatic can overwrite corrupt/unreadable mode data without a
  factory reset; Maintenance diagnostics reports read failures for recovery.
- Photo v2 advertises an optional four-packet client window using the existing
  cumulative ACKs and raw frames. Photo notifications use bounded congestion
  retries instead of a fixed 15 ms delay; older clients retain window 1. The
  native-link security check now documents its defense-in-depth purpose.
- CI runs the Photo v2 host regressions and compiles all four opt-in targets in
  a separate matrix without release/OTA artifacts.

## [1.52.0] - 2026-10-21

### Added

- Gesture-mode touch sleep logs the GT911's own gesture, frequency-hopping
  and scan-rate config bytes (read only) before it parks the controller
  (dmellok/tesserae#327). In gesture mode the panel idles near 1.1 mA but
  steps to about 11 mA for a few seconds every ~17 s; the log line shows
  whether the controller's periodic noise check is on before anything is
  changed.

## [1.51.0] - 2026-10-21

### Changed

- A set-up panel waiting out a Wi-Fi outage no longer reopens the setup
  portal on every retry (dmellok/tesserae#270). The portal still opens once
  after the existing ~12 minutes of retries; if it expires unused, the panel
  paints a "Wi-Fi unavailable" screen once and then retries the stored
  network every 12 minutes (30 minutes after about two hours) in deep sleep,
  with no SoftAP and no repaint per retry. Before, each 30-minute sleep was
  followed by another 15-minute portal and a portal splash repaint. Setup
  reopens on a power-on or RESET, a front-button press on boards with
  buttons, or once the stored Wi-Fi credentials change; holding Refresh still
  enters Bluetooth maintenance. A panel that was never set up, and a wrong
  password entered in setup, behave as before. The "Wi-Fi unavailable"
  screen clears the cached frame ETag, so the dashboard repaints when the
  network returns instead of a 304 leaving the setup screen up.

### Fixed

- microSD cards that refuse CMD59 (SPI data CRC on) or time out reading the
  SD status register now mount instead of being reported absent (#34). Both
  steps are optional, and ESP-IDF aborts the whole card init on either; the
  firmware wraps them so only that one failure is forgiven, with a warning in
  the log: the card then runs without SPI data CRC, or without its
  allocation-unit and erase hints, which FATFS does not use. Cards that mount
  today take the same path as before. Applies to every board with an SD slot.
  Not yet checked with either reported card.

## [1.50.0] - 2026-10-20

### Added

- Dual-depth firmware for six mono panels: the Elecrow CrowPanel 5.79", the
  Seeed XIAO ePaper 7.5" kit, the XIAO 7.5" ePaper Panel (C3), the EE04 with
  the 7.5" mono panel, the Waveshare ESP32 Driver Board 7.5" and the Xteink
  X4. Each board's existing build now paints a 4-level grey frame as well as
  its mono one, picked by the frame's length, and lists
  `"gamuts": ["mono", "gray_4"]` on register and every status beat so the
  server knows it may send either. A mono frame paints exactly as before, so
  existing devices take this as a normal update and change nothing until the
  server is set to send them grey. Same envs, same kinds, same OTA lineage;
  no reflash.
  - New optional driver entry point `display_gray`, and
    `epd_frame_bytes_ok()` / `epd_display_frame()` so the server, relay, deck
    and Album paths accept either length and route by it.
  - CrowPanel: `ssd1683_dual` uploads a 4-gray waveform for a grey frame and
    writes both RAM planes. The waveform, gate and source rails and plane
    encoding are Good Display's set for their SSD1683 4.2" glass; on this
    panel VCOM stays the panel's own and the end option is the normal 0x22,
    since the set's 0x07 let the image go soft a second after each refresh.
    Checked on hardware: the selftest ramp and a live grey dashboard. Grey
    frame 53856 bytes.
  - The four UC8179 7.5" boards: `mono_spi` compiles the E1001's 4-gray path
    beside its 1bpp one, probing the glass for its waveform on the first grey
    paint only. Grey frame 96000 bytes.
  - X4: `ssd1677_gray` paints a grey frame through its 4-gray path while the
    build stays mono in every other respect. Grey frame 96000 bytes, the
    bytes CrossInk paints for `xteink_x4_gray`.
  - Each board's `-selftest` env shows the grey ramp. Only the CrowPanel's
    grey path is checked on hardware so far, and on the C3 and classic-ESP32 boards
    (no PSRAM) a grey frame needs twice the mono buffer of internal RAM,
    which is also unchecked. Relay-paired panels keep mono: the pairing
    report carries one gamut.

## [1.49.0] - 2026-10-20

### Added

- Elecrow CrowPanel ESP32 5.79" (`elecrow-crowpanel-579`): the 792x272
  black-and-white panel on a new `ssd1683_dual` driver for its two cascaded
  SSD1683 controllers. Each controller drives 396 of its 400 columns and the
  driver inserts the 8-column seam, so the frame is the 26928-byte 1-bit
  buffer of the `elecrow_crowpanel_579` kind. The rotary switch moves through
  the rotation and its press re-renders, the microSD slot is on its own bus,
  and the board has no battery sense. The module's 8 MB flash takes a new A/B
  table (`partitions_8m_ota.csv`, `sdkconfig.8m.defaults`). Runs on hardware;
  the microSD slot is not yet checked.

## [1.48.0] - 2026-10-15

### Added

- Soldered Inkplate 13SPECTRA (`soldered-inkplate-13spectra`): the 13.3"
  Spectra 6 panel on the shared T133A01 dual-controller driver with Soldered's
  init values, battery through the PCAL6416A expander (needs JP5 shorted) and
  the GPIO18 wake button. It registers with `rotation: 0`, so the server packs
  frames at the panel's portrait 1200x1600 stride even though the catalog entry
  for the kind is landscape. Every panel pin is driven low for 500 ms before
  power-on, as Soldered's library does, so paints after a deep-sleep wake work
  (#46), and the slow-refresh warning waits 30 s rather than 10 s since a good
  refresh takes about 22 s. The build declares the module's octal flash. Boot,
  colour, battery with JP5 shorted, button and timer wake and deep sleep are
  checked on hardware; JP5 open and the other board revision are not yet.

- `epdiy-v7-ed133ut2-wholerect`, the v7 build with `EPD_PAR_PARTIAL_WHOLE_RECT`:
  a grey partial drives every pixel of its whole rect through the clear and
  the grey matrix, not only the pixels and rows that differ from the glass
  copy, so a window updates as one conventional flash and shows exactly what
  the rect holds. For telling a masking fault from a wrong rect on glass
  (#39). The default build is unchanged.

### Fixed

- Holding Refresh to switch from Wi-Fi setup to Bluetooth no longer formats
  log messages on the small button-monitor task, avoiding its stack overflow
  on reTerminal E1003 with log capture enabled.
- reTerminal E1003 keeps its large HTTP response and touch-control buffers in
  PSRAM, leaving internal RAM for the display's DMA transfers and Bluetooth
  controller during setup and maintenance.

## [1.47.0] - 2026-10-11

### Added

- Partial refresh on the epdiy v7 + ED133UT2 (#39), so a small change such as
  a clock tick repaints only what changed instead of flashing the whole panel.
  The parallel driver keeps a copy of what the glass shows and drives only the
  pixels that differ: a grey partial runs the full clear and grey matrix on
  those pixels alone, so they land on the same tone as a full paint, and a
  1-bit partial is a few passes of black or white. After a reboot or deep sleep
  the first partial is a full refresh, so partials need the panel set to Stay
  awake in Tesserae. The board now advertises overlay schema 2, so the server
  sends small periodic changes as patches; in always-on mode the firmware
  fetches them just before each frame poll. It does not advertise proto v2,
  which would tell the server to leave touch controls out of the frame. The
  PaperS3 is unchanged. Checked on an ED133UT2 with
  `epdiy-v7-ed133ut2-partialtest`: a grey partial takes about 3 s and a 1-bit
  partial about 0.36 s, with the rest of the panel left still.

## [1.46.0] - 2026-10-11

### Added

- The Waveshare 7.3" e-Paper (F), the 7-colour ACeP glass, on an ESP32-S3
  (env `waveshare-epaper-73f`, kind `waveshare_epaper_73f`). It reuses the
  single-controller Spectra driver with the panel's own init block
  (`EPD_INIT_ACEP_7IN3F`); the frame is the server's `inky_7colour` packing,
  sent unchanged. The panel has no standard board, so the pins are a
  DevKitC-1 default and each can be overridden from `build_flags`. Unverified
  on hardware; flash `waveshare-epaper-73f-selftest` first.
- The epdiy v7 board with an ED133UT2 13.3" panel, 1600x1200 at 16 greys (env
  `epdiy-v7-ed133ut2`, kind `epdiy_v7_ed133ut2`, #39). It runs on the same
  parallel driver as the PaperS3, a FastEPD port, with the v7's TPS65185 and
  PCA9535 power path and gate timing from FastEPD and the grey matrix and VCOM
  (-2.28 V) tuned for this panel in bitbank2/FastEPD#44. Logs go to the UART
  with USB as the second console. The selftest's grey sheets have been seen on
  a real ED133UT2; a dashboard frame has not yet, so flash
  `epdiy-v7-ed133ut2-selftest` first.

### Fixed

- Tapping a device-drawn control to wake a reTerminal Sticky or M5Stack
  PaperMono no longer erases the other controls (#43). After deep sleep the
  SSD1677 driver no longer knows what is on the glass, so the press effect,
  drawn into a blank buffer, repainted the whole screen, and an unchanged
  frame (304) left it that way. The press effect is now skipped when the panel
  cannot refresh just that control, the tap is still sent, and such a wake
  fetches the full frame so the screen is redrawn and taps in the linger
  window that follows animate again. The reTerminal E1003 is unchanged.

## [1.45.0] - 2026-10-09

### Added

- The Good Display ESP32-133C02, Good Display's ESP32-S3 carrier for the
  13.3" GDEP133C02 Spectra 6 panel (env `gooddisplay-esp32-133c02`, kind
  `gooddisplay_esp32_133c02`). It shares the reTerminal E1004's dual-controller
  driver and frame format (960000 bytes, 4 bpp) and takes Good Display's own
  init values for this glass; the E1004 and EE02 keep theirs. The onboard
  microSD slot sits on its own SPI bus, and the three buttons on Ref2 boards
  are active-high, so boards can now declare either; Ref1 boards, which lack
  the buttons, run the same image. Verified on hardware by the contributor.

## [1.44.0] - 2026-10-05

### Added

- A third touch setting for the reTerminal E1003 and reTerminal Sticky,
  "Touch wake": tap (the default, as before) or gesture. With gesture, the
  GT911 is parked in its gesture mode across deep sleep (the datasheet's
  "doze" row, 0.78 mA typical) instead of scanning at several mA, and a double
  tap or a swipe wakes the panel; a first single tap does not, and taps work
  as usual once it is awake. The server sends it as `touch_wake` in the status
  config block next to `touch_enabled`; it is stored in NVS, an older server
  that never sends it leaves the mode alone, and a board whose TP_RST is not
  wired to the MCU keeps the tap wake. The gesture-mode path that sat behind
  the `TOUCH_GESTURE_SLEEP` build flag is now this runtime mode and the flag
  is gone (server #327).

## [1.43.0] - 2026-10-03

### Added

- Setup over USB. The console port now answers a small newline-delimited JSON
  protocol (docs/serial-setup-protocol.md): `get` says what the board is and
  how it is set up, and `set` saves Wi-Fi and the server the same way the
  hotspot form does, then restarts. The web flasher at tesserae.ink/flash and
  the Tesserae Cloud setup page use it to configure a board right after
  flashing it, with no hotspot step. The listener runs whenever the board is
  awake, so a plugged-in board can be reconfigured at any time.
- A Cloud tab on the setup hotspot, beside Local and Relay: the panel pairs
  with Tesserae Cloud with nothing but a claim code, the address being fixed.
  Local stays the default. The three ways in share one set of rules
  (src/setup_fields.c, host-tested).

### Changed

- The hotspot's connection switch has three segments. Cloud takes the cloud
  glyph that Remote used to wear; Relay gets a pair of passing arrows.
- The M5Paper build keeps the Wi-Fi receive path out of IRAM
  (`CONFIG_ESP_WIFI_RX_IRAM_OPT=n`). The console UART driver the serial setup
  installs lives in IRAM, and this board's link had 3.4 KB to spare. A panel
  fetching one frame per wake should not notice the slower receive path.

## [1.42.0] - 2026-09-30

### Fixed

- Deep-sleep current on the reTerminal E1003 and the other reTerminals
  (server #327). The rail latches added in 1.40.0 held their pins low with the
  ESP32-S3's internal pull-up still enabled, because the pins had been
  configured with it and a pad hold latches the pull-up along with the level.
  Each such pin drew roughly 70 uA through its own pull-up for the whole sleep:
  SD slot power on every reTerminal and the Sticky, the IT8951 and panel-bias
  enables (GPIO21, GPIO11) and, with touch off, the GT911 INT line on the
  E1003. The pulls are now switched off before each hold, and the same goes for
  the unused mic and header rail enables. Seeed's E1003 schematic has 100k
  pull-downs on all of these enables, so the rails still stay off.
- A wedged IT8951 no longer keeps the E1003 awake. The first HRDY timeout
  outside init now makes the rest of that operation skip its waits until the
  next init attempt. Before, every wait in the paint ran to its own 3 s cap,
  and the refresh wait repeats register reads up to 3000 times, so one wedge
  held the SoC at active current for minutes with nothing reaching the glass.
- A paint the driver reports as failed no longer stores the frame's ETag, so
  the next wake fetches and paints the frame again instead of getting a 304
  and leaving the old image up. This happens once per frame, so a driver whose
  timeout fires on paints that do land cannot cause a repaint on every wake.
- The first touch-on sleep after a touch-off one could end at once: the GT911
  had just been reset and could still hold INT low when INT joined the wake
  mask. The firmware now waits up to 100 ms for INT to go idle, and if it
  stays asserted the touch wake is skipped for that one sleep (buttons and the
  timer still wake the panel).

### Added

- With touch off, the E1003 logs whether TP_INT has an external pull-up on the
  digitiser side (`park_idle: TP_INT with controller asleep reads ...`), read
  with the controller asleep and only a weak internal pull-down on the line.
  If one is present, holding INT low through sleep costs that resistor's
  current, and the log line shows it.

## [1.41.0] - 2026-09-29

### Added

- Device log upload (protocol v1). Every `esp_log` line still goes to the UART
  unchanged; a copy, with the ANSI colour codes stripped, the query string of
  every `http://` / `https://` URL replaced by `?<redacted>` and any
  `Bearer <token>` by `Bearer <redacted>`, is kept in two places: a 3072-byte
  ring in RTC memory that survives deep sleep, software reset and panic (lost
  on power-off), and a 32 KB buffer in PSRAM holding the current boot. Each
  boot starts with a `# tesserae-log v1 fw=... boot=... reset=... wake=...
  epoch=...` header line. Nothing is sent unless the server asks: a `/status`
  response carrying `"logs": {"upload": true}` makes the panel POST the batch
  (`text/plain`) to `/api/v1/device/<id>/log` straight after the status and
  before Wi-Fi goes down, so a timed wake delivers the previous wake's tail,
  its paint included, with no extra radio time. The batch is the unsent part
  of the RTC ring from earlier boots followed by the current boot so far,
  front-truncated to 64 KB with a `# ... N bytes dropped` line. Bytes a server
  has accepted (any 2xx) are never sent again; a failed upload is not retried
  that wake and stays eligible for the next request. The always-on loop does
  the same on its heartbeat. Every status body advertises the capability as
  `"logs": {"schema": 1, "ring_bytes": 3072}`. Relay-only panels do not upload
  yet. Boards without PSRAM keep no wake buffer by default and upload from the
  RTC ring. Server #342.
- Detected-failure reports. A latch in RTC memory records the IT8951 failing
  its init verify once recovery is exhausted (`init_failed`), an HRDY timeout
  during image load or display commands (`ready_timeout`; a wedge the init
  ladder recovers from is not reported) and a LUTAFSR timeout
  (`refresh_timeout`), plus the BUSY timeouts in the mono,
  JD79676, SSD1677, Spectra 6 single, T133A01 and 10.85" drivers
  (`ready_timeout`), and a brownout, panic or watchdog as the reason a boot
  started. The next status carries it as `"diag": {"id", "paint_error",
  "reset", "at"}` on every beat until one comes back 2xx, so a paint that
  failed with the radio already down now reaches the server on the following
  wake, and the server can answer that same status with `logs.upload`. The id
  starts at a random value on power-on and moves on once per delivered
  report.

### Fixed

- A relay transport error during pairing no longer writes the pairing code to
  the log: the poll URL (`/v1/pair/<code>`) is logged with the code replaced.

## [1.40.0] - 2026-09-28

### Fixed

- reTerminal E1003: the GT911 digitiser is now commanded into its sleep mode
  before every deep sleep when the operator has touch switched OFF. This board
  does not gate the digitiser rail, and TP_RST is held high by an external
  pull-up, so the controller came out of reset at power-up and free-ran in
  normal scan for the entire sleep -- mA-class current, around the clock,
  whether or not anything was listening for a touch. Nothing in the firmware
  ever opened the bus to tell it otherwise: `touch_prepare_sleep()` runs only
  on the touch-enabled path, and the one low-power mode already implemented
  (gesture mode) is behind a build flag the shipping target does not set. The
  new park costs a ~120 ms controller reset on the following wake, since a
  sleeping GT911 stops answering its product id. TP_INT is driven low and
  latched for the sleep as part of Goodix's enter-sleep sequence -- the
  controller wakes on a high there, and a released line with nothing holding it
  can drift up on its own, which would have left the park looking like it
  worked while saving nothing. With touch ENABLED nothing changes: the
  controller still has to scan to wake the panel. Boards that gate the rail
  (Sticky, PaperMono) were already spending nothing here. Server #327.
- reTerminal E1001/E1002/E1003/E1004, Sticky: the microSD slot-power enable is
  latched at its off level through deep sleep rather than isolating with the
  rest of the pads. It was already driven low before sleeping, but that lasts
  only until the pads let go, leaving a load-switch enable floating for the
  whole interval -- a state its datasheet does not define.
- reTerminal E1003: the IT8951 rail enables (GPIO11, the TPS65185 bias rail;
  GPIO21, the controller core) are latched off through deep sleep the same way,
  including on wakes that synced the deck cache -- `sdcard_mount()` boots the
  controller for its own bus reasons well after the paint has slept it, and
  until now nothing put it back down before the sleep. Opt-in per board
  (`BOARD_EPD_HOLD_RAILS_IN_SLEEP`): the EE03, M5Paper and PaperS3 share this
  driver with different wiring and no open report.

These are correctness fixes against pin states that were undefined during
sleep, and the GT911 one has a datasheet-level explanation, but the actual
saving on this hardware is UNMEASURED -- no bench current figure was taken for
any of the three. The reporter's third-party measurements put the unexplained
E1003 sleep draw at ~4.95 mA, which is the right order for a scanning GT911.
Note also that the wake cycle itself is not free on this board (1.3 MB frame
over Wi-Fi plus a full GC16 paint, 288 times a day at a five-minute interval),
so a drain figure in percent per day cannot be attributed to sleep current
alone without separating the two.

## [1.39.0] - 2026-09-16

### Fixed

- The touch-linger values poll (`/frame/data`, ~1 s while awake after a
  tap) now feeds touch-v3 controls as well as the overlay and protocol-v2
  layers. A switch or bound button previously only learned its confirmed
  state from the next status poll, so the fill caught up on the next tap
  or heartbeat rather than a second or two after the action.
- A tap on a switch or a bound button keeps the radio up and lingers for
  at least 10 s even when the configured touch linger is 0, so the
  confirmed state has time to arrive from integrations that report it
  after the service call returns.

## [1.38.0] - 2026-09-16

### Added

- Touch-v3 buttons that carry a `value_key` (server 0.419.0 and later) hold
  an on/off state like a switch and are drawn with the whole rect inverted
  while on. State arrives seeded in the frame spec and moves on the values
  stream and the interact reconcile; a tap stays momentary and never flips
  it locally. Buttons without a binding are unchanged.

## [1.37.0] - 2026-09-14

### Added

- IT8951 boards can INIT-clear (mode 0, whole panel to white) before every
  full paint with `EPD_IT8951_INIT_BEFORE_FULL`, not only over a retained
  reference. Off by default; the EE03 header turns it on, where the extra
  ~4 s per paint is nothing at its cadence and it removes the retained-
  reference ghosting class (dmellok/tesserae#274) on the IT8951 side.
- The IT8951 driver logs the controller's firmware and waveform-LUT
  version strings, stored VCOM and temperature reading on every init, and
  the VCOM read-back after any override.

### Changed

- Seeed XIAO EE03: hardware-verified (selftest ramp, registration,
  dashboard frames over REST). Its IT8951 firmware ignores host VCOM
  writes, so `EPD_VCOM_MV` is now 0 (keep the stored value), overridable
  from build flags.

### Fixed

- The cold-boot logo splash could stay on the glass: the held frame ETag
  survived the splash, so an unchanged dashboard 304'd and the paint was
  skipped until content changed. The splash now drops the REST frame ETag
  and the relay ETag so the next poll always repaints.

## [1.36.0] - 2026-09-13

### Added

- M5Stack PaperMono and PaperMono Lite (env `m5stack-papermono`, kind
  `m5stack_papermono`): the 3.97" 480x800 4-level greyscale SSD1677 panel on
  an ESP32-S3R8, so it reuses the reTerminal Sticky's `ssd1677_gray` driver
  and the same 96000-byte 2bpp frame. The panel's reset and 3.3 V enable are
  outputs of an M5IOE1 I2C expander rather than GPIOs, so the driver now
  accepts `EPD_RST_M5IOE1_PIN` / `EPD_EN_M5IOE1_PIN` in place of
  `EPD_PIN_RST` / `EPD_PIN_EN`, routed through the new `src/m5ioe1.c`
  (outputs only). Battery voltage comes from the M5PM1 PMIC over I2C
  (`src/m5pm1.c`, `BOARD_BATTERY_M5PM1`): the cell reaches no ESP32 ADC pin.
  Two side keys (rotate prev / next, both ext1 wake) and the buzzer are
  wired. Not wired: FT6336G touch (a different register map from the GT911
  driver), the expander-gated microSD slot, the frontlight, the RGB LED.
  Verified on hardware 2026-09-12: selftest ramp, captive portal, register,
  a dashboard frame over REST (upright, correct greys), both side keys,
  PMIC battery.
- PaperMono, second pass the same day: FT6336G touch (new
  `src/touch_ft6336.c` behind the shared touch API, selected by
  `BOARD_TOUCH_FT6336`; reset and power on the expander, INT on GPIO4 in the
  ext1 wake mask, corner taps land on the frame's corners), the microSD deck
  cache over SDMMC with the slot rail and card detect on the expander
  (`SD_EN_M5IOE1_PIN` / `SD_DET_M5IOE1_PIN` in sdcard.c; a 16 GB card mounts
  at 20 MHz and passes the write/read selftest), partial refresh
  (`BOARD_OVERLAY_PARTIAL`, ~0.78 s a window, verified with the overlay
  selftest), the frontlight as server config `frontlight_pct` driven through
  the M5PM1's PWM0 (the PMIC keeps it lit across deep sleep), and the red
  LED as the boot indicator through the PMIC's LED_EN (`BOARD_LED_M5PM1` in
  led.c). The live touch path is not yet signed off: with Touch input on,
  the bench unit fell into a repaint-every-cycle loop that is most likely
  the touch3 spec restored from SD re-flagging a repaint on every boot (see
  notes/papermono-bringup-2026-09-12.md); the FT6336 driver now also holds
  INT high through deep sleep and withholds the touch wake if the line reads
  low, and the PMIC's battery sample is taken before any PMIC write.
  Second-day fixes (2026-09-13): `sdkconfig.usbjtag.defaults` now gives the
  main task 16 KB like every other fragment (8 KB overflowed on the SD-backed
  paths after the status post: a panic every cycle with a card fitted, on
  the PaperMono and potentially the PaperS3); PMIC transactions are paced
  and read-modify-writes are defensive; VBAT decodes all 16 bits (readings
  above 4096 mV were chopped to ~120 mV); the frontlight keeps the panel
  rail up because its LEDs sit on it; the SD slot rail is raised once and
  kept (`SD_RAIL_KEEP`); the FT6336 driver latches INT on a falling edge so
  the always-on loop catches short taps.
- `deck_cache` steps its DMA bounce buffer down from 32 KB when a contiguous
  block is not available (after Wi-Fi, TLS and touch buffers are up) instead
  of failing every frame write, and logs which step failed with errno.
- `ssd1677_gray` gained two per-glass knobs the PaperMono needed:
  `EPD_SSD1677_GRAY_TEMP` (the temperature value that selects the 4-gray OTP
  waveform; default the Sticky's 0x67, the PaperMono wants 0x5A and paints
  static with 0x67) and `EPD_SSD1677_GRAY_MID_SWAP` (which plane carries
  which mid-grey bit; the PaperMono's OTP table is the Sticky's swapped).
  Sticky behaviour is unchanged.

## [1.35.0] - 2026-09-11

Review of Seeed's reTerminal firmware hub (Seeed-Projects/OSHW-reTerminal-Series-E-D,
2026-09-11; notes/seeed-oshw-review-2026-09-11.md) brought the items below
across. Everything marked *bench* is compiled and wired but not yet measured
on hardware; see notes/testing-plan-2026-09-11.md.

### Added

- Light sleep during panel refreshes (`src/panel/busy_sleep.c`): every driver's
  BUSY wait now naps the SoC with a GPIO level wake on BUSY plus a timer
  backstop instead of spinning at full clock for the 2-30 s paint, as the
  official TRMNL build does on the same glass. Gated on the radios being down
  (every Wi-Fi / BLE start and stop reports in) and skipped while a host is on
  the native USB console; `-DEPD_NO_LIGHT_SLEEP` disables it. The paint log
  line now carries the nap count. The IT8951 boards (E1003, M5Paper, EE03)
  are excluded: their long wait polls a controller register over SPI and
  their HRDY waits are per-row, too short to nap. Two things the bench
  taught (E1002, 2026-09-11): the nap's timer backstop must exceed the S3's
  sleep entry overhead or IDF rejects it (floor 200 ms; the BUSY wake ends it
  early), and IDF's sleep GPIO workaround must be switched off for light
  sleep or every pad floats mid-waveform (the panel aborted, BUSY read high,
  a 29 s refresh "finished" in 11 s). With both fixed the E1002 splash takes
  its normal 29 s with the SoC awake for 0.3 s of it. *bench: paint-phase
  current still unmeasured.*
- Per-model battery state-of-charge tables for the E1001/E1002, E1003 and
  E1004 (Seeed's measured 101-point curves), replacing the generic two-segment
  Li-Po line on those boards. A full reTerminal now reads 100 percent at its
  real 4.11 V termination instead of never, and the middle of the curve stops
  under-reporting by about half.
- Board RTC support (`src/rtc_pcf8563.c`): the PCF8563 on every reTerminal is
  read at boot to seed the system clock (when its voltage-low flag is clear
  and the year is plausible) and written back whenever the server's Date
  header moves the clock by more than 2 s; CLKOUT is switched off. Quiet
  hours and wake alignment now have a clock before the first fetch.
- Charger IC readout (`src/sy6974.c`, read-only): the status heartbeat carries
  `vbus`, `charging` and, when raised, `battery_fault` from the SY6974 on
  every reTerminal (E1001/E1002 reach it over a second I2C bus on GPIO39/40).
  *bench: confirm the chip answers on each model.*
- Green status LED (`src/led.c`): on through a cold boot until the first
  paint, slow blink while the captive portal or a Bluetooth session is open,
  a short fast blink before a no-network retry sleep, dark on timed wakes and
  in deep sleep. E1001/E1002 GPIO6, E1003 GPIO16, E1004 GPIO48 (*bench: E1004
  polarity is disputed between Seeed's own sources*).
- E1001 fast and partial refresh in `mono_spi.c`, ported from bb_epaper (the
  TRMNL build's driver): a FAST full-refresh mode selectable at runtime and a
  `display_partial` path (previous frame to DTM1, new to DTM2, PTOU + DRF,
  forced full paint after 8 partials). Both compiled for the OTP and the
  register-LUT glass batches. The partial path, and with it the overlay
  capability on the E1001, stays behind `-DEPD_MONO_PARTIAL` until both
  batches pass on the bench; `seeed-reterminal-e1001-partialtest` is the
  bring-up env. *bench.*
- GT911 gesture mode across deep sleep behind `-DTOUCH_GESTURE_SLEEP` (E1003,
  Sticky): the controller is put into its low-power gesture mode before sleep
  and wakes the SoC on INT via ext0, instead of scanning at mA-class current
  for the whole sleep. Off by default. *bench: sleep current and whether a
  plain tap wakes.*
- IT8951 image loads at 10 MHz on the E1003 (second SPI device for the
  pixel-data burst only; commands and reads stay at 4 MHz). GT911 bus at
  400 kHz on the E1003.
- Core-dump partition (64 KB after ota_1) on every 16 MB OTA layout and
  flash core dumps enabled through `sdkconfig.coredump.defaults`; the 4 MB
  layouts are unchanged. Applies at the next USB flash, not over OTA.
- Timed deep-sleep wakes skip the bootloader's image hash
  (`CONFIG_BOOTLOADER_SKIP_VALIDATE_IN_DEEP_SLEEP`); power-on, RESET and OTA
  boots still validate and rollback is unaffected.
- reTerminal Sticky: the battery self-latch from the TRMNL Sticky build
  (GPIO45 data, GPIO46 clock) is driven at boot. *bench: whether a Sticky on
  battery now stays up after the power button is released.*
- microSD mounts log the card type, name and clock, and the retry ladder now
  also steps the SPI clock down (configured -> 4 MHz -> 1 MHz) between
  power-cycled attempts. The E1001 and E1002 start at 10 MHz instead of
  IDF's 20 MHz default, matching the E1004; a card in #34 passed init and
  then timed out on its first data read, which runs at the full clock.

### Changed

- The battery voltage is sampled once before the radio comes up and reused
  for the rest of the wake (60 s cache), so the status report no longer
  reads the cell under a Wi-Fi TX burst.
- E1004: the BUSY waits are bounded (PON 5 s, DRF 60 s, POF 5 s) and wait
  for BUSY to assert before polling for idle, so a stuck controller still
  reaches POF / DSLP / rail-off instead of hanging the wake.
- Unused load-switch enables (the microphone rail on GPIO38; on the E1003
  also the header rail on GPIO46) are driven low and held through deep sleep.
  *bench: sleep current before/after.*

### Fixed

- Shared-bus microSD boards (reTerminal E1001 / E1002 / E1003 / E1004) no
  longer leave the card half-selected on the panel's SPI lines after a failed
  mount: ESP-IDF's sdspi teardown hands the card's chip-select back as a
  floating input, and every panel refresh that followed ran over SCLK/MOSI
  with a fitted, unpowered, un-deselected card -- the "update logged as
  successful, glass unchanged" symptom whenever a card would not mount
  (firmware #34). Chip-select is now re-parked high and the slot rail cut
  after every failed mount and every unmount, the same parking the boot path
  already did.
- microSD probing tolerates slow-starting cards: the slot rail settles 50 ms
  (was 10 ms) before the first command, and card init gets up to three
  power-cycled attempts instead of ESP-IDF's single shot. Seeed's Arduino
  reference for these slots retries `SD.begin()` for seconds; the one-shot
  probe is the leading suspect for cards answering CMD59 with "illegal
  command" on an E1002 (firmware #34).

### Added

- `seeed-reterminal-e1002-sdtest`: microSD bring-up env for the E1002 (mount
  + write/read/digest-verify over serial), matching the E1001 / E1003 ones.

## [1.34.0] - 2026-09-11

### Added

- M5Stack M5Paper (env `m5stack-m5paper`), the original pre-S3 M5Paper: the
  4.7" 960x540 16-level greyscale panel reached through an IT8951 controller,
  so it reuses the E1003's `it8951_gray` driver with only a new board header.
  First classic-ESP32 (Xtensa LX6) target **with PSRAM**, on its own
  `sdkconfig.esp32-psram.defaults` (quad PSRAM, 16 MB flash, UART0 console) --
  the 259200-byte frame does not fit the classic ESP32's internal DRAM. One
  combined T-CON power/reset rail on GPIO23, a GPIO2 battery self-latch.
  Verified end-to-end on hardware 2026-09-10: panel, battery telemetry, the
  three side buttons cycling dashboards, the SHT30 sensor, and GT911 touch
  dispatch through the server. Not wired: microSD deck cache, and deep-sleep
  wake for touch or the outer buttons.
- `buttons.h` gained a classic-ESP32 deep-sleep wake backend. Its ext1 has no
  `ANY_LOW` mode and it has no GPIO deep-sleep wake, so it falls back to ext0
  on the refresh pin -- one button wakes, the rest work while awake. S3 / S2 /
  C6 / C3 button paths are byte-identical.
- `battery.c` picks the ADC calibration scheme per target
  (`ADC_CALI_SCHEME_*_SUPPORTED`) instead of hard-coding curve fitting, which
  the classic ESP32 lacks -- it has line fitting off eFuse Two Point / Vref.
  The `BATTERY_DEBUG_SWEEP` bring-up path chooses the same way.
- `it8951_gray` gained board knobs: `EPD_IT8951_FORCE_TEMP_C` (waveform-LUT
  temperature, default 14 as before; M5Paper uses 22), `EPD_IT8951_MIRROR_X`
  (the ED047TC1 is not left-right mirrored like the E1003's ED103TC2), and
  `EPD_VCOM_MV 0` to keep the controller's factory VCOM instead of overriding
  it. The stored VCOM is logged at init. Its selftest now clears the glass to
  white before painting the grey ramp -- on every board using this driver, not
  just the new one: a GC16 ramp painted straight after a cold power-up derives
  its transitions from whatever the controller's DRAM held, so the light bands
  came out uneven.
- GT911 touch on a board with no TP_RST line (`BOARD_TOUCH_RST_PIN` undefined):
  `touch_gt911.c` skips the reset / address-strap sequence and probes the
  controller's two possible I2C addresses. New `BOARD_TOUCH_FRAME_W/H` (default
  `EPD_WIDTH/HEIGHT`) let a board whose server renderer rotates the frame
  report taps in composition space -- the M5Paper composes 540x960 and
  `esp32_gray_bin` rotates to the 960x540 panel. Always-on only (deep-sleep
  touch wake needs the ext1 `ANY_LOW` the classic ESP32 lacks).
- New `src/sht3x.c`: a Sensirion SHT3x reader (its single-shot command set
  differs from the SHT4x and SHTC3), shares the I2C bus through
  `i2c_bus_get()`.

## [1.33.1] - 2026-09-09

### Fixed

- Over-the-air updates on the paperlesspaper OpenPaper 7: the wake's frame is
  released before the firmware download starts. The ESP32-C6 has no PSRAM, so
  holding the 192000-byte frame left no room for the TLS session and the
  download buffer, and both attempts on the bench failed (`download_error`,
  then `flash_error`). An applied install reboots without painting the frame
  anyway, and the ETag is stored at paint time, so a failed install simply
  refetches on the next wake. Frames flashed with v1.33.0 need one USB flash
  to pick this up; later updates go over the air.

## [1.33.0] - 2026-09-09

### Added

- paperlesspaper OpenPaper 7 (env `paperlesspaper-openpaper-7`): the first
  ESP32-C6 target, with its own `sdkconfig.c6.defaults` (UART0 console through
  the board's CP2102N, USB PHY off so GPIO12/13 are plain GPIO). The 7.3"
  Spectra 6 panel runs the single-controller driver with the vendor's own
  GDEP073E01 init block (`EPD_S6_INIT_GDEP073E01_V2`). The 4 × AAA NiMH pack
  reports through a new NiMH percentage curve, an active-low load switch and a
  fractional divider (`BOARD_BATTERY_DIVIDER_X100`); the low-battery goodbye
  and OTA floor are per-board overrides now, since the Li-Po figures would
  have hibernated a healthy NiMH pack. On a PSRAM-less board the frame
  download buffer is sized to one frame up front instead of doubling, so the
  192000-byte frame is allocated once and never copied. Confirmed on the bench
  2026-09-09: selftest bands, setup splash and a full server cycle; the glass
  is mounted upside down in the frame, so the board draws at 180 degrees.
- paperlesspaper OpenPaper L (env `paperlesspaper-openpaper-l`), built without
  the hardware: the 13.3" EL133UF3 panel on the same ESP32-C6. Its two
  controllers have no DC line (`EPD_NO_DC`: every command is one CS-framed
  burst, which is how the dual driver already framed them), and its
  960000-byte frame cannot exist in the C6's RAM, so `TESSERAE_STREAM_FRAMES`
  streams the HTTP body straight into the panel controllers in 100-row
  partial-window blocks (new `stream_begin / stream_rows / stream_end` driver
  entry points and `image_fetch_to_sink()`), and the splash renders in the
  same bands. The dual driver's clear now streams a half-row instead of
  allocating a 480 KB PSRAM scratch; the bytes on the wire are unchanged.

## [1.32.2] - 2026-09-08

### Fixed

- IT8951 panels (reTerminal E1003, XIAO EE03): the INIT clear that v1.28.1
  ran before a full paint following a tap echo now runs before any full paint
  that follows an earlier refresh in the same power session
  (dmellok/tesserae#274). A second full paint in a touch-linger window, with
  no partial pass in between, ghosted the same way: the controller keeps the
  previous image as its GC16 reference, and only a paint that starts from a
  cleared reference comes out clean on this glass. A hard reset still counts
  as clean unless a refresh ran within the previous two minutes, since the
  controller's memory can hold the old image across a short power-off. The
  first paint of a timed wake is unchanged; later paints in the same wake
  cost one extra flash and about 1.5 s.

## [1.32.1] - 2026-09-07

### Fixed

- The Waveshare ESP32 Driver Board factory image and flasher parts now place
  the bootloader at 0x1000, where the classic ESP32 ROM looks for it. v1.32.0
  merged it at 0x0, the S3 and C3 location, so the board reported "invalid
  header" on every boot after flashing. Other targets are unaffected.

## [1.32.0] - 2026-09-07

### Added

- Waveshare E-Paper ESP32 Driver Board with a 7.5" mono panel (V2, 800x480),
  as the `waveshare-esp32-driver-75` build. This is the first classic-ESP32
  target (ESP32-WROOM-32, 4 MB flash, no PSRAM, UART console), so it brings
  its own `sdkconfig.esp32.defaults` base and reuses the 4 MB A/B partition
  table. The panel is the same UC8179 glass as the reTerminal E1001 and the
  XIAO 7.5" boards, so the mono driver and the 48000-byte frame carry over
  unchanged. Built from the vendor pin map and not yet verified on hardware;
  flash the `-selftest` build first.

### Changed

- The USB-host check at sleep entry is now compiled only on chips with a
  USB-Serial-JTAG peripheral; the classic ESP32 goes straight to the battery
  path, as the older 4.2" client did.

## [1.31.0] - 2026-09-06

### Changed

- Bluetooth setup and maintenance now exit after a brief Refresh press and
  release instead of another 3-second hold. The screen shows the exit gesture,
  saved settings are retained, and expired maintenance QR codes are cleared.
  Leaving also cancels the saved-Wi-Fi connection wait; unfinished setup still
  returns to the captive portal.

## [1.30.1] - 2026-09-04

### Fixed

- reTerminal Sticky: a partial refresh no longer dims the rest of the page.
  The controller's partial waveform runs over the whole panel and drives
  every pixel whose two RAM planes differ; after a 4-gray paint the planes
  differ for every grey pixel, so a windowed patch shifted every grey on
  the page. Both planes are now seeded from the driver's mono shadow before
  the window is written, so everything outside it is a no-change pixel.
  Costs about 200 ms per patch (roughly 875 ms all in).

## [1.30.0] - 2026-09-04

### Added

- Partial refresh on the Seeed reTerminal Sticky. The SSD1677 driver gains a
  windowed two-tone partial path: the controller's differential partial
  waveform driven from a driver-kept 1bpp shadow of what the glass shows,
  with the frame rect transposed onto the controller's scan and the temp /
  border selection restored before the next 4-gray paint. A patch takes about
  620 ms against 1.2 s for a full paint and leaves the rest of the panel
  alone (verified with the new `seeed-reterminal-sticky-overlaytest` env).
  The board advertises overlay, so tap echo, touch-v3 primitives, live value
  slots and frame patches all apply; the overlay, touch-v3 and proto2 drawing
  code learned the 2bpp (4-gray) framebuffer format on the way, with host
  tests for the new depth. Quality and hygiene requests fall back to a full
  4-gray paint, since the glass has no grayscale partial. Icons come from the
  bundled Phosphor font as on the E1003. Env `seeed-reterminal-sticky-touch3test`
  exercises the primitives offline.

### Fixed

- The protocol v2 push stream (SSE) now stays connected. The pump's short
  read timeout, which an idle stream hits between 25-second keepalives, comes
  back from the HTTP client as a negative "try again" code rather than zero
  bytes, and the pump took it for a dropped connection: it closed and
  reopened the stream about once a second, so no server push ever arrived
  that way and the one-second linger poll was quietly doing all the work.
  A timed-out read is now treated as idle. Affects every board with overlay
  (reTerminal E1003, XIAO EE03, reTerminal Sticky).

## [1.29.1] - 2026-09-04

### Fixed

- Always-on panels now answer taps and front-button presses. The stay-awake
  loop only serviced the digitiser on boards with partial refresh, and never
  polled the buttons at all, so a reTerminal Sticky set to stay awake ignored
  every tap and press (and their beeps). Every touch board now polls the
  GT911 while awake, presses are dispatched like a button wake, and the
  touch driver configures TP_INT as an input on the warm init path too, where
  it had been left unconfigured.

## [1.29.0] - 2026-09-04

### Added

- Touch on the Seeed reTerminal Sticky: the board header now declares its
  GT911 (own I2C bus on SDA3/SCL2, INT GPIO21, RST GPIO41, power-gated by
  TOUCH_EN on GPIO42), so touch wake, stroke capture and the RTC wake-stub
  quick-tap path build for the `seeed-reterminal-sticky` env, switched on by
  the server's `touch_enabled` config like the E1003. To get there the GT911
  driver and the wake stub take a dedicated `BOARD_TOUCH_I2C_*` bus (falling
  back to the SHT4x bus), a gated `BOARD_TOUCH_EN_PIN` held high across deep
  sleep, and an opt-in `BOARD_TOUCH_HOLD_RST`; the shared I2C accessor caches
  one bus per hardware port instead of one overall. Orientation verified on
  hardware with the `-selftest` env's corner-tap readout (no swap, Y
  inverted).

## [1.28.1] - 2026-09-03

### Fixed

- IT8951 panels (reTerminal E1003, XIAO EE03): a full paint that follows a
  partial pass in the same wake now runs an INIT clear first
  (dmellok/tesserae#274). The controller derives GC16 transitions from the
  previous image it holds, and after a touch wake that hard-reset it and
  loaded only the tap echo's rect, that reference no longer matched the
  glass; the pushed frame painted in the linger window then left the old
  frame's dark content showing through, while timed paints stayed clean.
  INIT drives every pixel to white regardless of the reference, so the GC16
  that follows starts true. Costs one extra flash and about 1.5 s, only on
  full paints that follow a tap.

## [1.28.0] - 2026-09-03

### Added

- New target: Waveshare 10.85-inch e-Paper HAT+ (G) driven by an ESP32-S3
  Zero. The 1360x480 dual-controller B/W/Y/R panel has a dedicated software-SPI
  driver, because its reference adapter requires chip-select to pulse for every
  byte. Frames use the native 2bpp `bwry_4` wire format (163200 bytes) and are
  split into two 170-byte halves per row. Envs `waveshare-1085g` and
  `waveshare-1085g-selftest`, hardware-catalog kind `waveshare_1085g`.
  Verified on physical hardware.

## [1.27.4] - 2026-09-02

### Changed

- A pushed patch whose rects cover 60% or more of the panel now paints with
  a full flashing refresh instead of a GC16 window pass
  (dmellok/tesserae#274). The window pass transitions pixels without an
  inversion flash, so residue from a DU pass written just before it (the
  tap echo's inverted rect) can survive at high contrast; at that coverage
  the full refresh costs about the same and leaves clean glass. Smaller
  patches keep the flash-free GC16 window pass.

## [1.27.3] - 2026-09-01

### Added

- New target: Seeed XIAO ePaper Display Board EE03 driving the 10.3"
  monochrome panel (ED103TC2, 1872x1404, 16-level grayscale via an onboard
  IT8951E/DX). Reuses the it8951_gray driver unchanged; the board header
  carries the EE03 pin map (single PWR_EN rail gate on GPIO43, battery sense
  on GPIO1 gated by GPIO6, buttons on GPIO2/3/5, SHT40 on GPIO42/41).
  Envs `seeed-ee03` and `seeed-ee03-selftest`, hardware-catalog kind
  `seeed_ee03`, BLE hardware code 11. Builds green; awaiting hardware
  verification.

### Changed

- Server-pushed frame patches now refresh with the full-quality GC16
  waveform instead of DU (dmellok/tesserae#274). A patch is a content
  change rather than a tap echo, so it is not latency-bound, but it was
  painted with the echo path's fast 2-level waveform, which leaves a
  visible ghost on high-contrast areas that stays on glass until the next
  timed full repaint. GC16 clears as it paints and costs about 20% more
  than DU on the E1003 (1564 vs 1330 ms in the 2026-07-27 mode sweep).
  Touch echoes and slot value redraws keep their fast waveforms.

## [1.27.2] - 2026-08-31

### Fixed

- Seeed XIAO EE05 (JD79676): `bwry_4` indices stream verbatim and the 0/1
  swap LUT that exchanged black and white is dropped.

## [1.27.1] - 2026-08-31

### Changed

- An onboarded panel no longer needs a manual RESET after a long Wi-Fi
  outage (dmellok/tesserae#270). Previously, once the short retry ladder was exhausted and
  the captive portal expired idle, the device deep-slept with no wake
  source, so a network that is switched off overnight left the panel on the
  pairing screen until someone pressed RESET. Now a device that has already
  onboarded (home-server token or relay pairing) sleeps for 30 minutes
  after an idle portal expiry, wakes, retries the stored network, and on
  another miss reopens the portal; the cycle repeats until the network is
  back, so the panel rejoins on its own within one cycle of the outage
  ending. A never-onboarded device keeps the old behaviour, since there the
  stored configuration itself is the likely problem. Relay-paired panels
  without a home-server token now also get the retry ladder instead of
  dropping to the portal on the first missed connect.

## [1.27.0] - 2026-08-28

### Added

- Synchronized wake support. When the server's `/status` response carries a
  `wake_at` epoch (wake alignment enabled for the device), the sleep duration
  is now derived from that absolute target at the moment of deep-sleep entry,
  so the frame fetch and panel refresh that happen after the response no
  longer push the wake late. The wall clock is already disciplined from the
  server's `Date` header on every response; the adjustment applied by each
  discipline, measured against the time since the previous one, now also
  feeds a drift estimate (EWMA, kept in RTC RAM) that trims the deep-sleep
  timer, so long aligned sleeps land on the wall-clock instant rather than
  drifting with the internal RC oscillator. Servers that don't send `wake_at`
  see no behaviour change.

- The M5Stack PaperS3 selftest sheet now paints a candidate grey matrix on its
  bottom half, derived from the epdiy project's waveform for this exact glass
  (ED047TC1, from-white mode, LGPL-3.0). Where the shipped matrix mixes darken
  and lighten codes per level, the candidate is a pulse-width ramp: each level
  darkens for a number of passes proportional to its distance from white, so
  the ramp cannot invert, only space unevenly. Normal display keeps the shipped
  matrix until the candidate is judged on glass and promoted. The grey driver
  now accepts a candidate with a different pass count from the shipped matrix;
  the sheet runs the longer waveform and floats the shorter half's pixels for
  the extra passes.

## [1.26.1] - 2026-08-27

### Fixed

- Fixed downloaded pictures silently never reaching the screen on displays
  without extra memory when an SD card is fitted (seen on the Xteink X4). The
  picture was downloaded and checked, then a second copy of it was made, and on
  a full memory that copy quietly failed; the display logged nothing and kept
  its old image. The copy is no longer made at all.

## [1.26.0] - 2026-08-27

### Added

- Added support for the Xteink X4, the 4.26" e-ink reader, turning one into a
  dedicated Tesserae panel. Pictures are black and white. Its one usable key is
  the power button: it wakes the display and advances to the next dashboard in a
  rotation. Needs a Tesserae hardware entry for `xteink_x4`; the display pairs
  without one but never receives a picture it can show.

## [1.25.1] - 2026-08-27

### Fixed

- Fixed the beep never sounding on button-only displays (reTerminal E1001 and
  E1002). The beep setting was only written to flash on displays that also
  have a touch screen, so a button-only display re-learned it from the server
  on every wake, always after the moment of the press it should have sounded
  for. The setting now persists on any display with a buzzer, and the press
  beeps from the second wake after it is turned on.

## [1.25.0] - 2026-08-26

### Changed

- M5Stack PaperS3: the retuned grey matrix is promoted to the shipped
  waveform; the candidate ramp is corrected and an ordered check sheet added.

## [1.24.0] - 2026-08-26

### Added

- The PaperS3 grey selftest paints a lettered, scrambled bar sheet so a
  tester's ranking is not biased by position.

### Changed

- Every board now advertises `can_stay_awake`; whether a panel stays awake is
  the operator's decision in the server, not a board property.

## [1.23.0] - 2026-08-26

### Added

- Added support for the Seeed XIAO ePaper Display Board EE05 with the 2.13"
  quadruple-colour panel (black, white, yellow and red; issue #29). This is the
  first four-colour panel here that takes a single interleaved colour buffer
  rather than separate ink planes, so it arrives with a new JD79676 panel
  driver. The panel's controller drives 128 columns but only 122 reach the
  glass; the server is told about the hidden columns and pads the frame, so the
  firmware streams it unchanged. Not yet confirmed on physical hardware; flash
  the `seeed-ee05-selftest` build first. Its test pattern doubles as the
  bring-up questionnaire: which edge swallows the hidden columns, whether the
  colour order is right, and which way the rows run can all be read off a
  photo of the glass.

## [1.22.1] - 2026-08-25

### Fixed

- Fixed physical button presses not beeping on displays where the beep was
  turned on. Touches sounded correctly; presses did not. A press is handled
  almost at the top of boot, before the display or the network exist, and the
  setting it reads lives in flash that had not been initialised yet, so it read
  as switched off. Flash now comes up first and a press reads the real setting.

## [1.22.0] - 2026-08-24

### Added

- Displays in the reTerminal E series can now beep when you touch them or press
  a button. E-ink takes seconds to repaint, so until it does there is nothing to
  tell the person standing at the display that it heard them. The buzzer on the
  board sounds the moment the input registers, before the server is contacted at
  all, and the tone and volume are yours to choose from the display's settings
  in Tesserae. Off unless you turn it on. Needs Tesserae v0.362.0 or later.

## [1.21.0] - 2026-08-24

### Fixed

- A touch display that is already awake now picks up a whole new dashboard
  rather than sleeping through it. After a tap the display stays awake for its
  touch linger window, watching for small changes it can paint as rectangles,
  but a change too big for that arrives as a new frame instead, and nothing
  told the display to go and get one. Tapping a button that rewrites most of
  the screen therefore did nothing visible until the next scheduled wake, up to
  a full sleep interval later. The server now says when the frame on screen has
  been superseded (Tesserae v0.360.0), and the display fetches it before the
  window closes. Mains-powered displays bring their next scheduled check
  forward instead, so the panel's own refresh limit still governs how often the
  screen is driven. Displays showing a Deck page or Album photo from their own
  card are left alone.

## [1.20.0] - 2026-08-24

### Added

- Added support for the M5Stack PaperS3, the 4.7" touch e-ink handheld. This is
  the first display here whose screen has no controller chip of its own: the
  ESP32-S3 drives the glass directly and the sixteen grey levels come from a
  waveform table in the firmware rather than from the panel. Greyscale tuning is
  therefore a firmware change rather than a panel setting, and partial refresh is
  not available yet, so this display does not offer tap feedback or on-device
  touch controls. The touch digitiser is present but not yet enabled: the board
  gives the processor no touch reset line, which the existing touch driver needs.
  Not yet confirmed on physical hardware; flash the `m5stack-papers3-selftest`
  build first and check the sixteen grey bands are evenly spaced.

## [1.19.0] - 2026-08-23

### Added

- The reTerminal Sticky reports its battery through the onboard BQ27220
  fuel gauge (#27).

## [1.18.0] - 2026-08-23

### Added

- Added support for the Seeed reTerminal Sticky (SSD1677, 4-level
  grayscale), verified on hardware, built and published by CI (#25, #26).

### Fixed

- E1001 4-gray probe: sample the data line late, sanity-gate the answer, and
  remember it across wakes (#24).

## [1.17.1] - 2026-08-22

### Fixed

- Album sync reports a failing sync instead of showing "syncing"
  indefinitely (#23).

## [1.17.0] - 2026-08-22

### Added

- Always-on mode for mains-powered panels: the panel stays awake between
  refreshes instead of deep-sleeping (#22).

## [1.16.4] - 2026-08-20

### Fixed

- reTerminal E1001 4-gray: the firmware asks the panel which waveform it
  carries and drives it the way Seeed's own firmware does (#19).

## [1.16.3] - 2026-08-19

### Fixed

- Fixed the XIAO 7.5" ePaper Panel reporting an empty battery. It has a cell
  but no way to measure it, and it was sending a literal zero, which reads as
  flat rather than unknown. It now omits the reading entirely, so nothing shows
  a permanently empty battery for that display.

- Fixed over-the-air updates never installing on the XIAO 7.5" ePaper Panel.
  Updates are held back when a display is low on charge, and the unmeasurable
  battery above counted as empty, so every update was deferred indefinitely.
  Displays that cannot measure their charge now skip that check.

## [1.16.2] - 2026-08-19

### Fixed

- Fixed the browser flasher warning that a display was being given firmware
  built for the wrong processor. Every published image was labelled ESP32-S3
  regardless of the board, so the XIAO 7.5" ePaper Panel, which uses an
  ESP32-C3, was advertised incorrectly. The firmware itself was always correct,
  and anyone who flashed past the warning got a working display.

## [1.16.1] - 2026-08-19

### Fixed

- The setup screen now shows the Wi-Fi password for the display's own setup
  network, next to the network name. It named a network while giving no way to
  join it, leaving the QR code as the only route in, and many phones do not act
  on a Wi-Fi QR code. The password is also written to the serial log.

## [1.16.0] - 2026-08-19

### Added

- Added support for the Seeed XIAO 7.5" ePaper Panel, the all-in-one display
  built around a XIAO ESP32-C3. This is a different board from the XIAO ePaper
  7.5" kit already listed, which pairs an ESP32-S3 with a separate driver
  board, and the two are not interchangeable. Setup is through the captive
  portal, since the panel has no Refresh button, and it does not report battery
  level because the hardware provides no way to measure it. Not yet confirmed
  on physical hardware.

## [1.15.0] - 2026-08-19

### Changed

- Added a line to the setup screen on displays that support it, pointing out
  that holding Refresh switches to app setup over Bluetooth. The captive portal
  page already said so, but only once you had joined the Wi-Fi network the app
  was meant to save you from.

- Holding Refresh again for 3 seconds during Bluetooth setup now returns to the
  captive portal instead of leaving the display on the pairing screen for the
  rest of its five-minute window. The screen says so.

### Fixed

- Fixed the captive portal losing its automatic pop-up after a Bluetooth
  session. Returning to the portal left the previous DNS responder's socket
  open, so the new one could not start and the setup page had to be reached by
  typing its address.

## [1.14.0] - 2026-08-19

### Added

- Added a stable hardware identifier to Bluetooth discovery so Companion can
  show a nearby display's brand and model before connecting.

- Added a five-minute Bluetooth setup and maintenance mode for nearby Companion
  apps. On supported Seeed displays with a Refresh button, new displays open
  the captive-portal AP first and switch to Bluetooth after a 3-second Refresh
  hold; existing displays use the same gesture. The portal explains the app
  option, and Bluetooth timeout returns to the AP. Users can scan an ephemeral
  on-screen QR code or use a six-digit LE Secure Connections passkey to scan
  and test Wi-Fi, connect a Tesserae server, inspect bounded diagnostics,
  reboot, clear Wi-Fi settings, or factory reset. Configuration is saved only
  after both Wi-Fi and server checks pass, and the existing captive portal
  remains the fallback.

### Changed

- Aligned the Bluetooth setup screen with the captive-portal design, centering
  the Tesserae branding, QR code, Companion scan prompt, and fallback passkey.

- Limited the NimBLE setup stack to supported Seeed displays with a Refresh
  button. Other boards retain captive-portal setup without carrying an
  unreachable Bluetooth implementation.

### Fixed

- Fixed the nearby-network scan Companion runs during Bluetooth setup, which
  asked the Wi-Fi driver for a faster per-channel dwell than it accepts while
  Bluetooth is on. The driver rejected the request and warned, and the scan
  could return fewer networks than are really in range. Scans now use the
  driver's own timing whenever Bluetooth is active, and keep the faster dwell
  for the captive portal, where the radio is not shared.

- Increased the Bluetooth host task stack used by authenticated setup so
  connection key derivation cannot corrupt NimBLE state before the first
  Companion command.

- Serialized Bluetooth worker, host-loop, task, and memory shutdown so setup,
  Wi-Fi clearing, and factory-reset sessions no longer corrupt NimBLE queues or
  reboot unexpectedly during the next Companion connection.

- Prevented AP-first onboarding from rebooting when Companion requests its
  first Bluetooth Wi-Fi scan after switching from the captive portal.

- Allowed the same on-screen Bluetooth QR code to reconnect throughout its
  five-minute maintenance session, while deriving a new encrypted channel for
  every connection so captured commands cannot be replayed after reconnecting.

- Kept Bluetooth setup and maintenance text and QR codes inside their assigned
  regions across portrait and landscape displays, with shorter instructions
  and text-width-aware font scaling for each panel size.

- Returned a registered display to Bluetooth maintenance first after Companion
  clears its Wi-Fi, preserving its server identity and avoiding an unnecessary
  new pairing code; brand-new and factory-reset displays remain AP-first.

- Made a 3-second Refresh hold enter Bluetooth maintenance consistently during
  both deep-sleep wake and active button windows; short presses still perform
  an ordinary refresh after release.

- Allowed authenticated Bluetooth maintenance to repair only Wi-Fi while
  preserving the exact saved server URL and device token, avoiding an
  unnecessary new device pairing code.

- Allowed maintenance command acknowledgements and the Bluetooth disconnect to
  finish before rebooting, so Companion can visibly confirm restart and reset
  actions.

- Forced a full server-frame repaint after leaving Bluetooth maintenance so an
  unchanged `304` response cannot leave the setup QR code on the e-paper panel.

- Advertised the ephemeral Bluetooth session ID so Companion can distinguish a
  newly started maintenance session from an earlier one on the same display.

- Prevented reTerminal E1004 from rebooting while painting the Bluetooth setup
  QR screen, which left Companion seeing a stale advertisement and timing out
  while connecting.

- Connected saved Wi-Fi during Bluetooth maintenance so diagnostics report the
  display's live IP address and signal strength instead of blank values.

## [1.13.0] - 2026-08-12

### Fixed

- reTerminal E1001 legacy glass: the 4-gray LUTs are compensated for
  temperature, the plane encoding is derived from the hardware rather than
  assumed, the LUT drive time is stretched, and the border artefact is fixed.
  Panel refresh now confirms the refresh started before powering the panel
  down.

## [1.12.0] - 2026-08-06

### Added

- Added SD-backed offline Albums for storage-capable displays: manifests and
  verified frame blobs sync incrementally, up to 32 photos play sequentially or
  in a shuffle bag with the requested repeat policy, and local photo wakes keep
  Wi-Fi off between independent server heartbeats. One-off Image or Dashboard
  frames interrupt the Album until its next scheduled playback deadline without
  repeatedly postponing that deadline; reassignment or unbinding stops it on
  the next successful heartbeat.

### Fixed

- Stabilized reTerminal E1004 microSD reads after deep-sleep wake so cached
  Deck and Album frames remain usable instead of being treated as corrupt.

- Allowed the same rendered photo to occupy multiple Album positions without
  rejecting the complete collection manifest.

- Kept transient short SD reads from being mistaken for corrupt cached Deck or
  Album frames, and prevented repeated network frames from starving Album
  playback indefinitely.
