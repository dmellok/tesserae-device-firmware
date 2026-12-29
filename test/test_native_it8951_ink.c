#include "native_it8951_ink.h"
#include "panel/drivers/it8951_row.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

enum { WIDTH = 16, HEIGHT = 12, FRAME_BYTES = WIDTH * HEIGHT / 2 };

static void expect_area(native_ink_area_t actual, native_ink_area_t expected)
{
    if (actual.x1 != expected.x1 || actual.y1 != expected.y1 ||
        actual.x2 != expected.x2 || actual.y2 != expected.y2) {
        fprintf(stderr, "got (%d,%d)..(%d,%d), expected (%d,%d)..(%d,%d)\n",
                actual.x1, actual.y1, actual.x2, actual.y2,
                expected.x1, expected.y1, expected.x2, expected.y2);
        assert(0);
    }
}

/* Apply the driver window to a copy of the last complete frame. */
static void apply_window(uint8_t *panel, const uint8_t *frame, native_ink_area_t area)
{
    const int left = area.x1 & ~3;
    const int right = area.x2 | 3;
    for (int y = area.y1; y <= area.y2; y++) {
        const int offset = y * (WIDTH / 2) + left / 2;
        memcpy(panel + offset, frame + offset, (size_t)(right - left + 1) / 2);
    }
}

static void draw_digit(uint8_t *luma, const char *const glyph[5])
{
    for (int row = 0; row < 5; row++) {
        for (int col = 0; col < 3; col++) {
            luma[(row + 2) * WIDTH + col + 5] = glyph[row][col] == '#' ? 0 : 255;
        }
    }
}

static void test_changed_digit(void)
{
    static const char *const two[] = {"###", "..#", "###", "#..", "###"};
    static const char *const four[] = {"#.#", "#.#", "###", "..#", "..#"};
    const native_ink_area_t full = {0, 0, WIDTH - 1, HEIGHT - 1};
    const native_ink_area_t redraw = {1, 0, 12, 9};
    uint8_t luma[WIDTH * HEIGHT], gray[FRAME_BYTES], mono[FRAME_BYTES], panel[FRAME_BYTES];
    native_it8951_frame_t frame = {luma, gray, mono, WIDTH, HEIGHT, 0};
    memset(luma, 0xff, sizeof luma);
    memset(gray, 0xff, sizeof gray);
    memset(mono, 0xff, sizeof mono);
    for (int y = 2; y < 7; y++) luma[y * WIDTH + 2] = 0;
    draw_digit(luma, two);
    native_it8951_pack(&frame, full);
    memcpy(panel, gray, sizeof panel);

    draw_digit(luma, four);
    const native_it8951_update_t update = native_it8951_pack(&frame, redraw);
    expect_area(update.changed, (native_ink_area_t){5, 2, 7, 6});
    apply_window(panel, gray, update.changed);

    uint8_t full_gray[FRAME_BYTES];
    memset(full_gray, 0xff, sizeof full_gray);
    frame.gray = full_gray;
    native_it8951_pack(&frame, full);
    assert(memcmp(panel, full_gray, sizeof panel) == 0);

    frame.gray = gray;
    const native_it8951_update_t repeat = native_it8951_pack(&frame, redraw);
    assert(repeat.changed.x1 > repeat.changed.x2);
}

static void test_portrait_gray_step(void)
{
    const native_ink_area_t redraw = {0, 0, 5, 8};
    uint8_t luma[WIDTH * HEIGHT], gray[FRAME_BYTES], mono[FRAME_BYTES];
    const native_it8951_frame_t frame = {luma, gray, mono, WIDTH, HEIGHT, 90};
    memset(luma, 0xff, sizeof luma);
    memset(gray, 0xff, sizeof gray);
    memset(mono, 0xff, sizeof mono);

    luma[2 * HEIGHT + 1] = 110;
    native_it8951_pack(&frame, redraw);
    const int packed = WIDTH / 2 + 13 / 2;
    assert(gray[packed] == 0xf6);

    luma[2 * HEIGHT + 1] = 128;
    const native_it8951_update_t update = native_it8951_pack(&frame, redraw);
    expect_area(update.changed, (native_ink_area_t){13, 1, 13, 1});
    assert(update.has_gray && gray[packed] == 0xf8 && mono[packed] == 0xff);

    luma[2 * HEIGHT + 1] = 129;
    const native_it8951_update_t repeat = native_it8951_pack(&frame, redraw);
    assert(repeat.changed.x1 > repeat.changed.x2);
}

