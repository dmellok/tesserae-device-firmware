# esp_lcd from ESP-IDF 5.5.2, patched

A copy of ESP-IDF 5.5.2's `components/esp_lcd`, overriding the framework's own,
with two upstream fixes to the RGB panel's bounce-buffer bookkeeping that no
5.5.x tag carries yet (espressif/esp-idf#19070):

- c0fb05b37e: resync the bounce-buffer index whenever DMA restarts
- 201ad05197: recover from excess as well as missing EOF counts

Without them one lost DMA interrupt (Wi-Fi starting on the panel's core is
enough) shifts the picture by one bounce band until the panel is reset.
A third change is Tesserae's own, in the MIPI DSI panel (`dsi/esp_lcd_panel_dpi.c`,
marked `TESSERAE`): with one frame buffer the panel can be given a longer span of
PSRAM in place of its own (`esp_lcd_dpi_panel_adopt_frame`) and told to read its
next frame from anywhere along it (`esp_lcd_dpi_panel_set_scanout`). The address
is written into the DMA's one link item in the interrupt that starts each frame,
so a frame is never half from one place and half from another. The reTerminal
D1001 slides a page by moving where the panel reads (src/panel/drivers/jd9365_dsi.c).
Upstream has no such call; keep it when the copy is moved to a newer IDF.

Delete the first two once the IDF in use carries both fixes. The test apps were
left out.
