/*
 * backend_wayland.c - Wayland + EGL backend. One xdg-shell toplevel and one
 * wl_egl_window per window; everything the compositor says is normalized into
 * core_push_event. No input logic lives here; that is the core's job.
 *
 * Built in phases (notes/docs/WAYLAND.md). What is not here yet answers like a
 * platform that lacks the feature, so the library links and the core keeps
 * working.
 */
#define _GNU_SOURCE
#include "core_internal.h"
#include "backend.h"
#include "error_internal.h"
#include "gamepad_internal.h"
#include "mime_util.h"
#include "uri_list.h"

#include <wayland-client.h>
#include <wayland-cursor.h>
#include <wayland-egl.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <xkbcommon/xkbcommon.h>
#include <xkbcommon/xkbcommon-compose.h>
#include "xdg-shell-client-protocol.h"
#ifdef ZEN_WL_POINTER_LOCK
#include "pointer-constraints-unstable-v1-client-protocol.h"
#include "relative-pointer-unstable-v1-client-protocol.h"
#endif
#ifdef ZEN_WL_XDG_DECORATION
#include "xdg-decoration-unstable-v1-client-protocol.h"
#endif
#ifdef ZEN_WL_PRIMARY
#include "primary-selection-unstable-v1-client-protocol.h"
#endif

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

/* linux/input-event-codes.h, the buttons wl_pointer reports */
#define BTN_LEFT 0x110
#define BTN_RIGHT 0x111
#define BTN_MIDDLE 0x112
#define BTN_SIDE 0x113
#define BTN_EXTRA 0x114

/* ---- global connection ---- */

enum
{
    DECOR_TOP,
    DECOR_LEFT,
    DECOR_RIGHT,
    DECOR_BOTTOM,
    DECOR_COUNT
};

typedef struct DecorPart
{
    struct wl_surface *surface;
    struct wl_subsurface *sub;
    struct wl_buffer *buffer; /* the one on the surface, until the compositor lets go */
    BackendWindow *owner;
    int part;
} DecorPart;

/* ---- the selections: CLIPBOARD (wl_data_device) and PRIMARY (zwp_primary_selection_unstable_v1) ----
 * The two protocols have the same shape (a device per seat, a source we make, an offer another program makes, a pipe for the
 * data) and one implementation serves both, the selection being a number (WSEL_*); the few calls whose names differ are
 * wrapped once (sel_*_proxy). See the section "the selections" below. */

enum
{
    WSEL_CLIPBOARD,
    WSEL_PRIMARY,
    WSEL_COUNT
};

#define WSEL_ITEMS_MAX 8   /* the representations of one content we offer (as on X11) */
#define WSEL_MIMES_MAX 64  /* the types of an offer we remember */
#define WSEL_MIME_LEN 255  /* longer type names are not ours to carry */
#define WSEL_SEND_MAX 16   /* readers served at the same time */

/* the bytes of one representation, shared by the source and by the transfers still writing it when the source goes */
typedef struct WlBlob
{
    int refs;
    size_t size;
    uint8_t data[];
} WlBlob;

typedef struct
{
    char *mime;
    WlBlob *blob;
    bool text; /* the CLIPBOARD_TEXT item: offered under every text name, and as Latin-1 for STRING */
} WlItem;

/* what we offer: the source and the content behind it */
typedef struct
{
    void *proxy; /* wl_data_source or zwp_primary_selection_source_v1 */
    int sel;
    WlItem items[WSEL_ITEMS_MAX];
    int n;
} WlSource;

/* what another program offers (or we do, as the compositor reports it back): the types it listed */
typedef struct
{
    void *proxy; /* wl_data_offer or zwp_primary_selection_offer_v1 */
    int sel;
    char *mimes[WSEL_MIMES_MAX];
    int n;
    double dead_until; /* ms: the owner did not answer, it is not asked again before */
} WlOffer;

/* a reader's pipe being filled from the event loop, never from a blocking call */
typedef struct
{
    int fd;
    WlBlob *blob;
    size_t off;
    double deadline; /* ms */
} WlSend;

typedef struct
{
    void *device;
    WlOffer *pending; /* a data_offer whose types are being listed, selected or not yet */
    WlOffer *offer;   /* the selection of another program, or ours as the compositor reports it */
    WlSource *own;    /* what we offer as the selection, while we own it */
} WlSel;

static struct
{
    struct wl_display *display;
    struct wl_registry *registry;
    struct wl_compositor *compositor;
    struct xdg_wm_base *wm_base;

    EGLDisplay egl;
    bool egl_create_context; /* version and profile attributes: EGL 1.5 or the KHR extension */
    bool egl_buffer_age;     /* EGL_EXT_buffer_age */
    PFNEGLSWAPBUFFERSWITHDAMAGEEXTPROC egl_swap_damage; /* or the KHR one, the same call; NULL: none */
    bool lost;               /* the connection broke; the close event was sent */

    BackendWindow *windows; /* every window, to find the one a surface belongs to */

    struct wl_seat *seat;
    struct wl_keyboard *keyboard;
    struct wl_pointer *pointer;
    BackendWindow *keyboard_focus, *pointer_focus;
    uint32_t serial; /* of the last key or button, which clipboard and move requests quote */
    uint32_t enter_serial; /* of the pointer's last enter, which a cursor request quotes */

    struct wl_data_device_manager *data_manager;
#ifdef ZEN_WL_PRIMARY
    struct zwp_primary_selection_device_manager_v1 *primary_manager;
#endif
    WlSel sel[WSEL_COUNT];
    WlSend send[WSEL_SEND_MAX]; /* readers being served, see sel_send_service */
    int send_n;

    struct wl_subcompositor *subcompositor;
#ifdef ZEN_WL_XDG_DECORATION
    struct zxdg_decoration_manager_v1 *deco_manager;
#endif
    DecorPart *pointer_decor; /* the part of a frame the pointer is on, if any */
    int decor_x, decor_y;     /* where, in that part */
    int decor_shape;          /* the cursor it shows: asked for only when it changes */

    struct wl_shm *shm;
    struct wl_cursor_theme *theme; /* loaded on first use */
    struct wl_surface *cursor_surface;
#ifdef ZEN_WL_POINTER_LOCK
    struct zwp_pointer_constraints_v1 *constraints;
    struct zwp_relative_pointer_manager_v1 *relative_manager;
#endif

    struct xkb_context *xkb;
    struct xkb_keymap *keymap;
    struct xkb_state *xkb_state;
    struct xkb_compose_state *compose;
    xkb_mod_index_t mod_shift, mod_ctrl, mod_alt, mod_super, mod_caps, mod_num;

    /* The compositor sends no repeats: the client makes them from repeat_info. */
    int repeat_rate;  /* per second, 0 is off */
    int repeat_delay; /* ms before the first one */
    xkb_keycode_t repeat_key;
    double repeat_next; /* ms */

    /* Files dragged into a window (the CLIPBOARD's wl_data_device). */
    WlOffer *dnd_offer; /* the one being dragged over a window */
    bool dnd_uri;
    BackendWindow *dnd_window;
    char **drop_paths; /* the last drop's paths: kept until the next drop, poll_event reads them later */
    int drop_n;

    int pointer_x, pointer_y;
    double axis_x, axis_y; /* continuous scroll of the current pointer frame */
    int v120_x, v120_y;    /* wheel notches of it, in 1/120 */
    bool frame_woke; /* an awaited frame callback came (wait_events returns) */
} g;

static const struct wl_seat_listener seat_listener;
static void sel_try_devices(void);
static void sel_teardown(void);
static void sel_send_service(void);
static int sel_send_pollfds(struct pollfd *out, int max);
static int64_t sel_send_next_ms(void);
static void apply_cursor(BackendWindow *b);
static void set_pointer_cursor(int shape, struct PlatformCursor *image, bool hidden);
static void apply_limits(BackendWindow *b);
static DecorPart *decor_for_surface(struct wl_surface *surface);
static void decor_enter(DecorPart *d, int x, int y);
static void decor_motion(DecorPart *d, int x, int y);
static void decor_leave(DecorPart *d);
static void decor_button(DecorPart *d, uint32_t serial, uint32_t button, bool down);
static void decor_extents(const BackendWindow *b, bool maximized, bool fullscreen, int *l, int *t, int *r, int *bt);
static void start_move_resize(BackendWindow *b, HitTestResult r, uint32_t serial);
static int hit_cursor_for(HitTestResult r);

struct BackendWindow
{
    struct wl_surface *surface;
    struct xdg_surface *xdg_surface;
    struct xdg_toplevel *toplevel;
    struct wl_egl_window *egl_window;
    EGLSurface egl_surface;
    EGLContext context;
    EGLConfig config; /* what a new surface is made with when the window is shown again */

    RenderMode render;
    int width, height; /* screen coordinates */
    int restore_w, restore_h; /* the size before maximize or fullscreen took it */
    char *title;
    int min_w, min_h, max_w, max_h; /* 0 is no limit */

    /* what the last toplevel.configure said, applied when its xdg_surface.configure arrives */
    int pending_w, pending_h; /* 0 leaves the choice to the client */
    bool pending_focused, pending_maximized, pending_fullscreen;
    bool configured;

    bool focused, maximized, fullscreen; /* as applied */
    bool want_maximized;                 /* asked for; also what a hidden window comes back as */
    bool visible;                        /* false between hide and show: the shell objects are gone */
    WindowMode mode;                     /* as asked for: fullscreen and borderless are the same here */

    bool vsync;
    struct wl_callback *frame_cb; /* the frame callback of the last swap, until the compositor answers */
    double frame_asked_at;        /* when it was asked for */
    bool frame_awaited;           /* window_frame_ready said no: its answer ends wait_events */

    bool hovered;
    BackendWindow *next; /* g.windows */

    int cursor_idx;                /* the CURSOR_* shape */
    struct PlatformCursor *cursor_image;
    int mouse_mode;                /* MOUSE_MODE_* */
#ifdef ZEN_WL_POINTER_LOCK
    struct zwp_locked_pointer_v1 *locked_pointer;
    struct zwp_relative_pointer_v1 *relative_pointer;
#endif
    DecorPart decor[DECOR_COUNT];
    bool decorated;     /* asked for */
    bool server_side;   /* the compositor said it draws the frame */
    bool csd;           /* decorated, and drawn here */
    bool decor_dirty;
    int decor_ext[4];   /* the frame as last sent: left, top, right, bottom */
    int hover_button, press_button;
    double title_click_ms;
    HitTestFunc hit_cb; /* a title bar and edges of the application's own */
    PlatformWindow *hit_w;
    void *hit_user;
    bool hit_press;
    int hit_cursor;     /* the resize cursor the hit test asks for, or -1 */
#ifdef ZEN_WL_XDG_DECORATION
    struct zxdg_toplevel_decoration_v1 *xdg_deco;
#endif
    bool locked;                   /* the compositor holds the pointer still */
    double virt_x, virt_y;         /* where the pointer would be: moved by the raw deltas while locked */
    int lock_x, lock_y;            /* where it was when the lock began */

    /* events the listeners raised, handed to the core by the window's own pump:
       the connection is shared, so any window's pump may dispatch for another */
    Event *queue;
    int queue_n, queue_cap;
};

static bool has_word(const char *list, const char *word)
{
    size_t n = strlen(word);
    for (const char *p = list; p && *p;)
    {
        const char *end = strchr(p, ' ');
        size_t len = end ? (size_t)(end - p) : strlen(p);
        if (len == n && strncmp(p, word, n) == 0)
            return true;
        p = end ? end + 1 : p + len;
    }
    return false;
}

static double now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

static BackendWindow *window_for_surface(struct wl_surface *surface)
{
    for (BackendWindow *w = g.windows; w; w = w->next)
    {
        if (w->surface == surface)
            return w;
    }
    return NULL;
}

static void push(BackendWindow *b, const Event *e)
{
    if (b->queue_n == b->queue_cap)
    {
        int cap = b->queue_cap ? b->queue_cap * 2 : 16;
        Event *q = realloc(b->queue, (size_t)cap * sizeof *q);
        if (!q)
            return;
        b->queue = q;
        b->queue_cap = cap;
    }
    b->queue[b->queue_n++] = *e;
}

/* ========================================================================== */
/*  registry                                                                  */
/* ========================================================================== */

static void registry_global(void *data, struct wl_registry *reg, uint32_t name, const char *iface, uint32_t version)
{
    (void)data;
    if (strcmp(iface, wl_compositor_interface.name) == 0)
        g.compositor = wl_registry_bind(reg, name, &wl_compositor_interface, version < 4 ? version : 4);
    else if (strcmp(iface, xdg_wm_base_interface.name) == 0)
        g.wm_base = wl_registry_bind(reg, name, &xdg_wm_base_interface, version < 5 ? version : 5);
    else if (strcmp(iface, wl_shm_interface.name) == 0)
        g.shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
    else if (strcmp(iface, wl_subcompositor_interface.name) == 0)
        g.subcompositor = wl_registry_bind(reg, name, &wl_subcompositor_interface, 1);
#ifdef ZEN_WL_XDG_DECORATION
    else if (strcmp(iface, zxdg_decoration_manager_v1_interface.name) == 0)
        g.deco_manager = wl_registry_bind(reg, name, &zxdg_decoration_manager_v1_interface, 1);
#endif
#ifdef ZEN_WL_POINTER_LOCK
    else if (strcmp(iface, zwp_pointer_constraints_v1_interface.name) == 0)
        g.constraints = wl_registry_bind(reg, name, &zwp_pointer_constraints_v1_interface, 1);
    else if (strcmp(iface, zwp_relative_pointer_manager_v1_interface.name) == 0)
        g.relative_manager = wl_registry_bind(reg, name, &zwp_relative_pointer_manager_v1_interface, 1);
#endif
    else if (strcmp(iface, wl_seat_interface.name) == 0 && !g.seat)
    {
        g.seat = wl_registry_bind(reg, name, &wl_seat_interface, version < 8 ? version : 8);
        wl_seat_add_listener(g.seat, &seat_listener, NULL);
        sel_try_devices();
    }
    else if (strcmp(iface, wl_data_device_manager_interface.name) == 0 && !g.data_manager)
    {
        g.data_manager = wl_registry_bind(reg, name, &wl_data_device_manager_interface, version < 3 ? version : 3);
        sel_try_devices();
    }
#ifdef ZEN_WL_PRIMARY
    else if (strcmp(iface, zwp_primary_selection_device_manager_v1_interface.name) == 0)
    {
        g.primary_manager = wl_registry_bind(reg, name, &zwp_primary_selection_device_manager_v1_interface, 1);
        sel_try_devices();
    }
#endif
}

static void registry_global_remove(void *data, struct wl_registry *reg, uint32_t name)
{
    (void)data;
    (void)reg;
    (void)name;
}

static const struct wl_registry_listener registry_listener = {
    .global = registry_global,
    .global_remove = registry_global_remove,
};

/* A compositor that gets no pong in time calls the client unresponsive. */
static void wm_base_ping(void *data, struct xdg_wm_base *wm, uint32_t serial)
{
    (void)data;
    xdg_wm_base_pong(wm, serial);
}

static const struct xdg_wm_base_listener wm_base_listener = {
    .ping = wm_base_ping,
};

/* ========================================================================== */
/*  init / shutdown                                                           */
/* ========================================================================== */

static EGLDisplay open_egl_display(void)
{
    PFNEGLGETPLATFORMDISPLAYEXTPROC get_platform_display = NULL;
    const char *ext = eglQueryString(EGL_NO_DISPLAY, EGL_EXTENSIONS);
    if (ext && has_word(ext, "EGL_EXT_platform_base"))
        *(void **)&get_platform_display = (void *)eglGetProcAddress("eglGetPlatformDisplayEXT");
    if (get_platform_display)
        return get_platform_display(EGL_PLATFORM_WAYLAND_EXT, g.display, NULL);
    return eglGetDisplay((EGLNativeDisplayType)g.display);
}

bool backend_init(void)
{
    g.display = wl_display_connect(NULL);
    if (!g.display)
        return error_set("cannot connect to the Wayland display");

    g.repeat_rate = 25;
    g.repeat_delay = 600;
    g.xkb = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    if (g.xkb)
    {
        const char *locale = getenv("LC_ALL");
        if (!locale || !*locale)
            locale = getenv("LC_CTYPE");
        if (!locale || !*locale)
            locale = getenv("LANG");
        struct xkb_compose_table *table =
            xkb_compose_table_new_from_locale(g.xkb, locale && *locale ? locale : "C", XKB_COMPOSE_COMPILE_NO_FLAGS);
        if (table)
        {
            g.compose = xkb_compose_state_new(table, XKB_COMPOSE_STATE_NO_FLAGS);
            xkb_compose_table_unref(table);
        }
    }
    else
    {
        log_warn("Wayland: xkbcommon did not start, there will be no keyboard");
    }

    g.registry = wl_display_get_registry(g.display);
    wl_registry_add_listener(g.registry, &registry_listener, NULL);
    wl_display_roundtrip(g.display);
    if (!g.compositor || !g.wm_base)
    {
        error_set("the compositor has no %s", g.compositor ? "xdg_wm_base" : "wl_compositor");
        backend_shutdown();
        return false;
    }
    xdg_wm_base_add_listener(g.wm_base, &wm_base_listener, NULL);
    if (g.seat)
    {
        wl_display_roundtrip(g.display); /* the seat's capabilities, and so the keyboard and pointer */
        wl_display_roundtrip(g.display); /* the keymap and repeat_info of the keyboard */
    }

    g.egl = open_egl_display();
    EGLint major = 0, minor = 0;
    if (g.egl == EGL_NO_DISPLAY || !eglInitialize(g.egl, &major, &minor))
    {
        error_set("cannot initialize EGL on the Wayland display");
        backend_shutdown();
        return false;
    }
    g.egl_create_context = major > 1 || minor >= 5 ||
                           has_word(eglQueryString(g.egl, EGL_EXTENSIONS), "EGL_KHR_create_context");
    const char *egl_ext = eglQueryString(g.egl, EGL_EXTENSIONS);
    g.egl_buffer_age = has_word(egl_ext, "EGL_EXT_buffer_age");
    g.egl_swap_damage = NULL;
    if (has_word(egl_ext, "EGL_KHR_swap_buffers_with_damage"))
        g.egl_swap_damage = (PFNEGLSWAPBUFFERSWITHDAMAGEEXTPROC)eglGetProcAddress("eglSwapBuffersWithDamageKHR");
    else if (has_word(egl_ext, "EGL_EXT_swap_buffers_with_damage"))
        g.egl_swap_damage = (PFNEGLSWAPBUFFERSWITHDAMAGEEXTPROC)eglGetProcAddress("eglSwapBuffersWithDamageEXT");
    return true;
}

static void dnd_forget(void);

