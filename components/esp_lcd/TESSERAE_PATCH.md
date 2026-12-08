# esp_lcd from ESP-IDF 5.5.2, patched

A copy of ESP-IDF 5.5.2's `components/esp_lcd`, overriding the framework's own,
with two upstream fixes to the RGB panel's bounce-buffer bookkeeping that no
5.5.x tag carries yet (espressif/esp-idf#19070):

- c0fb05b37e: resync the bounce-buffer index whenever DMA restarts
- 201ad05197: recover from excess as well as missing EOF counts

Without them one lost DMA interrupt (Wi-Fi starting on the panel's core is
enough) shifts the picture by one bounce band until the panel is reset.
Delete this copy once the IDF in use carries both fixes. The test apps were
left out.
