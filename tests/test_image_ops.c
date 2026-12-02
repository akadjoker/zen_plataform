/*
 * test_image_ops.c - The whole-image transforms of image_ops.c, pixel by pixel, headless: crop and crop_extended,
 * resize nearest and bilinear, flips, quarter turns, trim bounds and region copy (overlapping ones included), each
 * also on a source whose stride is wider than its width and with out == src.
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

/* A pixel that says where it came from: opaque, red = x, green = y. */
static uint32_t tag(int x, int y)
{
    return 0xFF000000u | (uint32_t)x << 16 | (uint32_t)y << 8;
}

static void make_tagged(Framebuffer *fb, int w, int h)
{
    framebuffer_alloc(fb, w, h);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++)
            fb->pixels[(size_t)y * fb->stride + x] = tag(x, y);
}

/* A w x h view into a buffer with stride w + 3, the padding filled with a colour no test expects. */
static uint32_t g_strided[64 * 64];
static Framebuffer strided_tagged(int w, int h)
{
    Framebuffer fb = {g_strided, w, h, w + 3};
    for (size_t i = 0; i < sizeof g_strided / sizeof *g_strided; i++)
        g_strided[i] = 0xDEADBEEF;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++)
            fb.pixels[(size_t)y * fb.stride + x] = tag(x, y);
    return fb;
}

static uint32_t px(const Framebuffer *fb, int x, int y)
{
    return fb->pixels[(size_t)y * fb->stride + x];
}

static void test_crop(void)
{
    Framebuffer src = strided_tagged(6, 5), out = {0};
    CHECK(fb_crop(&out, &src, 2, 1, 3, 2));
    CHECK(out.width == 3 && out.height == 2 && out.stride == 3);
    bool ok = true;
    for (int y = 0; y < 2; y++)
        for (int x = 0; x < 3; x++)
            ok &= px(&out, x, y) == tag(x + 2, y + 1);
    CHECK(ok);
    framebuffer_free(&out);

    /* Clipped to the source: from -2,-1 a 4x3 holds only 2x2 of it. */
    CHECK(fb_crop(&out, &src, -2, -1, 4, 3));
    CHECK(out.width == 2 && out.height == 2);
    CHECK(px(&out, 0, 0) == tag(0, 0) && px(&out, 1, 1) == tag(1, 1));
    framebuffer_free(&out);

    CHECK(fb_crop(&out, &src, 4, 3, 100, 100));
    CHECK(out.width == 2 && out.height == 2 && px(&out, 1, 1) == tag(5, 4));
    framebuffer_free(&out);

    /* Nothing inside: refused, out untouched. Huge coordinates do not overflow. */
    Framebuffer keep = {(uint32_t *)1, 7, 7, 7};
    out = keep;
    CHECK(!fb_crop(&out, &src, 6, 0, 2, 2));
    CHECK(!fb_crop(&out, &src, -10, 0, 5, 2));
    CHECK(!fb_crop(&out, &src, 0, 0, 0, 2));
    CHECK(!fb_crop(&out, &src, 2147483647, 0, 2147483647, 1));
    CHECK(memcmp(&out, &keep, sizeof out) == 0);
    CHECK(fb_crop(&out, &src, 3, 0, 2147483647, 1));
    CHECK(out.width == 3 && out.height == 1 && px(&out, 2, 0) == tag(5, 0));
    framebuffer_free(&out);

    /* In place on an owned framebuffer. */
    Framebuffer own;
    make_tagged(&own, 4, 4);
    CHECK(fb_crop(&own, &own, 1, 1, 2, 3));
    CHECK(own.width == 2 && own.height == 3 && own.stride == 2);
    CHECK(px(&own, 0, 0) == tag(1, 1) && px(&own, 1, 2) == tag(2, 3));
    framebuffer_free(&own);
}