void backend_shutdown(void)
{
    dnd_forget();
    sel_teardown();
    if (g.egl)
        eglTerminate(g.egl);
    if (g.theme)
        wl_cursor_theme_destroy(g.theme);
    if (g.cursor_surface)
        wl_surface_destroy(g.cursor_surface);
#ifdef ZEN_WL_POINTER_LOCK
    if (g.relative_manager)
        zwp_relative_pointer_manager_v1_destroy(g.relative_manager);
    if (g.constraints)
        zwp_pointer_constraints_v1_destroy(g.constraints);
#endif
    if (g.shm)
        wl_shm_destroy(g.shm);
    if (g.keyboard)
        wl_keyboard_release(g.keyboard);
    if (g.pointer)
        wl_pointer_release(g.pointer);
    for (int i = 0; i < g.drop_n; i++)
        free(g.drop_paths[i]);
    free(g.drop_paths);
    if (g.seat)
        wl_seat_destroy(g.seat);
    xkb_compose_state_unref(g.compose);
    xkb_state_unref(g.xkb_state);
    xkb_keymap_unref(g.keymap);
    xkb_context_unref(g.xkb);
    if (g.wm_base)
        xdg_wm_base_destroy(g.wm_base);
    if (g.subcompositor)
        wl_subcompositor_destroy(g.subcompositor);
#ifdef ZEN_WL_XDG_DECORATION
    if (g.deco_manager)
        zxdg_decoration_manager_v1_destroy(g.deco_manager);
#endif
    if (g.compositor)
        wl_compositor_destroy(g.compositor);
    if (g.registry)
        wl_registry_destroy(g.registry);
    if (g.display)
    {
        wl_display_flush(g.display);
        wl_display_disconnect(g.display);
    }
    memset(&g, 0, sizeof g);
}

/* ========================================================================== */
/*  xdg-shell listeners                                                       */
/* ========================================================================== */

static void set_opaque_region(BackendWindow *b)
{
    /* The framebuffer has an alpha channel; without this the compositor blends the
       window with what is behind it wherever the application left alpha at zero. */
    struct wl_region *r = wl_compositor_create_region(g.compositor);
    wl_region_add(r, 0, 0, b->width, b->height);
    wl_surface_set_opaque_region(b->surface, r);
    wl_region_destroy(r);
}

/* A window is at most WL_SIZE_MAX pixels wide or high: a wl_shm pool is sized in an int (a buffer of w * h * 4 bytes, and
   the stride, have to fit it) and a size past that is a protocol error, which the compositor answers by closing the
   connection (error 71, and every window of the program with it). 16384 x 16384 is a gigabyte of pixels. */
#define WL_SIZE_MAX 16384

static char *title_copy(const char *title);

static int clamp_dim(int v)
{
    return v < 1 ? 1 : v > WL_SIZE_MAX ? WL_SIZE_MAX : v;
}

static void apply_size(BackendWindow *b, int w, int h)
{
    w = clamp_dim(w); /* what the application asks and what the compositor configures alike */
    h = clamp_dim(h);
    if (w == b->width && h == b->height)
        return;
    b->width = w;
    b->height = h;
    if (b->egl_window)
        wl_egl_window_resize(b->egl_window, w, h, 0, 0);
    set_opaque_region(b);

    Event r = {.type = EVENT_WINDOW_RESIZE};
    r.data.resize.w = w;
    r.data.resize.h = h;
    push(b, &r);
    Event fbr = {.type = EVENT_WINDOW_FB_RESIZE};
    fbr.data.resize.w = w; /* no buffer scale yet: fb == size */
    fbr.data.resize.h = h;
    push(b, &fbr);
}

/* The state arrives in toplevel.configure and takes effect with the xdg_surface
   configure that follows it, once acknowledged. */
static void toplevel_configure(void *data, struct xdg_toplevel *t, int32_t w, int32_t h, struct wl_array *states)
{
    BackendWindow *b = data;
    (void)t;
    b->pending_w = w;
    b->pending_h = h;

    b->pending_focused = b->pending_maximized = b->pending_fullscreen = false;
    uint32_t *s;
    wl_array_for_each(s, states)
    {
        switch (*s)
        {
        case XDG_TOPLEVEL_STATE_ACTIVATED:
            b->pending_focused = true;
            break;
        case XDG_TOPLEVEL_STATE_MAXIMIZED:
            b->pending_maximized = true;
            break;
        case XDG_TOPLEVEL_STATE_FULLSCREEN:
            b->pending_fullscreen = true;
            break;
        }
    }
}

static void toplevel_close(void *data, struct xdg_toplevel *t)
{
    (void)t;
    Event e = {.type = EVENT_WINDOW_CLOSE};
    push(data, &e);
}

static void toplevel_configure_bounds(void *data, struct xdg_toplevel *t, int32_t w, int32_t h)
{
    (void)data;
    (void)t;
    (void)w;
    (void)h;
}

static void toplevel_wm_capabilities(void *data, struct xdg_toplevel *t, struct wl_array *caps)
{
    (void)data;
    (void)t;
    (void)caps;
}

static const struct xdg_toplevel_listener toplevel_listener = {
    .configure = toplevel_configure,
    .close = toplevel_close,
    .configure_bounds = toplevel_configure_bounds,
    .wm_capabilities = toplevel_wm_capabilities,
};

static void surface_configure(void *data, struct xdg_surface *s, uint32_t serial)
{
    BackendWindow *b = data;
    xdg_surface_ack_configure(s, serial);

    bool was_tiled = b->maximized || b->fullscreen;
    bool now_tiled = b->pending_maximized || b->pending_fullscreen;
    if (!was_tiled && now_tiled)
    {
        b->restore_w = b->width;
        b->restore_h = b->height;
    }

    /* A zero size says the client picks. Leaving maximized or fullscreen that is
       the size it had before; otherwise the one it has. */
    int w = b->pending_w, h = b->pending_h;
    if (w <= 0 || h <= 0)
    {
        if (was_tiled && !now_tiled && b->restore_w > 0)
        {
            w = b->restore_w;
            h = b->restore_h;
        }
        else
        {
            w = b->width;
            h = b->height;
        }
    }
    else
    {
        /* the size the compositor gives is the window's, frame included */
        int l, t, r, bt;
        decor_extents(b, b->pending_maximized, b->pending_fullscreen, &l, &t, &r, &bt);
        w -= l + r;
        h -= t + bt;
        if (w < 1)
            w = 1;
        if (h < 1)
            h = 1;
    }
    apply_size(b, w, h);
    b->decor_dirty = true;

    if (b->pending_maximized != b->maximized)
    {
        b->maximized = b->pending_maximized;
        Event e = {.type = b->maximized ? EVENT_WINDOW_MAXIMIZE : EVENT_WINDOW_RESTORE};
        push(b, &e);
    }
    if (b->pending_fullscreen != b->fullscreen)
    {
        /* Someone else took the window in or out of fullscreen. */
        if (!b->pending_fullscreen)
            b->mode = WINDOW_WINDOWED;
        else if (b->mode == WINDOW_WINDOWED)
            b->mode = WINDOW_FULLSCREEN;
    }
    b->fullscreen = b->pending_fullscreen;
    if (b->pending_focused != b->focused)
    {
        b->focused = b->pending_focused;
        Event e = {.type = EVENT_WINDOW_FOCUS};
        e.data.focus.gained = b->focused;
        push(b, &e);
    }
    b->configured = true;
}

static const struct xdg_surface_listener surface_listener = {
    .configure = surface_configure,
};

/* ========================================================================== */
/*  seat: keyboard and pointer                                                */
/* ========================================================================== */

static int translate_keysym(xkb_keysym_t ks)
{
    if (ks >= XKB_KEY_a && ks <= XKB_KEY_z)
        return KEY_A + (int)(ks - XKB_KEY_a);
    if (ks >= XKB_KEY_A && ks <= XKB_KEY_Z)
        return KEY_A + (int)(ks - XKB_KEY_A);
    if (ks >= XKB_KEY_0 && ks <= XKB_KEY_9)
        return KEY_ZERO + (int)(ks - XKB_KEY_0);
    if (ks >= XKB_KEY_F1 && ks <= XKB_KEY_F12)
        return KEY_F1 + (int)(ks - XKB_KEY_F1);
    if (ks >= XKB_KEY_KP_0 && ks <= XKB_KEY_KP_9)
        return KEY_KP_0 + (int)(ks - XKB_KEY_KP_0);

    switch (ks)
    {
    case XKB_KEY_space:
        return KEY_SPACE;
    case XKB_KEY_apostrophe:
        return KEY_APOSTROPHE;
    case XKB_KEY_comma:
        return KEY_COMMA;
    case XKB_KEY_minus:
        return KEY_MINUS;
    case XKB_KEY_period:
        return KEY_PERIOD;
    case XKB_KEY_slash:
        return KEY_SLASH;
    case XKB_KEY_semicolon:
        return KEY_SEMICOLON;
    case XKB_KEY_equal:
    case XKB_KEY_plus: /* its key on the layouts that have it unshifted (pt, de, es): that of = and + */
        return KEY_EQUAL;
    case XKB_KEY_bracketleft:
        return KEY_LEFT_BRACKET;
    case XKB_KEY_backslash:
        return KEY_BACKSLASH;
    case XKB_KEY_bracketright:
        return KEY_RIGHT_BRACKET;
    case XKB_KEY_grave:
        return KEY_GRAVE;
    case XKB_KEY_Escape:
        return KEY_ESCAPE;
    case XKB_KEY_Return:
        return KEY_ENTER;
    case XKB_KEY_Tab:
        return KEY_TAB;
    case XKB_KEY_BackSpace:
        return KEY_BACKSPACE;
    case XKB_KEY_Insert:
        return KEY_INSERT;
    case XKB_KEY_Delete:
        return KEY_DELETE;
    case XKB_KEY_Right:
        return KEY_RIGHT;
    case XKB_KEY_Left:
        return KEY_LEFT;
    case XKB_KEY_Down:
        return KEY_DOWN;
    case XKB_KEY_Up:
        return KEY_UP;
    case XKB_KEY_Page_Up:
        return KEY_PAGE_UP;
    case XKB_KEY_Page_Down:
        return KEY_PAGE_DOWN;
    case XKB_KEY_Home:
        return KEY_HOME;
    case XKB_KEY_End:
        return KEY_END;
    case XKB_KEY_Caps_Lock:
        return KEY_CAPS_LOCK;
    case XKB_KEY_Num_Lock:
        return KEY_NUM_LOCK;
    case XKB_KEY_Print:
        return KEY_PRINT_SCREEN;
    case XKB_KEY_Pause:
        return KEY_PAUSE;
    case XKB_KEY_Scroll_Lock:
        return KEY_SCROLL_LOCK;
    case XKB_KEY_Menu:
        return KEY_MENU;
    case XKB_KEY_KP_Insert:
        return KEY_KP_0;
    case XKB_KEY_KP_End:
        return KEY_KP_1;
    case XKB_KEY_KP_Down:
        return KEY_KP_2;
    case XKB_KEY_KP_Page_Down:
        return KEY_KP_3;
    case XKB_KEY_KP_Left:
        return KEY_KP_4;
    case XKB_KEY_KP_Begin:
        return KEY_KP_5;
    case XKB_KEY_KP_Right:
        return KEY_KP_6;
    case XKB_KEY_KP_Home:
        return KEY_KP_7;
    case XKB_KEY_KP_Up:
        return KEY_KP_8;
    case XKB_KEY_KP_Page_Up:
        return KEY_KP_9;
    case XKB_KEY_KP_Delete:
    case XKB_KEY_KP_Decimal:
    case XKB_KEY_KP_Separator:
        return KEY_KP_DECIMAL;
    case XKB_KEY_KP_Divide:
        return KEY_KP_DIVIDE;
    case XKB_KEY_KP_Multiply:
        return KEY_KP_MULTIPLY;
    case XKB_KEY_KP_Subtract:
        return KEY_KP_SUBTRACT;
    case XKB_KEY_KP_Add:
        return KEY_KP_ADD;
    case XKB_KEY_KP_Enter:
        return KEY_KP_ENTER;
    case XKB_KEY_KP_Equal:
        return KEY_KP_EQUAL;
    case XKB_KEY_Shift_L:
        return KEY_LEFT_SHIFT;
    case XKB_KEY_Control_L:
        return KEY_LEFT_CONTROL;
    case XKB_KEY_Alt_L:
        return KEY_LEFT_ALT;
    case XKB_KEY_Super_L:
        return KEY_LEFT_SUPER;
    case XKB_KEY_Shift_R:
        return KEY_RIGHT_SHIFT;
    case XKB_KEY_Control_R:
        return KEY_RIGHT_CONTROL;
    case XKB_KEY_Alt_R:
        return KEY_RIGHT_ALT;
    case XKB_KEY_Super_R:
        return KEY_RIGHT_SUPER;
    default:
        return KEY_NULL;
    }
}

static int current_mods(void)
{
    static const struct
    {
        xkb_mod_index_t *index;
        int mod;
    } map[] = {{&g.mod_shift, KEYMOD_SHIFT}, {&g.mod_ctrl, KEYMOD_CTRL},
               {&g.mod_alt, KEYMOD_ALT},     {&g.mod_super, KEYMOD_SUPER}};
    int mods = 0;
    if (!g.xkb_state)
        return 0;
    for (size_t i = 0; i < sizeof map / sizeof *map; i++)
    {
        if (xkb_state_mod_index_is_active(g.xkb_state, *map[i].index, XKB_STATE_MODS_EFFECTIVE) > 0)
            mods |= map[i].mod;
    }
    return mods;
}

static void push_text(BackendWindow *b, const char *utf8)
{
    for (const unsigned char *p = (const unsigned char *)utf8; *p;)
    {
        uint32_t cp;
        int len;
        if (*p < 0x80)
        {
            cp = *p;
            len = 1;
        }
        else if ((*p >> 5) == 0x6)
        {
            cp = *p & 0x1F;
            len = 2;
        }
        else if ((*p >> 4) == 0xE)
        {
            cp = *p & 0x0F;
            len = 3;
        }
        else if ((*p >> 3) == 0x1E)
        {
            cp = *p & 0x07;
            len = 4;
        }
        else
        {
            p++;
            continue;
        }
        for (int i = 1; i < len && p[i]; i++)
            cp = (cp << 6) | (p[i] & 0x3F);
        if (cp >= 0x20 && cp != 0x7F)
        {
            Event e = {.type = EVENT_CHAR};
            e.data.codepoint = cp;
            push(b, &e);
        }
        p += len;
    }
}

/* Dead keys and Compose sequences go through the compose state; a key in the
   middle of one gives no text yet. */
static void key_text(BackendWindow *b, xkb_keycode_t kc)
{
    char buf[32];
    if (g.compose)
    {
        xkb_keysym_t sym = xkb_state_key_get_one_sym(g.xkb_state, kc);
        if (sym != XKB_KEY_NoSymbol && xkb_compose_state_feed(g.compose, sym) == XKB_COMPOSE_FEED_ACCEPTED)
        {
            switch (xkb_compose_state_get_status(g.compose))
            {
            case XKB_COMPOSE_COMPOSING:
            case XKB_COMPOSE_CANCELLED:
                return;
            case XKB_COMPOSE_COMPOSED:
                if (xkb_compose_state_get_utf8(g.compose, buf, sizeof buf) > 0)
                    push_text(b, buf);
                xkb_compose_state_reset(g.compose);
                return;
            default:
                break;
            }
        }
    }
    if (xkb_state_key_get_utf8(g.xkb_state, kc, buf, sizeof buf) > 0)
        push_text(b, buf);
}

static void key_event(BackendWindow *b, xkb_keycode_t kc, bool down, bool repeat)
{
    /* The key is the first layout's first level, as XLookupKeysym(0) gives on X11:
       it does not move with Shift or with a switch of layout. */
    const xkb_keysym_t *syms = NULL;
    int n = xkb_keymap_key_get_syms_by_level(g.keymap, kc, 0, 0, &syms);

    Event e = {.type = EVENT_KEY};
    e.data.key.key = n > 0 ? translate_keysym(syms[0]) : KEY_NULL;
    e.data.key.scancode = (int)kc;
    e.data.key.down = down;
    e.data.key.repeat = repeat;
    e.data.key.mods = current_mods();
    push(b, &e);

    if (down)
    {
        /* A key pressed with Ctrl or Super held is a shortcut and types nothing (the rule in platform.h): xkbcommon turns
           Ctrl+letter into a control character, dropped by push_text, but gives Ctrl+1, Ctrl+minus, Ctrl+comma as the plain
           character and Ctrl+space as a space. A Compose sequence waiting is cancelled, not finished by the shortcut.
           AltGr is a level of the key, not Ctrl, so what a layout puts on it is text. */
        if (e.data.key.mods & (KEYMOD_CTRL | KEYMOD_SUPER))
        {
            if (g.compose)
                xkb_compose_state_reset(g.compose);
        }
        else
            key_text(b, kc);
    }
}

/* A held key repeats while its window has the focus, and the pump is what drives
   it, so a late frame gets the repeats it missed (a few at most). */
static void repeat_keys(BackendWindow *b)
{
    if (!g.repeat_key || g.keyboard_focus != b || g.repeat_rate <= 0)
        return;
    double interval = 1000.0 / g.repeat_rate;
    double now = now_ms();
    for (int i = 0; i < 8 && now >= g.repeat_next; i++)
    {
        key_event(b, g.repeat_key, true, true);
        g.repeat_next += interval;
    }
    if (now >= g.repeat_next)
        g.repeat_next = now + interval;
}

