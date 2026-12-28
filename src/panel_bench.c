/*
 * panel_bench.c: a serial bench for the reTerminal Sticky's panel.
 *
 * BENCH ONLY (-DEPD_BENCH, the seeed-reterminal-sticky-bench env). No
 * networking and no panel driver: the board takes one line of commands at a
 * time on its console and does exactly what the line says to the controller
 * behind the glass, so a waveform or a sequence can be tried from a script on
 * the computer without a build for each try. The answers carry the board's
 * own clock, in microseconds, which is what times a refresh.
 *
 * The board keeps two pictures, both 2 bits a pixel in the frame's own layout
 * (480 x 800, 0 = black .. 3 = white): `fb`, what is to be shown, and `shown`,
 * what the glass is taken to show. A stream command sends, for every pixel of
 * a controller window, a code looked up from the pair (shown, fb), so the
 * script decides what each change means.
 *
 * A line is commands separated by ';'. Each answers one line starting "> ",
 * and the line ends with "OK" (or "ERR ..."). Numbers are decimal but for
 * command and data bytes, which are hex.
 *
 *   id                      power the panel, reset it, say which controller
 *   en 0|1                  panel power
 *   rst [low_ms high_ms]    hardware reset
 *   busy                    the BUSY line, and which level means busy
 *   busyact 0|1             set which level means busy
 *   c CC [DD..]             command CC with data bytes (hex, spaces optional)
 *   r CC N [s]              command CC, read N bytes back (s: wait for BUSY
 *                           between the two)
 *   w [timeout_ms]          wait until not busy; answers the time it took
 *   d MS                    delay
 *   spi HZ                  bus clock for writes
 *   fill X Y W H V          fill a frame rect of fb with level V
 *   img X Y W H HEX         a frame rect of fb from 2bpp rows (W a multiple of 4)
 *   commit [X Y W H]        shown := fb (the rect, or all of it)
 *   shown X Y W H V         fill a frame rect of shown with level V
 *   px CC MAP [CX CY CW CH] stream 2-bit codes after command CC: MAP is 16
 *                           digits 0..3, indexed shown * 4 + fb. The window is
 *                           in CONTROLLER pixels (800 x 480; controller pixel
 *                           (cx, cy) is frame pixel (cy, cx)), CX and CW
 *                           multiples of 4. Default: the whole scan.
 *   pl CC MAP [CX CY CW CH] the same as one bit a pixel: MAP is 16 digits
 *                           0..1, CX and CW multiples of 8.
 *   dinit / dfull / dsleep  the real driver: init, a whole refresh of fb, sleep
 *   dpart X Y W H           the real driver's partial of a frame rect of fb
 *   temp                    the board's SHT40
 *   t                       the clock
 *
 * The commands that program a controller's one-time memory are refused.
 */
#include "app_config.h"

#if defined(EPD_BENCH) && defined(PANEL_DRIVER_SSD1677_GRAY)

#include "panel_bench.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "driver/uart.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sht4x.h"
#include "epd_driver.h"

#define BENCH_LINE_MAX 8400
#define SCAN_W EPD_PANEL_SCAN_W
#define SCAN_H EPD_PANEL_SCAN_H
#define FB_STRIDE (EPD_WIDTH / 4)

static spi_device_handle_t s_wr, s_rd;
static int s_hz = 4 * 1000 * 1000;
static uint8_t *s_fb, *s_shown;
static int s_busy_active = 0;   /* the level that means busy */
static int s_ic = 0;            /* 1677, 2677, or 0 before `id` */
static volatile int64_t s_edge_us;   /* when BUSY last changed */

static void IRAM_ATTR busy_isr(void *arg)
{
    (void)arg;
    s_edge_us = esp_timer_get_time();
}

static inline bool is_busy(void) { return gpio_get_level(EPD_PIN_BUSY) == s_busy_active; }

static void tx(const uint8_t *data, size_t len)
{
    for (size_t off = 0; off < len; off += 4096) {
        spi_transaction_t t = {0};
        const size_t n = (len - off > 4096) ? 4096 : (len - off);
        t.length = n * 8;
        t.tx_buffer = data + off;
        spi_device_polling_transmit(s_wr, &t);
    }
}

