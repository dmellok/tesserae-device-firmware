/* sdcard.c -- runtime-probed microSD mount. See sdcard.h for the contract. */

#include "sdcard.h"
#ifdef TESSERAE_BOARD_SEEED_STICKY
#include "rest_config.h"
#endif

#if defined(TESSERAE_SD_SLOT)

#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_vfs_fat.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "pmic.h"    /* PhotoPainter: the TF slot rides the AXP2101 rails */
#include "sdmmc_cmd.h"

#if defined(SD_USE_SDMMC)
#include "driver/sdmmc_host.h"
#else
#include "driver/sdspi_host.h"
#include "driver/spi_master.h"
#endif

static const char *TAG = "sdcard";

/* Slot power and card detect. Usually GPIOs (SD_PIN_EN / SD_PIN_DET); the
 * M5Stack PaperMono has both on its M5IOE1 expander instead
 * (SD_EN_M5IOE1_PIN / SD_DET_M5IOE1_PIN, expander pin indices). */
#if defined(SD_EN_M5IOE1_PIN) || defined(SD_DET_M5IOE1_PIN)
#include "m5ioe1.h"
#endif
#if defined(SD_EN_M5IOE1_PIN)
#  define SD_HAVE_EN 1
#  define SD_RAIL_SET(on) ((void)m5ioe1_set_output(SD_EN_M5IOE1_PIN, (on)))
#elif defined(SD_PIN_EN)
#  define SD_HAVE_EN 1
#  define SD_RAIL_SET(on) gpio_set_level((gpio_num_t)SD_PIN_EN, (on))
#else
#  define SD_HAVE_EN 0
#  define SD_RAIL_SET(on) ((void)0)
#endif

static sdmmc_card_t *s_card;

/* A mount that failed earlier this wake, and the error it ended on. Plain RAM
 * on purpose: a deep-sleep wake starts from reset and clears it, so a card
 * put in while the board slept is found on the next wake. On a board with no
 * card-detect line an empty slot costs every attempt in sdcard_mount(), and
 * the decks and the albums each ask for the card at boot (firmware #168). */
static bool      s_mount_failed;
static esp_err_t s_mount_err;

bool sdcard_mounted(void) { return s_card != NULL; }

/* Release a slot-power latch left by sdcard_prepare_sleep(). A held pad
 * IGNORES gpio_set_level(), so every path that drives SD_PIN_EN has to call
 * this first or the rail never comes back after the first deep sleep. Cheap
 * no-op when nothing is held, and on boards whose rail is not a GPIO. */
static void sd_rail_unlatch(void)
{
#if defined(SD_PIN_EN)
    gpio_hold_dis((gpio_num_t)SD_PIN_EN);
#endif
}

/* Park the SD lines: CS driven high (deselected) and the slot rail off.
 * Called at boot (sdcard_quiesce) and again after every failed mount and
 * every unmount, because ESP-IDF's sdspi teardown (deinit_slot) hands CS
 * back as a FLOATING INPUT -- with a card fitted that is exactly the
 * half-selected state that stalled E1001 refreshes on the bench
 * (2026-07-23), and it is the state an E1002 sat in for the whole panel
 * refresh whenever its card failed to mount (firmware #34). */
