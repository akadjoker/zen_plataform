/*
 * image_ops.c - Whole-image transforms over a Framebuffer: crop (inside the image or padded past its edges), resize
 * (nearest or bilinear), flips, quarter turns, the bounds of the visible pixels and a raw region copy. Ported from the
 * Pixmap of prisma3d (RGBA bytes) and the ComputeTrimBounds of Kinetix2D, to the one pixel format here, 0xAARRGGBB.
 *
 * None of these looks at the scissor of draw_set_clip: they work on the whole image, not on a drawing. A source may
 * have a stride wider than its width; every framebuffer made here is packed (stride == width). The ones that make a
 * new framebuffer take `out` and may be handed `out == src`: the old pixels are then released with framebuffer_free,
 * so only an owned framebuffer may be transformed in place that way. On failure `out` is left as it was.
 */
#include "platform.h"

#include <stdlib.h>
#include <string.h>

static inline const uint32_t *row_of(const Framebuffer *fb, int y)
{
    return fb->pixels + (size_t)y * fb->stride;
}

static inline bool fb_ok(const Framebuffer *fb)
{
    return fb && fb->pixels && fb->width > 0 && fb->height > 0 && fb->stride >= fb->width;
}

/* Hand the finished image to out, releasing what out held when it was the source. */
static void give(Framebuffer *out, const Framebuffer *src, Framebuffer *made)
{
    if (out == src)
        framebuffer_free(out);
    *out = *made;
}

bool fb_crop_extended(Framebuffer *out, const Framebuffer *src, int x, int y, int w, int h, uint32_t fill)
{
    if (!out || !fb_ok(src) || w <= 0 || h <= 0)
        return false;
    Framebuffer r;
    if (!framebuffer_alloc(&r, w, h))
        return false;
    if (fill)
        draw_clear(&r, fill);

    /* The part of the rectangle inside the source, in 64 bits: x + w can pass INT_MAX. */
    int64_t x0 = x < 0 ? 0 : x, y0 = y < 0 ? 0 : y;
    int64_t x1 = (int64_t)x + w, y1 = (int64_t)y + h;
    if (x1 > src->width)
        x1 = src->width;
    if (y1 > src->height)
        y1 = src->height;
    for (int64_t sy = y0; sy < y1 && x0 < x1; sy++)
        memcpy(r.pixels + (size_t)(sy - y) * r.stride + (size_t)(x0 - x), row_of(src, (int)sy) + x0,
               (size_t)(x1 - x0) * sizeof *r.pixels);
    give(out, src, &r);
    return true;
}

bool fb_crop(Framebuffer *out, const Framebuffer *src, int x, int y, int w, int h)
{
    if (!out || !fb_ok(src) || w <= 0 || h <= 0)
        return false;
    int64_t x0 = x < 0 ? 0 : x, y0 = y < 0 ? 0 : y;
    int64_t x1 = (int64_t)x + w, y1 = (int64_t)y + h;
    if (x1 > src->width)
        x1 = src->width;
    if (y1 > src->height)
        y1 = src->height;
    if (x0 >= x1 || y0 >= y1)
        return false;
    return fb_crop_extended(out, src, (int)x0, (int)y0, (int)(x1 - x0), (int)(y1 - y0), 0);
}

/* ---- resize ---- */

static inline int clamp_i(int64_t v, int count)
{
    return v < 0 ? 0 : v >= count ? count - 1 : (int)v;
}

/* Four texels mixed with weights summing to 65536, in premultiplied alpha: a transparent texel adds nothing to the
   colour, so the colour hidden under alpha 0 (black, often) does not bleed into the edge of a sprite. All opaque, it
   is the plain weighted mean; all transparent, it is 0. */