static void wr_cmd(uint8_t c)
{
    gpio_set_level(EPD_PIN_DC, 0);
    tx(&c, 1);
    gpio_set_level(EPD_PIN_DC, 1);
}

static void add_writer(void)
{
    spi_device_interface_config_t dev = {
        .clock_speed_hz = s_hz,
        .mode = 0,
        .spics_io_num = -1,
        .queue_size = 1,
    };
    ESP_ERROR_CHECK(spi_bus_add_device(EPD_SPI_HOST, &dev, &s_wr));
}

static void port_up(void)
{
    gpio_config_t out = {
        .mode = GPIO_MODE_OUTPUT,
        .pin_bit_mask = (1ULL << EPD_PIN_RST) | (1ULL << EPD_PIN_DC) | (1ULL << EPD_PIN_CS) |
                        (1ULL << EPD_PIN_EN)
#ifdef SD_PIN_CS
                        | (1ULL << SD_PIN_CS)
#endif
        ,
    };
    gpio_config(&out);
    gpio_config_t in = {
        .mode = GPIO_MODE_INPUT,
        .pin_bit_mask = (1ULL << EPD_PIN_BUSY),
        .intr_type = GPIO_INTR_ANYEDGE,
    };
    gpio_config(&in);
    gpio_install_isr_service(0);
    gpio_isr_handler_add(EPD_PIN_BUSY, busy_isr, NULL);
#ifdef SD_PIN_CS
    gpio_set_level(SD_PIN_CS, 1);   /* the card shares the bus: keep it off it */
#endif
    gpio_set_level(EPD_PIN_CS, 1);
    gpio_set_level(EPD_PIN_DC, 1);
    gpio_set_level(EPD_PIN_RST, 1);
    gpio_set_level(EPD_PIN_EN, 1);

    spi_bus_config_t bus = {
        .miso_io_num = -1,
        .mosi_io_num = EPD_PIN_MOSI,
        .sclk_io_num = EPD_PIN_SCLK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = 4096,
    };
    /* The card slot shares this bus and may have brought it up already. */
    const esp_err_t bus_err = spi_bus_initialize(EPD_SPI_HOST, &bus, SPI_DMA_CH_AUTO);
    if (bus_err != ESP_OK && bus_err != ESP_ERR_INVALID_STATE) ESP_ERROR_CHECK(bus_err);
    add_writer();
    spi_device_interface_config_t rd = {
        .clock_speed_hz = 1 * 1000 * 1000,
        .mode = 0,
        .spics_io_num = -1,
        .queue_size = 1,
        .flags = SPI_DEVICE_3WIRE | SPI_DEVICE_HALFDUPLEX,
    };
    ESP_ERROR_CHECK(spi_bus_add_device(EPD_SPI_HOST, &rd, &s_rd));
}

static void hw_reset(int low_ms, int high_ms)
{
    gpio_set_level(EPD_PIN_RST, 0);
    vTaskDelay(pdMS_TO_TICKS(low_ms));
    gpio_set_level(EPD_PIN_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(high_ms));
}

/* Command, then `n` bytes read back on the data line. */
static bool rd_reg(uint8_t c, uint8_t *out, size_t n, bool settle, int timeout_ms)
{
    spi_device_acquire_bus(s_rd, portMAX_DELAY);
    gpio_set_level(EPD_PIN_DC, 0);
    gpio_set_level(EPD_PIN_CS, 0);
    spi_transaction_t t = {0};
    t.flags = SPI_TRANS_USE_TXDATA;
    t.length = 8;
    t.tx_data[0] = c;
    esp_err_t err = spi_device_polling_transmit(s_rd, &t);
    bool ready = true;
    if (settle) {
        gpio_set_level(EPD_PIN_CS, 1);
        const int64_t until = esp_timer_get_time() + (int64_t)timeout_ms * 1000;
        vTaskDelay(1);
        while (is_busy() && esp_timer_get_time() < until) vTaskDelay(1);
        ready = !is_busy();
        gpio_set_level(EPD_PIN_CS, 0);
    }
    gpio_set_level(EPD_PIN_DC, 1);
    for (size_t off = 0; ready && err == ESP_OK && off < n;) {
        uint8_t chunk[64];
        const size_t take = (n - off) > sizeof chunk ? sizeof chunk : (n - off);
        spi_transaction_t rx = {0};
        rx.rxlength = take * 8;
        rx.rx_buffer = chunk;
        err = spi_device_polling_transmit(s_rd, &rx);
        if (err == ESP_OK) memcpy(out + off, chunk, take);
        off += take;
    }
    gpio_set_level(EPD_PIN_CS, 1);
    spi_device_release_bus(s_rd);
    return ready && err == ESP_OK;
}