static void park_lines(void)
{
    sd_rail_unlatch();   /* parking DRIVES the rail low; a latch would block it */
#if defined(SD_USE_SDMMC)
    /* Dedicated pins: nothing shares them, so parking is just the rail --
     * unless the board asks for it to stay up (SD_RAIL_KEEP). */
#if !defined(SD_RAIL_KEEP)
    SD_RAIL_SET(0);
#endif
#else
    gpio_config_t out = {
        .pin_bit_mask = (1ULL << SD_PIN_CS)
#ifdef SD_PIN_EN
                      | (1ULL << SD_PIN_EN)
#endif
        ,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    gpio_config(&out);
    gpio_set_level((gpio_num_t)SD_PIN_CS, 1);
#ifdef SD_PIN_EN
    gpio_set_level((gpio_num_t)SD_PIN_EN, 0);
#endif
#endif /* !SD_USE_SDMMC */
}

void sdcard_quiesce(void)
{
    /* Shared bus: deselect the card (CS high) and cut the slot rail so a
     * fitted card can never sit half-selected on the panel's SPI lines. The
     * sdspi driver re-owns CS on mount; mount re-raises the rail. */
    park_lines();
}

/* Card init is a one-shot in ESP-IDF (no retry inside sdmmc_card_init), and
 * a card that is still finishing its own power-on reset answers the first
 * commands with junk -- Seeed's Arduino reference for these slots retries
 * SD.begin() for seconds. Settle longer after raising the rail, and give the
 * probe a few power-cycled attempts before declaring the card absent. */
#ifndef SD_RAIL_SETTLE_MS
#define SD_RAIL_SETTLE_MS   50
#endif
#ifndef SD_MOUNT_ATTEMPTS
#define SD_MOUNT_ATTEMPTS   3
#endif
#define SD_RETRY_OFF_MS     100

static void slot_power_cycle(void)
{
#if SD_HAVE_EN && !defined(SD_RAIL_KEEP)
    SD_RAIL_SET(0);
    vTaskDelay(pdMS_TO_TICKS(SD_RETRY_OFF_MS));
    SD_RAIL_SET(1);
    vTaskDelay(pdMS_TO_TICKS(SD_RAIL_SETTLE_MS));
#else
    vTaskDelay(pdMS_TO_TICKS(SD_RETRY_OFF_MS));
#endif
}

#if !defined(SD_USE_SDMMC)
/* The SPI bus the card sits on, set up with the card's MISO. On boards where
 * the card shares the panel's bus, whichever side initialises it first decides
 * its pins; the other gets ESP_ERR_INVALID_STATE and inherits it. The panel
 * drivers configure the bus without a MISO (the panel never answers), so if the
 * panel came first the card could not reply and every mount timed out. */
static esp_err_t sd_bus_init(void)
{
    /* Shared panel bus: initialise it with the panel's own geometry so the
     * panel driver's later spi_bus_initialize() (which tolerates
     * ESP_ERR_INVALID_STATE) inherits a bus that fits full frames. */
    spi_bus_config_t bus = {
#ifdef SD_USE_DEDICATED_SPI
        .mosi_io_num = SD_PIN_MOSI,
        .miso_io_num = SD_PIN_MISO,
        .sclk_io_num = SD_PIN_SCLK,
        .max_transfer_sz = 4096,
#else
        .mosi_io_num = EPD_PIN_MOSI,
        .miso_io_num = SD_PIN_MISO,
        .sclk_io_num = EPD_PIN_SCLK,
        .max_transfer_sz = EPD_BUF_BYTES,
#endif
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
    };
#ifdef SD_USE_DEDICATED_SPI
    return spi_bus_initialize(SD_SPI_HOST, &bus, SPI_DMA_CH_AUTO);
#else
    return spi_bus_initialize(EPD_SPI_HOST, &bus, SPI_DMA_CH_AUTO);
#endif
}
#endif /* !SD_USE_SDMMC */

void sdcard_reserve_bus(void)
{
#if !defined(SD_USE_SDMMC) && !defined(SD_USE_DEDICATED_SPI)
    /* Claim the shared bus before anything can paint: since the cold-boot
     * splash moved ahead of the Wi-Fi start (v1.56.0), the panel was setting
     * the bus up first, and the card stopped mounting on every boot that drew
     * the logo. A deep-sleep wake mounts before the panel and was unaffected;
     * this makes a cold boot match it. No card power, no mount. */
    esp_err_t err = sd_bus_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "reserving the shared bus: %s", esp_err_to_name(err));
    }
#endif
}

