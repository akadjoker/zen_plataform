/*
 * test_image_ops.c - The whole-image transforms of image_ops.c, pixel by pixel, headless: crop and crop_extended,
 * resize nearest and bilinear, flips, quarter turns, trim bounds and region copy (overlapping ones included), each
 * also on a source whose stride is wider than its width and with out == src. Then colour and filters: tint, replace,
 * colour key, alpha edges, outline, blurs, 3x3 kernels, height/edge/normal maps and the colour count.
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

/* ---- colour and filters ---- */

static void fill_fb(Framebuffer *fb, int w, int h, uint32_t c)
{
    framebuffer_alloc(fb, w, h);
    draw_clear(fb, c);
}

static void test_tint(void)
{
    Framebuffer fb;
    fill_fb(&fb, 2, 1, 0xFF804020u);
    fb.pixels[1] = 0x80FFFFFFu;
    fb_tint(&fb, 0xFFFFFFFFu); /* white changes nothing */
    CHECK(px(&fb, 0, 0) == 0xFF804020u && px(&fb, 1, 0) == 0x80FFFFFFu);
    fb_tint(&fb, 0xFF808080u);
    CHECK(px(&fb, 0, 0) == 0xFF402010u); /* 0x80 * 0x80 / 255 = 64.25 -> 0x40 */
    CHECK(px(&fb, 1, 0) == 0x80808080u);
    fb_tint(&fb, 0x80FFFFFFu); /* alpha fades */
    CHECK(px(&fb, 0, 0) == 0x80402010u && px(&fb, 1, 0) == 0x40808080u);
    framebuffer_free(&fb);

    /* Strided: the padding is not touched. */
    Framebuffer s = strided_tagged(3, 2);
    fb_tint(&s, 0xFF000000u);
    CHECK(px(&s, 2, 1) == 0xFF000000u && s.pixels[3] == 0xDEADBEEFu && s.pixels[s.stride + 3] == 0xDEADBEEFu);
}

static void test_replace_and_key(void)
{
    Framebuffer fb;
    framebuffer_alloc(&fb, 5, 1);
    const uint32_t in[5] = {0xFF102030u, 0xFF122030u, 0xFF132030u, 0xFD102030u, 0x00102030u};
    memcpy(fb.pixels, in, sizeof in);
    CHECK(fb_replace_color(&fb, 0xFF102030u, 0xFF0000FFu, 0) == 1);
    CHECK(px(&fb, 0, 0) == 0xFF0000FFu && px(&fb, 1, 0) == 0xFF122030u);
    memcpy(fb.pixels, in, sizeof in);
    CHECK(fb_replace_color(&fb, 0xFF102030u, 0xFF0000FFu, 2) == 3); /* red +2 and alpha -2 in, red +3 out */
    CHECK(px(&fb, 1, 0) == 0xFF0000FFu && px(&fb, 2, 0) == 0xFF132030u && px(&fb, 3, 0) == 0xFF0000FFu);
    CHECK(px(&fb, 4, 0) == 0x00102030u); /* alpha differs by 255 */

    const uint32_t mag[5] = {0xFFFF00FFu, 0xFFFE01FFu, 0xFFFD00FFu, 0x00FF00FFu, 0x80FF00FFu};
    memcpy(fb.pixels, mag, sizeof mag);
    CHECK(fb_color_key(&fb, 0xFFFF00FFu, 1) == 3); /* the invisible one is not counted, half alpha is keyed */
    CHECK(px(&fb, 0, 0) == 0x00FF00FFu && px(&fb, 1, 0) == 0x00FE01FFu && px(&fb, 2, 0) == 0xFFFD00FFu);
    CHECK(px(&fb, 4, 0) == 0x00FF00FFu);
    CHECK(fb_color_key(&fb, 0x00FF00FFu, 0) == 0); /* the key's alpha does not matter, only visible pixels */
    framebuffer_free(&fb);
}

