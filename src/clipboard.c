/*
 * clipboard.c - the public clipboard API: text, MIME data and PNG images, over
 * the backend's three primitives.
 */
#include "platform.h"
#include "backend.h"
#include "error_internal.h"
#include "png_internal.h"
#include "core_internal.h"

#include <stdlib.h>
#include <string.h>

static char *g_text;    /* what clipboard_get last returned */
static char *g_primary; /* what clipboard_get_primary last returned */

bool clipboard_set_items(const ClipboardItem *items, int count)
{
    if (count < 0 || (count > 0 && !items))
        return error_set("invalid clipboard items");
    for (int i = 0; i < count; i++)
        if (!items[i].mime || !items[i].mime[0] || (items[i].size && !items[i].data))
            return error_set("invalid clipboard item %d", i);
    if (!core_platform_ready())
        return error_set("the platform is not initialized (platform_init has not succeeded)");
    return backend_clipboard_set(items, count);
}

bool clipboard_set_data(const char *mime, const void *data, size_t size)
{
    ClipboardItem it = {mime, data, size};
    return clipboard_set_items(&it, 1);
}

bool clipboard_has_data(const char *mime)
{
    return core_platform_ready() && mime && mime[0] && backend_clipboard_has(mime);
}

void *clipboard_get_data(const char *mime, size_t *out_size)
{
    size_t n = 0;
    void *d = core_platform_ready() && mime && mime[0] ? backend_clipboard_get(mime, &n) : NULL;
    if (out_size)
        *out_size = d ? n : 0;
    return d;
}

void clipboard_set(const char *text)
{
    if (!text)
        clipboard_set_items(NULL, 0);
    else
        clipboard_set_data(CLIPBOARD_TEXT, text, strlen(text));
}

const char *clipboard_get(void)
{
    free(g_text);
    g_text = clipboard_get_data(CLIPBOARD_TEXT, NULL);
    return g_text ? g_text : "";
}

bool clipboard_set_image(const Framebuffer *fb)
{
    size_t n;
    uint8_t *png = png_encode(fb, &n);
    if (!png)
        return error_set("cannot encode the image as PNG");
    bool ok = clipboard_set_data(CLIPBOARD_PNG, png, n);
    free(png);
    return ok;
}

bool clipboard_get_image(Framebuffer *out)
{
    size_t n;
    void *png = clipboard_get_data(CLIPBOARD_PNG, &n);
    if (!png)
        return error_set("the clipboard has no image");
    bool ok = png_decode(png, n, out);
    free(png);
    if (!ok)
        return error_set("cannot decode the clipboard image");
    return true;
}

bool clipboard_has_primary_support(void)
{
    return core_platform_ready() && backend_primary_supported();
}

bool clipboard_set_primary(const char *utf8)
{
    if (!core_platform_ready())
        return error_set("the platform is not initialized (platform_init has not succeeded)");
    if (!backend_primary_supported())
        return false; /* no such thing here: nothing to report, clipboard_has_primary_support says so */
    return backend_primary_set(utf8, utf8 ? strlen(utf8) : 0);
}

const char *clipboard_get_primary(void)
{
    free(g_primary);
    g_primary = NULL;
    if (core_platform_ready() && backend_primary_supported())
    {
        size_t n = 0;
        g_primary = backend_primary_get(&n);
    }
    return g_primary ? g_primary : "";
}

bool clipboard_owns(SelectionKind which)
{
    return core_platform_ready() && backend_selection_owned((int)which);
}