static uint32_t mix4(const uint32_t p[4], const int64_t wt[4])
{
    int64_t sa = 0, sc[3] = {0, 0, 0};
    for (int k = 0; k < 4; k++)
    {
        int64_t a = (int64_t)(p[k] >> 24) * wt[k];
        sa += a;
        sc[0] += a * ((p[k] >> 16) & 0xFF);
        sc[1] += a * ((p[k] >> 8) & 0xFF);
        sc[2] += a * (p[k] & 0xFF);
    }
    if (sa == 0)
        return 0;
    uint32_t a = (uint32_t)((sa + 32768) >> 16);
    uint32_t r = (uint32_t)((sc[0] + sa / 2) / sa), g = (uint32_t)((sc[1] + sa / 2) / sa),
             b = (uint32_t)((sc[2] + sa / 2) / sa);
    return a << 24 | r << 16 | g << 8 | b;
}

bool fb_resize(Framebuffer *out, const Framebuffer *src, int width, int height, ScaleMode scale)
{
    if (!out || !fb_ok(src) || width <= 0 || height <= 0)
        return false;
    Framebuffer r;
    if (!framebuffer_alloc(&r, width, height))
        return false;
    const int sw = src->width, sh = src->height;

    if (scale != SCALE_BILINEAR)
    {
        /* Destination pixel i takes source texel floor(i * sw / width): exact, every texel used the same number of
           times (give or take one) at any ratio. */
        int *col = malloc((size_t)width * sizeof *col);
        if (!col)
        {
            framebuffer_free(&r);
            return false;
        }
        for (int i = 0; i < width; i++)
            col[i] = (int)((int64_t)i * sw / width);
        for (int j = 0; j < height; j++)
        {
            const uint32_t *in = row_of(src, (int)((int64_t)j * sh / height));
            uint32_t *o = r.pixels + (size_t)j * r.stride;
            for (int i = 0; i < width; i++)
                o[i] = in[col[i]];
        }
        free(col);
    }
    else
    {
        /* Pixel centres matched, as draw_blit does: source x = (i + 0.5) * sw / width - 0.5, in 16.16. Past an edge
           the edge texel repeats. */
        const int64_t stepx = ((int64_t)sw << 16) / width, stepy = ((int64_t)sh << 16) / height;
        const int64_t offx = stepx / 2 - 32768, offy = stepy / 2 - 32768;
        for (int j = 0; j < height; j++)
        {
            const int64_t fy = j * stepy + offy;
            const int64_t iy = fy >= 0 ? fy >> 16 : -((-fy + 65535) >> 16); /* floor */
            const int64_t ty = fy - iy * 65536;                          /* 0..65535 */
            const uint32_t *r0 = row_of(src, clamp_i(iy, sh)), *r1 = row_of(src, clamp_i(iy + 1, sh));
            uint32_t *o = r.pixels + (size_t)j * r.stride;
            for (int i = 0; i < width; i++)
            {
                const int64_t fx = i * stepx + offx;
                const int64_t ix = fx >= 0 ? fx >> 16 : -((-fx + 65535) >> 16);
                const int64_t tx = (fx - ix * 65536) >> 8, tyw = ty >> 8; /* 0..255 each */
                const int x0 = clamp_i(ix, sw), x1 = clamp_i(ix + 1, sw);
                const uint32_t p[4] = {r0[x0], r0[x1], r1[x0], r1[x1]};
                const int64_t wt[4] = {(256 - tx) * (256 - tyw), tx * (256 - tyw), (256 - tx) * tyw, tx * tyw};
                o[i] = mix4(p, wt);
            }
        }
    }
    give(out, src, &r);
    return true;
}

/* ---- flips and quarter turns ---- */

void fb_flip_h(Framebuffer *fb)
{
    if (!fb_ok(fb))
        return;
    for (int y = 0; y < fb->height; y++)
    {
        uint32_t *row = fb->pixels + (size_t)y * fb->stride;
        for (int a = 0, b = fb->width - 1; a < b; a++, b--)
        {
            uint32_t t = row[a];
            row[a] = row[b];
            row[b] = t;
        }
    }
}

void fb_flip_v(Framebuffer *fb)
{
    if (!fb_ok(fb))
        return;
    for (int a = 0, b = fb->height - 1; a < b; a++, b--)
    {
        uint32_t *ra = fb->pixels + (size_t)a * fb->stride, *rb = fb->pixels + (size_t)b * fb->stride;
        for (int x = 0; x < fb->width; x++)
        {
            uint32_t t = ra[x];
            ra[x] = rb[x];
            rb[x] = t;
        }
    }
}