static void test_fix_alpha_edges(void)
{
    Framebuffer fb;
    framebuffer_alloc(&fb, 5, 1);
    const uint32_t in[5] = {0xFFFF0000u, 0, 0x05000000u, 0x00123456u, 0xFF0000FFu};
    memcpy(fb.pixels, in, sizeof in);
    CHECK(fb_fix_alpha_edges(&fb, 0, 1));
    CHECK(px(&fb, 0, 0) == 0xFFFF0000u && px(&fb, 1, 0) == 0x00FF0000u);
    CHECK(px(&fb, 2, 0) == 0x05000000u); /* alpha 5 is above the threshold 0: solid, kept */
    CHECK(px(&fb, 3, 0) == 0x00000000u); /* x = 2 and x = 4 tie at distance 1: the first seen (black) wins */

    memcpy(fb.pixels, in, sizeof in);
    CHECK(fb_fix_alpha_edges(&fb, 10, 1));
    CHECK(px(&fb, 1, 0) == 0x00FF0000u && px(&fb, 3, 0) == 0x000000FFu);
    CHECK(px(&fb, 2, 0) == 0x05000000u); /* alpha 5 is now under the threshold, and no solid pixel is within 1 */

    /* Radius 1 cannot reach the middle; the whole-image flood does, from the first solid pixel queued. */
    const uint32_t gap[5] = {0xFFFF0000u, 0, 0x00ABCDEFu, 0, 0xFF0000FFu};
    memcpy(fb.pixels, gap, sizeof gap);
    CHECK(fb_fix_alpha_edges(&fb, 0, 1));
    CHECK(px(&fb, 2, 0) == 0x00ABCDEFu);
    CHECK(fb_fix_alpha_edges(&fb, 0, 0));
    CHECK(px(&fb, 2, 0) == 0x00FF0000u && px(&fb, 3, 0) == 0x000000FFu);
    framebuffer_free(&fb);

    /* Nothing solid: nothing changes. */
    Framebuffer e;
    fill_fb(&e, 3, 3, 0x00112233u);
    CHECK(fb_fix_alpha_edges(&e, 0, 0) && fb_fix_alpha_edges(&e, 0, 2));
    CHECK(px(&e, 1, 1) == 0x00112233u);
    framebuffer_free(&e);
}

static void test_outline(void)
{
    const uint32_t C = 0xFF00FF00u, V = 0xFFFFFFFFu;
    Framebuffer fb;
    fill_fb(&fb, 5, 5, 0);
    fb.pixels[2 * 5 + 2] = V;
    fb.pixels[0] = 0x01000000u; /* barely visible: it counts */
    CHECK(fb_outline(&fb, C, 1, false));
    CHECK(px(&fb, 2, 1) == C && px(&fb, 1, 2) == C && px(&fb, 3, 2) == C && px(&fb, 2, 3) == C);
    CHECK(px(&fb, 2, 2) == V && px(&fb, 1, 1) == 0 && px(&fb, 3, 3) == 0);
    CHECK(px(&fb, 1, 0) == C && px(&fb, 0, 1) == C && px(&fb, 0, 0) == 0x01000000u);

    framebuffer_free(&fb);
    fill_fb(&fb, 5, 5, 0);
    fb.pixels[2 * 5 + 2] = V;
    CHECK(fb_outline(&fb, C, 1, true));
    CHECK(px(&fb, 1, 1) == C && px(&fb, 3, 3) == C && px(&fb, 0, 0) == 0);

    /* Thickness 2 on the sides only: a diamond. */
    framebuffer_free(&fb);
    fill_fb(&fb, 5, 5, 0);
    fb.pixels[2 * 5 + 2] = V;
    CHECK(fb_outline(&fb, C, 2, false));
    int painted = 0;
    for (int y = 0; y < 5; y++)
        for (int x = 0; x < 5; x++)
        {
            const int d = abs(x - 2) + abs(y - 2);
            CHECK(px(&fb, x, y) == (d == 0 ? V : d <= 2 ? C : 0u));
            painted += px(&fb, x, y) == C;
        }
    CHECK(painted == 12);
    CHECK(fb_outline(&fb, C, 0, false)); /* nothing to do */
    framebuffer_free(&fb);
}