static void keyboard_keymap(void *data, struct wl_keyboard *kb, uint32_t format, int32_t fd, uint32_t size)
{
    (void)data;
    (void)kb;
    if (format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 || !g.xkb)
    {
        close(fd);
        return;
    }
    char *text = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (text == MAP_FAILED)
        return;
    /* The size is what the compositor says; the protocol does not say the text ends with a NUL (most send one, counted in the
       size). xkb_keymap_new_from_string reads until it finds one, which past the end of an exact-size mapping is another
       mapping or a fault, so the text is given to xkb with its length, less the NUL when there is one. */
    size_t length = size;
    if (length > 0 && text[length - 1] == '\0')
        length--;
    struct xkb_keymap *keymap =
        xkb_keymap_new_from_buffer(g.xkb, text, length, XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
    munmap(text, size);
    if (!keymap)
        return;
    struct xkb_state *state = xkb_state_new(keymap);
    if (!state)
    {
        xkb_keymap_unref(keymap);
        return;
    }
    xkb_state_unref(g.xkb_state);
    xkb_keymap_unref(g.keymap);
    g.keymap = keymap;
    g.xkb_state = state;
    g.mod_shift = xkb_keymap_mod_get_index(keymap, XKB_MOD_NAME_SHIFT);
    g.mod_ctrl = xkb_keymap_mod_get_index(keymap, XKB_MOD_NAME_CTRL);
    g.mod_alt = xkb_keymap_mod_get_index(keymap, XKB_MOD_NAME_ALT);
    g.mod_super = xkb_keymap_mod_get_index(keymap, XKB_MOD_NAME_LOGO);
    g.mod_caps = xkb_keymap_mod_get_index(keymap, XKB_MOD_NAME_CAPS);
    g.mod_num = xkb_keymap_mod_get_index(keymap, XKB_MOD_NAME_NUM);
    g.repeat_key = 0;
}

static void keyboard_enter(void *data, struct wl_keyboard *kb, uint32_t serial, struct wl_surface *surface,
                           struct wl_array *keys)
{
    (void)data;
    (void)kb;
    (void)keys;
    g.serial = serial;
    g.keyboard_focus = window_for_surface(surface);
}

static void keyboard_leave(void *data, struct wl_keyboard *kb, uint32_t serial, struct wl_surface *surface)
{
    (void)data;
    (void)kb;
    (void)surface;
    g.serial = serial;
    g.keyboard_focus = NULL;
    g.repeat_key = 0;
    if (g.compose)
        xkb_compose_state_reset(g.compose);
}

static void keyboard_key(void *data, struct wl_keyboard *kb, uint32_t serial, uint32_t time, uint32_t key,
                         uint32_t state)
{
    (void)data;
    (void)kb;
    (void)time;
    g.serial = serial;
    BackendWindow *b = g.keyboard_focus;
    if (!b || !g.xkb_state)
        return;

    xkb_keycode_t kc = key + 8; /* the evdev code plus 8, the number X11 reports as well */
    bool down = state == WL_KEYBOARD_KEY_STATE_PRESSED;
    key_event(b, kc, down, false);
    if (down)
    {
        if (g.repeat_rate > 0 && xkb_keymap_key_repeats(g.keymap, kc))
        {
            g.repeat_key = kc;
            g.repeat_next = now_ms() + g.repeat_delay;
        }
    }
    else if (g.repeat_key == kc)
    {
        g.repeat_key = 0;
    }
}

static void keyboard_modifiers(void *data, struct wl_keyboard *kb, uint32_t serial, uint32_t depressed,
                               uint32_t latched, uint32_t locked, uint32_t group)
{
    (void)data;
    (void)kb;
    (void)serial;
    if (g.xkb_state)
        xkb_state_update_mask(g.xkb_state, depressed, latched, locked, 0, 0, group);
}

static void keyboard_repeat_info(void *data, struct wl_keyboard *kb, int32_t rate, int32_t delay)
{
    (void)data;
    (void)kb;
    g.repeat_rate = rate;
    g.repeat_delay = delay;
}

static const struct wl_keyboard_listener keyboard_listener = {
    .keymap = keyboard_keymap,
    .enter = keyboard_enter,
    .leave = keyboard_leave,
    .key = keyboard_key,
    .modifiers = keyboard_modifiers,
    .repeat_info = keyboard_repeat_info,
};

static void pointer_enter(void *data, struct wl_pointer *p, uint32_t serial, struct wl_surface *surface,
                          wl_fixed_t sx, wl_fixed_t sy)
{
    (void)data;
    (void)p;
    g.serial = serial;
    g.enter_serial = serial;
    DecorPart *d = decor_for_surface(surface);
    if (d)
    {
        g.pointer_focus = NULL;
        decor_enter(d, wl_fixed_to_int(sx), wl_fixed_to_int(sy));
        return;
    }
    BackendWindow *b = window_for_surface(surface);
    g.pointer_focus = b;
    if (!b)
        return;
    g.pointer_x = wl_fixed_to_int(sx);
    g.pointer_y = wl_fixed_to_int(sy);
    b->hovered = true;
    apply_cursor(b);

    Event in = {.type = EVENT_WINDOW_ENTER};
    in.data.enter.entered = true;
    push(b, &in);
    Event mv = {.type = EVENT_MOUSE_MOVE};
    mv.data.mouse.x = g.pointer_x;
    mv.data.mouse.y = g.pointer_y;
    push(b, &mv);
}

static void pointer_leave(void *data, struct wl_pointer *p, uint32_t serial, struct wl_surface *surface)
{
    (void)data;
    (void)p;
    (void)surface;
    g.serial = serial;
    if (g.pointer_decor)
    {
        decor_leave(g.pointer_decor);
        return;
    }
    BackendWindow *b = g.pointer_focus;
    g.pointer_focus = NULL;
    if (!b)
        return;
    b->hovered = false;
    Event e = {.type = EVENT_WINDOW_ENTER};
    e.data.enter.entered = false;
    push(b, &e);
}

static void pointer_motion(void *data, struct wl_pointer *p, uint32_t time, wl_fixed_t sx, wl_fixed_t sy)
{
    (void)data;
    (void)p;
    (void)time;
    if (g.pointer_decor)
    {
        decor_motion(g.pointer_decor, wl_fixed_to_int(sx), wl_fixed_to_int(sy));
        return;
    }
    BackendWindow *b = g.pointer_focus;
    if (!b || b->locked)
        return;
    g.pointer_x = wl_fixed_to_int(sx);
    g.pointer_y = wl_fixed_to_int(sy);
    Event e = {.type = EVENT_MOUSE_MOVE};
    e.data.mouse.x = g.pointer_x;
    e.data.mouse.y = g.pointer_y;
    push(b, &e);

    /* The pointer over a resize edge of the application's own shows its cursor. */
    if (b->hit_cb && b->mouse_mode == MOUSE_MODE_NORMAL)
    {
        int want = hit_cursor_for(b->hit_cb(b->hit_w, g.pointer_x, g.pointer_y, b->hit_user));
        if (want != b->hit_cursor)
        {
            b->hit_cursor = want;
            apply_cursor(b);
        }
    }
}

static void pointer_button(void *data, struct wl_pointer *p, uint32_t serial, uint32_t time, uint32_t button,
                           uint32_t state)
{
    (void)data;
    (void)p;
    (void)time;
    g.serial = serial;
    if (g.pointer_decor)
    {
        decor_button(g.pointer_decor, serial, button, state == WL_POINTER_BUTTON_STATE_PRESSED);
        return;
    }
    BackendWindow *b = g.pointer_focus;
    if (!b)
        return;

    /* A press on a title bar or edge of the application's own is the window
       manager's, and the release that goes with it is nobody's. */
    if (b->hit_cb && button == BTN_LEFT)
    {
        if (state == WL_POINTER_BUTTON_STATE_PRESSED)
        {
            HitTestResult r = b->hit_cb(b->hit_w, g.pointer_x, g.pointer_y, b->hit_user);
            if (r != HIT_NORMAL)
            {
                b->hit_press = true;
                start_move_resize(b, r, serial);
                return;
            }
        }
        else if (b->hit_press)
        {
            b->hit_press = false;
            return;
        }
    }

    int mb;
    switch (button)
    {
    case BTN_LEFT:
        mb = MOUSE_LEFT;
        break;
    case BTN_RIGHT:
        mb = MOUSE_RIGHT;
        break;
    case BTN_MIDDLE:
        mb = MOUSE_MIDDLE;
        break;
    case BTN_SIDE:
        mb = MOUSE_X1;
        break;
    case BTN_EXTRA:
        mb = MOUSE_X2;
        break;
    default:
        return;
    }
    Event e = {.type = EVENT_MOUSE_BUTTON};
    e.data.mouse.button = mb;
    e.data.mouse.down = state == WL_POINTER_BUTTON_STATE_PRESSED;
    e.data.mouse.x = g.pointer_x;
    e.data.mouse.y = g.pointer_y;
    push(b, &e);
}

/* One wheel notch is 1.0, as on X11. A notch arrives as value120 when the
   compositor has it, else as a continuous axis value of about 10 per notch, which
   is also what a touchpad gives. The pointer frame closes a group of them, and
   wheel up is a negative vertical value on the wire. */
static void flush_scroll(void)
{
    BackendWindow *b = g.pointer_focus;
    float x, y;
    if (g.v120_x || g.v120_y)
    {
        x = (float)g.v120_x / 120.0f;
        y = (float)g.v120_y / 120.0f;
    }
    else
    {
        x = (float)(g.axis_x / 10.0);
        y = (float)(g.axis_y / 10.0);
    }
    g.axis_x = g.axis_y = 0.0;
    g.v120_x = g.v120_y = 0;
    if (!b || (x == 0.0f && y == 0.0f))
        return;
    Event e = {.type = EVENT_MOUSE_WHEEL};
    e.data.wheel.x = x;
    e.data.wheel.y = -y;
    push(b, &e);
}

static void pointer_axis(void *data, struct wl_pointer *p, uint32_t time, uint32_t axis, wl_fixed_t value)
{
    (void)data;
    (void)time;
    if (axis == WL_POINTER_AXIS_VERTICAL_SCROLL)
        g.axis_y += wl_fixed_to_double(value);
    else
        g.axis_x += wl_fixed_to_double(value);
    if (wl_pointer_get_version(p) < WL_POINTER_FRAME_SINCE_VERSION)
        flush_scroll();
}

static void pointer_frame(void *data, struct wl_pointer *p)
{
    (void)data;
    (void)p;
    flush_scroll();
}

static void pointer_axis_source(void *data, struct wl_pointer *p, uint32_t source)
{
    (void)data;
    (void)p;
    (void)source;
}

static void pointer_axis_stop(void *data, struct wl_pointer *p, uint32_t time, uint32_t axis)
{
    (void)data;
    (void)p;
    (void)time;
    (void)axis;
}

static void pointer_axis_discrete(void *data, struct wl_pointer *p, uint32_t axis, int32_t discrete)
{
    (void)data;
    /* Version 8 sends value120 as well, and that is the one counted. */
    if (wl_pointer_get_version(p) >= 8)
        return;
    if (axis == WL_POINTER_AXIS_VERTICAL_SCROLL)
        g.v120_y += discrete * 120;
    else
        g.v120_x += discrete * 120;
}

static void pointer_axis_value120(void *data, struct wl_pointer *p, uint32_t axis, int32_t value120)
{
    (void)data;
    (void)p;
    if (axis == WL_POINTER_AXIS_VERTICAL_SCROLL)
        g.v120_y += value120;
    else
        g.v120_x += value120;
}

#ifdef WL_POINTER_AXIS_RELATIVE_DIRECTION_SINCE_VERSION
static void pointer_axis_relative_direction(void *data, struct wl_pointer *p, uint32_t axis, uint32_t direction)
{
    (void)data;
    (void)p;
    (void)axis;
    (void)direction;
}
#endif

static const struct wl_pointer_listener pointer_listener = {
    .enter = pointer_enter,
    .leave = pointer_leave,
    .motion = pointer_motion,
    .button = pointer_button,
    .axis = pointer_axis,
    .frame = pointer_frame,
    .axis_source = pointer_axis_source,
    .axis_stop = pointer_axis_stop,
    .axis_discrete = pointer_axis_discrete,
    .axis_value120 = pointer_axis_value120,
#ifdef WL_POINTER_AXIS_RELATIVE_DIRECTION_SINCE_VERSION
    .axis_relative_direction = pointer_axis_relative_direction,
#endif
};

/* ========================================================================== */
/*  files dragged into a window (wl_data_device)                              */
/* ========================================================================== */
/* The compositor introduces an offer (data_offer, then its MIME types one by one: sel_new_offer keeps them) and then
   says what it is: the selection (see "the selections"), or a drag that entered one of our surfaces, which takes the
   offer from the selection's pending one. A drag that has text/uri-list is accepted as a copy; while it is over a window the pointer's place
   is handed on as pointer moves (the compositor sends no wl_pointer.motion during a drag), so mouse_position() at the
   EVENT_WINDOW_DROP is where the files were let go. At the drop the list is read from a pipe the source writes into. */

#define DND_MAX_PATHS 4096
#define DND_READ_MS 2000 /* how long the source has to send its list */

static void offer_free(WlOffer *o);

static bool offer_lists(const WlOffer *o, const char *mime)
{
    for (int i = 0; i < o->n; i++)
        if (strcmp(o->mimes[i], mime) == 0)
            return true;
    return false;
}

static void dnd_forget(void)
{
    offer_free(g.dnd_offer);
    g.dnd_offer = NULL;
    g.dnd_uri = false;
    g.dnd_window = NULL;
}

static void dnd_pointer(BackendWindow *b, wl_fixed_t sx, wl_fixed_t sy)
{
    if (!b || b->locked)
        return;
    g.pointer_x = wl_fixed_to_int(sx);
    g.pointer_y = wl_fixed_to_int(sy);
    Event e = {.type = EVENT_MOUSE_MOVE};
    e.data.mouse.x = g.pointer_x;
    e.data.mouse.y = g.pointer_y;
    push(b, &e);
}

static void dnd_device_enter(void *data, struct wl_data_device *device, uint32_t serial, struct wl_surface *surface, wl_fixed_t sx,
                         wl_fixed_t sy, struct wl_data_offer *offer)
{
    (void)data;
    (void)device;
    WlOffer *o = offer ? wl_proxy_get_user_data((struct wl_proxy *)offer) : NULL; /* NULL: sel_new_offer let it go */
    if (g.dnd_offer && g.dnd_offer != o)
        dnd_forget();
    if (o && o == g.sel[WSEL_CLIPBOARD].pending)
        g.sel[WSEL_CLIPBOARD].pending = NULL; /* claimed: it is the drag's now */
    g.dnd_offer = o;
    g.dnd_uri = o && offer_lists(o, "text/uri-list");
    g.dnd_window = surface ? window_for_surface(surface) : NULL; /* (a part of the frame is not the window) */
    if (!o)
        return;
    const bool take = g.dnd_uri && g.dnd_window;
    wl_data_offer_accept(offer, serial, take ? "text/uri-list" : NULL);
    if (wl_data_offer_get_version(offer) >= WL_DATA_OFFER_SET_ACTIONS_SINCE_VERSION)
        wl_data_offer_set_actions(offer, take ? WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY : WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE,
                                  take ? WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY : WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE);
    if (take)
        dnd_pointer(g.dnd_window, sx, sy);
}

static void dnd_device_leave(void *data, struct wl_data_device *device)
{
    (void)data;
    (void)device;
    dnd_forget();
}

static void dnd_device_motion(void *data, struct wl_data_device *device, uint32_t time, wl_fixed_t sx, wl_fixed_t sy)
{
    (void)data;
    (void)device;
    (void)time;
    if (g.dnd_uri && g.dnd_window)
        dnd_pointer(g.dnd_window, sx, sy);
}

/* Everything the source writes into the pipe, as a string; NULL when nothing came in time. */
static char *dnd_read(int fd)
{
    size_t cap = 4096, len = 0;
    char *buf = malloc(cap);
    struct timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    while (buf)
    {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        long left = DND_READ_MS - ((now.tv_sec - t0.tv_sec) * 1000 + (now.tv_nsec - t0.tv_nsec) / 1000000);
        if (left <= 0)
            break;
        struct pollfd pfd = {.fd = fd, .events = POLLIN};
        int r = poll(&pfd, 1, (int)left);
        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0)
            break;
        if (len + 1 >= cap)
        {
            if (cap > (size_t)16 * 1024 * 1024)
                break; /* a list of files is never this long */
            char *grown = realloc(buf, cap * 2);
            if (!grown)
                break;
            buf = grown;
            cap *= 2;
        }
        ssize_t got = read(fd, buf + len, cap - len - 1);
        if (got < 0 && (errno == EINTR || errno == EAGAIN))
            continue;
        if (got <= 0)
            break; /* the source closed its end: the list is whole */
        len += (size_t)got;
    }
    if (buf)
        buf[len] = 0;
    if (buf && len == 0)
    {
        free(buf);
        buf = NULL;
    }
    return buf;
}

static void dnd_device_drop(void *data, struct wl_data_device *device)
{
    (void)data;
    (void)device;
    struct wl_data_offer *offer = g.dnd_offer ? g.dnd_offer->proxy : NULL;
    BackendWindow *b = g.dnd_window;
    if (!offer || !g.dnd_uri || !b)
    {
        dnd_forget();
        return;
    }
    char *text = NULL;
    int fds[2];
    if (pipe2(fds, O_CLOEXEC) == 0)
    {
        wl_data_offer_receive(offer, "text/uri-list", fds[1]);
        close(fds[1]);
        wl_display_flush(g.display); /* the request has to reach the compositor before the source can write */
        text = dnd_read(fds[0]);
        close(fds[0]);
    }
    char *paths[DND_MAX_PATHS];
    int n = text ? uri_list_parse(text, paths, DND_MAX_PATHS) : 0;
    free(text);

    for (int i = 0; i < g.drop_n; i++)
        free(g.drop_paths[i]);
    free(g.drop_paths);
    g.drop_paths = NULL;
    g.drop_n = 0;
    if (n)
    {
        g.drop_paths = malloc((size_t)n * sizeof *g.drop_paths);
        if (g.drop_paths)
        {
            memcpy(g.drop_paths, paths, (size_t)n * sizeof *paths);
            g.drop_n = n;
        }
        else
            for (int i = 0; i < n; i++)
                free(paths[i]);
    }
    if (wl_data_offer_get_version(offer) >= WL_DATA_OFFER_FINISH_SINCE_VERSION)
        wl_data_offer_finish(offer);
    if (g.drop_n)
    {
        Event e = {.type = EVENT_WINDOW_DROP};
        e.data.drop.count = g.drop_n;
        e.data.drop.paths = (const char **)g.drop_paths;
        push(b, &e);
    }
    dnd_forget();
}

static void seat_capabilities(void *data, struct wl_seat *seat, uint32_t caps)
{
    (void)data;
    bool has_pointer = caps & WL_SEAT_CAPABILITY_POINTER;
    bool has_keyboard = caps & WL_SEAT_CAPABILITY_KEYBOARD;

    if (has_pointer && !g.pointer)
    {
        g.pointer = wl_seat_get_pointer(seat);
        wl_pointer_add_listener(g.pointer, &pointer_listener, NULL);
    }
    else if (!has_pointer && g.pointer)
    {
        wl_pointer_release(g.pointer);
        g.pointer = NULL;
        g.pointer_focus = NULL;
    }

    if (has_keyboard && !g.keyboard)
    {
        g.keyboard = wl_seat_get_keyboard(seat);
        wl_keyboard_add_listener(g.keyboard, &keyboard_listener, NULL);
    }
    else if (!has_keyboard && g.keyboard)
    {
        wl_keyboard_release(g.keyboard);
        g.keyboard = NULL;
        g.keyboard_focus = NULL;
        g.repeat_key = 0;
    }
}

static void seat_name(void *data, struct wl_seat *seat, const char *name)
{
    (void)data;
    (void)seat;
    (void)name;
}

static const struct wl_seat_listener seat_listener = {
    .capabilities = seat_capabilities,
    .name = seat_name,
};

/* ========================================================================== */
/*  decorations                                                               */
/* ========================================================================== */

/* GNOME draws no frame for a client: a title bar and a border are four wl_shm
   surfaces around the content, subsurfaces of it, and the window geometry says
   the frame is part of the window. Where the compositor draws the frame itself
   (xdg-decoration answers server-side) none of this exists. The border is mostly
   empty: it is there to be grabbed. */
#define TITLE_H 32
#define BORDER 6
#define BUTTON_W 40

enum
{
    TB_NONE = -1,
    TB_MINIMIZE,
    TB_MAXIMIZE,
    TB_CLOSE
};

static const uint32_t bar_color[2] = {0xFF232323, 0xFF2B2B2B}; /* unfocused, focused */
static const uint32_t line_color = 0xFF111111;
static const uint32_t icon_color[2] = {0xFF8A8A8A, 0xFFE6E6E6};
static const uint32_t hover_color = 0xFF3D3D3D;
static const uint32_t close_hover_color = 0xFFC42B1C;

static void buffer_release(void *data, struct wl_buffer *buffer)
{
    DecorPart *p = data;
    if (p && p->buffer == buffer)
        p->buffer = NULL;
    wl_buffer_destroy(buffer);
}

static const struct wl_buffer_listener buffer_listener = {
    .release = buffer_release,
};

/* A buffer that holds its own copy of the pixels: the pool and the file are gone
   as soon as it exists. With a part, it is destroyed when the compositor lets go
   of it. */
