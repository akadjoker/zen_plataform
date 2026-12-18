/*
 * test_image.c - Framebuffer ownership (alloc/free/from_pixels) and BMP round-trip,
 * headless. No window backend needed: these are pure pixel operations.
 */
#include "platform.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_pass, g_fail;

#define CHECK(cond)                                                \
    do                                                             \
    {                                                              \
        if (cond)                                                  \
        {                                                          \
            g_pass++;                                              \
        }                                                          \
        else                                                       \
        {                                                          \
            g_fail++;                                              \
            printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); \
        }                                                          \
    } while (0)

#define TMP "test_image_tmp.bmp"

static void test_from_pixels(void)
{
    uint32_t px[2] = {0xFF112233, 0xFFAABBCC};
    Framebuffer fb;
    CHECK(framebuffer_from_pixels(&fb, px, 2, 1));
    CHECK(draw_get_pixel(&fb, 0, 0) == 0xFF112233);
    CHECK(draw_get_pixel(&fb, 1, 0) == 0xFFAABBCC);

    px[0] = 0; /* it must be a copy, not a view */
    CHECK(draw_get_pixel(&fb, 0, 0) == 0xFF112233);
    framebuffer_free(&fb);
    CHECK(fb.pixels == NULL && fb.width == 0);
}

static void test_bmp_roundtrip(void)
{
    Framebuffer a;
    CHECK(framebuffer_alloc(&a, 5, 3));
    draw_clear(&a, 0xFF204060);
    draw_pixel(&a, 0, 0, 0xFF010203, BLEND_NONE);
    draw_pixel(&a, 4, 2, 0xFFFFFFFF, BLEND_NONE);
    draw_pixel(&a, 2, 1, 0x80AB12CD, BLEND_NONE); /* alpha preserved through 32-bit BMP */

    CHECK(framebuffer_save_bmp(&a, TMP));

    Framebuffer b;
    CHECK(framebuffer_load_bmp(&b, TMP));
    CHECK(b.width == 5 && b.height == 3);

    bool same = true;
    for (int y = 0; y < a.height; y++)
        for (int x = 0; x < a.width; x++)
            if (draw_get_pixel(&a, x, y) != draw_get_pixel(&b, x, y))
                same = false;
    CHECK(same);

    framebuffer_free(&a);
    framebuffer_free(&b);
    remove(TMP);
}

/* A BMP whose height is -2147483648: the file says top-down and the height is the negated value, which does not fit
   an int (undefined behaviour; with UBSan halting, a failure of the test). It is a file to refuse, not to crash on. */
static void test_bmp_height_int_min(void)
{
    Framebuffer a;
    CHECK(framebuffer_alloc(&a, 3, 2));
    CHECK(framebuffer_save_bmp(&a, TMP));
    framebuffer_free(&a);

    size_t size = 0;
    uint8_t *data = file_read(TMP, &size);
    CHECK(data != NULL && size > 54);
    if (data)
    {
        const uint8_t min[4] = {0x00, 0x00, 0x00, 0x80}; /* little-endian INT_MIN */
        memcpy(data + 22, min, 4);
        CHECK(file_write(TMP, data, size));
        fs_free(data);
        Framebuffer b;
        CHECK(!framebuffer_load_bmp(&b, TMP));
    }
    remove(TMP);
}

static void test_bad_input(void)
{
    Framebuffer fb;
    CHECK(!framebuffer_alloc(&fb, 0, 10));
    CHECK(!framebuffer_load_bmp(&fb, "does_not_exist.bmp"));
}

#define TMP_PNG "test_image_tmp.png"

static uint32_t lcg(uint32_t *s)
{
    *s = *s * 1664525u + 1013904223u;
    return *s;
}

/* Saves fb as PNG, loads it back and checks every pixel. */
static size_t png_roundtrip(const Framebuffer *fb)
{
    CHECK(framebuffer_save_png(fb, TMP_PNG));
    Framebuffer back = {0};
    CHECK(framebuffer_load_png(&back, TMP_PNG));
    CHECK(back.width == fb->width && back.height == fb->height);
    int bad = 0;
    for (int y = 0; y < fb->height && back.pixels; y++)
        for (int x = 0; x < fb->width; x++)
            bad += draw_get_pixel(&back, x, y) != fb->pixels[y * fb->stride + x];
    CHECK(bad == 0);
    framebuffer_free(&back);
    size_t size = 0;
    uint8_t *data = file_read(TMP_PNG, &size);
    free(data);
    return size;
}

