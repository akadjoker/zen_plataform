/*
 * image_ops.c - Whole-image transforms over a Framebuffer: crop (inside the image or padded past its edges), resize
 * (nearest or bilinear), flips, quarter turns, the bounds of the visible pixels and a raw region copy. Ported from the
 * Pixmap of prisma3d (RGBA bytes) and the ComputeTrimBounds of Kinetix2D, to the one pixel format here, 0xAARRGGBB.
 * Then colour and filters: tint, colour replace and key, alpha edge fix, outline, box and gaussian blur, sharpen,
 * emboss, edge, height and normal maps, and the count of distinct colours.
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

/* ==== colour and filters ====
 *
 * The in-place ones change fb and nothing else. The filters make a new image in `out` (out may be src, as above).
 * A neighbourhood that reaches past an edge repeats the edge pixel. Everything is integer (the core links no libm). */

static inline uint32_t ch(uint32_t p, int shift)
{
    return (p >> shift) & 0xFF;
}

static inline uint32_t mul8(uint32_t a, uint32_t b) /* a * b / 255, rounded: 255 * x = x */
{
    return (a * b + 127) / 255;
}

static inline int clamp255(int64_t v)
{
    return v < 0 ? 0 : v > 255 ? 255 : (int)v;
}

static inline uint32_t argb(uint32_t a, uint32_t r, uint32_t g, uint32_t b)
{
    return a << 24 | r << 16 | g << 8 | b;
}

/* Rec. 601 luma, rounded: 0..255. */
static inline int luma(uint32_t p)
{
    return (int)((299 * ch(p, 16) + 587 * ch(p, 8) + 114 * ch(p, 0) + 500) / 1000);
}

static inline uint32_t max_diff(uint32_t p, uint32_t q, bool alpha)
{
    uint32_t m = 0;
    for (int s = alpha ? 24 : 16; s >= 0; s -= 8)
    {
        uint32_t a = ch(p, s), b = ch(q, s), d = a > b ? a - b : b - a;
        if (d > m)
            m = d;
    }
    return m;
}

void fb_tint(Framebuffer *fb, uint32_t color)
{
    if (!fb_ok(fb))
        return;
    const uint32_t ta = ch(color, 24), tr = ch(color, 16), tg = ch(color, 8), tb = ch(color, 0);
    for (int y = 0; y < fb->height; y++)
    {
        uint32_t *row = fb->pixels + (size_t)y * fb->stride;
        for (int x = 0; x < fb->width; x++)
        {
            const uint32_t p = row[x];
            row[x] = argb(mul8(ch(p, 24), ta), mul8(ch(p, 16), tr), mul8(ch(p, 8), tg), mul8(ch(p, 0), tb));
        }
    }
}

size_t fb_replace_color(Framebuffer *fb, uint32_t from, uint32_t to, uint8_t tolerance)
{
    if (!fb_ok(fb))
        return 0;
    size_t n = 0;
    for (int y = 0; y < fb->height; y++)
    {
        uint32_t *row = fb->pixels + (size_t)y * fb->stride;
        for (int x = 0; x < fb->width; x++)
            if (max_diff(row[x], from, true) <= tolerance)
            {
                row[x] = to;
                n++;
            }
    }
    return n;
}

size_t fb_color_key(Framebuffer *fb, uint32_t key, uint8_t tolerance)
{
    if (!fb_ok(fb))
        return 0;
    size_t n = 0;
    for (int y = 0; y < fb->height; y++)
    {
        uint32_t *row = fb->pixels + (size_t)y * fb->stride;
        for (int x = 0; x < fb->width; x++)
            if ((row[x] >> 24) && max_diff(row[x], key, false) <= tolerance)
            {
                row[x] &= 0x00FFFFFFu;
                n++;
            }
    }
    return n;
}

/* Only the colour of pixels at or under the threshold changes, and only from pixels above it, whose colour never
   changes: no copy of the image is needed for the windowed search. */