static void test_crop_extended(void)
{
    Framebuffer src = strided_tagged(3, 2), out = {0};
    CHECK(fb_crop_extended(&out, &src, -1, -1, 5, 4, 0));
    CHECK(out.width == 5 && out.height == 4);
    bool ok = true;
    for (int y = 0; y < 4; y++)
        for (int x = 0; x < 5; x++)
        {
            int sx = x - 1, sy = y - 1;
            uint32_t want = (sx >= 0 && sx < 3 && sy >= 0 && sy < 2) ? tag(sx, sy) : 0;
            ok &= px(&out, x, y) == want;
        }
    CHECK(ok);
    framebuffer_free(&out);

    /* Entirely outside: all fill. */
    CHECK(fb_crop_extended(&out, &src, 10, 10, 2, 2, 0xFF00FF00));
    CHECK(px(&out, 0, 0) == 0xFF00FF00 && px(&out, 1, 1) == 0xFF00FF00);
    framebuffer_free(&out);

    CHECK(fb_crop_extended(&out, &src, 2, 1, 2, 2, 0x80123456));
    CHECK(px(&out, 0, 0) == tag(2, 1) && px(&out, 1, 0) == 0x80123456 && px(&out, 0, 1) == 0x80123456);
    framebuffer_free(&out);

    CHECK(!fb_crop_extended(&out, &src, 0, 0, -1, 2, 0));
    CHECK(!fb_crop_extended(&out, NULL, 0, 0, 1, 1, 0));
}

static void test_resize_nearest(void)
{
    Framebuffer src = strided_tagged(3, 2), out = {0};

    /* Same size: an exact copy. */
    CHECK(fb_resize(&out, &src, 3, 2, SCALE_NEAREST));
    bool ok = true;
    for (int y = 0; y < 2; y++)
        for (int x = 0; x < 3; x++)
            ok &= px(&out, x, y) == tag(x, y);
    CHECK(ok);
    framebuffer_free(&out);

    /* x4 up: every texel becomes a 4x4 block. */
    CHECK(fb_resize(&out, &src, 12, 8, SCALE_NEAREST));
    ok = true;
    for (int y = 0; y < 8; y++)
        for (int x = 0; x < 12; x++)
            ok &= px(&out, x, y) == tag(x / 4, y / 4);
    CHECK(ok);
    framebuffer_free(&out);

    /* Halved: every other texel. */
    Framebuffer big;
    make_tagged(&big, 8, 6);
    CHECK(fb_resize(&out, &big, 4, 3, SCALE_NEAREST));
    ok = true;
    for (int y = 0; y < 3; y++)
        for (int x = 0; x < 4; x++)
            ok &= px(&out, x, y) == tag(x * 2, y * 2);
    CHECK(ok);
    framebuffer_free(&out);

    /* In place. */
    CHECK(fb_resize(&big, &big, 16, 12, SCALE_NEAREST));
    CHECK(big.width == 16 && big.height == 12 && px(&big, 15, 11) == tag(7, 5) && px(&big, 3, 2) == tag(1, 1));
    framebuffer_free(&big);

    CHECK(!fb_resize(&out, &src, 0, 4, SCALE_NEAREST));
}