static struct wl_buffer *shm_buffer(const uint32_t *px, int w, int h, DecorPart *part)
{
    size_t size = (size_t)w * (size_t)h * 4;
    int fd = memfd_create("zen-buffer", MFD_CLOEXEC);
    if (fd < 0)
        return NULL;
    if (write(fd, px, size) != (ssize_t)size)
    {
        close(fd);
        return NULL;
    }
    struct wl_shm_pool *pool = wl_shm_create_pool(g.shm, fd, (int32_t)size);
    close(fd);
    if (!pool)
        return NULL;
    struct wl_buffer *buffer = wl_shm_pool_create_buffer(pool, 0, w, h, w * 4, WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    if (buffer && part)
        wl_buffer_add_listener(buffer, &buffer_listener, part);
    return buffer;
}

static void paint_rect(uint32_t *px, int stride, int x, int y, int w, int h, uint32_t c)
{
    for (int j = y; j < y + h; j++)
    {
        for (int i = x; i < x + w; i++)
            px[j * stride + i] = c;
    }
}

static void paint_outline(uint32_t *px, int stride, int x, int y, int w, int h, uint32_t c)
{
    paint_rect(px, stride, x, y, w, 1, c);
    paint_rect(px, stride, x, y + h - 1, w, 1, c);
    paint_rect(px, stride, x, y, 1, h, c);
    paint_rect(px, stride, x + w - 1, y, 1, h, c);
}

/* The title is a 5x7 bitmap font of the printable ASCII range at twice its size:
   the platform has no font of its own (the TrueType one is zen_ui's, above this
   layer). The Latin-1 letters lose their mark and the rest outside ASCII is drawn
   as '?'. One byte a column, the top row the lowest bit. */
#define TITLE_SCALE 2
#define TITLE_PAD 12

static const uint8_t font5x7[95][5] = {
    {0x00, 0x00, 0x00, 0x00, 0x00}, {0x00, 0x00, 0x5F, 0x00, 0x00}, {0x00, 0x07, 0x00, 0x07, 0x00},
    {0x14, 0x7F, 0x14, 0x7F, 0x14}, {0x24, 0x2A, 0x7F, 0x2A, 0x12}, {0x23, 0x13, 0x08, 0x64, 0x62},
    {0x36, 0x49, 0x55, 0x22, 0x50}, {0x00, 0x05, 0x03, 0x00, 0x00}, {0x00, 0x1C, 0x22, 0x41, 0x00},
    {0x00, 0x41, 0x22, 0x1C, 0x00}, {0x14, 0x08, 0x3E, 0x08, 0x14}, {0x08, 0x08, 0x3E, 0x08, 0x08},
    {0x00, 0x50, 0x30, 0x00, 0x00}, {0x08, 0x08, 0x08, 0x08, 0x08}, {0x00, 0x60, 0x60, 0x00, 0x00},
    {0x20, 0x10, 0x08, 0x04, 0x02}, {0x3E, 0x51, 0x49, 0x45, 0x3E}, {0x00, 0x42, 0x7F, 0x40, 0x00},
    {0x42, 0x61, 0x51, 0x49, 0x46}, {0x21, 0x41, 0x45, 0x4B, 0x31}, {0x18, 0x14, 0x12, 0x7F, 0x10},
    {0x27, 0x45, 0x45, 0x45, 0x39}, {0x3C, 0x4A, 0x49, 0x49, 0x30}, {0x01, 0x71, 0x09, 0x05, 0x03},
    {0x36, 0x49, 0x49, 0x49, 0x36}, {0x06, 0x49, 0x49, 0x29, 0x1E}, {0x00, 0x36, 0x36, 0x00, 0x00},
    {0x00, 0x56, 0x36, 0x00, 0x00}, {0x08, 0x14, 0x22, 0x41, 0x00}, {0x14, 0x14, 0x14, 0x14, 0x14},
    {0x00, 0x41, 0x22, 0x14, 0x08}, {0x02, 0x01, 0x51, 0x09, 0x06}, {0x32, 0x49, 0x79, 0x41, 0x3E},
    {0x7E, 0x11, 0x11, 0x11, 0x7E}, {0x7F, 0x49, 0x49, 0x49, 0x36}, {0x3E, 0x41, 0x41, 0x41, 0x22},
    {0x7F, 0x41, 0x41, 0x22, 0x1C}, {0x7F, 0x49, 0x49, 0x49, 0x41}, {0x7F, 0x09, 0x09, 0x09, 0x01},
    {0x3E, 0x41, 0x49, 0x49, 0x7A}, {0x7F, 0x08, 0x08, 0x08, 0x7F}, {0x00, 0x41, 0x7F, 0x41, 0x00},
    {0x20, 0x40, 0x41, 0x3F, 0x01}, {0x7F, 0x08, 0x14, 0x22, 0x41}, {0x7F, 0x40, 0x40, 0x40, 0x40},
    {0x7F, 0x02, 0x0C, 0x02, 0x7F}, {0x7F, 0x04, 0x08, 0x10, 0x7F}, {0x3E, 0x41, 0x41, 0x41, 0x3E},
    {0x7F, 0x09, 0x09, 0x09, 0x06}, {0x3E, 0x41, 0x51, 0x21, 0x5E}, {0x7F, 0x09, 0x19, 0x29, 0x46},
    {0x46, 0x49, 0x49, 0x49, 0x31}, {0x01, 0x01, 0x7F, 0x01, 0x01}, {0x3F, 0x40, 0x40, 0x40, 0x3F},
    {0x1F, 0x20, 0x40, 0x20, 0x1F}, {0x3F, 0x40, 0x38, 0x40, 0x3F}, {0x63, 0x14, 0x08, 0x14, 0x63},
    {0x07, 0x08, 0x70, 0x08, 0x07}, {0x61, 0x51, 0x49, 0x45, 0x43}, {0x00, 0x7F, 0x41, 0x41, 0x00},
    {0x02, 0x04, 0x08, 0x10, 0x20}, {0x00, 0x41, 0x41, 0x7F, 0x00}, {0x04, 0x02, 0x01, 0x02, 0x04},
    {0x40, 0x40, 0x40, 0x40, 0x40}, {0x00, 0x01, 0x02, 0x04, 0x00}, {0x20, 0x54, 0x54, 0x54, 0x78},
    {0x7F, 0x48, 0x44, 0x44, 0x38}, {0x38, 0x44, 0x44, 0x44, 0x20}, {0x38, 0x44, 0x44, 0x48, 0x7F},
    {0x38, 0x54, 0x54, 0x54, 0x18}, {0x08, 0x7E, 0x09, 0x01, 0x02}, {0x0C, 0x52, 0x52, 0x52, 0x3E},
    {0x7F, 0x08, 0x04, 0x04, 0x78}, {0x00, 0x44, 0x7D, 0x40, 0x00}, {0x20, 0x40, 0x44, 0x3D, 0x00},
    {0x7F, 0x10, 0x28, 0x44, 0x00}, {0x00, 0x41, 0x7F, 0x40, 0x00}, {0x7C, 0x04, 0x18, 0x04, 0x78},
    {0x7C, 0x08, 0x04, 0x04, 0x78}, {0x38, 0x44, 0x44, 0x44, 0x38}, {0x7C, 0x14, 0x14, 0x14, 0x08},
    {0x08, 0x14, 0x14, 0x18, 0x7C}, {0x7C, 0x08, 0x04, 0x04, 0x08}, {0x48, 0x54, 0x54, 0x54, 0x20},
    {0x04, 0x3F, 0x44, 0x40, 0x20}, {0x3C, 0x40, 0x40, 0x20, 0x7C}, {0x1C, 0x20, 0x40, 0x20, 0x1C},
    {0x3C, 0x40, 0x30, 0x40, 0x3C}, {0x44, 0x28, 0x10, 0x28, 0x44}, {0x0C, 0x50, 0x50, 0x50, 0x3C},
    {0x44, 0x64, 0x54, 0x4C, 0x44}, {0x00, 0x08, 0x36, 0x41, 0x00}, {0x00, 0x00, 0x7F, 0x00, 0x00},
    {0x00, 0x41, 0x36, 0x08, 0x00}, {0x10, 0x08, 0x08, 0x10, 0x08},
};

static void paint_glyph(uint32_t *px, int stride, int x, int y, uint32_t cp, uint32_t c)
{
    /* U+00C0..U+00FF as the letter without its mark: a title in Portuguese stays readable */
    static const char latin1_base[] = "AAAAAAACEEEEIIIIDNOOOOOxOUUUUYTs"
                                      "aaaaaaaceeeeiiiidnooooo/ouuuuyty";
    if (cp >= 0xC0 && cp <= 0xFF)
        cp = (unsigned char)latin1_base[cp - 0xC0];
    const uint8_t *col = font5x7[(cp >= 0x20 && cp <= 0x7E ? cp : '?') - 0x20];
    for (int i = 0; i < 5; i++)
    {
        for (int j = 0; j < 7; j++)
        {
            if (col[i] & (1 << j))
                paint_rect(px, stride, x + i * TITLE_SCALE, y + j * TITLE_SCALE, TITLE_SCALE, TITLE_SCALE, c);
        }
    }
}

static uint32_t next_codepoint(const char **s)
{
    const unsigned char *p = (const unsigned char *)*s;
    uint32_t c = *p++;
    int more = 0;
    if (c >= 0xF0)
    {
        c &= 0x07;
        more = 3;
    }
    else if (c >= 0xE0)
    {
        c &= 0x0F;
        more = 2;
    }
    else if (c >= 0xC0)
    {
        c &= 0x1F;
        more = 1;
    }
    else if (c >= 0x80)
    {
        c = '?'; /* a continuation byte with nothing before it */
    }
    for (; more > 0 && (*p & 0xC0) == 0x80; more--)
        c = (c << 6) | (*p++ & 0x3F);
    *s = (const char *)p;
    return c;
}

/* The title, from x and centred on mid, in avail pixels: cut with "..." when it
   does not fit. */
static void paint_title(uint32_t *px, int stride, int x, int mid, int avail, const char *title, uint32_t c)
{
    const int cell = 6 * TITLE_SCALE;
    int fit = avail / cell;
    if (fit <= 0)
        return;
    int count = 0;
    for (const char *s = title; *s;)
    {
        next_codepoint(&s);
        count++;
    }
    bool cut = count > fit;
    int shown = cut ? (fit > 3 ? fit - 3 : 0) : count;
    int y = mid - 7 * TITLE_SCALE / 2;

    const char *s = title;
    for (int i = 0; i < shown; i++)
        paint_glyph(px, stride, x + i * cell, y, next_codepoint(&s), c);
    if (cut && fit > 3)
    {
        for (int i = 0; i < 3; i++)
            paint_glyph(px, stride, x + (shown + i) * cell, y, '.', c);
    }
}

static void paint_icon(uint32_t *px, int stride, int cx, int cy, int which, bool maximized, uint32_t c)
{
    switch (which)
    {
    case TB_MINIMIZE:
        paint_rect(px, stride, cx - 5, cy + 2, 10, 1, c);
        break;
    case TB_MAXIMIZE:
        if (maximized)
        {
            paint_outline(px, stride, cx - 5, cy - 2, 8, 8, c);
            paint_outline(px, stride, cx - 3, cy - 4, 8, 8, c);
        }
        else
        {
            paint_outline(px, stride, cx - 5, cy - 5, 10, 10, c);
        }
        break;
    case TB_CLOSE:
        for (int i = 0; i < 10; i++)
        {
            px[(cy - 5 + i) * stride + cx - 5 + i] = c;
            px[(cy - 5 + i) * stride + cx + 4 - i] = c;
        }
        break;
    }
}

static void decor_extents(const BackendWindow *b, bool maximized, bool fullscreen, int *l, int *t, int *r, int *bt)
{
    int side = 0, top = 0;
    if (b->csd && !fullscreen)
    {
        top = TITLE_H;
        side = maximized ? 0 : BORDER;
    }
    *l = *r = *bt = side;
    *t = top;
}

/* The frame is drawn here when it is asked for, the compositor does not draw it,
   and there are subsurfaces and shared memory to draw it with. */
static bool wants_own_frame(const BackendWindow *b)
{
    return b->decorated && !b->server_side && g.subcompositor && g.shm;
}

static bool decor_resizable(const BackendWindow *b)
{
    return !(b->min_w > 0 && b->min_w == b->max_w && b->min_h == b->max_h);
}

/* What the pointer is over, in the coordinates of one of the four surfaces: an
   edge or corner to resize by, HIT_DRAG on the title bar, or HIT_NORMAL with the
   button it is on. */
static HitTestResult decor_hit(BackendWindow *b, int part, int x, int y, int *button)
{
    int l, t, r, bt;
    decor_extents(b, b->maximized, b->fullscreen, &l, &t, &r, &bt);
    int width = b->width + l + r;
    int corner = 2 * BORDER;
    bool resize = decor_resizable(b) && !b->maximized && !b->fullscreen;
    *button = TB_NONE;

    switch (part)
    {
    case DECOR_TOP:
        if (resize)
        {
            if (y < BORDER)
                return x < corner ? HIT_RESIZE_TOPLEFT : x >= width - corner ? HIT_RESIZE_TOPRIGHT : HIT_RESIZE_TOP;
            if (x < BORDER)
                return y < corner ? HIT_RESIZE_TOPLEFT : HIT_RESIZE_LEFT;
            if (x >= width - BORDER)
                return y < corner ? HIT_RESIZE_TOPRIGHT : HIT_RESIZE_RIGHT;
        }
        for (int i = 0; i < 3; i++)
        {
            int x0 = width - r - (3 - i) * BUTTON_W;
            if (x >= x0 && x < x0 + BUTTON_W)
            {
                *button = i;
                return HIT_NORMAL;
            }
        }
        return HIT_DRAG;
    case DECOR_LEFT:
        if (!resize)
            return HIT_NORMAL;
        return y >= b->height - corner ? HIT_RESIZE_BOTTOMLEFT : HIT_RESIZE_LEFT;
    case DECOR_RIGHT:
        if (!resize)
            return HIT_NORMAL;
        return y >= b->height - corner ? HIT_RESIZE_BOTTOMRIGHT : HIT_RESIZE_RIGHT;
    case DECOR_BOTTOM:
        if (!resize)
            return HIT_NORMAL;
        return x < corner ? HIT_RESIZE_BOTTOMLEFT : x >= width - corner ? HIT_RESIZE_BOTTOMRIGHT : HIT_RESIZE_BOTTOM;
    }
    return HIT_NORMAL;
}

static int hit_cursor_for(HitTestResult r)
{
    switch (r)
    {
    case HIT_RESIZE_TOPLEFT:
    case HIT_RESIZE_BOTTOMRIGHT:
        return CURSOR_RESIZE_NWSE;
    case HIT_RESIZE_TOPRIGHT:
    case HIT_RESIZE_BOTTOMLEFT:
        return CURSOR_RESIZE_NESW;
    case HIT_RESIZE_TOP:
    case HIT_RESIZE_BOTTOM:
        return CURSOR_RESIZE_NS;
    case HIT_RESIZE_LEFT:
    case HIT_RESIZE_RIGHT:
        return CURSOR_RESIZE_EW;
    default:
        return -1;
    }
}

static uint32_t resize_edge(HitTestResult r)
{
    switch (r)
    {
    case HIT_RESIZE_TOPLEFT:
        return XDG_TOPLEVEL_RESIZE_EDGE_TOP_LEFT;
    case HIT_RESIZE_TOP:
        return XDG_TOPLEVEL_RESIZE_EDGE_TOP;
    case HIT_RESIZE_TOPRIGHT:
        return XDG_TOPLEVEL_RESIZE_EDGE_TOP_RIGHT;
    case HIT_RESIZE_RIGHT:
        return XDG_TOPLEVEL_RESIZE_EDGE_RIGHT;
    case HIT_RESIZE_BOTTOMRIGHT:
        return XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM_RIGHT;
    case HIT_RESIZE_BOTTOM:
        return XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM;
    case HIT_RESIZE_BOTTOMLEFT:
        return XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM_LEFT;
    default:
        return XDG_TOPLEVEL_RESIZE_EDGE_LEFT;
    }
}

/* The window manager takes over the pointer from here: a move or a resize. */
static void start_move_resize(BackendWindow *b, HitTestResult r, uint32_t serial)
{
    if (!b->toplevel || !g.seat)
        return;
    if (r == HIT_DRAG)
        xdg_toplevel_move(b->toplevel, g.seat, serial);
    else
        xdg_toplevel_resize(b->toplevel, g.seat, serial, resize_edge(r));
}

static void paint_part(BackendWindow *b, int part, uint32_t *px, int w, int h, int l, int r)
{
    bool f = b->focused;
    memset(px, 0, (size_t)w * (size_t)h * 4);
    switch (part)
    {
    case DECOR_TOP:
    {
        int x0 = l, bar_w = w - l - r;
        paint_rect(px, w, x0, 0, bar_w, h, bar_color[f]);
        paint_rect(px, w, x0, h - 1, bar_w, 1, line_color);
        paint_rect(px, w, x0, 0, bar_w, 1, line_color);
        if (l)
        {
            paint_rect(px, w, l - 1, 0, 1, h, line_color);
            paint_rect(px, w, w - r, 0, 1, h, line_color);
        }
        int title_x = x0 + TITLE_PAD;
        int title_w = w - r - 3 * BUTTON_W - TITLE_PAD / 2 - title_x;
        if (b->title && title_w > 0)
            paint_title(px, w, title_x, h / 2, title_w, b->title, icon_color[f]);
        for (int i = 0; i < 3; i++)
        {
            int bx = w - r - (3 - i) * BUTTON_W;
            if (bx < l || (i == TB_MAXIMIZE && !decor_resizable(b)))
                continue; /* does not fit, or not for a window of one size */
            if (i == b->hover_button)
                paint_rect(px, w, bx, 1, BUTTON_W, h - 2, i == TB_CLOSE ? close_hover_color : hover_color);
            paint_icon(px, w, bx + BUTTON_W / 2, h / 2, i, b->maximized, icon_color[f]);
        }
        break;
    }
    case DECOR_LEFT:
        paint_rect(px, w, w - 1, 0, 1, h, line_color);
        break;
    case DECOR_RIGHT:
        paint_rect(px, w, 0, 0, 1, h, line_color);
        break;
    case DECOR_BOTTOM:
        paint_rect(px, w, l - 1 < 0 ? 0 : l - 1, 0, w - (l ? 2 * (l - 1) : 0), 1, line_color);
        break;
    }
}

/* Say the frame to the compositor, in the commit the swap is about to make: the
   window geometry, the four surfaces and their pixels all arrive together with
   the content, so a resize never shows one at the old size. */
static void decor_flush(BackendWindow *b)
{
    if (!b->decor_dirty || !b->xdg_surface || !g.shm || !g.subcompositor)
        return;
    b->decor_dirty = false;

    int l, t, r, bt;
    decor_extents(b, b->maximized, b->fullscreen, &l, &t, &r, &bt);
    int cw = b->width, ch = b->height;
    int ext[4] = {l, t, r, bt};
    if (memcmp(ext, b->decor_ext, sizeof ext) != 0)
    {
        memcpy(b->decor_ext, ext, sizeof ext);
        apply_limits(b); /* the limits are of the whole window */
    }
    xdg_surface_set_window_geometry(b->xdg_surface, -l, -t, cw + l + r, ch + t + bt);

    const int rect[DECOR_COUNT][4] = {
        {-l, -t, cw + l + r, t}, /* x, y, w, h: top, left, right, bottom */
        {-l, 0, l, ch},
        {cw, 0, r, ch},
        {-l, ch, cw + l + r, bt},
    };
    for (int i = 0; i < DECOR_COUNT; i++)
    {
        DecorPart *p = &b->decor[i];
        int w = rect[i][2], h = rect[i][3];
        if (w <= 0 || h <= 0)
        {
            if (p->surface)
            {
                wl_surface_attach(p->surface, NULL, 0, 0);
                wl_surface_commit(p->surface);
            }
            continue;
        }
        if (!p->surface)
        {
            p->owner = b;
            p->part = i;
            p->surface = wl_compositor_create_surface(g.compositor);
            p->sub = wl_subcompositor_get_subsurface(g.subcompositor, p->surface, b->surface);
        }
        wl_subsurface_set_position(p->sub, rect[i][0], rect[i][1]);

        uint32_t *px = malloc((size_t)w * (size_t)h * 4);
        if (!px)
            continue;
        paint_part(b, i, px, w, h, l, r);
        struct wl_buffer *buffer = shm_buffer(px, w, h, p);
        free(px);
        if (!buffer)
            continue;
        if (p->buffer)
            wl_buffer_set_user_data(p->buffer, NULL); /* destroyed when it is released, whoever is left */
        p->buffer = buffer;
        wl_surface_attach(p->surface, buffer, 0, 0);
        wl_surface_damage(p->surface, 0, 0, w, h);
        wl_surface_commit(p->surface);
    }
}

/* A change that does not wait for the next swap: a button lighting up. */
static void decor_flush_now(BackendWindow *b)
{
    b->decor_dirty = true;
    decor_flush(b);
    wl_surface_commit(b->surface);
}

static DecorPart *decor_for_surface(struct wl_surface *surface)
{
    /* An enter can name a surface that is already gone; the parts that have none
       yet must not answer to it. */
    if (!surface)
        return NULL;
    for (BackendWindow *w = g.windows; w; w = w->next)
    {
        for (int i = 0; i < DECOR_COUNT; i++)
        {
            if (w->decor[i].surface == surface)
                return &w->decor[i];
        }
    }
    return NULL;
}

static void decor_motion(DecorPart *d, int x, int y)
{
    BackendWindow *b = d->owner;
    int button;
    HitTestResult e = decor_hit(b, d->part, x, y, &button);
    g.decor_x = x;
    g.decor_y = y;

    int shape = hit_cursor_for(e);
    if (shape < 0)
        shape = CURSOR_DEFAULT;
    if (shape != g.decor_shape)
    {
        g.decor_shape = shape;
        set_pointer_cursor(shape, NULL, false);
    }
    if (button != b->hover_button)
    {
        b->hover_button = button;
        decor_flush_now(b);
    }
}

static void decor_enter(DecorPart *d, int x, int y)
{
    g.pointer_decor = d;
    g.decor_shape = -1;
    decor_motion(d, x, y);
}

static void decor_leave(DecorPart *d)
{
    BackendWindow *b = d->owner;
    g.pointer_decor = NULL;
    if (b->hover_button != TB_NONE)
    {
        b->hover_button = TB_NONE;
        decor_flush_now(b);
    }
}

static void decor_button(DecorPart *d, uint32_t serial, uint32_t button, bool down)
{
    BackendWindow *b = d->owner;
    int pressed;
    HitTestResult e = decor_hit(b, d->part, g.decor_x, g.decor_y, &pressed);

    if (button == BTN_LEFT)
    {
        if (down)
        {
            if (pressed != TB_NONE)
            {
                b->press_button = pressed;
            }
            else if (e == HIT_DRAG)
            {
                double now = now_ms();
                if (now - b->title_click_ms < 400.0 && decor_resizable(b))
                {
                    b->title_click_ms = 0.0;
                    if (b->maximized)
                        backend_restore(b);
                    else
                        backend_maximize(b);
                }
                else
                {
                    b->title_click_ms = now;
                    start_move_resize(b, HIT_DRAG, serial);
                }
            }
            else if (e != HIT_NORMAL)
            {
                start_move_resize(b, e, serial);
            }
        }
        else if (b->press_button != TB_NONE)
        {
            int which = b->press_button;
            b->press_button = TB_NONE;
            if (which == pressed)
            {
                if (which == TB_CLOSE)
                {
                    Event close = {.type = EVENT_WINDOW_CLOSE};
                    push(b, &close);
                }
                else if (which == TB_MAXIMIZE && decor_resizable(b))
                {
                    if (b->maximized)
                        backend_restore(b);
                    else
                        backend_maximize(b);
                }
                else if (which == TB_MINIMIZE)
                {
                    backend_minimize(b);
                }
            }
        }
    }
    else if (button == BTN_RIGHT && down && e == HIT_DRAG && b->toplevel && g.seat)
    {
        int l, t, r, bt;
        decor_extents(b, b->maximized, b->fullscreen, &l, &t, &r, &bt);
        xdg_toplevel_show_window_menu(b->toplevel, g.seat, serial, g.decor_x - l, g.decor_y - t);
    }
}

/* ========================================================================== */
/*  cursor and pointer lock                                                   */
/* ========================================================================== */

struct PlatformCursor
{
    struct wl_buffer *buffer;
    int w, h, hot_x, hot_y;
};

/* The names a shape goes by in the themes, the traditional X ones first. */
static const char *const cursor_names[CURSOR_COUNT][6] = {
    [CURSOR_DEFAULT] = {"left_ptr", "default", "arrow"},
    [CURSOR_ARROW] = {"left_ptr", "default", "arrow"},
    [CURSOR_IBEAM] = {"xterm", "text", "ibeam"},
    [CURSOR_CROSSHAIR] = {"crosshair", "cross"},
    [CURSOR_HAND] = {"hand2", "pointer", "hand1", "pointing_hand"},
    [CURSOR_RESIZE_EW] = {"sb_h_double_arrow", "ew-resize", "h_double_arrow", "col-resize", "size_hor"},
    [CURSOR_RESIZE_NS] = {"sb_v_double_arrow", "ns-resize", "v_double_arrow", "row-resize", "size_ver"},
    [CURSOR_NOT_ALLOWED] = {"crossed_circle", "not-allowed", "forbidden", "circle", "X_cursor"},
    [CURSOR_RESIZE_NWSE] = {"nwse-resize", "size_fdiag", "bd_double_arrow", "top_left_corner"},
    [CURSOR_RESIZE_NESW] = {"nesw-resize", "size_bdiag", "fd_double_arrow", "top_right_corner"},
    [CURSOR_RESIZE_ALL] = {"fleur", "all-scroll", "move", "size_all"},
};

static struct wl_cursor *theme_cursor(int shape)
{
    if (!g.theme)
    {
        const char *size = getenv("XCURSOR_SIZE");
        g.theme = wl_cursor_theme_load(getenv("XCURSOR_THEME"), size && atoi(size) > 0 ? atoi(size) : 24, g.shm);
        if (!g.theme)
            return NULL;
    }
    for (int i = 0; i < 6 && cursor_names[shape][i]; i++)
    {
        struct wl_cursor *c = wl_cursor_theme_get_cursor(g.theme, cursor_names[shape][i]);
        if (c && c->image_count > 0)
            return c;
    }
    return NULL;
}

/* What the pointer shows over this window: nothing, a cursor from an image, or
   the shape from the theme. It has to be said again at every enter, quoting the
   serial of that enter. */
static void set_pointer_cursor(int shape, struct PlatformCursor *image, bool hidden)
{
    if (!g.pointer)
        return;
    if (hidden)
    {
        wl_pointer_set_cursor(g.pointer, g.enter_serial, NULL, 0, 0);
        return;
    }

    struct wl_buffer *buffer = NULL;
    int w = 0, h = 0, hot_x = 0, hot_y = 0;
    if (image)
    {
        buffer = image->buffer;
        w = image->w;
        h = image->h;
        hot_x = image->hot_x;
        hot_y = image->hot_y;
    }
    else if (g.shm)
    {
        struct wl_cursor *c = theme_cursor(shape);
        if (c)
        {
            struct wl_cursor_image *img = c->images[0];
            buffer = wl_cursor_image_get_buffer(img);
            w = (int)img->width;
            h = (int)img->height;
            hot_x = (int)img->hotspot_x;
            hot_y = (int)img->hotspot_y;
        }
    }
    if (!buffer)
        return;

    if (!g.cursor_surface)
        g.cursor_surface = wl_compositor_create_surface(g.compositor);
    wl_surface_attach(g.cursor_surface, buffer, 0, 0);
    wl_surface_damage(g.cursor_surface, 0, 0, w, h);
    wl_surface_commit(g.cursor_surface);
    wl_pointer_set_cursor(g.pointer, g.enter_serial, g.cursor_surface, hot_x, hot_y);
}

/* What the pointer shows over this window: nothing, a cursor from an image, a
   resize cursor the hit test wants, or the shape from the theme. It has to be
   said again at every enter, quoting the serial of that enter. */
static void apply_cursor(BackendWindow *b)
{
    if (!g.pointer || g.pointer_focus != b)
        return;
    bool normal = b->mouse_mode == MOUSE_MODE_NORMAL;
    if (normal && b->hit_cursor >= 0)
        set_pointer_cursor(b->hit_cursor, NULL, false);
    else
        set_pointer_cursor(b->cursor_idx, normal ? b->cursor_image : NULL, !normal);
}

#ifdef ZEN_WL_POINTER_LOCK
static void locked_pointer_locked(void *data, struct zwp_locked_pointer_v1 *lp)
{
    BackendWindow *b = data;
    (void)lp;
    b->locked = true;
    b->lock_x = b->virt_x = g.pointer_x;
    b->lock_y = b->virt_y = g.pointer_y;
}

static void locked_pointer_unlocked(void *data, struct zwp_locked_pointer_v1 *lp)
{
    BackendWindow *b = data;
    (void)lp;
    b->locked = false;
}

static const struct zwp_locked_pointer_v1_listener locked_pointer_listener = {
    .locked = locked_pointer_locked,
    .unlocked = locked_pointer_unlocked,
};

/* The pointer does not move while it is locked, so the motion the core sees is a
   position that moves with the raw (unaccelerated) deltas and never stops at an
   edge: what mouse_delta reads from it is the relative motion. */
static void relative_pointer_motion(void *data, struct zwp_relative_pointer_v1 *rp, uint32_t hi, uint32_t lo,
                                    wl_fixed_t dx, wl_fixed_t dy, wl_fixed_t dx_unaccel, wl_fixed_t dy_unaccel)
{
    BackendWindow *b = data;
    (void)rp;
    (void)hi;
    (void)lo;
    (void)dx;
    (void)dy;
    if (!b->locked)
        return;
    double ux = wl_fixed_to_double(dx_unaccel), uy = wl_fixed_to_double(dy_unaccel);
    b->virt_x += ux;
    b->virt_y += uy;
    g.pointer_x = (int)b->virt_x;
    g.pointer_y = (int)b->virt_y;

    Event e = {.type = EVENT_MOUSE_MOVE};
    e.data.mouse.x = g.pointer_x;
    e.data.mouse.y = g.pointer_y;
    e.data.mouse.dx = (int)ux;
    e.data.mouse.dy = (int)uy;
    push(b, &e);
}

static const struct zwp_relative_pointer_v1_listener relative_pointer_listener = {
    .relative_motion = relative_pointer_motion,
};
#endif

static void lock_pointer(BackendWindow *b)
{
#ifdef ZEN_WL_POINTER_LOCK
    if (b->locked_pointer || !g.constraints || !g.relative_manager || !g.pointer)
        return;
    /* Persistent: the compositor locks again whenever the window gets the pointer back. */
    b->locked_pointer = zwp_pointer_constraints_v1_lock_pointer(
        g.constraints, b->surface, g.pointer, NULL, ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_PERSISTENT);
    zwp_locked_pointer_v1_add_listener(b->locked_pointer, &locked_pointer_listener, b);
    b->relative_pointer = zwp_relative_pointer_manager_v1_get_relative_pointer(g.relative_manager, g.pointer);
    zwp_relative_pointer_v1_add_listener(b->relative_pointer, &relative_pointer_listener, b);
#else
    (void)b;
#endif
}

static void unlock_pointer(BackendWindow *b)
{
#ifdef ZEN_WL_POINTER_LOCK
    if (!b->locked_pointer)
        return;
    /* The cursor comes back where it was when the lock began. */
    if (b->locked)
    {
        zwp_locked_pointer_v1_set_cursor_position_hint(b->locked_pointer, wl_fixed_from_int(b->lock_x),
                                                       wl_fixed_from_int(b->lock_y));
        wl_surface_commit(b->surface);
    }
    zwp_locked_pointer_v1_destroy(b->locked_pointer);
    zwp_relative_pointer_v1_destroy(b->relative_pointer);
    b->locked_pointer = NULL;
    b->relative_pointer = NULL;
    b->locked = false;
#else
    (void)b;
#endif
}

PlatformCursor *backend_cursor_create(const uint32_t *argb, int w, int h, int hot_x, int hot_y)
{
    if (!g.shm)
    {
        error_set("the compositor has no wl_shm, which a cursor from an image needs");
        return NULL;
    }
    uint32_t *px = malloc((size_t)w * (size_t)h * 4);
    if (!px)
        return NULL;
    for (int i = 0; i < w * h; i++) /* wl_shm wants premultiplied alpha */
    {
        uint32_t p = argb[i], a = p >> 24;
        uint32_t r = ((p >> 16) & 0xFF) * a / 255, gr = ((p >> 8) & 0xFF) * a / 255, bl = (p & 0xFF) * a / 255;
        px[i] = (a << 24) | (r << 16) | (gr << 8) | bl;
    }
    PlatformCursor *c = calloc(1, sizeof *c);
    if (c)
        c->buffer = shm_buffer(px, w, h, NULL);
    free(px);
    if (!c || !c->buffer)
    {
        free(c);
        error_set("cannot create the cursor");
        return NULL;
    }
    c->w = w;
    c->h = h;
    c->hot_x = hot_x;
    c->hot_y = hot_y;
    return c;
}

void backend_cursor_destroy(PlatformCursor *c)
{
    if (!c)
        return;
    wl_buffer_destroy(c->buffer);
    free(c);
}

void backend_set_cursor(BackendWindow *b, int cursor)
{
    if (cursor < 0 || cursor >= CURSOR_COUNT)
        cursor = CURSOR_DEFAULT;
    b->cursor_idx = cursor;
    b->cursor_image = NULL;
    apply_cursor(b);
}

void backend_set_cursor_image(BackendWindow *b, PlatformCursor *c)
{
    b->cursor_image = c;
    apply_cursor(b);
}

void backend_set_mouse_mode(BackendWindow *b, int mode)
{
    if (mode == b->mouse_mode)
        return;
    b->mouse_mode = mode;
    if (mode == MOUSE_MODE_CAPTURED)
        lock_pointer(b);
    else
        unlock_pointer(b);
    apply_cursor(b);
}

/* A client cannot move the pointer; the one place it can say where it is is a
   lock, and that only for where the cursor appears after it. */
void backend_set_mouse_pos(BackendWindow *b, int x, int y)
{
#ifdef ZEN_WL_POINTER_LOCK
    if (b->locked)
    {
        b->virt_x = b->lock_x = x;
        b->virt_y = b->lock_y = y;
        g.pointer_x = x;
        g.pointer_y = y;
    }
#else
    (void)b;
    (void)x;
    (void)y;
#endif
}

/* While a button is held the compositor already sends the pointer to the window
   that took the press, outside it too, which is the case this is for. */
bool backend_mouse_capture(BackendWindow *b, bool on)
{
    (void)b;
    (void)on;
    return true;
}

/* ========================================================================== */
/*  EGL context                                                               */
/* ========================================================================== */

static EGLConfig choose_config(const GLConfig *gl, GLProfile profile, int major)
{
    EGLint renderable = EGL_OPENGL_BIT;
    if (profile == GL_PROFILE_ES)
        renderable = major >= 3 ? EGL_OPENGL_ES3_BIT : EGL_OPENGL_ES2_BIT;

    const EGLint attribs[] = {
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
        EGL_RENDERABLE_TYPE, renderable,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, gl->alpha ? 8 : 0,
        EGL_DEPTH_SIZE, 24, EGL_STENCIL_SIZE, 8,
        EGL_SAMPLE_BUFFERS, gl->msaa > 0 ? 1 : 0,
        EGL_SAMPLES, gl->msaa,
        EGL_NONE};

    EGLConfig config;
    EGLint count = 0;
    if (!eglChooseConfig(g.egl, attribs, &config, 1, &count) || count == 0)
    {
        error_set("no framebuffer configuration with %s, depth 24, stencil 8 and %d samples", gl->alpha ? "RGBA8" : "RGB8",
                  gl->msaa);
        return NULL;
    }
    return config;
}

static EGLContext create_context(EGLConfig config, const GLConfig *gl, GLProfile profile, int major, int minor)
{
    const char *name = "core";
    EGLint mask = EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT;
    if (profile == GL_PROFILE_COMPAT)
    {
        name = "compatibility";
        mask = EGL_CONTEXT_OPENGL_COMPATIBILITY_PROFILE_BIT;
    }
    else if (profile == GL_PROFILE_ES)
    {
        name = "ES";
    }
    if (!g.egl_create_context)
    {
        error_set("EGL_KHR_create_context is not supported");
        return EGL_NO_CONTEXT;
    }

    if (!eglBindAPI(profile == GL_PROFILE_ES ? EGL_OPENGL_ES_API : EGL_OPENGL_API))
    {
        error_set("cannot create an OpenGL %s %d.%d context: the API is not there", name, major, minor);
        return EGL_NO_CONTEXT;
    }

    EGLint attribs[11];
    int n = 0;
    attribs[n++] = EGL_CONTEXT_MAJOR_VERSION;
    attribs[n++] = major;
    attribs[n++] = EGL_CONTEXT_MINOR_VERSION;
    attribs[n++] = minor;
    if (profile != GL_PROFILE_ES)
    {
        attribs[n++] = EGL_CONTEXT_OPENGL_PROFILE_MASK;
        attribs[n++] = mask;
    }
    if (gl->debug)
    {
        attribs[n++] = EGL_CONTEXT_OPENGL_DEBUG;
        attribs[n++] = EGL_TRUE;
    }
    attribs[n] = EGL_NONE;

    EGLContext c = eglCreateContext(g.egl, config, EGL_NO_CONTEXT, attribs);
    if (c == EGL_NO_CONTEXT)
    {
        error_set("cannot create an OpenGL %s %d.%d context%s", name, major, minor, gl->debug ? " with debug" : "");
        return EGL_NO_CONTEXT;
    }
    return c;
}

/* ========================================================================== */
/*  create / destroy                                                          */
/* ========================================================================== */

static void apply_limits(BackendWindow *b)
{
    if (!b->toplevel)
        return;
    int l, t, r, bt;
    decor_extents(b, b->maximized, b->fullscreen, &l, &t, &r, &bt);
    int min_w = b->min_w ? b->min_w + l + r : 0, min_h = b->min_h ? b->min_h + t + bt : 0;
    int max_w = b->max_w ? b->max_w + l + r : 0, max_h = b->max_h ? b->max_h + t + bt : 0;
    /* room for the three buttons, unless the window cannot be that wide */
    if (b->csd && min_w < 3 * BUTTON_W + 2 * BORDER)
        min_w = 3 * BUTTON_W + 2 * BORDER;
    if (max_w && min_w > max_w)
        min_w = max_w;
    xdg_toplevel_set_min_size(b->toplevel, min_w, min_h);
    xdg_toplevel_set_max_size(b->toplevel, max_w, max_h);
}

#ifdef ZEN_WL_XDG_DECORATION
static void deco_configure(void *data, struct zxdg_toplevel_decoration_v1 *deco, uint32_t mode)
{
    BackendWindow *b = data;
    (void)deco;
    b->server_side = mode == ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE;
    b->csd = wants_own_frame(b);
    b->decor_dirty = true;
}

static const struct zxdg_toplevel_decoration_v1_listener deco_listener = {
    .configure = deco_configure,
};
#endif

/* The xdg role of the window: made at creation and again by show after hide.
   Returns once the compositor has sent the first configure, since nothing may be
   attached before that one is acknowledged. */
static bool create_shell(BackendWindow *b)
{
    b->xdg_surface = xdg_wm_base_get_xdg_surface(g.wm_base, b->surface);
    xdg_surface_add_listener(b->xdg_surface, &surface_listener, b);
    b->toplevel = xdg_surface_get_toplevel(b->xdg_surface);
    xdg_toplevel_add_listener(b->toplevel, &toplevel_listener, b);

    xdg_toplevel_set_title(b->toplevel, b->title);
    xdg_toplevel_set_app_id(b->toplevel, program_invocation_short_name);
#ifdef ZEN_WL_XDG_DECORATION
    if (g.deco_manager)
    {
        b->xdg_deco = zxdg_decoration_manager_v1_get_toplevel_decoration(g.deco_manager, b->toplevel);
        zxdg_toplevel_decoration_v1_add_listener(b->xdg_deco, &deco_listener, b);
        zxdg_toplevel_decoration_v1_set_mode(b->xdg_deco, b->decorated
                                                             ? ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE
                                                             : ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE);
    }
#endif
    apply_limits(b);
    if (b->want_maximized)
        xdg_toplevel_set_maximized(b->toplevel);
    if (b->mode != WINDOW_WINDOWED)
        xdg_toplevel_set_fullscreen(b->toplevel, NULL);
    set_opaque_region(b);

    b->configured = false;
    wl_surface_commit(b->surface);
    while (!b->configured)
    {
        if (wl_display_dispatch(g.display) < 0)
            return false;
    }
    return true;
}

static void destroy_shell(BackendWindow *b)
{
#ifdef ZEN_WL_XDG_DECORATION
    if (b->xdg_deco)
        zxdg_toplevel_decoration_v1_destroy(b->xdg_deco);
    b->xdg_deco = NULL;
#endif
    if (b->toplevel)
        xdg_toplevel_destroy(b->toplevel);
    if (b->xdg_surface)
        xdg_surface_destroy(b->xdg_surface);
    b->toplevel = NULL;
    b->xdg_surface = NULL;
}

/* The four surfaces of the frame and the buffers on them. They are subsurfaces of
   the window's, so they go before it does and are made again by the next swap. */
static void decor_destroy(BackendWindow *b)
{
    for (int i = 0; i < DECOR_COUNT; i++)
    {
        DecorPart *d = &b->decor[i];
        if (g.pointer_decor == d)
            g.pointer_decor = NULL;
        if (d->buffer)
            wl_buffer_destroy(d->buffer);
        if (d->sub)
            wl_subsurface_destroy(d->sub);
        if (d->surface)
            wl_surface_destroy(d->surface);
        memset(d, 0, sizeof *d);
    }
    b->decor_dirty = true;
}

BackendWindow *backend_create(const WindowConfig *cfg)
{
    if (cfg->render != RENDER_GL)
    {
        error_set("the Wayland backend has only RENDER_GL windows so far");
        return NULL;
    }

    GLProfile profile = cfg->gl.profile == GL_PROFILE_DEFAULT ? GL_PROFILE_CORE : cfg->gl.profile;
    int major = cfg->gl.major;
    int minor = cfg->gl.minor;
    if (major == 0)
    {
        major = 3;
        minor = profile == GL_PROFILE_ES ? 0 : 3;
    }

    /* The context needs no window, so a configuration the driver refuses fails
       before anything is shown. */
    EGLConfig config = choose_config(&cfg->gl, profile, major);
    if (!config)
        return NULL;
    EGLContext context = create_context(config, &cfg->gl, profile, major, minor);
    if (context == EGL_NO_CONTEXT)
        return NULL;

    BackendWindow *b = calloc(1, sizeof *b);
    if (!b)
    {
        eglDestroyContext(g.egl, context);
        return NULL;
    }
    b->context = context;
    b->config = config;
    b->render = cfg->render;
    b->mode = cfg->mode;
    b->visible = true;
    b->width = clamp_dim(cfg->width > 0 ? cfg->width : 640);
    b->height = clamp_dim(cfg->height > 0 ? cfg->height : 480);
    b->title = title_copy(cfg->title);
    b->hover_button = b->press_button = TB_NONE;
    b->hit_cursor = -1;
    b->decorated = !cfg->undecorated && cfg->kind != WINDOW_KIND_POPUP && cfg->kind != WINDOW_KIND_TOOLTIP;
    b->csd = wants_own_frame(b); /* until the compositor says it draws the frame */
    b->decor_dirty = true;
    if (!cfg->resizable)
    {
        b->min_w = b->max_w = b->width;
        b->min_h = b->max_h = b->height;
    }

    b->surface = wl_compositor_create_surface(g.compositor);
    b->next = g.windows;
    g.windows = b;
    if (!b->title || !create_shell(b))
    {
        error_set("the Wayland connection broke while the window was being created");
        backend_destroy(b);
        return NULL;
    }

    b->egl_window = wl_egl_window_create(b->surface, b->width, b->height);
    if (b->egl_window)
        b->egl_surface = eglCreateWindowSurface(g.egl, config, (EGLNativeWindowType)b->egl_window, NULL);
    if (b->egl_surface == EGL_NO_SURFACE || !eglMakeCurrent(g.egl, b->egl_surface, b->egl_surface, b->context))
    {
        error_set("cannot create the EGL surface of the window");
        backend_destroy(b);
        return NULL;
    }
    /* EGL's own default is 1; the pacing is backend_swap's (see there). */
    eglSwapInterval(g.egl, 0);
    b->vsync = cfg->vsync;
    return b;
}

void backend_destroy(BackendWindow *b)
{
    if (!b)
        return;
    /* Leave another window's context current, unless it draws to this window. */
    if (b->egl_surface != EGL_NO_SURFACE && (eglGetCurrentContext() == b->context ||
                                             eglGetCurrentSurface(EGL_DRAW) == b->egl_surface))
        eglMakeCurrent(g.egl, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    if (b->egl_surface)
        eglDestroySurface(g.egl, b->egl_surface);
    if (b->context)
        eglDestroyContext(g.egl, b->context);
    if (b->egl_window)
        wl_egl_window_destroy(b->egl_window);
    for (BackendWindow **p = &g.windows; *p; p = &(*p)->next)
    {
        if (*p == b)
        {
            *p = b->next;
            break;
        }
    }
    if (g.keyboard_focus == b)
    {
        g.keyboard_focus = NULL;
        g.repeat_key = 0;
    }
    if (g.dnd_window == b)
        g.dnd_window = NULL;
    if (g.pointer_focus == b)
        g.pointer_focus = NULL;
    decor_destroy(b);
    unlock_pointer(b);
    destroy_shell(b);
    if (b->frame_cb)
        wl_callback_destroy(b->frame_cb);
    if (b->surface)
        wl_surface_destroy(b->surface);
    free(b->title);
    free(b->queue);
    free(b);
}

/* ========================================================================== */
/*  event pump                                                                */
/* ========================================================================== */

/* Read what the compositor sent, waiting up to timeout_ms for it. */
static void dispatch(int timeout_ms)
{
    while (wl_display_prepare_read(g.display) != 0)
        wl_display_dispatch_pending(g.display);

    if (wl_display_flush(g.display) < 0 && errno != EAGAIN)
    {
        wl_display_cancel_read(g.display);
        return;
    }
    struct pollfd pfd = {.fd = wl_display_get_fd(g.display), .events = POLLIN};
    if (poll(&pfd, 1, timeout_ms) > 0)
        wl_display_read_events(g.display);
    else
        wl_display_cancel_read(g.display);
    wl_display_dispatch_pending(g.display);
}

/* ---- sleeping until the compositor, a gamepad or platform_wake has something (platform_wait_events) ---- */

#define WAIT_PADS 40 /* the descriptors of the gamepads and joysticks, and the one that watches /dev/input */

/* Whether a listener has raised an event that some window's pump has not handed to the core yet. */
static bool events_queued(void)
{
    for (const BackendWindow *w = g.windows; w; w = w->next)
        if (w->queue_n > 0)
            return true;
    return false;
}

/* The protocol libwayland prescribes for a thread that waits on the connection: prepare_read says nobody else is about to
   read (if it fails, what is already read is dispatched first), the output is flushed, poll, then read_events or cancel_read
   exactly once. Everything dispatched here only fills the windows' queues (the listeners do nothing else), so the events
   are still the pump's to hand to the core, and the wait also answers a ping of the compositor while it sleeps. The queues are
   looked at after every dispatch: an event that arrives together with the one that ends a frame callback is already in
   libwayland's buffer and the socket is quiet, so poll alone would sleep through it. */
static bool wait_events(int64_t timeout_ns)
{
    int64_t limit = timeout_ns;
    if (g.repeat_key && g.keyboard_focus && g.repeat_rate > 0)
    {
        /* the compositor sends no repeats: the pump makes them, so the sleep ends when the next is due (false: the pump
           does it, no event is waiting yet) */
        double due = g.repeat_next - now_ms();
        int64_t d = due > 0 ? (int64_t)(due * 1e6) : 0;
        if (limit < 0 || d < limit)
            limit = d;
    }
    const int64_t start = (int64_t)time_nanos();
    for (;;)
    {
        if (g.frame_woke)
        {
            g.frame_woke = false;
            return true;
        }
        if (g.lost || wl_display_get_error(g.display) != 0 || events_queued())
            return true; /* a broken connection is told to each window by the pump */
        while (wl_display_prepare_read(g.display) != 0)
            wl_display_dispatch_pending(g.display);
        if (events_queued())
        {
            wl_display_cancel_read(g.display);
            return true;
        }
        bool want_out = false;
        if (wl_display_flush(g.display) < 0)
        {
            if (errno != EAGAIN)
            {
                wl_display_cancel_read(g.display);
                return true; /* the pump reports the lost connection */
            }
            want_out = true; /* the socket is full: wait until it takes more, and read meanwhile */
        }
        int64_t left = -1;
        if (limit >= 0)
        {
            left = limit - ((int64_t)time_nanos() - start);
            if (left < 0)
                left = 0;
        }
        struct pollfd fds[2 + WAIT_PADS + WSEL_SEND_MAX];
        int pad_fds[WAIT_PADS], n = 0;
        fds[n++] = (struct pollfd){.fd = wl_display_get_fd(g.display), .events = (short)(POLLIN | (want_out ? POLLOUT : 0))};
        int wake = core_wake_fd();
        if (wake >= 0)
            fds[n++] = (struct pollfd){.fd = wake, .events = POLLIN};
        const int first_pad = n;
        int pads = gamepad_wait_fds(pad_fds, WAIT_PADS);
        for (int i = 0; i < pads; i++)
            fds[n++] = (struct pollfd){.fd = pad_fds[i], .events = POLLIN};
        const int pad_end = n;
        int ms = (int)core_wait_ms(left);
        if (g.send_n)
        {
            /* the readers of what we offer: woken when a pipe takes more, and for the deadline of the slowest */
            n += sel_send_pollfds(fds + n, WSEL_SEND_MAX);
            int64_t next = sel_send_next_ms();
            if (next >= 0 && (ms < 0 || next < ms))
                ms = (int)next;
        }
        int r = poll(fds, (nfds_t)n, ms);
        if (r < 0)
        {
            wl_display_cancel_read(g.display);
            return false; /* EINTR: a signal; the caller may have a flag to look at */
        }
        if (r > 0 && (fds[0].revents & (POLLIN | POLLHUP | POLLERR)))
            wl_display_read_events(g.display); /* a failure is the connection's error, seen at the top of the loop */
        else
            wl_display_cancel_read(g.display);
        wl_display_dispatch_pending(g.display);
        if (g.send_n)
            sel_send_service(); /* served here, as the pump does: a program that only waits is still a clipboard owner */
        if (r > 0)
        {
            bool woke = wake >= 0 && (fds[1].revents & POLLIN) && core_wake_take();
            bool pad = false;
            for (int i = first_pad; i < pad_end; i++)
                pad |= fds[i].revents != 0;
            if (woke || pad)
                return true;
        }
        if (events_queued())
            return true;
        if (g.frame_woke)
            continue;
        if (limit >= 0 && (int64_t)time_nanos() - start >= limit)
            return false;
    }
}

/* The listeners the dispatch runs call the application's code (the hit test of a window with its own title bar): a program
   that destroys the window there must wait until the dispatch is over, here as in the pump (see platform.h). */
bool backend_wait_events(int64_t timeout_ns)
{
    core_scope_enter();
    bool r = wait_events(timeout_ns);
    core_scope_leave();
    return r;
}

void backend_wake(void)
{
}

void backend_pump_events(BackendWindow *b, Core *core)
{
    dispatch(0);
    if (g.send_n)
        sel_send_service(); /* the readers of what we offer: a pipe that was full takes more */

    if (!g.lost && wl_display_get_error(g.display) != 0)
    {
        g.lost = true;
        log_error("Wayland: the connection to the compositor broke (error %d)", wl_display_get_error(g.display));
        Event e = {.type = EVENT_WINDOW_CLOSE};
        push(b, &e);
    }

    repeat_keys(b);

    /* A hook may reach back into the backend, so the queue can grow underneath. */
    for (int i = 0; i < b->queue_n; i++)
    {
        Event e = b->queue[i];
        if (e.type == EVENT_CHAR)
            core_push_char(core, e.data.codepoint);
        else
            core_push_event(core, &e);
    }
    b->queue_n = 0;
}

/* ========================================================================== */
/*  GL context glue                                                           */
/* ========================================================================== */

static void frame_done(void *data, struct wl_callback *cb, uint32_t time)
{
    BackendWindow *b = data;
    (void)time;
    wl_callback_destroy(cb);
    b->frame_cb = NULL;
    if (b->frame_awaited)
        g.frame_woke = true;
    b->frame_awaited = false;
}

static const struct wl_callback_listener frame_listener = {
    .done = frame_done,
};

/* The swap interval is done here, not by EGL: Mesa's swap with an interval waits
   for the compositor's frame callback without a limit, and a minimized or covered
   window never gets one, so the loop would stop inside the swap and the pings go
   unanswered. Waiting here keeps the connection served, and gives up after a
   moment: such a window then runs slowly instead of not at all. */
#define FRAME_WAIT_MS 50
/* A window whose frame callback does not come (covered, minimized) is drawn this often by a loop that asks backend_frame_ready. */
#define COVERED_FRAME_MS 1000

bool backend_frame_ready(BackendWindow *b)
{
    if (b->render != RENDER_GL || !b->visible || !b->vsync || !b->frame_cb)
        return true;
    dispatch(0);
    if (!b->frame_cb || now_ms() - b->frame_asked_at >= COVERED_FRAME_MS)
        return true;
    b->frame_awaited = true;
    return false;
}

static void swap(BackendWindow *b, const EGLint *damage)
{
    if (b->render != RENDER_GL || !b->visible)
        return;

    if (b->vsync)
    {
        double deadline = now_ms() + FRAME_WAIT_MS;
        if (b->frame_cb && now_ms() - b->frame_asked_at >= COVERED_FRAME_MS)
            deadline = 0; /* (nobody is looking: waiting longer brings nothing) */
        for (double left = deadline - now_ms(); b->frame_cb && left > 0; left = deadline - now_ms())
            dispatch((int)left + 1);
        if (!b->frame_cb)
        {
            b->frame_asked_at = now_ms();
            b->frame_cb = wl_surface_frame(b->surface);
            wl_callback_add_listener(b->frame_cb, &frame_listener, b);
        }
    }
    decor_flush(b);
    if (damage && g.egl_swap_damage)
        g.egl_swap_damage(g.egl, b->egl_surface, (EGLint *)damage, 1);
    else
        eglSwapBuffers(g.egl, b->egl_surface);
}

void backend_swap(BackendWindow *b)
{
    swap(b, NULL);
}

int backend_buffer_age(BackendWindow *b)
{
    EGLint age = 0;
    if (b->render != RENDER_GL || !b->visible || !g.egl_buffer_age || !eglQuerySurface(g.egl, b->egl_surface, EGL_BUFFER_AGE_EXT, &age))
        return 0;
    return age;
}

void backend_swap_damage(BackendWindow *b, int x, int y, int w, int h)
{
    const EGLint rect[4] = {x, y, w, h};
    swap(b, rect);
}

void backend_make_current(BackendWindow *b)
{
    if (b->render == RENDER_GL)
        eglMakeCurrent(g.egl, b->egl_surface, b->egl_surface, b->context);
}

void backend_make_current_on(BackendWindow *target, BackendWindow *context)
{
    if (target->render == RENDER_GL && context->render == RENDER_GL)
        eglMakeCurrent(g.egl, target->egl_surface, target->egl_surface, context->context);
}

void backend_set_vsync(BackendWindow *b, bool on)
{
    b->vsync = on;
}

void *backend_gl_proc_address(const char *name)
{
    return (void *)eglGetProcAddress(name);
}

BackendGLWorker *backend_gl_worker_create(BackendWindow *b)
{
    (void)b;
    return NULL;
}
bool backend_gl_worker_make_current(BackendGLWorker *worker, bool current)
{
    (void)worker;
    (void)current;
    return false;
}
void backend_gl_worker_destroy(BackendGLWorker *worker)
{
    (void)worker;
}

/* ========================================================================== */
/*  geometry and state                                                        */
/* ========================================================================== */

void backend_get_size(BackendWindow *b, int *w, int *h)
{
    if (w)
        *w = b->width;
    if (h)
        *h = b->height;
}

/* A client sets the size of a floating window by attaching a buffer of that size;
   the resize reaches the compositor with the next swap. */
void backend_set_size(BackendWindow *b, int w, int h)
{
    if (w > 0 && h > 0 && !b->maximized && !b->fullscreen)
        apply_size(b, w, h);
}

void backend_get_fb_size(BackendWindow *b, int *w, int *h)
{
    if (w)
        *w = b->width;
    if (h)
        *h = b->height;
}

/* Wayland tells a client nothing about where its window is. */
void backend_get_pos(BackendWindow *b, int *x, int *y)
{
    (void)b;
    if (x)
        *x = 0;
    if (y)
        *y = 0;
}

void backend_set_pos(BackendWindow *b, int x, int y)
{
    (void)b;
    (void)x;
    (void)y;
}

float backend_content_scale(BackendWindow *b)
{
    (void)b;
    return 1.0f;
}

/* A copy of the title cut to what one Wayland message holds: the connection carries 4096 bytes a message, and a longer one
   (a title of 4 KB) is not sent, it breaks the connection (error 7, E2BIG) and every window of the program with it. The
   cut is made on a character boundary. */
#define WL_TITLE_MAX 4000

static char *title_copy(const char *title)
{
    if (!title)
        title = "";
    size_t n = strlen(title);
    if (n > WL_TITLE_MAX)
    {
        n = WL_TITLE_MAX;
        while (n > 0 && ((unsigned char)title[n] & 0xC0) == 0x80)
            n--;
    }
    char *copy = malloc(n + 1);
    if (copy)
    {
        memcpy(copy, title, n);
        copy[n] = 0;
    }
    return copy;
}

void backend_set_title(BackendWindow *b, const char *title)
{
    char *copy = title_copy(title);
    if (!copy)
        return;
    if (b->title && strcmp(b->title, copy) != 0)
        b->decor_dirty = true; /* drawn on the bar, by the next swap */
    free(b->title);
    b->title = copy;
    if (b->toplevel)
        xdg_toplevel_set_title(b->toplevel, b->title);
}

void backend_set_size_limits(BackendWindow *b, int minw, int minh, int maxw, int maxh)
{
    b->min_w = minw > 0 ? minw : 0;
    b->min_h = minh > 0 ? minh : 0;
    b->max_w = maxw > 0 ? maxw : 0;
    b->max_h = maxh > 0 ? maxh : 0;
    if (!b->toplevel)
        return;
    apply_limits(b);
    wl_surface_commit(b->surface); /* the limits are double-buffered state */
}

/* ========================================================================== */
/*  window state                                                              */
/* ========================================================================== */

/* The compositor never says a window is minimized, so there is no event and no
   flag for it; the request is all a client can make, and there is no way back
   from a client either (activation needs a token, see request_attention). */
void backend_minimize(BackendWindow *b)
{
    if (b->toplevel)
        xdg_toplevel_set_minimized(b->toplevel);
}

void backend_maximize(BackendWindow *b)
{
    b->want_maximized = true;
    if (b->toplevel)
        xdg_toplevel_set_maximized(b->toplevel);
}

void backend_restore(BackendWindow *b)
{
    b->want_maximized = false;
    if (b->toplevel)
        xdg_toplevel_unset_maximized(b->toplevel);
}

/* A toplevel has no mapped state of its own: hiding it takes its shell objects
   away and attaches nothing, showing it makes them again and waits for the
   compositor to configure the window anew. */
void backend_hide(BackendWindow *b)
{
    if (!b->visible)
        return;
    destroy_shell(b);
    if (b->frame_cb)
    {
        wl_callback_destroy(b->frame_cb);
        b->frame_cb = NULL;
    }
    wl_surface_attach(b->surface, NULL, 0, 0);
    wl_surface_commit(b->surface);
    b->visible = false;
    if (b->focused)
    {
        b->focused = false;
        Event e = {.type = EVENT_WINDOW_FOCUS};
        push(b, &e);
    }
}

/* A window comes back on a wl_surface of its own, with a new wl_egl_window and EGL
   surface. A new role on the surface the old one had gives the compositor the same
   surface to show twice while it is still playing the closing of the first: GNOME
   Shell 46 asserts in clutter_actor_insert_child_at_index and then dies with
   SIGSEGV in its destroy animation (reproduced with test_hide_show), and with it
   the whole session. Nothing the compositor holds has been told about this one.
   The window stays hidden, on its old objects, when any step fails. */
static bool show_on_new_surface(BackendWindow *b)
{
    struct wl_surface *surface = wl_compositor_create_surface(g.compositor);
    if (!surface)
        return false;

    unlock_pointer(b); /* it is bound to the surface that goes away */
    decor_destroy(b);
    b->hover_button = b->press_button = TB_NONE;

    struct wl_surface *old_surface = b->surface;
    struct wl_egl_window *old_window = b->egl_window;
    EGLSurface old_egl = b->egl_surface;
    b->surface = surface;
    b->egl_window = NULL; /* the configure that comes is the new one's */
    b->egl_surface = EGL_NO_SURFACE;

    EGLSurface egl = EGL_NO_SURFACE;
    if (create_shell(b))
    {
        b->egl_window = wl_egl_window_create(surface, b->width, b->height);
        if (b->egl_window)
            egl = eglCreateWindowSurface(g.egl, b->config, (EGLNativeWindowType)b->egl_window, NULL);
    }
    if (egl == EGL_NO_SURFACE)
    {
        if (b->egl_window)
            wl_egl_window_destroy(b->egl_window);
        destroy_shell(b);
        wl_surface_destroy(surface);
        b->surface = old_surface;
        b->egl_window = old_window;
        b->egl_surface = old_egl;
        return false;
    }
    b->egl_surface = egl;

    /* What the context draws to moves along; the swap interval is the surface's own. */
    EGLContext cur = eglGetCurrentContext();
    EGLSurface draw = eglGetCurrentSurface(EGL_DRAW);
    EGLSurface read = eglGetCurrentSurface(EGL_READ);
    if (eglMakeCurrent(g.egl, egl, egl, b->context))
        eglSwapInterval(g.egl, 0);
    if (cur != EGL_NO_CONTEXT)
        eglMakeCurrent(g.egl, draw == old_egl ? egl : draw, read == old_egl ? egl : read, cur);
    else
        eglMakeCurrent(g.egl, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);

    eglDestroySurface(g.egl, old_egl);
    if (old_window)
        wl_egl_window_destroy(old_window);
    wl_surface_destroy(old_surface);

    if (b->mouse_mode == MOUSE_MODE_CAPTURED)
        lock_pointer(b);
    return true;
}

void backend_show(BackendWindow *b)
{
    if (b->visible)
        return;
    if (!show_on_new_surface(b))
    {
        log_error("Wayland: cannot show the window again");
        return;
    }
    b->visible = true;
    b->decor_dirty = true; /* the geometry went with the old shell */
}

void backend_set_mode(BackendWindow *b, WindowMode mode, int monitor)
{
    (void)monitor; /* the compositor picks the output until the monitors are known */
    b->mode = mode;
    if (!b->toplevel)
        return;
    if (mode != WINDOW_WINDOWED)
        xdg_toplevel_set_fullscreen(b->toplevel, NULL);
    else
        xdg_toplevel_unset_fullscreen(b->toplevel);
}

WindowMode backend_get_mode(BackendWindow *b)
{
    return b->mode;
}

bool backend_get_flag(BackendWindow *b, int flag)
{
    switch (flag)
    {
    case WIN_FLAG_FOCUSED:
        return b->focused;
    case WIN_FLAG_MAXIMIZED:
        return b->maximized;
    case WIN_FLAG_VISIBLE:
        return b->visible;
    case WIN_FLAG_HOVERED:
        return b->hovered;
    }
    return false;
}

/* ========================================================================== */
/*  not there yet                                                             */
/* ========================================================================== */

void backend_focus(BackendWindow *b) { (void)b; }
void backend_request_attention(BackendWindow *b) { (void)b; }

void backend_set_icon(BackendWindow *b, int w, int h, const uint8_t *rgba)
{
    (void)b; (void)w; (void)h; (void)rgba;
}

void backend_set_opacity(BackendWindow *b, float a) { (void)b; (void)a; }
void backend_set_always_on_top(BackendWindow *b, bool on) { (void)b; (void)on; }
void backend_set_decorated(BackendWindow *b, bool on)
{
    b->decorated = on;
#ifdef ZEN_WL_XDG_DECORATION
    if (b->xdg_deco)
        zxdg_toplevel_decoration_v1_set_mode(b->xdg_deco, on ? ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE
                                                             : ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE);
#endif
    b->csd = wants_own_frame(b);
    b->decor_dirty = true;
    if (b->visible && b->xdg_surface)
        decor_flush_now(b);
}

void backend_set_hit_test(BackendWindow *b, PlatformWindow *w, HitTestFunc fn, void *user)
{
    b->hit_cb = fn;
    b->hit_w = w;
    b->hit_user = user;
    if (!fn && b->hit_cursor >= 0)
    {
        b->hit_cursor = -1;
        apply_cursor(b);
    }
}

void *backend_native_handle(BackendWindow *b, NativeHandleType type)
{
    switch (type)
    {
    case NATIVE_DISPLAY:
        return g.display;
    case NATIVE_WINDOW:
        return b->surface;
    case NATIVE_GL_CONTEXT:
        return b->context;
    }
    return NULL;
}

const char *const *backend_vulkan_extensions(uint32_t *count)
{
    *count = 0;
    return NULL;
}

bool backend_vulkan_create_surface(BackendWindow *b, void *instance, const void *allocator, uint64_t *out_surface)
{
    (void)b; (void)instance; (void)allocator; (void)out_surface;
    return error_set("Vulkan is not supported by the Wayland backend yet");
}

bool backend_lock_pixels(BackendWindow *b, Framebuffer *out)
{
    (void)b; (void)out;
    return false;
}

void backend_present_pixels(BackendWindow *b) { (void)b; }

void backend_set_live_callback(BackendWindow *b, PlatformWindow *w, FrameCallback cb, void *user)
{
    (void)b; (void)w; (void)cb; (void)user;
}

int backend_lock_state(void)
{
    int locks = 0;
    if (!g.xkb_state)
        return 0;
    if (xkb_state_mod_index_is_active(g.xkb_state, g.mod_caps, XKB_STATE_MODS_LOCKED) > 0)
        locks |= KEYMOD_CAPS_LOCK;
    if (xkb_state_mod_index_is_active(g.xkb_state, g.mod_num, XKB_STATE_MODS_LOCKED) > 0)
        locks |= KEYMOD_NUM_LOCK;
    return locks;
}

void backend_set_text_input(BackendWindow *b, bool on) { (void)b; (void)on; }

void backend_set_text_input_rect(BackendWindow *b, int x, int y, int w, int h)
{
    (void)b; (void)x; (void)y; (void)w; (void)h;
}

/* ========================================================================== */
/*  the selections: CLIPBOARD and PRIMARY                                     */
/* ========================================================================== */

/* What the protocols give a client, and what this code does with it.
 *
 *  - There is no hidden owner window as on X11: the selection belongs to a wl_data_source (a zwp_primary_selection_source_v1
 *    for PRIMARY) that the client made, and a source is tied to the connection, not to a window. Destroying the window that
 *    took part in the copy leaves the selection where it was; it goes when the connection does (platform_shutdown or the end
 *    of the process). The protocols have nothing like a clipboard manager that could keep it after that: a program that
 *    wants the text to outlive it has to hand it to one of the optional manager protocols (wlr-data-control,
 *    ext-data-control) or to a helper such as wl-clipboard, and the library does neither.
 *  - A selection is taken with the serial of a recent input event of this client (g.serial: the last key, button or focus
 *    change), and a compositor takes it only for the client whose surface has the keyboard focus. When it does not, it
 *    ignores the request (GNOME) or sends `cancelled` to the source at once (wlroots, KDE); the call has returned true by
 *    then, because the protocol has no answer to a request. The platform keeps its own copy and answers reads of it as the
 *    owner does, so the program sees its text; another program does not.
 *  - What another program offers reaches only a client with the keyboard focus (the compositor sends `selection` when the
 *    focus arrives). A program that never had the focus reads nothing.
 *  - A read is the other program writing into a pipe, and the end of the data is the pipe closing: nothing tells a text
 *    that was cut short (the owner died) from one that was whole. A PNG that was cut fails to decode, which is the check.
 *  - What we write is written from the event loop, in pipes that never block (sel_send_service), so a reader that stops
 *    reading holds nobody up: its transfer is dropped after a deadline.
 *  - The types: text goes out under text/plain;charset=utf-8, text/plain, UTF8_STRING, TEXT (UTF-8 all) and STRING
 *    (Latin-1, with ? for what does not fit); it comes in from the first of these an owner lists. Any other type goes out
 *    and comes in under its own name.
 */

static const char *const text_mimes[] = {"text/plain;charset=utf-8", "text/plain", "UTF8_STRING", "TEXT", "STRING"};
#define TEXT_MIME_COUNT 5
#define TEXT_STRING 4                   /* the Latin-1 one */
static const char *const text_read_order[] = {"text/plain;charset=utf-8", "UTF8_STRING", "text/plain", "TEXT", "STRING"};
#define SEL_READ_LIMIT (512u << 20)     /* a bigger content is refused (the same limit as X11's) */
#define SEL_STEP_MS 1000                /* wait for the owner, per step */
#define SEL_BASE_MS 10000               /* the whole transfer: this and 4 ms for every KB that has arrived */
#define SEL_DEAD_MS 10000               /* how long an owner that did not answer is not asked again */

/* ---- the calls whose names differ between the two protocols ---- */

static void *sel_create_source_proxy(int sel)
{
    if (sel == WSEL_CLIPBOARD)
        return g.data_manager ? (void *)wl_data_device_manager_create_data_source(g.data_manager) : NULL;
#ifdef ZEN_WL_PRIMARY
    return g.primary_manager ? (void *)zwp_primary_selection_device_manager_v1_create_source(g.primary_manager) : NULL;
#else
    return NULL;
#endif
}

static void sel_source_offer_proxy(int sel, void *src, const char *mime)
{
    if (sel == WSEL_CLIPBOARD)
        wl_data_source_offer(src, mime);
#ifdef ZEN_WL_PRIMARY
    else
        zwp_primary_selection_source_v1_offer(src, mime);
#endif
}

static void sel_source_destroy_proxy(int sel, void *src)
{
    if (sel == WSEL_CLIPBOARD)
        wl_data_source_destroy(src);
#ifdef ZEN_WL_PRIMARY
    else
        zwp_primary_selection_source_v1_destroy(src);
#endif
}

static void sel_set_selection_proxy(int sel, void *src, uint32_t serial)
{
    if (sel == WSEL_CLIPBOARD)
        wl_data_device_set_selection(g.sel[sel].device, src, serial);
#ifdef ZEN_WL_PRIMARY
    else
        zwp_primary_selection_device_v1_set_selection(g.sel[sel].device, src, serial);
#endif
}

static void sel_offer_receive_proxy(int sel, void *offer, const char *mime, int fd)
{
    if (sel == WSEL_CLIPBOARD)
        wl_data_offer_receive(offer, mime, fd);
#ifdef ZEN_WL_PRIMARY
    else
        zwp_primary_selection_offer_v1_receive(offer, mime, fd);
#endif
}

static void sel_offer_destroy_proxy(int sel, void *offer)
{
    if (sel == WSEL_CLIPBOARD)
        wl_data_offer_destroy(offer);
#ifdef ZEN_WL_PRIMARY
    else
        zwp_primary_selection_offer_v1_destroy(offer);
#endif
}

/* ---- content ---- */

static WlBlob *blob_new(const void *data, size_t size)
{
    WlBlob *b = malloc(sizeof *b + size + 1);
    if (!b)
        return NULL;
    b->refs = 1;
    b->size = size;
    if (size)
        memcpy(b->data, data, size); /* data is NULL only when the caller fills the bytes in itself */
    b->data[size] = 0;
    return b;
}

static WlBlob *blob_ref(WlBlob *b)
{
    b->refs++;
    return b;
}

static void blob_unref(WlBlob *b)
{
    if (b && --b->refs == 0)
        free(b);
}

/* UTF-8 narrowed to Latin-1 for STRING: a character above U+00FF, or a byte sequence that is not UTF-8, becomes a ? */
static WlBlob *blob_latin1(const WlBlob *utf8)
{
    WlBlob *out = blob_new(NULL, 0);
    WlBlob *wide = out ? realloc(out, sizeof *out + utf8->size + 1) : NULL;
    if (!wide)
    {
        free(out);
        return NULL;
    }
    out = wide;
    size_t n = 0;
    for (size_t i = 0; i < utf8->size;)
    {
        uint8_t c = utf8->data[i];
        if (c < 0x80)
        {
            out->data[n++] = c;
            i++;
        }
        else if ((c & 0xE0) == 0xC0 && i + 1 < utf8->size && (utf8->data[i + 1] & 0xC0) == 0x80)
        {
            uint32_t cp = (uint32_t)(c & 0x1F) << 6 | (utf8->data[i + 1] & 0x3F);
            out->data[n++] = cp <= 0xFF ? (uint8_t)cp : '?';
            i += 2;
        }
        else
        {
            out->data[n++] = '?';
            i++;
            while (i < utf8->size && (utf8->data[i] & 0xC0) == 0x80)
                i++; /* the rest of a longer character is one ? */
        }
    }
    out->data[n] = 0;
    out->size = n;
    return out;
}

static bool is_text_type(const char *mime)
{
    return clip_mime_equal(mime, CLIPBOARD_TEXT);
}

/* the content of a source for a type a reader asked for (a new reference), or NULL when it has none of that type */
static WlBlob *source_blob_for(const WlSource *s, const char *mime)
{
    for (int i = 0; i < s->n; i++)
    {
        const WlItem *it = &s->items[i];
        if (it->text)
        {
            for (int k = 0; k < TEXT_MIME_COUNT; k++)
                if (strcasecmp(mime, text_mimes[k]) == 0)
                    return k == TEXT_STRING ? blob_latin1(it->blob) : blob_ref(it->blob);
        }
        else if (strcmp(mime, it->mime) == 0)
            return blob_ref(it->blob);
    }
    return NULL;
}

/* what the platform's own copy answers for an API type (CLIPBOARD_TEXT, or any other name) */
static const WlItem *source_item_for(const WlSource *s, const char *mime)
{
    for (int i = 0; i < s->n; i++)
        if (clip_mime_equal(s->items[i].mime, mime))
            return &s->items[i];
    return NULL;
}

static void source_free(WlSource *s)
{
    if (!s)
        return;
    if (s->proxy)
        sel_source_destroy_proxy(s->sel, s->proxy);
    for (int i = 0; i < s->n; i++)
    {
        free(s->items[i].mime);
        blob_unref(s->items[i].blob);
    }
    free(s);
}

static void offer_free(WlOffer *o)
{
    if (!o)
        return;
    sel_offer_destroy_proxy(o->sel, o->proxy);
    for (int i = 0; i < o->n; i++)
        free(o->mimes[i]);
    free(o);
}

/* the index in text_read_order of the best text type this offer lists, or -1 */
static int offer_text_rank(const WlOffer *o)
{
    int best = -1;
    for (int i = 0; i < o->n; i++)
        for (int k = 0; k < TEXT_MIME_COUNT; k++)
            if (strcasecmp(o->mimes[i], text_read_order[k]) == 0 && (best < 0 || k < best))
                best = k;
    return best;
}

/* the name to ask an owner for the API type `mime` under: the best text one, or the type under the owner's own spelling */
static const char *offer_wire_type(const WlOffer *o, const char *mime, bool *latin1)
{
    *latin1 = false;
    if (is_text_type(mime))
    {
        int k = offer_text_rank(o);
        if (k < 0)
            return NULL;
        *latin1 = strcmp(text_read_order[k], "STRING") == 0;
        return text_read_order[k];
    }
    for (int i = 0; i < o->n; i++)
        if (clip_mime_equal(o->mimes[i], mime))
            return o->mimes[i];
    return NULL;
}

/* ---- serving: what we offer ---- */

/* Fill the pipes of the readers as far as they take, without waiting: each is non-blocking, one that is full is left for the
   next pump or wait (which polls it for POLLOUT), a reader that went away or whose deadline came is closed. The deadline is
   the one of the read side: 10 s and 4 ms for every KB to send, from the moment the reader asked. A write to a pipe whose
   reader has gone raises SIGPIPE, which is blocked for the time of the writes and then taken, so that it never reaches the
   program. */
static void sel_send_service(void)
{
    if (g.send_n == 0)
        return;
    sigset_t block, old;
    sigemptyset(&block);
    sigaddset(&block, SIGPIPE);
    pthread_sigmask(SIG_BLOCK, &block, &old);
    bool broken = false;
    const double now = now_ms();
    for (int i = 0; i < g.send_n;)
    {
        WlSend *t = &g.send[i];
        bool done = false;
        while (t->off < t->blob->size)
        {
            ssize_t w = write(t->fd, t->blob->data + t->off, t->blob->size - t->off);
            if (w > 0)
                t->off += (size_t)w;
            else if (w < 0 && errno == EINTR)
                continue;
            else if (w == 0 || (w < 0 && errno == EAGAIN))
                break; /* full: the reader has not taken what is there */
            else
            {
                done = broken = true; /* the reader closed its end */
                break;
            }
        }
        if (t->off >= t->blob->size || now >= t->deadline)
            done = true;
        if (done)
        {
            close(t->fd);
            blob_unref(t->blob);
            *t = g.send[--g.send_n];
        }
        else
            i++;
    }
    if (broken)
    {
        const struct timespec none = {0, 0};
        sigtimedwait(&block, NULL, &none); /* the one our write raised: it does not fire when the mask is restored */
    }
    pthread_sigmask(SIG_SETMASK, &old, NULL);
}

static int sel_send_pollfds(struct pollfd *out, int max)
{
    int n = 0;
    for (int i = 0; i < g.send_n && n < max; i++)
        out[n++] = (struct pollfd){.fd = g.send[i].fd, .events = POLLOUT};
    return n;
}

/* ms until the first deadline of a reader being served, 0 if it has passed, -1 when there is none */
static int64_t sel_send_next_ms(void)
{
    if (g.send_n == 0)
        return -1;
    double first = g.send[0].deadline;
    for (int i = 1; i < g.send_n; i++)
        if (g.send[i].deadline < first)
            first = g.send[i].deadline;
    double left = first - now_ms();
    return left <= 0 ? 0 : (int64_t)left + 1;
}

/* A reader wants a type of what we offer: the compositor hands us the write end of its pipe. */
static void sel_source_send(WlSource *s, const char *mime, int fd)
{
    WlBlob *blob = source_blob_for(s, mime);
    if (!blob || g.send_n == WSEL_SEND_MAX)
    {
        blob_unref(blob);
        close(fd); /* a type we do not have, or too many readers at once: the reader sees the end at once */
        return;
    }
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    g.send[g.send_n++] = (WlSend){fd, blob, 0, now_ms() + SEL_BASE_MS + (double)blob->size / 256.0};
    sel_send_service(); /* what a pipe takes at once (all of a short text) goes now */
}

/* Another program took the selection, or the compositor does not want ours: what we offered is not wanted any more. */
static void sel_source_cancelled(WlSource *s)
{
    WlSel *sel = &g.sel[s->sel];
    const int which = s->sel;
    if (sel->own == s)
    {
        sel->own = NULL;
        core_selection_lost(which);
    }
    source_free(s);
}

/* ---- what another program offers ---- */

static void sel_offer_type(WlOffer *o, const char *mime)
{
    if (o->n >= WSEL_MIMES_MAX || strlen(mime) > WSEL_MIME_LEN)
        return;
    o->mimes[o->n] = strdup(mime);
    if (o->mimes[o->n])
        o->n++;
}

/* the compositor made an offer: its types follow, and a `selection` event says whether it is the selection */
static WlOffer *sel_new_offer(int sel, void *proxy)
{
    WlOffer *o = calloc(1, sizeof *o);
    if (!o)
    {
        sel_offer_destroy_proxy(sel, proxy);
        return NULL;
    }
    o->proxy = proxy;
    o->sel = sel;
    offer_free(g.sel[sel].pending); /* one that was never selected */
    g.sel[sel].pending = o;
    return o;
}

static void sel_selection_event(int sel, void *proxy)
{
    WlSel *s = &g.sel[sel];
    WlOffer *o = proxy ? wl_proxy_get_user_data(proxy) : NULL;
    if (o == s->pending)
        s->pending = NULL;
    if (s->offer != o)
        offer_free(s->offer);
    s->offer = o;
}

/* ---- wl_data_device (CLIPBOARD; the drags are taken by the dnd_* handlers above) ---- */

static void data_offer_offer(void *data, struct wl_data_offer *offer, const char *mime)
{
    (void)offer;
    sel_offer_type(data, mime);
}

static void data_offer_source_actions(void *data, struct wl_data_offer *offer, uint32_t actions)
{
    (void)data, (void)offer, (void)actions;
}

static void data_offer_action(void *data, struct wl_data_offer *offer, uint32_t action)
{
    (void)data, (void)offer, (void)action;
}

static const struct wl_data_offer_listener data_offer_listener = {
    .offer = data_offer_offer,
    .source_actions = data_offer_source_actions,
    .action = data_offer_action,
};

static void data_source_target(void *data, struct wl_data_source *src, const char *mime)
{
    (void)data, (void)src, (void)mime;
}

static void data_source_send(void *data, struct wl_data_source *src, const char *mime, int32_t fd)
{
    (void)src;
    sel_source_send(data, mime, fd);
}

static void data_source_cancelled(void *data, struct wl_data_source *src)
{
    (void)src;
    sel_source_cancelled(data);
}

static void data_source_dnd_drop_performed(void *data, struct wl_data_source *src)
{
    (void)data, (void)src;
}

static void data_source_dnd_finished(void *data, struct wl_data_source *src)
{
    (void)data, (void)src;
}

static void data_source_action(void *data, struct wl_data_source *src, uint32_t action)
{
    (void)data, (void)src, (void)action;
}

static const struct wl_data_source_listener data_source_listener = {
    .target = data_source_target,
    .send = data_source_send,
    .cancelled = data_source_cancelled,
    .dnd_drop_performed = data_source_dnd_drop_performed,
    .dnd_finished = data_source_dnd_finished,
    .action = data_source_action,
};

static void data_device_data_offer(void *data, struct wl_data_device *dev, struct wl_data_offer *offer)
{
    (void)data, (void)dev;
    WlOffer *o = sel_new_offer(WSEL_CLIPBOARD, offer);
    if (o)
        wl_data_offer_add_listener(offer, &data_offer_listener, o);
}

static void data_device_selection(void *data, struct wl_data_device *dev, struct wl_data_offer *offer)
{
    (void)data, (void)dev;
    sel_selection_event(WSEL_CLIPBOARD, offer);
}

static const struct wl_data_device_listener data_device_listener = {
    .data_offer = data_device_data_offer,
    .enter = dnd_device_enter,
    .leave = dnd_device_leave,
    .motion = dnd_device_motion,
    .drop = dnd_device_drop,
    .selection = data_device_selection,
};

/* ---- zwp_primary_selection ---- */

#ifdef ZEN_WL_PRIMARY
static void primary_offer_offer(void *data, struct zwp_primary_selection_offer_v1 *offer, const char *mime)
{
    (void)offer;
    sel_offer_type(data, mime);
}

static const struct zwp_primary_selection_offer_v1_listener primary_offer_listener = {.offer = primary_offer_offer};

static void primary_source_send(void *data, struct zwp_primary_selection_source_v1 *src, const char *mime, int32_t fd)
{
    (void)src;
    sel_source_send(data, mime, fd);
}

static void primary_source_cancelled(void *data, struct zwp_primary_selection_source_v1 *src)
{
    (void)src;
    sel_source_cancelled(data);
}

static const struct zwp_primary_selection_source_v1_listener primary_source_listener = {
    .send = primary_source_send,
    .cancelled = primary_source_cancelled,
};

static void primary_device_data_offer(void *data, struct zwp_primary_selection_device_v1 *dev,
                                      struct zwp_primary_selection_offer_v1 *offer)
{
    (void)data, (void)dev;
    WlOffer *o = sel_new_offer(WSEL_PRIMARY, offer);
    if (o)
        zwp_primary_selection_offer_v1_add_listener(offer, &primary_offer_listener, o);
}

static void primary_device_selection(void *data, struct zwp_primary_selection_device_v1 *dev,
                                     struct zwp_primary_selection_offer_v1 *offer)
{
    (void)data, (void)dev;
    sel_selection_event(WSEL_PRIMARY, offer);
}

static const struct zwp_primary_selection_device_v1_listener primary_device_listener = {
    .data_offer = primary_device_data_offer,
    .selection = primary_device_selection,
};
#endif

/* a device exists once its manager and the seat have been announced, in whichever order */
static void sel_try_devices(void)
{
    if (!g.seat)
        return;
    if (g.data_manager && !g.sel[WSEL_CLIPBOARD].device)
    {
        struct wl_data_device *dev = wl_data_device_manager_get_data_device(g.data_manager, g.seat);
        if (dev)
        {
            wl_data_device_add_listener(dev, &data_device_listener, NULL);
            g.sel[WSEL_CLIPBOARD].device = dev;
        }
    }
#ifdef ZEN_WL_PRIMARY
    if (g.primary_manager && !g.sel[WSEL_PRIMARY].device)
    {
        struct zwp_primary_selection_device_v1 *dev =
            zwp_primary_selection_device_manager_v1_get_device(g.primary_manager, g.seat);
        if (dev)
        {
            zwp_primary_selection_device_v1_add_listener(dev, &primary_device_listener, NULL);
            g.sel[WSEL_PRIMARY].device = dev;
        }
    }
#endif
}

static void sel_teardown(void)
{
    for (int i = 0; i < g.send_n; i++)
    {
        close(g.send[i].fd);
        blob_unref(g.send[i].blob);
    }
    g.send_n = 0;
    for (int k = 0; k < WSEL_COUNT; k++)
    {
        WlSel *s = &g.sel[k];
        if (s->offer != s->pending)
            offer_free(s->offer);
        offer_free(s->pending);
        source_free(s->own);
        s->offer = s->pending = NULL;
        s->own = NULL;
        if (!s->device)
            continue;
        if (k == WSEL_CLIPBOARD)
        {
            if (wl_proxy_get_version(s->device) >= WL_DATA_DEVICE_RELEASE_SINCE_VERSION)
                wl_data_device_release(s->device);
            else
                wl_data_device_destroy(s->device);
        }
#ifdef ZEN_WL_PRIMARY
        else
            zwp_primary_selection_device_v1_destroy(s->device);
#endif
        s->device = NULL;
    }
    if (g.data_manager)
        wl_data_device_manager_destroy(g.data_manager);
    g.data_manager = NULL;
#ifdef ZEN_WL_PRIMARY
    if (g.primary_manager)
        zwp_primary_selection_device_manager_v1_destroy(g.primary_manager);
    g.primary_manager = NULL;
#endif
}

/* ---- the calls of the backend interface, one set for both selections ---- */

/* Take the selection and offer `items` (copies). count 0 gives it up, when it is ours. */
static bool sel_set(int sel, const ClipboardItem *items, int count)
{
    WlSel *s = &g.sel[sel];
    if (!s->device)
        return error_set(sel == WSEL_CLIPBOARD ? "the compositor has no data device manager (wl_data_device_manager)"
                                               : "the compositor has no primary selection");
    if (count > WSEL_ITEMS_MAX)
        count = WSEL_ITEMS_MAX;
    if (count <= 0)
    {
        /* given up: the compositor is told when it is ours; a selection of another program is left alone */
        if (s->own)
        {
            sel_set_selection_proxy(sel, NULL, g.serial);
            source_free(s->own);
            s->own = NULL;
            wl_display_flush(g.display);
        }
        return true;
    }
    WlSource *src = calloc(1, sizeof *src);
    if (!src)
        return error_set("out of memory");
    src->sel = sel;
    for (int i = 0; i < count; i++)
    {
        WlItem *it = &src->items[src->n];
        const bool long_name = strlen(items[i].mime) > WSEL_MIME_LEN;
        it->mime = long_name ? NULL : strdup(items[i].mime);
        it->blob = it->mime ? blob_new(items[i].data, items[i].size) : NULL;
        if (!it->mime || !it->blob)
        {
            free(it->mime);
            it->mime = NULL;
            source_free(src);
            return error_set(long_name ? "the clipboard type name is too long" : "out of memory");
        }
        it->text = is_text_type(it->mime);
        src->n++;
    }
    src->proxy = sel_create_source_proxy(sel);
    if (!src->proxy)
    {
        source_free(src);
        return error_set("the compositor did not give a selection source");
    }
    for (int i = 0; i < src->n; i++)
    {
        if (src->items[i].text)
            for (int k = 0; k < TEXT_MIME_COUNT; k++)
                sel_source_offer_proxy(sel, src->proxy, text_mimes[k]);
        else
            sel_source_offer_proxy(sel, src->proxy, src->items[i].mime);
    }
    if (sel == WSEL_CLIPBOARD)
        wl_data_source_add_listener(src->proxy, &data_source_listener, src);
#ifdef ZEN_WL_PRIMARY
    else
        zwp_primary_selection_source_v1_add_listener(src->proxy, &primary_source_listener, src);
#endif
    /* the compositor takes a selection on the serial of a recent input event of this client, for the window with the focus */
    sel_set_selection_proxy(sel, src->proxy, g.serial);
    WlSource *old = s->own;
    s->own = src;
    source_free(old); /* replaced: the compositor cancels it, and its events are dropped once it is destroyed */
    wl_display_flush(g.display);
    return true;
}

static WlSel *sel_current(int sel)
{
    WlSel *s = &g.sel[sel];
    if (!s->device)
        return NULL;
    dispatch(0); /* what the compositor has said since the last frame: a selection taken, ours cancelled */
    return s;
}

static bool sel_has(int sel, const char *mime)
{
    WlSel *s = sel_current(sel);
    if (!s)
        return false;
    if (s->own)
        return source_item_for(s->own, mime) != NULL;
    bool latin1;
    return s->offer && offer_wire_type(s->offer, mime, &latin1) != NULL;
}

/* Read what another program offers: ask for the type through a pipe and read it while the program that owns it writes.
   The protections of the X11 read: one second per step, a deadline for the whole transfer, a limit on the size, and an
   owner that did not answer is not asked again for a while. */
static void *sel_read(WlOffer *o, const char *wire, bool latin1, size_t *size)
{
    if (now_ms() < o->dead_until)
        return NULL;
    int fds[2];
    if (pipe2(fds, O_CLOEXEC) != 0)
        return NULL;
    sel_offer_receive_proxy(o->sel, o->proxy, wire, fds[1]);
    close(fds[1]);
    if (wl_display_flush(g.display) < 0 && errno != EAGAIN)
    {
        close(fds[0]);
        return NULL;
    }
    uint8_t *all = malloc(4096 + 1);
    size_t have = 0, cap = 4096;
    const double start = now_ms();
    bool ok = all != NULL;
    while (ok)
    {
        if (now_ms() - start > SEL_BASE_MS + (double)have / 256.0)
        {
            o->dead_until = now_ms() + SEL_DEAD_MS;
            ok = false;
            break;
        }
        struct pollfd pfd = {.fd = fds[0], .events = POLLIN};
        int r = poll(&pfd, 1, SEL_STEP_MS);
        if (r == 0)
        {
            o->dead_until = now_ms() + SEL_DEAD_MS; /* neither data nor the end: it is not asked again for a while */
            ok = false;
            break;
        }
        if (r < 0)
        {
            if (errno == EINTR)
                continue;
            ok = false;
            break;
        }
        if (have == cap)
        {
            if (cap >= SEL_READ_LIMIT)
            {
                ok = false;
                break;
            }
            uint8_t *grown = realloc(all, cap * 2 + 1);
            if (!grown)
            {
                ok = false;
                break;
            }
            all = grown;
            cap *= 2;
        }
        ssize_t n = read(fds[0], all + have, cap - have);
        if (n > 0)
            have += (size_t)n;
        else if (n == 0)
            break; /* the end: the source closed its side */
        else if (errno != EINTR && errno != EAGAIN)
            ok = false;
    }
    close(fds[0]);
    if (!ok)
    {
        free(all);
        return NULL;
    }
    all[have] = '\0';
    if (latin1)
    {
        /* Latin-1 widened to UTF-8 */
        uint8_t *wide = malloc(have * 2 + 1);
        if (!wide)
        {
            free(all);
            return NULL;
        }
        size_t n = 0;
        for (size_t i = 0; i < have; i++)
        {
            if (all[i] < 0x80)
                wide[n++] = all[i];
            else
            {
                wide[n++] = (uint8_t)(0xC0 | (all[i] >> 6));
                wide[n++] = (uint8_t)(0x80 | (all[i] & 0x3F));
            }
        }
        wide[n] = '\0';
        free(all);
        all = wide;
        have = n;
    }
    *size = have;
    return all;
}

static void *sel_get(int sel, const char *mime, size_t *size)
{
    WlSel *s = sel_current(sel);
    if (!s)
        return NULL;
    if (s->own)
    {
        const WlItem *it = source_item_for(s->own, mime);
        if (!it)
            return NULL;
        uint8_t *copy = malloc(it->blob->size + 1);
        if (!copy)
            return NULL;
        memcpy(copy, it->blob->data, it->blob->size + 1);
        *size = it->blob->size;
        return copy;
    }
    if (!s->offer)
        return NULL;
    bool latin1;
    const char *wire = offer_wire_type(s->offer, mime, &latin1);
    return wire ? sel_read(s->offer, wire, latin1, size) : NULL;
}

bool backend_clipboard_set(const ClipboardItem *items, int count)
{
    return sel_set(WSEL_CLIPBOARD, items, count);
}

bool backend_clipboard_has(const char *mime)
{
    return sel_has(WSEL_CLIPBOARD, mime);
}

void *backend_clipboard_get(const char *mime, size_t *size)
{
    return sel_get(WSEL_CLIPBOARD, mime, size);
}

bool backend_primary_supported(void)
{
    return g.sel[WSEL_PRIMARY].device != NULL;
}

bool backend_primary_set(const char *utf8, size_t len)
{
    if (!g.sel[WSEL_PRIMARY].device)
        return false;
    const ClipboardItem item = {CLIPBOARD_TEXT, utf8, len};
    return sel_set(WSEL_PRIMARY, &item, utf8 && len ? 1 : 0);
}

void *backend_primary_get(size_t *size)
{
    return sel_get(WSEL_PRIMARY, CLIPBOARD_TEXT, size);
}

bool backend_selection_owned(int which)
{
    return which >= 0 && which < WSEL_COUNT && g.sel[which].own != NULL;
}

int backend_monitor_count(void)
{
    return 0;
}

bool backend_monitor_info(int index, MonitorInfo *out)
{
    (void)index; (void)out;
    return false;
}

/* Wayland has no global pointer position either. */
bool backend_mouse_global_position(int *x, int *y)
{
    (void)x; (void)y;
    return false;
}

void backend_run(BackendWindow *b, PlatformWindow *w, FrameCallback frame, void *user)
{
    (void)b;
    while (!window_should_close(w))
    {
        window_begin_frame(w);
        frame(w, user);
        window_swap(w);
    }
}