static void test_monochrome_then_gray(void)
{
    const native_ink_area_t redraw = {0, 0, WIDTH - 1, HEIGHT - 1};
    uint8_t luma[WIDTH * HEIGHT], gray[FRAME_BYTES], mono[FRAME_BYTES], panel[FRAME_BYTES];
    const native_it8951_frame_t frame = {luma, gray, mono, WIDTH, HEIGHT, 0};
    memset(luma, 0xff, sizeof luma);
    memset(gray, 0xff, sizeof gray);
    memset(mono, 0xff, sizeof mono);
    memset(panel, 0xff, sizeof panel);

    luma[3 * WIDTH + 1] = 144;
    const native_it8951_update_t update = native_it8951_pack(&frame, redraw);
    expect_area(update.changed, (native_ink_area_t){1, 3, 1, 3});
    assert(update.has_gray);
    apply_window(panel, mono, update.changed);
    assert(panel[3 * (WIDTH / 2)] == 0xff);
    apply_window(panel, gray, update.changed);
    assert(panel[3 * (WIDTH / 2)] == 0xf8);
    assert(memcmp(panel, gray, sizeof panel) == 0);

    luma[3 * WIDTH + 1] = 255;
    const native_it8951_update_t erase = native_it8951_pack(&frame, redraw);
    expect_area(erase.changed, update.changed);
    assert(erase.has_gray);
}

/* Grey waveforms need only one packed frame. Skipping the A2 preview must
 * leave both the pixels and the partial refresh decision unchanged. */
static void test_gray_only(int turn)
{
    uint8_t luma[WIDTH * HEIGHT], gray[FRAME_BYTES], mono[FRAME_BYTES], gray_only[FRAME_BYTES];
    const native_it8951_frame_t both = {luma, gray, mono, WIDTH, HEIGHT, turn};
    const native_it8951_frame_t single = {luma, gray_only, NULL, WIDTH, HEIGHT, turn};
    const int w = turn ? HEIGHT : WIDTH, h = turn ? WIDTH : HEIGHT;
    const native_ink_area_t full = {0, 0, w - 1, h - 1}, patch = {1, 2, 7, 5};
    memset(gray, 0xff, sizeof gray);
    memset(gray_only, 0xff, sizeof gray_only);
    memset(mono, 0xff, sizeof mono);
    for (int i = 0; i < w * h; i++) luma[i] = (uint8_t)(i * 37);
    for (int pass = 0; pass < 3; pass++) {
        if (pass == 1) luma[3 * w + 5] ^= 0xff;
        const native_ink_area_t area = pass == 0 ? full : patch;
        const native_it8951_update_t expected = native_it8951_pack(&both, area);
        const native_it8951_update_t actual = native_it8951_pack(&single, area);
        expect_area(actual.changed, expected.changed);
        assert(actual.has_gray == expected.has_gray);
        assert(memcmp(gray_only, gray, sizeof gray) == 0);
        assert((actual.changed.x1 > actual.changed.x2) == (pass == 2));
    }
}

static void test_levels_and_order(void)
{
    uint8_t luma[WIDTH * HEIGHT], gray[FRAME_BYTES] = {0}, wire[WIDTH / 2];
    const native_it8951_frame_t frame = {luma, gray, NULL, WIDTH, HEIGHT, 0};
    const native_ink_area_t full = {0, 0, WIDTH - 1, HEIGHT - 1};
    for (int i = 0; i < WIDTH * HEIGHT; ++i) luma[i] = (uint8_t)((i % WIDTH) * 17);
    const uint8_t expected[] = {0x01,0x23,0x45,0x67,0x89,0xab,0xcd,0xef};
    const uint8_t mirrored[] = {0xfe,0xdc,0xba,0x98,0x76,0x54,0x32,0x10};
    assert(native_it8951_pack(&frame, full).has_gray);
    assert(!memcmp(gray, expected, sizeof expected));
    it8951_mirror_row(gray, wire, sizeof wire);
    assert(!memcmp(wire, mirrored, sizeof wire));
    for (int v = 0; v < 256; ++v) {
        memset(luma, v, sizeof luma);
        native_it8951_pack(&frame, full);
        const int level = (v * 15 + 127) / 255;
        for (int i = 0; i < FRAME_BYTES; ++i) assert(gray[i] == level * 17);
        assert(15 - level == ((255 - v) * 15 + 127) / 255);
    }
}

static void test_refresh(void)
{
    for (int mode = GLASS_QUICK; mode <= GLASS_CLEAN; ++mode) {
        native_wave_t idle = native_it8951_wave(mode, false, true);
        assert(!idle.quick && !idle.a2 && !idle.tidy);
        native_wave_t touch = native_it8951_wave(mode, true, true);
        assert(touch.tidy == (mode != GLASS_CLEAN));
        assert(touch.a2 == (mode == GLASS_QUICKEST || mode == GLASS_QUICKEST_ONLY));
        assert(touch.quick == (mode == GLASS_QUICK || mode == GLASS_QUICK_ONLY));
    }
    assert(!native_it8951_wave(GLASS_QUICK_ONLY, true, false).tidy);
    assert(native_it8951_wave(GLASS_QUICKEST_ONLY, true, false).tidy);
}

int main(void)
{
    test_levels_and_order();
    test_refresh();
    test_changed_digit();
    test_portrait_gray_step();
    test_monochrome_then_gray();
    test_gray_only(0);
    test_gray_only(90);
    test_gray_only(270);
    puts("native_it8951_ink: levels, mirror, refresh, digit, portrait, monochrome and grey-only checks passed");
    return 0;
}