static inline uint8_t px_get(const uint8_t *img, int fx, int fy)
{
    return (uint8_t)((img[(size_t)fy * FB_STRIDE + (fx >> 2)] >> ((3 - (fx & 3)) * 2)) & 3);
}

static inline void px_put(uint8_t *img, int fx, int fy, uint8_t v)
{
    uint8_t *b = img + (size_t)fy * FB_STRIDE + (fx >> 2);
    const int sh = (3 - (fx & 3)) * 2;
    *b = (uint8_t)((*b & ~(3 << sh)) | ((v & 3) << sh));
}

static bool clip(int *x, int *y, int *w, int *h)
{
    if (*x < 0) { *w += *x; *x = 0; }
    if (*y < 0) { *h += *y; *y = 0; }
    if (*x + *w > EPD_WIDTH) *w = EPD_WIDTH - *x;
    if (*y + *h > EPD_HEIGHT) *h = EPD_HEIGHT - *y;
    return *w > 0 && *h > 0;
}

static void fill(uint8_t *img, int x, int y, int w, int h, uint8_t v)
{
    if (!clip(&x, &y, &w, &h)) return;
    for (int fy = y; fy < y + h; fy++)
        for (int fx = x; fx < x + w; fx++) px_put(img, fx, fy, v);
}

/* Stream codes for a controller window: `bits` a pixel (1 or 2). */
static void stream(uint8_t c, const uint8_t map[16], int cx0, int cy0, int cw, int ch, int bits)
{
    const int per = 8 / bits;
    uint8_t row[SCAN_W / 4];
    gpio_set_level(EPD_PIN_CS, 0);
    wr_cmd(c);
    for (int cy = cy0; cy < cy0 + ch; cy++) {
        int nb = 0;
        for (int cx = cx0; cx < cx0 + cw; cx += per) {
            uint8_t o = 0;
            for (int k = 0; k < per; k++) {
                /* Controller pixel (cx, cy) is frame pixel (cy, cx). */
                const uint8_t was = px_get(s_shown, cy, cx + k), now = px_get(s_fb, cy, cx + k);
                o = (uint8_t)((o << bits) | map[was * 4 + now]);
            }
            row[nb++] = o;
        }
        tx(row, (size_t)nb);
    }
    gpio_set_level(EPD_PIN_CS, 1);
}

static bool forbidden(uint8_t c)
{
    /* One-time memory programming. SSD2677: program mode, active program.
     * SSD1677: VCOM, waveform and option programming, and program mode. */
    const bool s16 = c == 0x2a || c == 0x30 || c == 0x36 || c == 0x38 || c == 0x39;
    const bool s26 = c == 0x90 || c == 0x91;
    if (s_ic == 1677) return s16;
    if (s_ic == 2677) return s26;
    return s16 || s26;   /* before `id`: both lists */
}

static int hexval(int ch)
{
    if (ch >= '0' && ch <= '9') return ch - '0';
    ch = tolower(ch);
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    return -1;
}

/* Hex bytes from the tokens argv[from..], spaces optional. -1 on a bad digit. */
static int parse_hex(char **argv, int argc, int from, uint8_t *out, int cap)
{
    int n = 0, hi = -1;
    for (int i = from; i < argc; i++)
        for (const char *p = argv[i]; *p; p++) {
            const int v = hexval((unsigned char)*p);
            if (v < 0) return -1;
            if (hi < 0) hi = v;
            else {
                if (n >= cap) return -1;
                out[n++] = (uint8_t)((hi << 4) | v);
                hi = -1;
            }
        }
    return hi < 0 ? n : -1;
}