static void test_blur(void)
{
    Framebuffer fb;
    framebuffer_alloc(&fb, 3, 1);
    fb.pixels[0] = 0xFF000000u, fb.pixels[1] = 0xFFFFFFFFu, fb.pixels[2] = 0xFF000000u;
    Framebuffer out = {0};
    CHECK(fb_blur(&out, &fb, 1));
    CHECK(out.width == 3 && out.height == 1);
    CHECK(px(&out, 0, 0) == 0xFF555555u && px(&out, 1, 0) == 0xFF555555u && px(&out, 2, 0) == 0xFF555555u);
    framebuffer_free(&out);

    /* Premultiplied: the green hidden under alpha 0 does not reach the red. */
    fb.pixels[0] = 0xFFFF0000u, fb.pixels[1] = 0x0000FF00u, fb.pixels[2] = 0x0000FF00u;
    CHECK(fb_blur(&out, &fb, 1));
    CHECK(px(&out, 0, 0) == 0xAAFF0000u && px(&out, 1, 0) == 0x55FF0000u && px(&out, 2, 0) == 0);
    framebuffer_free(&out);

    /* Radius 0 copies. */
    CHECK(fb_blur(&out, &fb, 0));
    CHECK(px(&out, 0, 0) == 0xFFFF0000u && px(&out, 1, 0) == 0);
    framebuffer_free(&out);

    /* out == src on an owned one. */
    CHECK(fb_blur(&fb, &fb, 1));
    CHECK(px(&fb, 0, 0) == 0xAAFF0000u);
    framebuffer_free(&fb);

    /* A flat colour stays exactly itself, from a strided source, with a big radius. */
    Framebuffer s = strided_tagged(5, 4);
    for (int y = 0; y < 4; y++)
        for (int x = 0; x < 5; x++)
            s.pixels[(size_t)y * s.stride + x] = 0xC8102030u;
    CHECK(fb_blur(&out, &s, 7));
    int same = 1;
    for (int y = 0; y < 4; y++)
        for (int x = 0; x < 5; x++)
            same &= px(&out, x, y) == 0xC8102030u;
    CHECK(same);
    framebuffer_free(&out);
    CHECK(fb_gaussian_blur(&out, &s, 2.5f));
    same = 1;
    for (int y = 0; y < 4; y++)
        for (int x = 0; x < 5; x++)
            same &= px(&out, x, y) == 0xC8102030u;
    CHECK(same);
    framebuffer_free(&out);
}

static void test_gaussian(void)
{
    Framebuffer fb, out = {0};
    fill_fb(&fb, 9, 9, 0xFF000000u);
    fb.pixels[4 * 9 + 4] = 0xFFFFFFFFu;
    CHECK(fb_gaussian_blur(&out, &fb, 1.0f));
    const uint32_t c = px(&out, 4, 4) & 0xFF, side = px(&out, 5, 4) & 0xFF, corner = px(&out, 5, 5) & 0xFF;
    CHECK(c > side && side > corner && corner > 0);
    /* sigma 1: centre weight 1 / (sum of e^(-i^2/2))^2 = 0.1592; times 255 = 40.6 */
    CHECK(c >= 40 && c <= 41);
    CHECK(px(&out, 3, 4) == px(&out, 5, 4) && px(&out, 4, 3) == px(&out, 4, 5) && px(&out, 4, 3) == px(&out, 5, 4));
    CHECK(px(&out, 3, 3) == px(&out, 5, 5) && px(&out, 3, 5) == px(&out, 5, 3));
    CHECK(px(&out, 0, 0) == 0xFF000000u); /* past 3 sigma */
    CHECK((px(&out, 4, 4) >> 24) == 0xFF);
    uint32_t total = 0;
    for (int i = 0; i < 81; i++)
        total += out.pixels[i] & 0xFF;
    CHECK(total >= 245 && total <= 265); /* the light is spread, not lost (each pixel rounds on its own) */
    framebuffer_free(&out);

    CHECK(fb_gaussian_blur(&out, &fb, 0.0f)); /* no blur: a copy */
    CHECK(px(&out, 4, 4) == 0xFFFFFFFFu && px(&out, 5, 4) == 0xFF000000u);
    framebuffer_free(&out);
    framebuffer_free(&fb);
}