static void test_resize_bilinear(void)
{
    Framebuffer out = {0};

    /* Same size: exact, transparent pixels too. */
    uint32_t p4[4] = {0xFF102030, 0x00000000, 0x80FF0000, 0xFF00FF00};
    Framebuffer src;
    framebuffer_from_pixels(&src, p4, 2, 2);
    CHECK(fb_resize(&out, &src, 2, 2, SCALE_BILINEAR));
    CHECK(memcmp(out.pixels, p4, sizeof p4) == 0);
    framebuffer_free(&out);
    framebuffer_free(&src);

    /* A flat colour stays flat at any size. */
    Framebuffer flat;
    framebuffer_alloc(&flat, 3, 3);
    draw_clear(&flat, 0xC0336699);
    CHECK(fb_resize(&out, &flat, 7, 5, SCALE_BILINEAR));
    bool ok = true;
    for (int i = 0; i < 35; i++)
        ok &= out.pixels[i] == 0xC0336699;
    CHECK(ok);
    framebuffer_free(&out);
    framebuffer_free(&flat);

    /* 2x1 black|white to 4x1: centres at -0.25, 0.25, 0.75, 1.25 of the source, so 0, 64, 191, 255 (the ends clamp). */
    uint32_t bw[2] = {0xFF000000, 0xFFFFFFFF};
    framebuffer_from_pixels(&src, bw, 2, 1);
    CHECK(fb_resize(&out, &src, 4, 1, SCALE_BILINEAR));
    CHECK(out.pixels[0] == 0xFF000000);
    CHECK(out.pixels[1] == 0xFF404040);
    CHECK(out.pixels[2] == 0xFFBFBFBF);
    CHECK(out.pixels[3] == 0xFFFFFFFF);
    framebuffer_free(&out);

    /* 2x1 down to 1x1: the mean. */
    CHECK(fb_resize(&out, &src, 1, 1, SCALE_BILINEAR));
    CHECK(out.pixels[0] == 0xFF808080);
    framebuffer_free(&out);
    framebuffer_free(&src);

    /* Opaque red beside transparent black: the colour stays red (premultiplied), only alpha fades. */
    uint32_t rt[2] = {0xFFFF0000, 0x00000000};
    framebuffer_from_pixels(&src, rt, 2, 1);
    CHECK(fb_resize(&out, &src, 1, 1, SCALE_BILINEAR));
    CHECK(out.pixels[0] == 0x80FF0000);
    framebuffer_free(&out);
    CHECK(fb_resize(&out, &src, 4, 1, SCALE_BILINEAR));
    CHECK(out.pixels[0] == 0xFFFF0000 && out.pixels[1] == 0xBFFF0000 && out.pixels[2] == 0x40FF0000 &&
          out.pixels[3] == 0);
    framebuffer_free(&out);
    framebuffer_free(&src);

    /* From a strided source, in the middle of a ramp. */
    Framebuffer s = strided_tagged(5, 1);
    CHECK(fb_resize(&out, &s, 10, 1, SCALE_BILINEAR));
    CHECK(out.pixels[0] == tag(0, 0) && out.pixels[9] == tag(4, 0));
    CHECK(((out.pixels[4] >> 16) & 0xFF) == 2 && ((out.pixels[5] >> 16) & 0xFF) == 2); /* 1.75 and 2.25 round */
    framebuffer_free(&out);
}

static void test_flips(void)
{
    Framebuffer fb = strided_tagged(5, 3);
    fb_flip_h(&fb);
    bool ok = true;
    for (int y = 0; y < 3; y++)
        for (int x = 0; x < 5; x++)
            ok &= px(&fb, x, y) == tag(4 - x, y);
    CHECK(ok);
    CHECK(g_strided[5] == 0xDEADBEEF); /* the padding untouched */

    fb = strided_tagged(4, 3);
    fb_flip_v(&fb);
    ok = true;
    for (int y = 0; y < 3; y++)
        for (int x = 0; x < 4; x++)
            ok &= px(&fb, x, y) == tag(x, 2 - y);
    CHECK(ok);

    /* Twice is the identity, even sizes too. */
    Framebuffer e;
    make_tagged(&e, 4, 4);
    fb_flip_h(&e);
    fb_flip_v(&e);
    fb_flip_h(&e);
    fb_flip_v(&e);
    ok = true;
    for (int y = 0; y < 4; y++)
        for (int x = 0; x < 4; x++)
            ok &= px(&e, x, y) == tag(x, y);
    CHECK(ok);
    framebuffer_free(&e);

    fb_flip_h(NULL);
    fb_flip_v(NULL);
}