bool sdcard_mount(void)
{
    if (s_card) return true;
#ifdef TESSERAE_BOARD_SEEED_STICKY
    /* Do not even raise the rail when the user has no card. The shared
     * display bus is still reserved independently before the first paint. */
    if (rest_config_get()->skip_sd_card) return false;
#endif
    if (s_mount_failed) {
        /* Nothing to undo: the failed attempt already parked the lines and
         * cut the slot rail, and nothing below has run. */
        ESP_LOGI(TAG, "mount skipped: the earlier attempt this wake failed (%s)",
                 esp_err_to_name(s_mount_err));
        return false;
    }

#ifdef BOARD_HAS_PMIC
    /* PhotoPainter: the TF slot is on the AXP2101's ALDO rail group, which
     * may still be down this early in the wake (the panel driver raises it
     * much later). Idempotent + cheap on repeat calls; no-op on non-PMIC. */
    pmic_init();
    pmic_rails_set(true);
    vTaskDelay(pdMS_TO_TICKS(10));   /* rail settle before the probe */
#endif

#if defined(SD_DET_M5IOE1_PIN)
    /* Card-detect on the expander, active low like the GPIO flavour below. A
     * failed expander read falls through to the mount attempt rather than
     * declaring the slot empty. */
    {
        int lvl = 0;
        if (m5ioe1_read_input(SD_DET_M5IOE1_PIN, &lvl) == ESP_OK && lvl != 0) {
            ESP_LOGD(TAG, "no card detected");
            return false;
        }
    }
#elif defined(SD_PIN_DET)
    /* Card-detect is active low. No card -> skip the whole probe (fast path
     * for cardless devices on every wake). */
    gpio_config_t det = {
        .pin_bit_mask = 1ULL << SD_PIN_DET,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    gpio_config(&det);
    if (gpio_get_level((gpio_num_t)SD_PIN_DET) != 0) {
        ESP_LOGD(TAG, "no card detected");
        return false;
    }
#endif
#if SD_HAVE_EN
    /* Slot power gate (active high). Give the card a moment on the rail. */
#ifdef SD_PIN_EN
    sd_rail_unlatch();   /* or the last sleep's latch swallows SD_RAIL_SET(1) */
    gpio_config_t en = {
        .pin_bit_mask = 1ULL << SD_PIN_EN,
        .mode = GPIO_MODE_OUTPUT,
    };
    gpio_config(&en);
#endif
    SD_RAIL_SET(1);
    vTaskDelay(pdMS_TO_TICKS(SD_RAIL_SETTLE_MS));
#endif

    esp_vfs_fat_sdmmc_mount_config_t mnt = {
        .format_if_mount_failed = false,   /* the card is the USER'S: never format */
        .max_files = 4,
        .allocation_unit_size = 0,
    };
    esp_err_t err;

#if defined(SD_USE_SDMMC)
    /* Dedicated SDMMC pins; 1-bit keeps the pin count and EMI down and is
     * ample for <=1 MB frames (~2 MB/s). */
    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
    slot.clk = (gpio_num_t)SD_MMC_PIN_CLK;
    slot.cmd = (gpio_num_t)SD_MMC_PIN_CMD;
    slot.d0  = (gpio_num_t)SD_MMC_PIN_D0;
    slot.width = 1;
    slot.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;
    for (int attempt = 1;; attempt++) {
        err = esp_vfs_fat_sdmmc_mount(SDCARD_MOUNT_POINT, &host, &slot, &mnt, &s_card);
        if (err == ESP_OK || attempt >= SD_MOUNT_ATTEMPTS) break;
        ESP_LOGW(TAG, "mount attempt %d: %s; retrying", attempt, esp_err_to_name(err));
        slot_power_cycle();
    }
#else
    /* Fellow SPI devices must stay quiet while the card talks: park every
     * panel chip-select deselected. On the E1003 the IT8951 also shares the
     * READ line (MISO 8), and SD access requires it POWERED AND BOOTED --
     * every other state corrupts the bus (bench 2026-07-24: unpowered = ESD
     * clamp kills even card init; RST floating = jabber; RST held low =
     * line drag, ~123 ms/block). Boot it cleanly here with CS parked high;
     * the panel driver then SOFT-ATTACHES to the already-booted chip rather
     * than power-cycling it (power-cycling a live controller wedges it; a
     * GPIO "off" never truly discharges it -- see it8951_gray.c). */
    {
        uint64_t park_mask = 0;
#ifdef EPD_PIN_CS
        park_mask |= 1ULL << EPD_PIN_CS;
#endif
#ifdef EPD_PIN_CS_M
        park_mask |= 1ULL << EPD_PIN_CS_M;
#endif
#ifdef EPD_PIN_CS_S
        park_mask |= 1ULL << EPD_PIN_CS_S;
#endif
#ifdef EPD_PIN_VCC_EN
        park_mask |= (1ULL << EPD_PIN_EN) | (1ULL << EPD_PIN_VCC_EN)
                   | (1ULL << EPD_PIN_RST);
#endif
        if (park_mask) {
#if defined(EPD_PIN_VCC_EN) && defined(BOARD_EPD_HOLD_RAILS_IN_SLEEP)
            /* This function boots the IT8951 itself rather than going through
             * the panel driver, so it owns the other half of the deep-sleep
             * rail latch: without these the controller stays dark and every
             * card access on the shared bus fails against an unpowered chip
             * (the ESD-clamp failure mode from the 2026-07-24 bench). */
            gpio_hold_dis((gpio_num_t)EPD_PIN_EN);
            gpio_hold_dis((gpio_num_t)EPD_PIN_VCC_EN);
#endif
            gpio_config_t park = {
                .pin_bit_mask = park_mask,
                .mode = GPIO_MODE_OUTPUT,
                .pull_up_en = GPIO_PULLUP_ENABLE,
            };
            gpio_config(&park);
#ifdef EPD_PIN_CS
            gpio_set_level((gpio_num_t)EPD_PIN_CS, 1);
#endif
#ifdef EPD_PIN_CS_M
            gpio_set_level((gpio_num_t)EPD_PIN_CS_M, 1);
#endif
#ifdef EPD_PIN_CS_S
            gpio_set_level((gpio_num_t)EPD_PIN_CS_S, 1);
#endif
#ifdef EPD_PIN_VCC_EN
            gpio_set_level((gpio_num_t)EPD_PIN_EN, 1);
            gpio_set_level((gpio_num_t)EPD_PIN_VCC_EN, 1);
            vTaskDelay(pdMS_TO_TICKS(20));
            gpio_set_level((gpio_num_t)EPD_PIN_RST, 1);
            vTaskDelay(pdMS_TO_TICKS(10));
            gpio_set_level((gpio_num_t)EPD_PIN_RST, 0);
            vTaskDelay(pdMS_TO_TICKS(10));
            gpio_set_level((gpio_num_t)EPD_PIN_RST, 1);
            vTaskDelay(pdMS_TO_TICKS(200));   /* controller boot to idle */
#endif
        }
    }

#ifdef SD_USE_DEDICATED_SPI
    const spi_host_device_t sd_host = SD_SPI_HOST;
#else
    const spi_host_device_t sd_host = EPD_SPI_HOST;
#endif
    err = sd_bus_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "spi_bus_initialize: %s", esp_err_to_name(err));
        goto fail_power;
    }
    /* SD lines idle high; weak pull-ups firm up the shared lines between
     * blocks (standard SDSPI practice, matters on loaded buses). */
    gpio_set_pull_mode((gpio_num_t)SD_PIN_MISO, GPIO_PULLUP_ONLY);