static void test_kernels3(void)
{
    Framebuffer fb, out = {0};
    fill_fb(&fb, 3, 3, 0x80646464u); /* grey 100, half alpha */
    fb.pixels[4] = 0x40787878u;      /* centre 120 */
    CHECK(fb_sharpen(&out, &fb));
    CHECK(px(&out, 1, 1) == 0x40C8C8C8u); /* 5 * 120 - 4 * 100 = 200, its own alpha */
    CHECK(px(&out, 1, 0) == 0x80505050u); /* 5 * 100 - 3 * 100 - 120 = 80 */
    CHECK(px(&out, 0, 0) == 0x80646464u); /* corner: 5 * 100 - 4 * 100 */
    framebuffer_free(&out);
    framebuffer_free(&fb);

    fill_fb(&fb, 2, 2, 0xFF3200FFu);
    CHECK(fb_emboss(&out, &fb));
    CHECK(px(&out, 0, 0) == 0xFFB280FFu && px(&out, 1, 1) == 0xFFB280FFu); /* flat: c + 128, clamped */
    framebuffer_free(&out);
    framebuffer_free(&fb);

    fill_fb(&fb, 3, 1, 0xFF000000u);
    fb.pixels[2] = 0xFFFFFFFFu;
    CHECK(fb_sharpen(&fb, &fb)); /* out == src */
    CHECK(px(&fb, 1, 0) == 0xFF000000u && px(&fb, 2, 0) == 0xFFFFFFFFu);
    framebuffer_free(&fb);
}

static void test_height_edge_normal(void)
{
    Framebuffer fb, out = {0};
    framebuffer_alloc(&fb, 4, 1);
    fb.pixels[0] = 0xFFFFFFFFu, fb.pixels[1] = 0x80FFFFFFu, fb.pixels[2] = 0xFFFF0000u, fb.pixels[3] = 0x00FFFFFFu;
    CHECK(fb_heightmap(&out, &fb));
    CHECK(px(&out, 0, 0) == 0xFFFFFFFFu && px(&out, 1, 0) == 0xFF808080u);
    CHECK(px(&out, 2, 0) == 0xFF4C4C4Cu); /* luma of red: 76.2 */
    CHECK(px(&out, 3, 0) == 0xFF000000u); /* transparent is the ground */
    framebuffer_free(&out);
    framebuffer_free(&fb);

    /* A step: black on the left column, white on the rest. */
    fill_fb(&fb, 4, 3, 0xFFFFFFFFu);
    for (int y = 0; y < 3; y++)
        fb.pixels[y * 4] = 0xFF000000u;
    CHECK(fb_edge(&out, &fb));
    for (int y = 0; y < 3; y++)
    {
        CHECK(px(&out, 0, y) == 0xFFFFFFFFu && px(&out, 1, y) == 0xFFFFFFFFu); /* gx = 1020, clamped */
        CHECK(px(&out, 2, y) == 0xFF000000u && px(&out, 3, y) == 0xFF000000u);
    }
    framebuffer_free(&out);

    CHECK(fb_normal_map(&out, &fb, 1.0f));
    CHECK(px(&out, 3, 1) == 0xFF8080FFu); /* flat */
    const uint32_t n = px(&out, 1, 1);
    CHECK(((n >> 16) & 0xFF) < 0x80 && ((n >> 8) & 0xFF) == 0x80); /* climbing right: leans left */
    framebuffer_free(&out);
    framebuffer_free(&fb);

    /* Climbing down the image leans up: green above the middle (OpenGL). */
    fill_fb(&fb, 3, 4, 0xFFFFFFFFu);
    for (int x = 0; x < 3; x++)
        fb.pixels[x] = 0xFF000000u;
    CHECK(fb_normal_map(&out, &fb, 2.0f));
    const uint32_t m = px(&out, 1, 1);
    CHECK(((m >> 8) & 0xFF) > 0x80 && ((m >> 16) & 0xFF) == 0x80);
    /* Unit length: x^2 + y^2 + z^2 = 1 within the byte rounding. */
    const int ny = (int)((m >> 8) & 0xFF) * 2 - 255, nz = (int)(m & 0xFF) * 2 - 255;
    const int len2 = ny * ny + nz * nz;
    CHECK(len2 > 255 * 255 - 1100 && len2 < 255 * 255 + 1100);
    framebuffer_free(&out);
    CHECK(fb_normal_map(&out, &fb, 0.0f)); /* no strength: all flat */
    CHECK(px(&out, 1, 1) == 0xFF8080FFu);
    framebuffer_free(&out);
    framebuffer_free(&fb);
}