static void test_rotate(void)
{
    Framebuffer src = strided_tagged(3, 2), out = {0};

    /* Clockwise: dst(x', y') = src(y', h - 1 - x'). The top-left goes to the top-right. */
    CHECK(fb_rotate90(&out, &src, 1));
    CHECK(out.width == 2 && out.height == 3);
    bool ok = true;
    for (int y = 0; y < 3; y++)
        for (int x = 0; x < 2; x++)
            ok &= px(&out, x, y) == tag(y, 1 - x);
    CHECK(ok);
    CHECK(px(&out, 1, 0) == tag(0, 0));
    framebuffer_free(&out);

    CHECK(fb_rotate90(&out, &src, 2));
    CHECK(out.width == 3 && out.height == 2);
    ok = true;
    for (int y = 0; y < 2; y++)
        for (int x = 0; x < 3; x++)
            ok &= px(&out, x, y) == tag(2 - x, 1 - y);
    CHECK(ok);
    framebuffer_free(&out);

    /* -1 is 3: counter-clockwise, the top-left goes to the bottom-left. */
    CHECK(fb_rotate90(&out, &src, -1));
    CHECK(out.width == 2 && out.height == 3);
    ok = true;
    for (int y = 0; y < 3; y++)
        for (int x = 0; x < 2; x++)
            ok &= px(&out, x, y) == tag(2 - y, x);
    CHECK(ok);
    CHECK(px(&out, 0, 2) == tag(0, 0));
    framebuffer_free(&out);

    CHECK(fb_rotate90(&out, &src, 4));
    CHECK(out.width == 3 && px(&out, 2, 1) == tag(2, 1));
    framebuffer_free(&out);

    /* Four quarter turns in place come back to the start. */
    Framebuffer own;
    make_tagged(&own, 5, 2);
    for (int i = 0; i < 4; i++)
        CHECK(fb_rotate90(&own, &own, 1));
    ok = own.width == 5 && own.height == 2;
    for (int y = 0; y < 2 && ok; y++)
        for (int x = 0; x < 5; x++)
            ok &= px(&own, x, y) == tag(x, y);
    CHECK(ok);
    framebuffer_free(&own);
}

static void test_trim_bounds(void)
{
    Framebuffer fb;
    framebuffer_alloc(&fb, 10, 8);
    int x = -1, y = -1, w = -1, h = -1;
    CHECK(!fb_trim_bounds(&fb, 0, &x, &y, &w, &h));
    CHECK(x == -1 && w == -1);

    fb.pixels[2 * 10 + 3] = 0xFF000000; /* 3,2 */
    fb.pixels[6 * 10 + 7] = 0x10FFFFFF; /* 7,6, faint */
    fb.pixels[4 * 10 + 1] = 0x01000000; /* 1,4, almost nothing */
    CHECK(fb_trim_bounds(&fb, 0, &x, &y, &w, &h));
    CHECK(x == 1 && y == 2 && w == 7 && h == 5);
    CHECK(fb_trim_bounds(&fb, 1, &x, &y, &w, &h));
    CHECK(x == 3 && y == 2 && w == 5 && h == 5);
    CHECK(fb_trim_bounds(&fb, 0x10, &x, &y, &w, &h));
    CHECK(x == 3 && y == 2 && w == 1 && h == 1);
    CHECK(!fb_trim_bounds(&fb, 0xFF, &x, &y, &w, &h));
    CHECK(fb_trim_bounds(&fb, 0, NULL, NULL, &w, NULL) && w == 7);
    framebuffer_free(&fb);

    /* The padding of a strided view is not part of the image. */
    Framebuffer s = strided_tagged(4, 4);
    for (int i = 0; i < 4 * 7; i++)
        if (i % 7 < 4)
            g_strided[i] = 0;
    g_strided[1 * 7 + 2] = 0xFF000000;
    CHECK(fb_trim_bounds(&s, 0, &x, &y, &w, &h));
    CHECK(x == 2 && y == 1 && w == 1 && h == 1);
}