#ifndef SD_USE_DEDICATED_SPI
    gpio_set_pull_mode((gpio_num_t)EPD_PIN_MOSI, GPIO_PULLUP_ONLY);
#endif
    gpio_set_pull_mode((gpio_num_t)SD_PIN_CS, GPIO_PULLUP_ONLY);

    sdmmc_host_t host = SDSPI_HOST_DEFAULT();
    host.slot = sd_host;
#ifdef SD_SPI_MAX_KHZ
    /* Boards with a heavily loaded shared bus (E1003: the IT8951 hangs off
     * the same MISO) can't run the SDSPI default 20 MHz -- init passes but
     * bulk data reads fail (bench 2026-07-24). */
    host.max_freq_khz = SD_SPI_MAX_KHZ;
#elif defined(SD_SPI_HZ)
    host.max_freq_khz = SD_SPI_HZ / 1000;
#endif
    sdspi_device_config_t slot = SDSPI_DEVICE_CONFIG_DEFAULT();
    slot.host_id = sd_host;
    slot.gpio_cs = (gpio_num_t)SD_PIN_CS;
    for (int attempt = 1;; attempt++) {
        err = esp_vfs_fat_sdspi_mount(SDCARD_MOUNT_POINT, &host, &slot, &mnt, &s_card);
        if (err == ESP_OK || attempt >= SD_MOUNT_ATTEMPTS) break;
        /* A failed attempt leaves CS floating (IDF deinit_slot); the next
         * sdspi init re-owns it, so only the rail needs cycling here. Step
         * the data clock down as well: Seeed's own SD code never exceeds
         * 4 MHz on this shared bus and ladders 4 -> 2 -> 1 MHz on failure,
         * and the E1004 showed a card that inits fine at 20 MHz and then
         * times out on its first bulk read. */
        int next_khz = host.max_freq_khz > 4000 ? 4000
                     : host.max_freq_khz > 1000 ? 1000 : host.max_freq_khz;
        ESP_LOGW(TAG, "mount attempt %d at %d kHz: %s; power-cycling the slot, next %d kHz",
                 attempt, host.max_freq_khz, esp_err_to_name(err), next_khz);
        host.max_freq_khz = next_khz;
        slot_power_cycle();
    }