bool fb_rotate90(Framebuffer *out, const Framebuffer *src, int turns)
{
    if (!out || !fb_ok(src))
        return false;
    turns %= 4;
    if (turns < 0)
        turns += 4;
    const int w = src->width, h = src->height;
    const bool swap = turns & 1;
    Framebuffer r;
    if (!framebuffer_alloc(&r, swap ? h : w, swap ? w : h))
        return false;
    for (int y = 0; y < h; y++)
    {
        const uint32_t *in = row_of(src, y);
        for (int x = 0; x < w; x++)
        {
            int dx, dy;
            switch (turns)
            {
            case 1: /* clockwise: the left column becomes the top row */
                dx = h - 1 - y, dy = x;
                break;
            case 2:
                dx = w - 1 - x, dy = h - 1 - y;
                break;
            case 3: /* counter-clockwise */
                dx = y, dy = w - 1 - x;
                break;
            default:
                dx = x, dy = y;
                break;
            }
            r.pixels[(size_t)dy * r.stride + dx] = in[x];
        }
    }
    give(out, src, &r);
    return true;
}

/* ---- bounds and region copy ---- */

bool fb_trim_bounds(const Framebuffer *fb, uint8_t alpha_threshold, int *x, int *y, int *w, int *h)
{
    if (!fb_ok(fb))
        return false;
    int minx = fb->width, miny = fb->height, maxx = -1, maxy = -1;
    for (int py = 0; py < fb->height; py++)
    {
        const uint32_t *row = row_of(fb, py);
        for (int px = 0; px < fb->width; px++)
        {
            if ((row[px] >> 24) <= alpha_threshold)
                continue;
            if (px < minx)
                minx = px;
            if (px > maxx)
                maxx = px;
            if (py < miny)
                miny = py;
            maxy = py; /* rows go down: the last one seen is the largest */
        }
    }
    if (maxx < 0)
        return false;
    if (x)
        *x = minx;
    if (y)
        *y = miny;
    if (w)
        *w = maxx - minx + 1;
    if (h)
        *h = maxy - miny + 1;
    return true;
}

void fb_copy_region(Framebuffer *dst, const Framebuffer *src, int sx, int sy, int sw, int sh, int dx, int dy)
{
    if (!fb_ok(dst) || !fb_ok(src) || sw <= 0 || sh <= 0)
        return;
    /* Clip the source rectangle to the source, moving the destination with it, then both to the destination. 64 bits:
       a coordinate plus a size can pass INT_MAX. */
    int64_t x0 = sx, y0 = sy, x1 = (int64_t)sx + sw, y1 = (int64_t)sy + sh;
    int64_t ox = (int64_t)dx - sx, oy = (int64_t)dy - sy; /* destination = source + offset */
    if (x0 < 0)
        x0 = 0;
    if (y0 < 0)
        y0 = 0;
    if (x1 > src->width)
        x1 = src->width;
    if (y1 > src->height)
        y1 = src->height;
    if (x0 + ox < 0)
        x0 = -ox;
    if (y0 + oy < 0)
        y0 = -oy;
    if (x1 + ox > dst->width)
        x1 = dst->width - ox;
    if (y1 + oy > dst->height)
        y1 = dst->height - oy;
    if (x0 >= x1 || y0 >= y1)
        return;

    /* The same image, a region moved down: copy the rows bottom up so none is overwritten before it is read
       (memmove takes care of the overlap within a row). */
    const size_t n = (size_t)(x1 - x0) * sizeof *dst->pixels;
    const bool up = dst->pixels == src->pixels && oy > 0;
    for (int64_t k = 0; k < y1 - y0; k++)
    {
        const int64_t yy = up ? y1 - 1 - k : y0 + k;
        memmove(dst->pixels + (size_t)(yy + oy) * dst->stride + (size_t)(x0 + ox),
                src->pixels + (size_t)yy * src->stride + (size_t)x0, n);
    }
}