static bool parse_map(const char *s, uint8_t map[16], int max)
{
    if (strlen(s) != 16) return false;
    for (int i = 0; i < 16; i++) {
        if (s[i] < '0' || s[i] > '0' + max) return false;
        map[i] = (uint8_t)(s[i] - '0');
    }
    return true;
}

static uint8_t s_data[BENCH_LINE_MAX / 2];

/* One command. Returns false, with a reason printed, when it is not understood. */
static bool run(char *text)
{
    char *argv[48];
    int argc = 0;
    for (char *tok = strtok(text, " \t"); tok && argc < 48; tok = strtok(NULL, " \t")) argv[argc++] = tok;
    if (argc == 0) return true;
    const char *c = argv[0];
#define ARG(i, def) (argc > (i) ? atoi(argv[i]) : (def))
#define NOW ((long long)esp_timer_get_time())

    if (!strcmp(c, "t")) {
        printf("> t @%lld\n", NOW);
    } else if (!strcmp(c, "en")) {
        gpio_set_level(EPD_PIN_EN, ARG(1, 1));
        printf("> en %d @%lld\n", ARG(1, 1), NOW);
    } else if (!strcmp(c, "rst")) {
        hw_reset(ARG(1, 20), ARG(2, 10));
        printf("> rst @%lld\n", NOW);
    } else if (!strcmp(c, "busy")) {
        printf("> busy level=%d active=%d @%lld\n", gpio_get_level(EPD_PIN_BUSY), s_busy_active, NOW);
    } else if (!strcmp(c, "busyact")) {
        s_busy_active = ARG(1, 0) ? 1 : 0;
        printf("> busyact %d\n", s_busy_active);
    } else if (!strcmp(c, "id")) {
        gpio_set_level(EPD_PIN_EN, 1);
        vTaskDelay(pdMS_TO_TICKS(10));
        hw_reset(20, 10);
        vTaskDelay(pdMS_TO_TICKS(150));
        const int rest = gpio_get_level(EPD_PIN_BUSY);
        uint8_t id[3] = {0};
        rd_reg(0x70, id, sizeof id, false, 0);
        s_ic = (id[0] == 0x07 || rest) ? 2677 : 1677;
        s_busy_active = s_ic == 2677 ? 0 : 1;
        printf("> id ic=%d rest=%d rev=%02x%02x%02x @%lld\n", s_ic, rest, id[0], id[1], id[2], NOW);
    } else if (!strcmp(c, "c")) {
        if (argc < 2) { printf("ERR c needs a command byte\n"); return false; }
        const int n = parse_hex(argv, argc, 1, s_data, sizeof s_data);
        if (n < 1) { printf("ERR bad hex\n"); return false; }
        if (forbidden(s_data[0])) { printf("ERR command %02x is refused\n", s_data[0]); return false; }
        gpio_set_level(EPD_PIN_CS, 0);
        wr_cmd(s_data[0]);
        if (n > 1) tx(s_data + 1, (size_t)(n - 1));
        gpio_set_level(EPD_PIN_CS, 1);
        printf("> c %02x +%d @%lld\n", s_data[0], n - 1, NOW);
    } else if (!strcmp(c, "r")) {
        if (argc < 3) { printf("ERR r needs a command and a count\n"); return false; }
        uint8_t cc;
        if (parse_hex(argv, 2, 1, &cc, 1) != 1) { printf("ERR bad hex\n"); return false; }
        if (forbidden(cc)) { printf("ERR command %02x is refused\n", cc); return false; }
        int n = atoi(argv[2]);
        if (n < 1 || n > (int)sizeof s_data) { printf("ERR bad count\n"); return false; }
        const bool ok = rd_reg(cc, s_data, (size_t)n, argc > 3 && argv[3][0] == 's', 3000);
        printf("> r %02x %s ", cc, ok ? "ok" : "fail");
        for (int i = 0; i < n; i++) printf("%02x", s_data[i]);
        printf(" @%lld\n", NOW);
    } else if (!strcmp(c, "w")) {
        const int timeout = ARG(1, 60000);
        const int64_t t0 = esp_timer_get_time();
        /* The controller takes a moment to raise BUSY after a command. */
        bool seen = is_busy();
        while (!seen && esp_timer_get_time() - t0 < 3000) seen = is_busy();
        bool timed_out = false;
        while (is_busy()) {
            if (esp_timer_get_time() - t0 > (int64_t)timeout * 1000) { timed_out = true; break; }
            vTaskDelay(1);
        }
        const int64_t end = (seen && !timed_out && s_edge_us > t0) ? s_edge_us : esp_timer_get_time();
        printf("> w %lld us%s%s @%lld\n", (long long)(end - t0), seen ? "" : " idle",
               timed_out ? " TIMEOUT" : "", (long long)end);
    } else if (!strcmp(c, "d")) {
        vTaskDelay(pdMS_TO_TICKS(ARG(1, 10)));
        printf("> d @%lld\n", NOW);
    } else if (!strcmp(c, "spi")) {
        s_hz = ARG(1, 4000000);
        spi_bus_remove_device(s_wr);
        add_writer();
        printf("> spi %d\n", s_hz);
    } else if (!strcmp(c, "fill") || !strcmp(c, "shown")) {
        if (argc < 6) { printf("ERR %s X Y W H V\n", c); return false; }
        fill(c[0] == 'f' ? s_fb : s_shown, atoi(argv[1]), atoi(argv[2]), atoi(argv[3]), atoi(argv[4]),
             (uint8_t)atoi(argv[5]));
        printf("> %s\n", c);
    } else if (!strcmp(c, "img")) {
        if (argc < 6) { printf("ERR img X Y W H HEX\n"); return false; }
        const int x = atoi(argv[1]), y = atoi(argv[2]), w = atoi(argv[3]), h = atoi(argv[4]);
        const int n = parse_hex(argv, argc, 5, s_data, sizeof s_data);
        if (w <= 0 || h <= 0 || (w & 3) || n != w * h / 4 || x < 0 || y < 0 || x + w > EPD_WIDTH ||
            y + h > EPD_HEIGHT) {
            printf("ERR img: %d bytes for %dx%d\n", n, w, h);
            return false;
        }
        for (int j = 0; j < h; j++)
            for (int i = 0; i < w; i++)
                px_put(s_fb, x + i, y + j, (uint8_t)((s_data[(j * w + i) / 4] >> ((3 - (i & 3)) * 2)) & 3));
        printf("> img\n");
    } else if (!strcmp(c, "commit")) {
        if (argc >= 5) {
            int x = atoi(argv[1]), y = atoi(argv[2]), w = atoi(argv[3]), h = atoi(argv[4]);
            if (clip(&x, &y, &w, &h))
                for (int fy = y; fy < y + h; fy++)
                    for (int fx = x; fx < x + w; fx++) px_put(s_shown, fx, fy, px_get(s_fb, fx, fy));
        } else {
            memcpy(s_shown, s_fb, EPD_BUF_BYTES);
        }
        printf("> commit\n");
    } else if (!strcmp(c, "px") || !strcmp(c, "pl")) {
        const int bits = c[1] == 'x' ? 2 : 1;
        uint8_t cc, map[16];
        if (argc < 3 || parse_hex(argv, 2, 1, &cc, 1) != 1 || !parse_map(argv[2], map, bits == 2 ? 3 : 1)) {
            printf("ERR %s CC MAP [CX CY CW CH]\n", c);
            return false;
        }
        if (forbidden(cc)) { printf("ERR command %02x is refused\n", cc); return false; }
        const int cx = ARG(3, 0), cy = ARG(4, 0), cw = ARG(5, SCAN_W), ch = ARG(6, SCAN_H);
        const int per = 8 / bits;
        if (cx < 0 || cy < 0 || cw <= 0 || ch <= 0 || cx + cw > SCAN_W || cy + ch > SCAN_H || (cx % per) ||
            (cw % per)) {
            printf("ERR bad window\n");
            return false;
        }
        const int64_t t0 = esp_timer_get_time();
        stream(cc, map, cx, cy, cw, ch, bits);
        printf("> %s %02x %d bytes in %lld us @%lld\n", c, cc, cw / per * ch,
               (long long)(esp_timer_get_time() - t0), NOW);
    } else if (c[0] == 'd' && c[1]) {
        /* The real driver, on the same two pictures. Its log lines come out
         * between the answers. Do not mix with the raw commands without a
         * `dinit` (or an `id`) in between: each side assumes the controller
         * is as it left it. */
        static bool up;
        if (!up) {
            epd_port_init();
            esp_log_level_set("epd_ssd1677", ESP_LOG_INFO);
            up = true;
        }
        const int64_t t0 = esp_timer_get_time();
        if (!strcmp(c, "dinit")) {
            epd_init();
        } else if (!strcmp(c, "dfull")) {
            epd_display(s_fb);
            memcpy(s_shown, s_fb, EPD_BUF_BYTES);
        } else if (!strcmp(c, "dpart")) {
            if (argc < 5) { printf("ERR dpart X Y W H\n"); return false; }
            printf("> rect safe %d\n", epd_partial_is_rect_safe(EPD_RF_DU));
            epd_display_partial_mode(s_fb, atoi(argv[1]), atoi(argv[2]), atoi(argv[3]), atoi(argv[4]), EPD_RF_DU);
            memcpy(s_shown, s_fb, EPD_BUF_BYTES);
        } else if (!strcmp(c, "dsleep")) {
            epd_sleep();
        } else if (!strcmp(c, "dset")) {
            /* dset [L D B W G S1 L16 D16]: pulse lengths, 0 or absent = the driver's own. */
            extern int epd_bench_knob[8];
            for (int i = 0; i < 8; i++) epd_bench_knob[i] = ARG(1 + i, 0);
        } else {
            printf("ERR unknown command '%s'\n", c);
            return false;
        }
        printf("> %s %lld us @%lld\n", c, (long long)(esp_timer_get_time() - t0), NOW);
    } else if (!strcmp(c, "temp")) {
        sht4x_sample_t s;
        if (sht4x_read(&s) == ESP_OK) printf("> temp %.2f C %.1f %%\n", s.temperature_c, s.humidity_pct);
        else printf("> temp unavailable\n");
    } else {
        printf("ERR unknown command '%s'\n", c);
        return false;
    }
    return true;
#undef ARG
#undef NOW
}