static void test_copy_region(void)
{
    Framebuffer src = strided_tagged(4, 4), dst;
    framebuffer_alloc(&dst, 5, 5);

    fb_copy_region(&dst, &src, 1, 1, 2, 2, 3, 0);
    CHECK(px(&dst, 3, 0) == tag(1, 1) && px(&dst, 4, 1) == tag(2, 2));
    CHECK(px(&dst, 2, 0) == 0 && px(&dst, 3, 2) == 0);

    /* Clipped on every side: from -1,-1 a 6x6 to -2,3, only a 3x1 strip lands. */
    draw_clear(&dst, 0);
    fb_copy_region(&dst, &src, -1, -1, 6, 6, -2, 3);
    /* destination = source + (-1, 4): source x 1..3 to dest 0..2, source y 0 to dest 4 */
    CHECK(px(&dst, 0, 4) == tag(1, 0) && px(&dst, 2, 4) == tag(3, 0));
    CHECK(px(&dst, 3, 4) == 0 && px(&dst, 0, 3) == 0);

    /* Overwrites, does not blend: a transparent source clears. */
    draw_clear(&dst, 0xFF112233);
    Framebuffer clear;
    framebuffer_alloc(&clear, 2, 2);
    fb_copy_region(&dst, &clear, 0, 0, 2, 2, 1, 1);
    CHECK(px(&dst, 1, 1) == 0 && px(&dst, 2, 2) == 0 && px(&dst, 0, 0) == 0xFF112233 && px(&dst, 3, 3) == 0xFF112233);
    framebuffer_free(&clear);

    /* Huge coordinates: nothing, no overflow. */
    fb_copy_region(&dst, &src, 2147483647, 0, 2147483647, 1, 0, 0);
    fb_copy_region(&dst, &src, 0, 0, 2147483647, 2147483647, -2147483647, 0);
    framebuffer_free(&dst);

    /* The same image, overlapping, in each direction: the result is as if read before written. */
    const int dirs[4][2] = {{1, 1}, {-1, -1}, {2, -1}, {-1, 2}};
    for (int d = 0; d < 4; d++)
    {
        Framebuffer a, ref;
        make_tagged(&a, 6, 6);
        make_tagged(&ref, 6, 6);
        fb_copy_region(&a, &a, 1, 1, 4, 4, 1 + dirs[d][0], 1 + dirs[d][1]);
        Framebuffer orig;
        make_tagged(&orig, 6, 6);
        for (int y = 1; y < 5; y++)
            for (int x = 1; x < 5; x++)
            {
                int tx = x + dirs[d][0], ty = y + dirs[d][1];
                if (tx >= 0 && tx < 6 && ty >= 0 && ty < 6)
                    ref.pixels[ty * 6 + tx] = orig.pixels[y * 6 + x];
            }
        CHECK(memcmp(a.pixels, ref.pixels, 36 * sizeof(uint32_t)) == 0);
        framebuffer_free(&a);
        framebuffer_free(&ref);
        framebuffer_free(&orig);
    }
}

/* The scissor of draw_set_clip belongs to drawing, not to these. */
static void test_ignores_clip(void)
{
    Framebuffer src = strided_tagged(4, 4), out = {0};
    draw_set_clip(0, 0, 1, 1);
    CHECK(fb_resize(&out, &src, 8, 8, SCALE_NEAREST));
    CHECK(px(&out, 7, 7) == tag(3, 3));
    Framebuffer dst;
    framebuffer_alloc(&dst, 4, 4);
    fb_copy_region(&dst, &src, 0, 0, 4, 4, 0, 0);
    CHECK(px(&dst, 3, 3) == tag(3, 3));
    draw_reset_clip();
    framebuffer_free(&dst);
    framebuffer_free(&out);
}

int main(void)
{
    test_crop();
    test_crop_extended();
    test_resize_nearest();
    test_resize_bilinear();
    test_flips();
    test_rotate();
    test_trim_bounds();
    test_copy_region();
    test_ignores_clip();
    printf("test_image_ops: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