bool fb_fix_alpha_edges(Framebuffer *fb, uint8_t alpha_threshold, int radius)
{
    if (!fb_ok(fb))
        return false;
    const int w = fb->width, h = fb->height;
#define SOLID(px) (((px) >> 24) > alpha_threshold)
    if (radius > 0)
    {
        for (int y = 0; y < h; y++)
        {
            uint32_t *row = fb->pixels + (size_t)y * fb->stride;
            for (int x = 0; x < w; x++)
            {
                if (SOLID(row[x]))
                    continue;
                int best = -1;
                uint32_t colour = 0;
                const int y0 = y - radius < 0 ? 0 : y - radius, y1 = y + radius >= h ? h - 1 : y + radius;
                const int x0 = x - radius < 0 ? 0 : x - radius, x1 = x + radius >= w ? w - 1 : x + radius;
                for (int ky = y0; ky <= y1; ky++)
                {
                    const uint32_t *r = row_of(fb, ky);
                    for (int kx = x0; kx <= x1; kx++)
                    {
                        const int d = (ky - y) * (ky - y) + (kx - x) * (kx - x);
                        if ((best < 0 || d < best) && SOLID(r[kx]))
                        {
                            best = d;
                            colour = r[kx];
                        }
                    }
                }
                if (best >= 0)
                    row[x] = (row[x] & 0xFF000000u) | (colour & 0x00FFFFFFu);
            }
        }
        return true;
    }

    /* No radius: spread the colours outwards over the whole image, a breadth-first flood from every solid pixel at
       once (the fill_transparent_color of the Pixmap). */
    const size_t count = (size_t)w * h;
    if (count > UINT32_MAX)
        return false;
    uint8_t *seen = calloc(count, 1);
    uint32_t *queue = malloc(count * sizeof *queue);
    if (!seen || !queue)
    {
        free(seen);
        free(queue);
        return false;
    }
    size_t tail = 0;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++)
            if (SOLID(row_of(fb, y)[x]))
            {
                seen[(size_t)y * w + x] = 1;
                queue[tail++] = (uint32_t)((size_t)y * w + x);
            }
    static const int step_x[4] = {1, -1, 0, 0}, step_y[4] = {0, 0, 1, -1};
    for (size_t head = 0; head < tail; head++)
    {
        const int x = (int)(queue[head] % (uint32_t)w), y = (int)(queue[head] / (uint32_t)w);
        const uint32_t colour = row_of(fb, y)[x] & 0x00FFFFFFu;
        for (int n = 0; n < 4; n++)
        {
            const int nx = x + step_x[n], ny = y + step_y[n];
            if (nx < 0 || ny < 0 || nx >= w || ny >= h || seen[(size_t)ny * w + nx])
                continue;
            seen[(size_t)ny * w + nx] = 1;
            uint32_t *p = fb->pixels + (size_t)ny * fb->stride + nx;
            *p = (*p & 0xFF000000u) | colour;
            queue[tail++] = (uint32_t)((size_t)ny * w + nx);
        }
    }
#undef SOLID
    free(seen);
    free(queue);
    return true;
}

bool fb_outline(Framebuffer *fb, uint32_t color, int thickness, bool diagonals)
{
    if (!fb_ok(fb))
        return false;
    if (thickness <= 0)
        return true;
    if (thickness > 65534)
        thickness = 65534;
    const int w = fb->width, h = fb->height;
    /* ring[i]: 0 empty, 1 visible from the start, k + 1 added by pass k. A pass only grows from rings before it. */
    uint16_t *ring = malloc((size_t)w * h * sizeof *ring);
    if (!ring)
        return false;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++)
            ring[(size_t)y * w + x] = (row_of(fb, y)[x] >> 24) ? 1 : 0;
    bool grew = true;
    for (int pass = 1; pass <= thickness && grew; pass++)
    {
        grew = false;
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++)
            {
                if (ring[(size_t)y * w + x])
                    continue;
                bool touch = false;
                for (int dy = -1; dy <= 1 && !touch; dy++)
                    for (int dx = -1; dx <= 1 && !touch; dx++)
                    {
                        if ((!dx && !dy) || (!diagonals && dx && dy))
                            continue;
                        const int nx = x + dx, ny = y + dy;
                        if (nx < 0 || ny < 0 || nx >= w || ny >= h)
                            continue;
                        const uint16_t r = ring[(size_t)ny * w + nx];
                        touch = r && r <= pass;
                    }
                if (touch)
                {
                    ring[(size_t)y * w + x] = (uint16_t)(pass + 1);
                    grew = true;
                }
            }
    }
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++)
            if (ring[(size_t)y * w + x] > 1)
                fb->pixels[(size_t)y * fb->stride + x] = color;
    free(ring);
    return true;
}

