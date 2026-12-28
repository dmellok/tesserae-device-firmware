# esp_new_jpeg

Builds for a lit screen with PSRAM (the Waveshare ESP32-S3-Touch-LCD-4) link
Espressif's JPEG decoder, `espressif/esp_new_jpeg`, fetched by the ESP-IDF
component manager at build time. It is what decodes a control panel's pictures
and a live camera's frames.

It is not part of this repository and it is not under this repository's
licence. It is distributed by Espressif as a compiled library without source,
under the "ESPRESSIF MIT License", which grants its permissions "for use on all
ESPRESSIF SYSTEMS products". Its text is in the component
(`managed_components/espressif__esp_new_jpeg/LICENSE` after a build) and at
https://components.espressif.com/components/espressif/esp_new_jpeg.

Why it is here: on an ESP32-S3 it decodes a 480x480 picture several times
faster than the open-source decoder (TJpgDec) the firmware used before it,
which is the difference between a camera that moves and one that steps. The
project's owner chose it on 7 December 2026 knowing the licence.

No other build links it. A build that must be source-only can go back to
TJpgDec: see the commit before the one that added this file.