static void test_count_colors(void)
{
    Framebuffer fb;
    framebuffer_alloc(&fb, 3, 2);
    const uint32_t in[6] = {0xFFFFFFFFu, 0xFF000000u, 0x00123456u, 0xFFFFFFFFu, 0x00000000u, 0x80FF0000u};
    memcpy(fb.pixels, in, sizeof in);
    uint32_t pal[8] = {0};
    CHECK(fb_count_colors(&fb, pal, 8) == 4);
    CHECK(pal[0] == 0xFFFFFFFFu && pal[1] == 0xFF000000u && pal[2] == 0 && pal[3] == 0x80FF0000u);
    uint32_t two[3] = {1, 1, 1};
    CHECK(fb_count_colors(&fb, two, 2) == 4);
    CHECK(two[0] == 0xFFFFFFFFu && two[1] == 0xFF000000u && two[2] == 1);
    CHECK(fb_count_colors(&fb, NULL, 0) == 4);
    framebuffer_free(&fb);

    /* Every pixel its own colour: the table grows many times. */
    Framebuffer big;
    framebuffer_alloc(&big, 200, 100);
    for (int i = 0; i < 200 * 100; i++)
        big.pixels[i] = 0xFF000000u | (uint32_t)i * 37u;
    CHECK(fb_count_colors(&big, NULL, 0) == 20000);
    framebuffer_free(&big);

    Framebuffer s = strided_tagged(4, 3);
    CHECK(fb_count_colors(&s, NULL, 0) == 12); /* the padding is not a colour */
}

static void test_bad_input(void)
{
    Framebuffer none = {0}, out = {0};
    fb_tint(&none, 0);
    CHECK(fb_replace_color(&none, 0, 1, 0) == 0 && fb_color_key(NULL, 0, 0) == 0);
    CHECK(!fb_fix_alpha_edges(&none, 0, 0) && !fb_outline(NULL, 0, 1, false));
    CHECK(!fb_blur(&out, &none, 1) && !fb_gaussian_blur(NULL, &none, 1) && !fb_sharpen(&out, NULL));
    CHECK(!fb_emboss(&out, &none) && !fb_heightmap(&out, &none) && !fb_edge(&out, &none));
    CHECK(!fb_normal_map(&out, &none, 1) && fb_count_colors(&none, NULL, 0) == 0);
    CHECK(out.pixels == NULL);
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
    test_tint();
    test_replace_and_key();
    test_fix_alpha_edges();
    test_outline();
    test_blur();
    test_gaussian();
    test_kernels3();
    test_height_edge_normal();
    test_count_colors();
    test_bad_input();
    printf("test_image_ops: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