static void test_png_roundtrip(void)
{
    /* noise (no matches), a pattern (long matches, distances past one row) and a flat colour */
    Framebuffer fb;
    CHECK(framebuffer_alloc(&fb, 300, 257));
    uint32_t seed = 7;
    for (int i = 0; i < 300 * 257; i++)
        fb.pixels[i] = lcg(&seed);
    png_roundtrip(&fb);

    for (int y = 0; y < fb.height; y++)
        for (int x = 0; x < fb.width; x++)
            fb.pixels[y * fb.width + x] = ((x / 8 + y / 8) & 1) ? 0xFF203040 : (uint32_t)(x * 0x010203 + y) | 0x80000000u;
    CHECK(png_roundtrip(&fb) < 20000); /* 308 KB raw; about 9.7 KB here, zlib -9 gives 6 KB */

    draw_clear(&fb, 0x00000000);
    size_t flat = png_roundtrip(&fb);
    CHECK(flat < 4000); /* 300 x 257 RGBA is 308 KB raw; fixed Huffman spends ~15 bits per 258-byte match */
    framebuffer_free(&fb);

    /* 1x1, and a view with stride wider than its width */
    CHECK(framebuffer_alloc(&fb, 1, 1));
    fb.pixels[0] = 0x7F00FF01;
    png_roundtrip(&fb);
    framebuffer_free(&fb);

    uint32_t px[6 * 3];
    for (int i = 0; i < 18; i++)
        px[i] = 0xFF000000u | (uint32_t)i * 0x0F0F0F;
    Framebuffer view = {0};
    view.pixels = px;
    view.width = 4;
    view.height = 3;
    view.stride = 6;
    png_roundtrip(&view);
    remove(TMP_PNG);
}

static void test_png_memory_and_image(void)
{
    Framebuffer fb, back = {0};
    CHECK(framebuffer_alloc(&fb, 5, 4));
    for (int i = 0; i < 20; i++)
        fb.pixels[i] = 0xFF000000u | (uint32_t)i * 0x0A0B0C;
    size_t size = 0;
    uint8_t *png = framebuffer_encode_png(&fb, &size);
    CHECK(png && size > 8);
    CHECK(framebuffer_decode_png(&back, png, size));
    CHECK(back.width == 5 && back.height == 4 && back.pixels && back.pixels[19] == fb.pixels[19]);
    framebuffer_free(&back);

    /* load_image picks the format from the bytes: a PNG and a BMP, both under a .bmp name */
    CHECK(file_write(TMP, png, size));
    CHECK(framebuffer_load_image(&back, TMP));
    CHECK(back.width == 5 && back.pixels && back.pixels[7] == fb.pixels[7]);
    framebuffer_free(&back);
    CHECK(framebuffer_save_bmp(&fb, TMP));
    CHECK(framebuffer_load_image(&back, TMP));
    CHECK(back.width == 5 && back.pixels && back.pixels[7] == fb.pixels[7]);
    framebuffer_free(&back);
    free(png);

    /* failures leave fb as it was */
    Framebuffer keep = fb;
    CHECK(!framebuffer_decode_png(&fb, "not a png", 9));
    CHECK(!framebuffer_load_png(&fb, "no_such_file.png"));
    CHECK(!framebuffer_load_image(&fb, "no_such_file.png"));
    CHECK(file_write(TMP, "garbage!garbage!", 16));
    CHECK(!framebuffer_load_image(&fb, TMP));
    CHECK(fb.pixels == keep.pixels && fb.width == keep.width);
    CHECK(!framebuffer_save_png(NULL, TMP_PNG));
    remove(TMP);
    framebuffer_free(&fb);
}

static void test_zlib_roundtrip(void)
{
    size_t n = 200000;
    unsigned char *plain = malloc(n);
    unsigned seed = 7;
    for (size_t i = 0; i < n; i++)
    {
        seed = seed * 1103515245u + 12345u;
        plain[i] = (unsigned char)((i % 97) < 60 ? "uniform sampler2D albedo;"[i % 25] : (seed >> 16));
    }
    size_t packed_size = 0;
    unsigned char *packed = zlib_compress(plain, n, &packed_size);
    CHECK(packed != NULL);
    CHECK(packed_size > 6 && packed_size < n);
    unsigned char *back = malloc(n + 1);
    CHECK(zlib_decompress(packed, packed_size, back, n));
    CHECK(memcmp(plain, back, n) == 0);
    CHECK(!zlib_decompress(packed, packed_size, back, n - 1));
    CHECK(!zlib_decompress(packed, packed_size, back, n + 1));
    packed[packed_size - 1] ^= 1u;
    CHECK(!zlib_decompress(packed, packed_size, back, n));
    packed[packed_size - 1] ^= 1u;
    CHECK(!zlib_decompress(packed, 3, back, n));

    size_t empty_size = 0;
    unsigned char *empty = zlib_compress(NULL, 0, &empty_size);
    CHECK(empty != NULL);
    CHECK(zlib_decompress(empty, empty_size, NULL, 0));
    fs_free(empty);
    fs_free(packed);
    free(back);
    free(plain);
}

int main(void)
{
    test_from_pixels();
    test_bmp_roundtrip();
    test_bad_input();
    test_bmp_height_int_min();
    test_png_roundtrip();
    test_png_memory_and_image();
    test_zlib_roundtrip();
    printf("%d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