/* ---- blurs: a separable kernel in premultiplied alpha, rounded once at the end ---- */

static bool convolve_separable(Framebuffer *out, const Framebuffer *src, const uint32_t *k, int r)
{
    const int w = src->width, h = src->height;
    uint64_t ksum = 0;
    for (int i = 0; i <= 2 * r; i++)
        ksum += k[i];
    const uint64_t total = ksum * ksum;
    Framebuffer res;
    if (!framebuffer_alloc(&res, w, h))
        return false;
    uint64_t *tmp = malloc((size_t)w * h * 4 * sizeof *tmp); /* per pixel: a, a*r, a*g, a*b, summed across */
    if (!tmp)
    {
        framebuffer_free(&res);
        return false;
    }
    for (int y = 0; y < h; y++)
    {
        const uint32_t *row = row_of(src, y);
        for (int x = 0; x < w; x++)
        {
            uint64_t s[4] = {0, 0, 0, 0};
            for (int i = -r; i <= r; i++)
            {
                const uint32_t p = row[clamp_i((int64_t)x + i, w)];
                const uint64_t a = (uint64_t)(p >> 24) * k[i + r];
                s[0] += a;
                s[1] += a * ch(p, 16);
                s[2] += a * ch(p, 8);
                s[3] += a * ch(p, 0);
            }
            memcpy(tmp + ((size_t)y * w + x) * 4, s, sizeof s);
        }
    }
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++)
        {
            uint64_t s[4] = {0, 0, 0, 0};
            for (int j = -r; j <= r; j++)
            {
                const uint64_t *t = tmp + ((size_t)clamp_i((int64_t)y + j, h) * w + x) * 4;
                for (int c = 0; c < 4; c++)
                    s[c] += t[c] * k[j + r];
            }
            uint32_t p = 0;
            if (s[0])
                p = argb((uint32_t)((s[0] + total / 2) / total), (uint32_t)((s[1] + s[0] / 2) / s[0]),
                         (uint32_t)((s[2] + s[0] / 2) / s[0]), (uint32_t)((s[3] + s[0] / 2) / s[0]));
            res.pixels[(size_t)y * res.stride + x] = p;
        }
    free(tmp);
    give(out, src, &res);
    return true;
}

#define MAX_BLUR_RADIUS 1024

bool fb_blur(Framebuffer *out, const Framebuffer *src, int radius)
{
    if (!out || !fb_ok(src))
        return false;
    if (radius < 0)
        radius = 0;
    if (radius > MAX_BLUR_RADIUS)
        radius = MAX_BLUR_RADIUS;
    uint32_t *k = malloc((size_t)(2 * radius + 1) * sizeof *k);
    if (!k)
        return false;
    for (int i = 0; i <= 2 * radius; i++)
        k[i] = 1;
    const bool ok = convolve_separable(out, src, k, radius);
    free(k);
    return ok;
}

/* e^-x for x >= 0, without libm: halve x until it is small, Taylor, then square back. */
static double exp_neg(double x)
{
    int halvings = 0;
    while (x > 0.25)
    {
        x *= 0.5;
        halvings++;
    }
    double term = 1.0, sum = 1.0;
    for (int n = 1; n <= 10; n++)
    {
        term *= -x / n;
        sum += term;
    }
    while (halvings--)
        sum *= sum;
    return sum;
}

bool fb_gaussian_blur(Framebuffer *out, const Framebuffer *src, float sigma)
{
    if (!out || !fb_ok(src))
        return false;
    if (!(sigma > 0.0f)) /* NaN too */
        sigma = 0.0f;
    if (sigma > MAX_BLUR_RADIUS / 3.0f)
        sigma = MAX_BLUR_RADIUS / 3.0f;
    const int r = (int)(3.0f * sigma + 0.999f); /* the kernel reaches 3 sigma */
    uint32_t *k = malloc((size_t)(2 * r + 1) * sizeof *k);
    if (!k)
        return false;
    k[r] = 4096; /* sigma 0 is a kernel of one: a copy (and no 0 / 0) */
    for (int i = 1; i <= r; i++)
        k[r - i] = k[r + i] = (uint32_t)(4096.0 * exp_neg((double)i * i / (2.0 * sigma * sigma)) + 0.5);
    const bool ok = convolve_separable(out, src, k, r);
    free(k);
    return ok;
}