void panel_bench_run(void)
{
    static char line[BENCH_LINE_MAX];
    s_fb = heap_caps_malloc(EPD_BUF_BYTES, MALLOC_CAP_SPIRAM);
    s_shown = heap_caps_malloc(EPD_BUF_BYTES, MALLOC_CAP_SPIRAM);
    if (!s_fb || !s_shown) {
        printf("ERR bench: no memory\n");
        while (1) vTaskDelay(pdMS_TO_TICKS(1000));
    }
    memset(s_fb, 0xff, EPD_BUF_BYTES);
    memset(s_shown, 0xff, EPD_BUF_BYTES);
    port_up();
    esp_log_level_set("*", ESP_LOG_WARN);   /* keep the answers readable */
    uart_driver_install(CONFIG_ESP_CONSOLE_UART_NUM, 16384, 0, 0, NULL, 0);
    printf("\nBENCH ready\n");

    size_t len = 0;
    for (;;) {
        uint8_t ch;
        if (uart_read_bytes(CONFIG_ESP_CONSOLE_UART_NUM, &ch, 1, pdMS_TO_TICKS(100)) != 1) continue;
        if (ch == '\r') continue;
        if (ch != '\n') {
            if (len < sizeof line - 1) line[len++] = (char)ch;
            continue;
        }
        line[len] = 0;
        len = 0;
        bool ok = true;
        char *save = NULL;
        /* strtok is used inside run(), so the line is split by hand here. */
        for (char *part = line; ok && part;) {
            char *next = strchr(part, ';');
            if (next) *next++ = 0;
            (void)save;
            ok = run(part);
            part = next;
        }
        if (ok) printf("OK\n");
        fflush(stdout);
    }
}

#endif /* EPD_BENCH */