#endif

    if (err != ESP_OK) {
        ESP_LOGW(TAG, "mount failed: %s (cache disabled this wake)",
                 esp_err_to_name(err));
        s_card = NULL;
        goto fail_power;
    }
    ESP_LOGI(TAG, "mounted %s (%llu MB, %llu MB free) %s %.*s @ %d kHz",
             SDCARD_MOUNT_POINT,
             ((uint64_t)s_card->csd.capacity * s_card->csd.sector_size) >> 20,
             sdcard_free_bytes() >> 20,
             s_card->is_mmc ? "MMC" : (s_card->ocr & (1u << 30)) ? "SDHC/SDXC" : "SDSC",
             (int)sizeof s_card->cid.name, s_card->cid.name, s_card->max_freq_khz);
    return true;

fail_power:
    /* Not just the rail: re-park CS too. IDF's failed-mount teardown leaves
     * it a floating input, and the panel refresh that follows runs over the
     * same SCLK/MOSI lines with the card still fitted. */
    park_lines();
    /* Remembered for the rest of this wake, so the next caller does not pay
     * for the same attempts again. An empty slot seen on a card-detect line
     * returns above and is not remembered: asking again costs nothing. */
    s_mount_failed = true;
    s_mount_err = err;
    return false;
}

void sdcard_unmount(void)
{
    if (s_card) {
        esp_vfs_fat_sdcard_unmount(SDCARD_MOUNT_POINT, s_card);
        s_card = NULL;
    }
    /* Cut slot power and re-park CS, which the sdspi teardown hands back as a
     * floating input. This leaves the rail DRIVEN low, which lasts only until
     * the pads isolate; sdcard_prepare_sleep() is what makes it last. */
    park_lines();
}

void sdcard_prepare_sleep(void)
{
    sdcard_unmount();   /* drives the rail low via park_lines() */

#if defined(EPD_PIN_VCC_EN) && defined(BOARD_EPD_HOLD_RAILS_IN_SLEEP)
    /* Hand the IT8951 back the way it8951_sleep() left it. The deck sync runs
     * AFTER the paint (main.c: epd_sleep() at the paint, deck_sync_tail() well
     * below it), so on any wake that touched the card, sdcard_mount() has since
     * unlatched these and driven them high for its own bus reasons -- and
     * nothing else would put them down again before the sleep. Idempotent on a
     * cycle that never mounted: the pads are still latched low and the writes
     * are no-ops. */
    gpio_set_level((gpio_num_t)EPD_PIN_EN, 0);
    gpio_set_level((gpio_num_t)EPD_PIN_VCC_EN, 0);
    /* sdcard_mount() parked these with the internal pull-up on; a held-low
     * pad with its pull-up latched leaks ~70 uA each (server #327). */
    gpio_set_pull_mode((gpio_num_t)EPD_PIN_EN, GPIO_FLOATING);
    gpio_set_pull_mode((gpio_num_t)EPD_PIN_VCC_EN, GPIO_FLOATING);
    gpio_hold_en((gpio_num_t)EPD_PIN_EN);
    gpio_hold_en((gpio_num_t)EPD_PIN_VCC_EN);
    gpio_deep_sleep_hold_en();
#endif

#if defined(SD_PIN_EN) && !defined(SD_RAIL_KEEP)
    /* Latch that low level through the sleep. Without this the pad isolates
     * with everything else and the load switch is left with a floating enable
     * for minutes at a time.
     *
     * park_lines() configured the pin with the internal pull-up on, and the
     * hold latches that too: a pull-up into a pad held low costs ~70 uA for
     * the whole sleep (server #327). Pulls off first. */
    gpio_set_pull_mode((gpio_num_t)SD_PIN_EN, GPIO_FLOATING);
    gpio_hold_en((gpio_num_t)SD_PIN_EN);
    gpio_deep_sleep_hold_en();
#endif
}

void *sdcard_handle(void) { return s_card; }

uint64_t sdcard_free_bytes(void)
{
    if (!s_card) return 0;
    uint64_t total = 0, free_b = 0;
    if (esp_vfs_fat_info(SDCARD_MOUNT_POINT, &total, &free_b) != ESP_OK) return 0;
    return free_b;
}

#endif /* TESSERAE_SD_SLOT */