/* ---- 3x3 kernels on the straight colour; alpha is kept ---- */

static bool convolve3(Framebuffer *out, const Framebuffer *src, const int k[9], int bias)
{
    const int w = src->width, h = src->height;
    Framebuffer res;
    if (!framebuffer_alloc(&res, w, h))
        return false;
    for (int y = 0; y < h; y++)
    {
        const uint32_t *rows[3] = {row_of(src, clamp_i(y - 1, h)), row_of(src, y), row_of(src, clamp_i(y + 1, h))};
        for (int x = 0; x < w; x++)
        {
            const int xs[3] = {clamp_i(x - 1, w), x, clamp_i(x + 1, w)};
            int64_t s[3] = {bias, bias, bias};
            for (int j = 0; j < 3; j++)
                for (int i = 0; i < 3; i++)
                {
                    const uint32_t p = rows[j][xs[i]];
                    const int kv = k[j * 3 + i];
                    s[0] += kv * (int)ch(p, 16);
                    s[1] += kv * (int)ch(p, 8);
                    s[2] += kv * (int)ch(p, 0);
                }
            res.pixels[(size_t)y * res.stride + x] =
                argb(rows[1][x] >> 24, (uint32_t)clamp255(s[0]), (uint32_t)clamp255(s[1]), (uint32_t)clamp255(s[2]));
        }
    }
    give(out, src, &res);
    return true;
}

bool fb_sharpen(Framebuffer *out, const Framebuffer *src)
{
    static const int k[9] = {0, -1, 0, -1, 5, -1, 0, -1, 0};
    return out && fb_ok(src) && convolve3(out, src, k, 0);
}

bool fb_emboss(Framebuffer *out, const Framebuffer *src)
{
    static const int k[9] = {-2, -1, 0, -1, 1, 1, 0, 1, 2};
    return out && fb_ok(src) && convolve3(out, src, k, 128);
}

/* ---- height: luma times alpha, so the transparent part is the ground ---- */

static inline int height_of(uint32_t p)
{
    return (int)mul8((uint32_t)luma(p), p >> 24);
}

/* Sobel of the height around x,y: gx grows to the right, gy downwards; each within +-1020. */
static void sobel(const Framebuffer *src, int x, int y, int *gx, int *gy)
{
    const int w = src->width, h = src->height;
    const uint32_t *rows[3] = {row_of(src, clamp_i(y - 1, h)), row_of(src, y), row_of(src, clamp_i(y + 1, h))};
    const int xs[3] = {clamp_i(x - 1, w), x, clamp_i(x + 1, w)};
    int v[3][3];
    for (int j = 0; j < 3; j++)
        for (int i = 0; i < 3; i++)
            v[j][i] = height_of(rows[j][xs[i]]);
    *gx = (v[0][2] + 2 * v[1][2] + v[2][2]) - (v[0][0] + 2 * v[1][0] + v[2][0]);
    *gy = (v[2][0] + 2 * v[2][1] + v[2][2]) - (v[0][0] + 2 * v[0][1] + v[0][2]);
}

static int isqrt(int64_t v)
{
    if (v <= 0)
        return 0;
    int64_t x = v, y = (x + 1) / 2;
    while (y < x)
    {
        x = y;
        y = (x + v / x) / 2;
    }
    return (int)x;
}

bool fb_heightmap(Framebuffer *out, const Framebuffer *src)
{
    if (!out || !fb_ok(src))
        return false;
    Framebuffer res;
    if (!framebuffer_alloc(&res, src->width, src->height))
        return false;
    for (int y = 0; y < src->height; y++)
        for (int x = 0; x < src->width; x++)
        {
            const uint32_t g = (uint32_t)height_of(row_of(src, y)[x]);
            res.pixels[(size_t)y * res.stride + x] = argb(255, g, g, g);
        }
    give(out, src, &res);
    return true;
}

bool fb_edge(Framebuffer *out, const Framebuffer *src)
{
    if (!out || !fb_ok(src))
        return false;
    Framebuffer res;
    if (!framebuffer_alloc(&res, src->width, src->height))
        return false;
    for (int y = 0; y < src->height; y++)
        for (int x = 0; x < src->width; x++)
        {
            int gx, gy;
            sobel(src, x, y, &gx, &gy);
            const uint32_t e = (uint32_t)clamp255(isqrt((int64_t)gx * gx + (int64_t)gy * gy));
            res.pixels[(size_t)y * res.stride + x] = argb(255, e, e, e);
        }
    give(out, src, &res);
    return true;
}

static float fsqrt(float v)
{
    if (v <= 0.0f)
        return 0.0f;
    uint32_t i;
    memcpy(&i, &v, sizeof i);
    i = 0x1fbd1df5u + (i >> 1);
    float r;
    memcpy(&r, &i, sizeof r);
    for (int k = 0; k < 4; k++)
        r = 0.5f * (r + v / r);
    return r;
}

static inline uint32_t unit_to_byte(float n) /* -1..1 to 0..255, 0 to 128 */
{
    return (uint32_t)clamp255((int64_t)((n * 0.5f + 0.5f) * 255.0f + 0.5f));
}

bool fb_normal_map(Framebuffer *out, const Framebuffer *src, float strength)
{
    if (!out || !fb_ok(src))
        return false;
    Framebuffer res;
    if (!framebuffer_alloc(&res, src->width, src->height))
        return false;
    for (int y = 0; y < src->height; y++)
        for (int x = 0; x < src->width; x++)
        {
            int gx, gy;
            sobel(src, x, y, &gx, &gy);
            /* The normal leans away from the climb. Green is up (OpenGL): a height rising down the image faces up. */
            float nx = -(float)gx / 255.0f * strength, ny = (float)gy / 255.0f * strength, nz = 1.0f;
            const float len = fsqrt(nx * nx + ny * ny + nz * nz);
            nx /= len, ny /= len, nz /= len;
            res.pixels[(size_t)y * res.stride + x] = argb(255, unit_to_byte(nx), unit_to_byte(ny), unit_to_byte(nz));
        }
    give(out, src, &res);
    return true;
}

/* ---- distinct colours ---- */

static inline size_t mix32(uint32_t h) /* every bit of the colour reaches the low bits of the slot */
{
    h ^= h >> 16;
    h *= 0x7feb352du;
    h ^= h >> 15;
    h *= 0x846ca68bu;
    h ^= h >> 16;
    return h;
}

size_t fb_count_colors(const Framebuffer *fb, uint32_t *colors, size_t max)
{
    if (!fb_ok(fb))
        return 0;
    /* The colours in order of first sight, and an open-addressing table of 1 + their index there (0: empty slot),
       grown when half full. */
    size_t cap = 1024, n = 0, room = 256;
    uint32_t *slot = calloc(cap, sizeof *slot), *seen = malloc(room * sizeof *seen);
    if (!slot || !seen)
        goto fail;
    for (int y = 0; y < fb->height; y++)
    {
        const uint32_t *row = row_of(fb, y);
        for (int x = 0; x < fb->width; x++)
        {
            const uint32_t p = (row[x] >> 24) ? row[x] : 0; /* every invisible pixel is the one colour 0 */
            size_t i = mix32(p) & (cap - 1);
            while (slot[i] && seen[slot[i] - 1] != p)
                i = (i + 1) & (cap - 1);
            if (slot[i])
                continue;
            if (n == room)
            {
                uint32_t *more = realloc(seen, room * 2 * sizeof *seen);
                if (!more)
                    goto fail;
                seen = more, room *= 2;
            }
            seen[n++] = p;
            slot[i] = (uint32_t)n;
            if (n * 2 > cap)
            {
                uint32_t *bigger = calloc(cap * 2, sizeof *bigger);
                if (!bigger)
                    goto fail;
                cap *= 2;
                for (size_t k = 0; k < n; k++)
                {
                    size_t j = mix32(seen[k]) & (cap - 1);
                    while (bigger[j])
                        j = (j + 1) & (cap - 1);
                    bigger[j] = (uint32_t)(k + 1);
                }
                free(slot);
                slot = bigger;
            }
        }
    }
    if (colors)
        memcpy(colors, seen, (n < max ? n : max) * sizeof *colors);
    free(slot);
    free(seen);
    return n;
fail:
    free(slot);
    free(seen);
    return 0;
}
