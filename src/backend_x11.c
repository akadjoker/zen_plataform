/*
 * backend_x11.c - X11 + GLX backend. Creates the window and GL context, pumps the
 * Xlib event queue, and normalizes everything into core_push_event / core_push_char.
 * No input logic lives here; that is the core's job.
 *
 * Naming note: the public opaque type is PlatformWindow precisely so Xlib's
 * 'Window' (an XID) can be used here without a clash. In this file 'Window' is
 * always Xlib's; our per-window handle is BackendWindow.
 */
#include "core_internal.h"
#include "backend.h"
#include "error_internal.h"
#include "uri_list.h"
#include "vulkan_internal.h"
#include "mime_util.h"
#include "preedit.h"
#include "gamepad_internal.h"
#include "title_click.h"

#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/Xatom.h>
#include <X11/XKBlib.h>
/* XInput 2.2 gives real touch events. Only the header is needed at build time: libXi
   itself is opened at run time, so nothing new is linked. Without the header the
   backend simply has no touch input. */
#if defined(__has_include) && !defined(ZEN_NO_XI2)
#if __has_include(<X11/extensions/XInput2.h>)
#include <X11/extensions/XInput2.h>
#define ZEN_HAVE_XI2 1
#endif
#endif
#include <X11/keysym.h>
#include <X11/cursorfont.h>
#include <X11/extensions/Xrandr.h>
#include <X11/Xresource.h>
#include <GL/glx.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>

#include <limits.h>
#include <locale.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <errno.h>
#include <poll.h>
#include <sys/select.h>
#include <time.h>

typedef GLXContext (*glXCreateContextAttribsARBProc)(Display *, GLXFBConfig, GLXContext, Bool, const int *);
typedef void (*glXSwapIntervalEXTProc)(Display *, GLXDrawable, int);
typedef int (*glXSwapIntervalMESAProc)(unsigned int);
typedef int (*glXSwapIntervalSGIProc)(int);

#define GLX_CONTEXT_MAJOR_VERSION_ARB 0x2091
#define GLX_CONTEXT_MINOR_VERSION_ARB 0x2092
#define GLX_CONTEXT_PROFILE_MASK_ARB 0x9126
#define GLX_CONTEXT_CORE_PROFILE_BIT_ARB 0x00000001
#ifndef GLX_CONTEXT_COMPATIBILITY_PROFILE_BIT_ARB
#define GLX_CONTEXT_COMPATIBILITY_PROFILE_BIT_ARB 0x00000002
#endif
#ifndef GLX_CONTEXT_ES2_PROFILE_BIT_EXT
#define GLX_CONTEXT_ES2_PROFILE_BIT_EXT 0x00000004
#endif
#ifndef GLX_CONTEXT_FLAGS_ARB
#define GLX_CONTEXT_FLAGS_ARB 0x2094
#endif
#ifndef GLX_CONTEXT_DEBUG_BIT_ARB
#define GLX_CONTEXT_DEBUG_BIT_ARB 0x00000001
#endif

/* ---- global connection ---- */

/* ---- clipboard state types ---- */
#define CLIP_MAX 8
#define CLIP_INCR_MAX 4
#define CLIP_CHUNK_MAX 262144       /* above this a paste goes by INCR */
#define CLIP_TIMEOUT_MS 1000        /* wait for another client, per step */
#define CLIP_DEAD_MS 10000          /* how long an owner that did not answer is not asked again */
#define CLIP_READ_LIMIT (512u << 20) /* refuse pastes larger than this */
/* An INCR transfer may last 10 s and 4 ms for every KB that has arrived (a rate of 256 KB/s is enough to keep it going): an
   owner that sends one byte every 900 ms never trips the one-second wait of each step, and used to hold the program for as
   long as it liked. */
#define CLIP_INCR_BASE_MS 10000

typedef struct
{
    char *mime;
    Atom atom; /* the selection target for this type */
    uint8_t *data;
    size_t size;
} ClipEntry;

typedef struct
{
    bool active;
    Window requestor;
    Atom property, target;
    const uint8_t *data; /* points into a ClipEntry; transfers are aborted when the entries go */
    size_t size, offset;
    int sel;             /* which selection the data belongs to (SEL_*) */
} IncrOut;

/* The two selections of X11 that carry text between programs: CLIPBOARD (copy and paste) and PRIMARY (what is selected, pasted
   with the middle button). The same code serves, offers and reads both; each has its own entries and its own memory of an
   owner that did not answer. */
enum
{
    SEL_CLIPBOARD,
    SEL_PRIMARY,
    SEL_COUNT
};

typedef struct
{
    Atom atom;              /* CLIPBOARD or XA_PRIMARY */
    ClipEntry clip[CLIP_MAX]; /* what we offer while we own the selection */
    int clip_count;
    Window dead_owner;      /* an owner that did not answer, failed at once until dead_until */
    long dead_until;        /* monotonic ms */
} ClipSel;

static struct
{
    Display *dpy;
    int screen;
    Window root;
    XContext ctx; /* xid -> BackendWindow* */
    XIM xim;
    bool im_lazy;              /* no input method yet: the built-in one is opened by the first key (im_open_local) */
    BackendWindow *windows;    /* every window, newest first, to give each an input context when the method opens late */
    bool detectable_repeat; /* a held key sends presses only, no synthetic releases */
    bool io_lost;           /* the connection to the server broke (it was killed, the socket cut) */
    XIOErrorHandler prev_io; /* the handler that was set before ours: another connection of the program goes to it */
    int xkb_event_base;     /* XKB events (XkbMapNotify, XkbNewKeyboardNotify) arrive as this event type, 0 without XKB */
    /* Caps Lock and Num Lock as KEYMOD_* flags, kept from the XkbStateNotify events (the server tells every client when a
       lock changes, focused or not) so that key_mods reads memory instead of asking the server. Not valid until the first
       call asks once, and again after a keymap change; a focus-in asks again. */
    int lock_state;
    bool lock_valid;
    /* keycode -> Key, filled on first use from the keysym of the first group and level, dropped when the keyboard
       mapping changes (MappingNotify, XkbMapNotify, XkbNewKeyboardNotify). Stored as key + 1: 0 is "not looked up". */
    short keytab[256];

    Atom WM_PROTOCOLS, WM_DELETE_WINDOW, NET_WM_NAME, UTF8_STRING;
    Atom NET_WM_STATE, NET_WM_STATE_FULLSCREEN, NET_WM_STATE_MAXIMIZED_VERT,
        NET_WM_STATE_MAXIMIZED_HORZ, NET_WM_STATE_HIDDEN, NET_WM_STATE_ABOVE,
        NET_WM_STATE_DEMANDS_ATTENTION, NET_ACTIVE_WINDOW, NET_WM_ICON,
        NET_WM_WINDOW_OPACITY, MOTIF_WM_HINTS;
    Atom CLIPBOARD, TARGETS, XSEL_DATA, INCR, TEXT_PLAIN, TEXT_PLAIN_UTF8, TEXT;
    Atom XdndAware, XdndEnter, XdndPosition, XdndStatus, XdndLeave, XdndDrop, XdndFinished,
        XdndSelection, XdndTypeList, XdndActionCopy, XDND_DATA, TEXT_URI_LIST;

    bool glx_loaded; /* glx_load has run */
    glXCreateContextAttribsARBProc create_context;
    bool has_es_profile;
    glXSwapIntervalEXTProc swap_ext;
    glXSwapIntervalMESAProc swap_mesa;
    glXSwapIntervalSGIProc swap_sgi;

    bool egl_tried;
    bool use_egl;
    bool egl_surfaceless;
    EGLDisplay egl;

    Cursor cursors[CURSOR_COUNT]; /* created on first use, shared by every window */

    Window helper; /* unmapped window that owns the CLIPBOARD and PRIMARY selections */
    int xi_opcode;   /* XInputExtension, when XInput 2.2 touch is available */
    bool xi_touch;
    int (*xi_select)(Display *, Window, void *mask, int count); /* XISelectEvents */
    ClipSel sel[SEL_COUNT];
    IncrOut incr[CLIP_INCR_MAX]; /* large pastes being sent in chunks */
} g;

static void clip_free_entries(ClipSel *s);
static void xdnd_free_drop(BackendWindow *b);

#define XDND_VERSION 5 /* the newest XDND version this file speaks */

struct BackendWindow
{
    Window win;
    GLXContext glc;
    GLXFBConfig fb;  /* kept with the settings for contexts that share with glc */
    EGLContext eglc;
    EGLSurface egls;
    EGLConfig eglcfg;
    GLConfig gl_cfg;
    Colormap colormap;
    XIC xic;
    BackendWindow *next; /* g.windows */
    bool lost_told;      /* EVENT_WINDOW_CLOSE was pushed for the lost connection */
    bool has_spot;       /* backend_set_text_input_rect was called: kept for a context created later */
    int spot_x, spot_y;
    /* input method: composing text shown by the application (XIM preedit callbacks) */
    Preedit preedit;
    bool preedit_dirty;           /* an EVENT_TEXT_EDIT is due at the end of the pump */
    bool text_input;              /* window_text_input_start/stop */
    XIMCallback cb_start, cb_done, cb_draw, cb_caret;
    Core *core; /* set at the start of each pump so handlers can reach the core */
    /* keys this window believes are down, by X keycode: lets a lost release be found
       by comparing with the server's keymap (sync_stuck_keys) */
    bool kc_down[256];
    int kc_key[256];
    double kc_gone[256]; /* when the server was first seen not holding the key, 0 while it does */
    double stuck_next;   /* the earliest time sync_stuck_keys asks the server again */
    struct
    {
        int type;
        unsigned keycode;
        unsigned long serial;
        Time time;
    } im_taken[64];
    int im_taken_next;
    int im_taken_live; /* how many im_taken entries are not yet matched: 0 lets im_copy skip the scan */
    unsigned long kc_serial[256];
    bool key_early;
    struct PendingX *pending; /* events other windows' pumps read off the shared queue for this one */
    int pending_n, pending_cap;

    /* files dragged in from another application (XDND) */
    Window xdnd_src;      /* source of the drag in progress, None when there is none */
    bool xdnd_uri;        /* the source offers text/uri-list */
    bool xdnd_converting; /* a drop waits for its selection */
    long xdnd_since;      /* monotonic ms the drop started waiting; it gives up after XDND_CONVERT_MS */
    char **drop_paths;    /* the last drop's paths: kept until the next drop, poll_event reads them later */
    int drop_n;

    WindowMode mode;
    int width, height;
    int pos_x, pos_y;
    int saved_x, saved_y, saved_w, saved_h; /* restore from fullscreen */
    bool focused, minimized, maximized, visible, hovered;

    int cursor_mode; /* MOUSE_MODE_* */
    Cursor active_cursor;
    int cursor_idx;                /* the CURSOR_* shape chosen with mouse_set_cursor */
    HitTestFunc hit_cb;            /* custom title bar / edges */
    PlatformWindow *hit_w;
    void *hit_user;
    bool hit_press;                /* a press was handed to the window manager */
    bool hit_menu;                 /* the same for the right button: the window menu */
    TitleClick title_click;
    int hit_cursor;                /* resize cursor showing from the hit test, or -1 */
    Cursor hidden_cursor;
    bool grabbed;  /* MOUSE_MODE_CAPTURED holds the pointer */
    bool captured; /* mouse_capture(true) holds it */
    int last_x, last_y; /* the pointer where the last MotionNotify left it */
    int warp_x, warp_y; /* where the pointer was sent back to, or -1: its echo is not motion */
    int virt_x, virt_y;
    bool reanchor;

    RenderMode render;
    GC gc;         /* pixel mode: blits the XImage to the window */
    XImage *image; /* pixel mode: the CPU framebuffer */
};

/* ========================================================================== */
/*  keysym + modifier translation                                             */
/* ========================================================================== */

static int translate_keysym(KeySym ks)
{
    if (ks >= XK_a && ks <= XK_z)
        return KEY_A + (int)(ks - XK_a);
    if (ks >= XK_A && ks <= XK_Z)
        return KEY_A + (int)(ks - XK_A);
    if (ks >= XK_0 && ks <= XK_9)
        return KEY_ZERO + (int)(ks - XK_0);
    if (ks >= XK_F1 && ks <= XK_F12)
        return KEY_F1 + (int)(ks - XK_F1);
    if (ks >= XK_KP_0 && ks <= XK_KP_9)
        return KEY_KP_0 + (int)(ks - XK_KP_0);

    switch (ks)
    {
    case XK_space:
        return KEY_SPACE;
    case XK_apostrophe:
        return KEY_APOSTROPHE;
    case XK_comma:
        return KEY_COMMA;
    case XK_minus:
        return KEY_MINUS;
    case XK_period:
        return KEY_PERIOD;
    case XK_slash:
        return KEY_SLASH;
    case XK_semicolon:
        return KEY_SEMICOLON;
    case XK_equal:
        return KEY_EQUAL;
    case XK_bracketleft:
        return KEY_LEFT_BRACKET;
    case XK_backslash:
        return KEY_BACKSLASH;
    case XK_bracketright:
        return KEY_RIGHT_BRACKET;
    case XK_grave:
        return KEY_GRAVE;
    case XK_Escape:
        return KEY_ESCAPE;
    case XK_Return:
        return KEY_ENTER;
    case XK_Tab:
        return KEY_TAB;
    case XK_BackSpace:
        return KEY_BACKSPACE;
    case XK_Insert:
        return KEY_INSERT;
    case XK_Delete:
        return KEY_DELETE;
    case XK_Right:
        return KEY_RIGHT;
    case XK_Left:
        return KEY_LEFT;
    case XK_Down:
        return KEY_DOWN;
    case XK_Up:
        return KEY_UP;
    case XK_Page_Up:
        return KEY_PAGE_UP;
    case XK_Page_Down:
        return KEY_PAGE_DOWN;
    case XK_Home:
        return KEY_HOME;
    case XK_End:
        return KEY_END;
    case XK_Caps_Lock:
        return KEY_CAPS_LOCK;
    case XK_Num_Lock:
        return KEY_NUM_LOCK;
    case XK_Print:
        return KEY_PRINT_SCREEN;
    case XK_Pause:
        return KEY_PAUSE;
    case XK_Scroll_Lock:
        return KEY_SCROLL_LOCK;
    case XK_Menu:
        return KEY_MENU;
    case XK_KP_Insert:
        return KEY_KP_0;
    case XK_KP_End:
        return KEY_KP_1;
    case XK_KP_Down:
        return KEY_KP_2;
    case XK_KP_Page_Down:
        return KEY_KP_3;
    case XK_KP_Left:
        return KEY_KP_4;
    case XK_KP_Begin:
        return KEY_KP_5;
    case XK_KP_Right:
        return KEY_KP_6;
    case XK_KP_Home:
        return KEY_KP_7;
    case XK_KP_Up:
        return KEY_KP_8;
    case XK_KP_Page_Up:
        return KEY_KP_9;
    case XK_KP_Delete:
    case XK_KP_Decimal:
    case XK_KP_Separator:
        return KEY_KP_DECIMAL;
    case XK_KP_Divide:
        return KEY_KP_DIVIDE;
    case XK_KP_Multiply:
        return KEY_KP_MULTIPLY;
    case XK_KP_Subtract:
        return KEY_KP_SUBTRACT;
    case XK_KP_Add:
        return KEY_KP_ADD;
    case XK_KP_Enter:
        return KEY_KP_ENTER;
    case XK_KP_Equal:
        return KEY_KP_EQUAL;
    case XK_Shift_L:
        return KEY_LEFT_SHIFT;
    case XK_Control_L:
        return KEY_LEFT_CONTROL;
    case XK_Alt_L:
        return KEY_LEFT_ALT;
    case XK_Super_L:
        return KEY_LEFT_SUPER;
    case XK_Shift_R:
        return KEY_RIGHT_SHIFT;
    case XK_Control_R:
        return KEY_RIGHT_CONTROL;
    case XK_Alt_R:
        return KEY_RIGHT_ALT;
    case XK_Super_R:
        return KEY_RIGHT_SUPER;
    default:
        return KEY_NULL;
    }
}

static int translate_mods(unsigned int state)
{
    int mods = 0;
    if (state & ShiftMask)
        mods |= KEYMOD_SHIFT;
    if (state & ControlMask)
        mods |= KEYMOD_CTRL;
    if (state & Mod1Mask)
        mods |= KEYMOD_ALT;
    if (state & Mod4Mask)
        mods |= KEYMOD_SUPER;
    return mods;
}

/* ========================================================================== */
/*  _NET_WM_STATE helpers                                                     */
/* ========================================================================== */

static void send_wm_state(BackendWindow *b, int action, Atom a, Atom bb)
{
    XEvent e = {0};
    e.type = ClientMessage;
    e.xclient.window = b->win;
    e.xclient.message_type = g.NET_WM_STATE;
    e.xclient.format = 32;
    e.xclient.data.l[0] = action; /* 0 remove, 1 add, 2 toggle */
    e.xclient.data.l[1] = (long)a;
    e.xclient.data.l[2] = (long)bb;
    e.xclient.data.l[3] = 1;
    XSendEvent(g.dpy, g.root, False,
               SubstructureNotifyMask | SubstructureRedirectMask, &e);
}

static void refresh_wm_state(BackendWindow *b)
{
    Atom type;
    int fmt;
    unsigned long n, after;
    unsigned char *data = NULL;
    if (XGetWindowProperty(g.dpy, b->win, g.NET_WM_STATE, 0, 64, False, XA_ATOM,
                           &type, &fmt, &n, &after, &data) != Success ||
        !data)
        return;

    Atom *states = (Atom *)data;
    bool maxv = false, maxh = false, hidden = false;
    for (unsigned long i = 0; i < n; i++)
    {
        if (states[i] == g.NET_WM_STATE_MAXIMIZED_VERT)
            maxv = true;
        else if (states[i] == g.NET_WM_STATE_MAXIMIZED_HORZ)
            maxh = true;
        else if (states[i] == g.NET_WM_STATE_HIDDEN)
            hidden = true;
    }
    b->maximized = maxv && maxh;
    b->minimized = hidden;
    XFree(data);
}

/* A window is at most 65535 pixels wide or high: the size is 16 bits in the protocol. */
#define X_SIZE_MAX 65535

/* ========================================================================== */
/*  GL context                                                                */
/* ========================================================================== */

static bool glx_has_extension(const char *name)
{
    const char *list = glXQueryExtensionsString(g.dpy, g.screen);
    size_t n = strlen(name);
    for (const char *p = list; p && *p;)
    {
        const char *end = strchr(p, ' ');
        size_t len = end ? (size_t)(end - p) : strlen(p);
        if (len == n && strncmp(p, name, n) == 0)
            return true;
        p = end ? end + 1 : p + len;
    }
    return false;
}

/* The GLX entry points and extensions are looked up when the first GL window is made, not in backend_init: the
   first call into libGLX makes it load the vendor's driver (Mesa and its LLVM, tens of megabytes), and a program
   that opens only pixel or Vulkan windows has no use for it. */
static void glx_load(void)
{
    if (g.glx_loaded)
        return;
    g.glx_loaded = true;
    g.create_context = (glXCreateContextAttribsARBProc)glXGetProcAddressARB((const GLubyte *)"glXCreateContextAttribsARB");
    g.has_es_profile = glx_has_extension("GLX_EXT_create_context_es2_profile");
    /* A non-null address does not mean the function is supported: only the extension string says so. */
    if (glx_has_extension("GLX_EXT_swap_control"))
        g.swap_ext = (glXSwapIntervalEXTProc)glXGetProcAddressARB((const GLubyte *)"glXSwapIntervalEXT");
    if (glx_has_extension("GLX_MESA_swap_control"))
        g.swap_mesa = (glXSwapIntervalMESAProc)glXGetProcAddressARB((const GLubyte *)"glXSwapIntervalMESA");
    if (glx_has_extension("GLX_SGI_swap_control"))
        g.swap_sgi = (glXSwapIntervalSGIProc)glXGetProcAddressARB((const GLubyte *)"glXSwapIntervalSGI");
}

/* The compositor blends a window of depth 32 with what is behind it wherever the program leaves alpha below one. A
   window that did not ask for alpha takes the screen's depth; where a driver has none of it, whatever there is. */
static int visual_score(const XVisualInfo *vi, const GLConfig *gl)
{
    if (gl->alpha)
        return vi->depth == 32 ? 2 : 1;
    if (vi->depth == DefaultDepth(g.dpy, g.screen))
        return 3;
    return vi->depth != 32 ? 2 : 1;
}

static GLXFBConfig choose_fbconfig(const GLConfig *gl)
{
    glx_load();
    int attribs[] = {
        GLX_X_RENDERABLE, True,
        GLX_DRAWABLE_TYPE, GLX_WINDOW_BIT,
        GLX_RENDER_TYPE, GLX_RGBA_BIT,
        GLX_X_VISUAL_TYPE, GLX_TRUE_COLOR,
        GLX_RED_SIZE, 8, GLX_GREEN_SIZE, 8, GLX_BLUE_SIZE, 8, GLX_ALPHA_SIZE, gl->alpha ? 8 : 0,
        GLX_DEPTH_SIZE, 24, GLX_STENCIL_SIZE, 8,
        GLX_DOUBLEBUFFER, True,
        GLX_SAMPLE_BUFFERS, gl->msaa > 0 ? 1 : 0,
        GLX_SAMPLES, gl->msaa > 0 ? gl->msaa : 0,
        None};

    int count = 0;
    GLXFBConfig *configs = glXChooseFBConfig(g.dpy, g.screen, attribs, &count);
    if (!configs || count == 0)
    {
        if (configs)
            XFree(configs);
        error_set("no framebuffer configuration with %s, depth 24, stencil 8 and %d samples", gl->alpha ? "RGBA8" : "RGB8",
                  gl->msaa);
        return NULL;
    }
    GLXFBConfig chosen = configs[0];
    int best = 0;
    for (int i = 0; i < count; i++)
    {
        XVisualInfo *vi = glXGetVisualFromFBConfig(g.dpy, configs[i]);
        if (!vi)
            continue;
        const int score = visual_score(vi, gl);
        XFree(vi);
        if (score > best)
        {
            best = score;
            chosen = configs[i];
        }
    }
    XFree(configs);
    return chosen;
}

static bool g_context_failed;

static int context_error_handler(Display *dpy, XErrorEvent *ev)
{
    (void)dpy;
    (void)ev;
    g_context_failed = true;
    return 0;
}

static GLXContext create_context(GLXFBConfig fb, const GLConfig *gl, GLXContext share)
{
    GLProfile profile = gl->profile == GL_PROFILE_DEFAULT ? GL_PROFILE_CORE : gl->profile;
    int major = gl->major;
    int minor = gl->minor;
    if (major == 0)
    {
        major = 3;
        minor = profile == GL_PROFILE_ES ? 0 : 3;
    }

    const char *name = "core";
    int mask = GLX_CONTEXT_CORE_PROFILE_BIT_ARB;
    if (profile == GL_PROFILE_COMPAT)
    {
        name = "compatibility";
        mask = GLX_CONTEXT_COMPATIBILITY_PROFILE_BIT_ARB;
    }
    else if (profile == GL_PROFILE_ES)
    {
        name = "ES";
        mask = GLX_CONTEXT_ES2_PROFILE_BIT_EXT;
        if (!g.has_es_profile)
        {
            error_set("GLX_EXT_create_context_es2_profile is not supported");
            return NULL;
        }
    }
    if (!g.create_context)
    {
        error_set("GLX_ARB_create_context is not supported");
        return NULL;
    }

    int attribs[9];
    int n = 0;
    attribs[n++] = GLX_CONTEXT_MAJOR_VERSION_ARB;
    attribs[n++] = major;
    attribs[n++] = GLX_CONTEXT_MINOR_VERSION_ARB;
    attribs[n++] = minor;
    attribs[n++] = GLX_CONTEXT_PROFILE_MASK_ARB;
    attribs[n++] = mask;
    if (gl->debug)
    {
        attribs[n++] = GLX_CONTEXT_FLAGS_ARB;
        attribs[n++] = GLX_CONTEXT_DEBUG_BIT_ARB;
    }
    attribs[n] = None;

    g_context_failed = false;
    XErrorHandler previous = XSetErrorHandler(context_error_handler);
    GLXContext c = g.create_context(g.dpy, fb, share, True, attribs);
    XSync(g.dpy, False);
    XSetErrorHandler(previous);

    if (g_context_failed || !c)
    {
        if (c)
            glXDestroyContext(g.dpy, c);
        error_set("cannot create an OpenGL %s %d.%d context%s", name, major, minor, gl->debug ? " with debug" : "");
        return NULL;
    }
    return c;
}

static bool word_in(const char *list, const char *name)
{
    size_t n = strlen(name);
    for (const char *p = list; p && *p;)
    {
        const char *end = strchr(p, ' ');
        size_t len = end ? (size_t)(end - p) : strlen(p);
        if (len == n && strncmp(p, name, n) == 0)
            return true;
        p = end ? end + 1 : p + len;
    }
    return false;
}

static bool egl_load(void)
{
    if (g.egl_tried)
        return g.use_egl;
    g.egl_tried = true;
    const char *api = getenv("ZEN_GL_API");
    if (api && strcmp(api, "glx") == 0)
        return false;
    PFNEGLGETPLATFORMDISPLAYEXTPROC get_display =
        (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
    if (!get_display || !word_in(eglQueryString(EGL_NO_DISPLAY, EGL_EXTENSIONS), "EGL_EXT_platform_x11"))
        return false;
    EGLDisplay d = get_display(EGL_PLATFORM_X11_EXT, g.dpy, NULL);
    EGLint major = 0, minor = 0;
    if (d == EGL_NO_DISPLAY || !eglInitialize(d, &major, &minor))
        return false;
    const char *ext = eglQueryString(d, EGL_EXTENSIONS);
    if (!(major > 1 || minor >= 5 || word_in(ext, "EGL_KHR_create_context")))
    {
        eglTerminate(d);
        return false;
    }
    g.egl = d;
    g.egl_surfaceless = word_in(ext, "EGL_KHR_surfaceless_context");
    g.use_egl = true;
    return true;
}

static GLProfile gl_profile(const GLConfig *gl)
{
    return gl->profile == GL_PROFILE_DEFAULT ? GL_PROFILE_CORE : gl->profile;
}

static void egl_bind(const GLConfig *gl)
{
    eglBindAPI(gl_profile(gl) == GL_PROFILE_ES ? EGL_OPENGL_ES_API : EGL_OPENGL_API);
}

static EGLConfig egl_choose_config(const GLConfig *gl, XVisualInfo **out_vi)
{
    *out_vi = NULL;
    EGLint renderable = EGL_OPENGL_BIT;
    if (gl_profile(gl) == GL_PROFILE_ES)
        renderable = gl->major == 0 || gl->major >= 3 ? EGL_OPENGL_ES3_BIT_KHR : EGL_OPENGL_ES2_BIT;
    const EGLint attribs[] = {
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
        EGL_RENDERABLE_TYPE, renderable,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, gl->alpha ? 8 : 0,
        EGL_DEPTH_SIZE, 24, EGL_STENCIL_SIZE, 8,
        EGL_SAMPLE_BUFFERS, gl->msaa > 0 ? 1 : 0,
        EGL_SAMPLES, gl->msaa > 0 ? gl->msaa : 0,
        EGL_NONE};
    EGLConfig configs[256];
    EGLint count = 0;
    if (!eglChooseConfig(g.egl, attribs, configs, 256, &count) || count <= 0)
    {
        error_set("no EGL configuration with %s, depth 24, stencil 8 and %d samples", gl->alpha ? "RGBA8" : "RGB8", gl->msaa);
        return NULL;
    }
    EGLConfig chosen = NULL;
    int best = 0;
    for (EGLint i = 0; i < count; i++)
    {
        EGLint id = 0;
        if (!eglGetConfigAttrib(g.egl, configs[i], EGL_NATIVE_VISUAL_ID, &id) || id == 0)
            continue;
        XVisualInfo tmpl = {0};
        tmpl.visualid = (VisualID)id;
        tmpl.screen = g.screen;
        int n = 0;
        XVisualInfo *vi = XGetVisualInfo(g.dpy, VisualIDMask | VisualScreenMask, &tmpl, &n);
        if (!vi || n <= 0)
            continue;
        const int score = visual_score(vi, gl);
        if (vi->class == TrueColor && score > best)
        {
            if (*out_vi)
                XFree(*out_vi);
            *out_vi = vi;
            best = score;
            chosen = configs[i];
        }
        else
            XFree(vi);
    }
    if (!chosen)
        error_set("no EGL configuration has an X visual");
    return chosen;
}

static EGLContext egl_create_context(EGLConfig config, const GLConfig *gl, EGLContext share)
{
    GLProfile profile = gl_profile(gl);
    int major = gl->major;
    int minor = gl->minor;
    if (major == 0)
    {
        major = 3;
        minor = profile == GL_PROFILE_ES ? 0 : 3;
    }
    const char *name = profile == GL_PROFILE_COMPAT ? "compatibility" : profile == GL_PROFILE_ES ? "ES" : "core";
    EGLint attribs[11];
    int n = 0;
    attribs[n++] = EGL_CONTEXT_MAJOR_VERSION_KHR;
    attribs[n++] = major;
    attribs[n++] = EGL_CONTEXT_MINOR_VERSION_KHR;
    attribs[n++] = minor;
    if (profile != GL_PROFILE_ES)
    {
        attribs[n++] = EGL_CONTEXT_OPENGL_PROFILE_MASK_KHR;
        attribs[n++] = profile == GL_PROFILE_COMPAT ? EGL_CONTEXT_OPENGL_COMPATIBILITY_PROFILE_BIT_KHR
                                                    : EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT_KHR;
    }
    if (gl->debug)
    {
        attribs[n++] = EGL_CONTEXT_FLAGS_KHR;
        attribs[n++] = EGL_CONTEXT_OPENGL_DEBUG_BIT_KHR;
    }
    attribs[n] = EGL_NONE;
    egl_bind(gl);
    EGLContext c = eglCreateContext(g.egl, config, share ? share : EGL_NO_CONTEXT, attribs);
    if (c == EGL_NO_CONTEXT)
    {
        error_set("cannot create an OpenGL %s %d.%d context%s (EGL 0x%x)", name, major, minor, gl->debug ? " with debug" : "",
                  (unsigned)eglGetError());
        return NULL;
    }
    return c;
}

/* ========================================================================== */
/*  init / shutdown                                                           */
/* ========================================================================== */

/* The server went away. Xlib's way of dealing with that is to print a message and call exit(): the program would end with
   no chance to save anything. Two handlers take its place for this connection (the exit handler, XSetIOErrorExitHandler,
   libX11 1.7, is only reached once the IO error handler has returned, and the default IO error handler is what ends the
   process): they only note it. From then on every call on the connection fails at once, and the pump tells each window
   to close. They must not call Xlib. */
static void io_error_exit(Display *d, void *data)
{
    (void)d, (void)data;
    g.io_lost = true;
}

static int io_error(Display *d)
{
    if (d != g.dpy && g.prev_io)
        return g.prev_io(d); /* a connection of the program's own: as it was */
    g.io_lost = true;
    return 0;
}

bool backend_init(void)
{
    /* A GL worker (gl_worker_create) makes its context current on another thread, which is a call on this
       connection: Xlib must lock it. This has to come before any other Xlib call. */
    XInitThreads();
    g.dpy = XOpenDisplay(NULL);
    if (!g.dpy)
        return error_set("cannot open the X display");
    {
        SharedLibrary *x = library_open("libX11.so.6");
        void (*set_exit)(Display *, void (*)(Display *, void *), void *) = NULL;
        if (x)
            *(void **)&set_exit = library_symbol(x, "XSetIOErrorExitHandler");
        if (set_exit)
        {
            set_exit(g.dpy, io_error_exit, NULL);
            g.prev_io = XSetIOErrorHandler(io_error);
        }
        if (x)
            library_close(x);
    }
    g.screen = DefaultScreen(g.dpy);
    g.root = RootWindow(g.dpy, g.screen);
    g.ctx = XUniqueContext();

    /* Without this a held key arrives as release/press pairs, and an input method
       that takes the events apart makes the key read as up between them. */
    Bool detectable = False;
    XkbSetDetectableAutoRepeat(g.dpy, True, &detectable);
    g.detectable_repeat = detectable == True;

    /* Watch for the keyboard mapping changing, so the keycode table (key_of) is dropped when it does. A MappingNotify
       comes to every client anyway; the XKB events cover a keymap loaded or a keyboard plugged in without one. */
    {
        int opcode, error, major = XkbMajorVersion, minor = XkbMinorVersion;
        if (XkbQueryExtension(g.dpy, &opcode, &g.xkb_event_base, &error, &major, &minor))
        {
            XkbSelectEvents(g.dpy, XkbUseCoreKbd, XkbMapNotifyMask | XkbNewKeyboardNotifyMask | XkbStateNotifyMask,
                            XkbMapNotifyMask | XkbNewKeyboardNotifyMask | XkbStateNotifyMask);
            /* of the state notifications only the locked modifiers: a Shift pressed in another program is not news here */
            XkbSelectEventDetails(g.dpy, XkbUseCoreKbd, XkbStateNotify, XkbAllStateComponentsMask, XkbModifierLockMask);
        }
        else
            g.xkb_event_base = 0;
    }

    /* Every atom in one request: one round trip to the server, not one per atom (34 of them at start-up). */
    static const struct
    {
        const char *name;
        Atom *atom;
    } atoms[] = {
        {"WM_PROTOCOLS", &g.WM_PROTOCOLS},
        {"WM_DELETE_WINDOW", &g.WM_DELETE_WINDOW},
        {"_NET_WM_NAME", &g.NET_WM_NAME},
        {"UTF8_STRING", &g.UTF8_STRING},
        {"_NET_WM_STATE", &g.NET_WM_STATE},
        {"_NET_WM_STATE_FULLSCREEN", &g.NET_WM_STATE_FULLSCREEN},
        {"_NET_WM_STATE_MAXIMIZED_VERT", &g.NET_WM_STATE_MAXIMIZED_VERT},
        {"_NET_WM_STATE_MAXIMIZED_HORZ", &g.NET_WM_STATE_MAXIMIZED_HORZ},
        {"_NET_WM_STATE_HIDDEN", &g.NET_WM_STATE_HIDDEN},
        {"_NET_WM_STATE_ABOVE", &g.NET_WM_STATE_ABOVE},
        {"_NET_WM_STATE_DEMANDS_ATTENTION", &g.NET_WM_STATE_DEMANDS_ATTENTION},
        {"_NET_ACTIVE_WINDOW", &g.NET_ACTIVE_WINDOW},
        {"_NET_WM_ICON", &g.NET_WM_ICON},
        {"_NET_WM_WINDOW_OPACITY", &g.NET_WM_WINDOW_OPACITY},
        {"_MOTIF_WM_HINTS", &g.MOTIF_WM_HINTS},
        {"CLIPBOARD", &g.CLIPBOARD},
        {"TARGETS", &g.TARGETS},
        {"PLATFORM_CLIPBOARD", &g.XSEL_DATA},
        {"INCR", &g.INCR},
        {"text/plain", &g.TEXT_PLAIN},
        {"text/plain;charset=utf-8", &g.TEXT_PLAIN_UTF8},
        {"TEXT", &g.TEXT},
        {"XdndAware", &g.XdndAware},
        {"XdndEnter", &g.XdndEnter},
        {"XdndPosition", &g.XdndPosition},
        {"XdndStatus", &g.XdndStatus},
        {"XdndLeave", &g.XdndLeave},
        {"XdndDrop", &g.XdndDrop},
        {"XdndFinished", &g.XdndFinished},
        {"XdndSelection", &g.XdndSelection},
        {"XdndTypeList", &g.XdndTypeList},
        {"XdndActionCopy", &g.XdndActionCopy},
        {"PLATFORM_XDND", &g.XDND_DATA},
        {"text/uri-list", &g.TEXT_URI_LIST},
    };
    enum { ATOM_COUNT = (int)(sizeof atoms / sizeof atoms[0]) };
    char *names[ATOM_COUNT];
    Atom found[ATOM_COUNT];
    for (int i = 0; i < ATOM_COUNT; i++)
        names[i] = (char *)atoms[i].name;
    if (XInternAtoms(g.dpy, names, ATOM_COUNT, False, found))
    {
        for (int i = 0; i < ATOM_COUNT; i++)
            *atoms[i].atom = found[i];
    }

    g.sel[SEL_CLIPBOARD].atom = g.CLIPBOARD;
    g.sel[SEL_PRIMARY].atom = XA_PRIMARY;
    /* A 1x1 unmapped window owns the CLIPBOARD and PRIMARY selections and answers conversion
       requests, so ownership outlives any single visible window. */
    g.helper = XCreateSimpleWindow(g.dpy, g.root, -10, -10, 1, 1, 0, 0, 0);
    XSelectInput(g.dpy, g.helper, PropertyChangeMask);

#if ZEN_HAVE_XI2
    {
        int ev, err;
        if (XQueryExtension(g.dpy, "XInputExtension", &g.xi_opcode, &ev, &err))
        {
            SharedLibrary *xi = library_open("libXi.so.6");
            int (*query)(Display *, int *, int *) = NULL;
            if (xi)
            {
                *(void **)&query = library_symbol(xi, "XIQueryVersion");
                *(void **)&g.xi_select = library_symbol(xi, "XISelectEvents");
            }
            int major = 2, minor = 2;
            if (query && g.xi_select && query(g.dpy, &major, &minor) == Success && (major > 2 || minor >= 2))
            {
                g.xi_touch = true;
                log_debug("X11: touch input through XInput %d.%d", major, minor);
            }
        }
    }
#endif

    /* An input method needs the locale's character set and its modifiers, or XOpenIM
       can only give the plain built-in one. Only LC_CTYPE is changed: number
       formatting stays as the application had it. */
    setlocale(LC_CTYPE, "");
    const bool locale_ok = XSupportsLocale();
    const char *modifiers = locale_ok ? XSetLocaleModifiers("") : NULL;
    if (modifiers && !strstr(modifiers, "@im="))
    {
        /* XMODIFIERS names no input method: XOpenIM can only open the built-in method of Xlib, whatever servers are
           running (Xlib looks for a server, in the XIM_SERVERS property, only for a name given with "@im="; measured with
           a real ibus-daemon -x up, which a program started without XMODIFIERS did not use). Opening it reads the locale's
           compose table, some 47 million instructions (10 to 30 ms) that a program that never gets a key would pay for
           nothing. It is opened by the first key instead, before that key is filtered, so the first dead key still
           composes (the same as below, for a server that is down). */
        g.im_lazy = true;
        return true;
    }
    g.xim = XOpenIM(g.dpy, NULL, NULL, NULL);
    /* The configured method is not there (XMODIFIERS names a server that is not running). The built-in method of Xlib
       is the fallback, with dead keys and compose, but opening it reads the locale's compose table: some 40 million
       instructions (10 to 30 ms), which a program that never gets a key would pay for nothing. It is opened by the
       first key press instead, before that key is filtered, so the first dead key still works. */
    if (!g.xim && locale_ok)
        g.im_lazy = true;
    return true;
}

void backend_shutdown(void)
{
    for (int i = 0; i < SEL_COUNT; i++)
        clip_free_entries(&g.sel[i]);
    for (int i = 0; i < CURSOR_COUNT; i++)
    {
        if (g.cursors[i])
            XFreeCursor(g.dpy, g.cursors[i]);
    }
    if (g.helper)
        XDestroyWindow(g.dpy, g.helper);
    if (g.xim)
        XCloseIM(g.xim);
    if (g.egl && !g.io_lost)
    {
        eglMakeCurrent(g.egl, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        eglTerminate(g.egl);
    }
    if (g.dpy)
        XCloseDisplay(g.dpy);
    if (g.prev_io || g.io_lost)
        XSetIOErrorHandler(g.prev_io);
    memset(&g, 0, sizeof g);
}

/* ========================================================================== */
/*  create / destroy                                                          */
/* ========================================================================== */

static void set_title(BackendWindow *b, const char *title)
{
    if (!title)
        title = "";
    /* One request carries what XMaxRequestSize says (256 KB on a server without BIG-REQUESTS) and a longer property is a
       BadLength, which Xlib answers by ending the process. A title is cut below that, on a character boundary. */
    size_t len = strlen(title), most = (size_t)XMaxRequestSize(g.dpy) * 4 - 256;
    char *cut = NULL;
    if (len > most)
    {
        len = most;
        while (len > 0 && ((unsigned char)title[len] & 0xC0) == 0x80)
            len--;
        cut = malloc(len + 1);
        if (!cut)
            return;
        memcpy(cut, title, len);
        cut[len] = 0;
        title = cut;
    }
    XStoreName(g.dpy, b->win, title);
    XChangeProperty(g.dpy, b->win, g.NET_WM_NAME, g.UTF8_STRING, 8,
                    PropModeReplace, (const unsigned char *)title, (int)len);
    free(cut);
}

/* ---- input method: on-the-spot composition through the XIM preedit callbacks ---- */

static int pre_start(XIC ic, XPointer client, XPointer call)
{
    (void)ic, (void)client, (void)call;
    return -1; /* no limit on the composition length */
}

static void pre_done(XIC ic, XPointer client, XPointer call)
{
    (void)ic, (void)call;
    BackendWindow *b = (BackendWindow *)client;
    preedit_clear(&b->preedit);
    b->preedit_dirty = true;
}

static void pre_draw(XIC ic, XPointer client, XPointer call)
{
    (void)ic;
    BackendWindow *b = (BackendWindow *)client;
    const XIMPreeditDrawCallbackStruct *d = (const XIMPreeditDrawCallbackStruct *)call;
    uint32_t ins[PREEDIT_CAP];
    int n = 0;
    if (d->text)
    {
        const XIMText *t = d->text;
        if (t->encoding_is_wchar && t->string.wide_char)
        {
            for (unsigned i = 0; i < t->length && n < PREEDIT_CAP; i++)
                ins[n++] = (uint32_t)t->string.wide_char[i];
        }
        else if (t->string.multi_byte)
            n = preedit_from_utf8(t->string.multi_byte, (int)strlen(t->string.multi_byte), ins, PREEDIT_CAP);
    }
    preedit_draw(&b->preedit, d->caret, d->chg_first, d->chg_length, ins, n);
    b->preedit_dirty = true;
}

static void pre_caret(XIC ic, XPointer client, XPointer call)
{
    (void)ic, (void)client, (void)call;
}

/* Whether the input method can hand the composition to the application. */
static bool im_has_callbacks(void)
{
    XIMStyles *styles = NULL;
    if (!g.xim || XGetIMValues(g.xim, XNQueryInputStyle, &styles, NULL) != NULL || !styles)
        return false;
    bool ok = false;
    for (unsigned i = 0; i < styles->count_styles; i++)
        ok |= styles->supported_styles[i] == (XIMPreeditCallbacks | XIMStatusNothing);
    XFree(styles);
    return ok;
}

static XIC create_ic(BackendWindow *b)
{
    if (!g.xim)
        return NULL;
    /* ZEN_NO_IME=1 keeps the input method out of the application's drawing, should one
       of them misbehave: it then composes in its own window. */
    if (!getenv("ZEN_NO_IME") && im_has_callbacks())
    {
        b->cb_start = (XIMCallback){(XPointer)b, (XIMProc)(void (*)(void))pre_start};
        b->cb_done = (XIMCallback){(XPointer)b, (XIMProc)(void (*)(void))pre_done};
        b->cb_draw = (XIMCallback){(XPointer)b, (XIMProc)(void (*)(void))pre_draw};
        b->cb_caret = (XIMCallback){(XPointer)b, (XIMProc)(void (*)(void))pre_caret};
        XVaNestedList list = XVaCreateNestedList(0, XNPreeditStartCallback, &b->cb_start, XNPreeditDoneCallback,
                                                 &b->cb_done, XNPreeditDrawCallback, &b->cb_draw,
                                                 XNPreeditCaretCallback, &b->cb_caret, NULL);
        XIC ic = XCreateIC(g.xim, XNInputStyle, XIMPreeditCallbacks | XIMStatusNothing, XNClientWindow, b->win,
                           XNFocusWindow, b->win, XNPreeditAttributes, list, NULL);
        XFree(list);
        if (ic)
        {
            log_debug("X11: the input method composes through preedit callbacks");
            return ic;
        }
    }
    return XCreateIC(g.xim, XNInputStyle, XIMPreeditNothing | XIMStatusNothing, XNClientWindow, b->win, XNFocusWindow,
                     b->win, NULL);
}

static void apply_spot(BackendWindow *b)
{
    XPoint spot = {(short)b->spot_x, (short)b->spot_y};
    XVaNestedList list = XVaCreateNestedList(0, XNSpotLocation, &spot, NULL);
    XSetICValues(b->xic, XNPreeditAttributes, list, NULL); /* some methods ignore it */
    XFree(list);
}

/* An input context for a window made before the method was open: the state the window has by now goes into it. */
static void im_attach(BackendWindow *b)
{
    b->xic = create_ic(b);
    if (!b->xic)
        return;
    if (b->focused && b->text_input)
        XSetICFocus(b->xic);
    if (b->has_spot)
        apply_spot(b);
}

/* The built-in input method, opened late (see backend_init): called before the first key event is filtered, so the
   filter exists when that very key (a dead key, the compose key) is handed to XFilterEvent. */
static void im_open_local(void)
{
    g.im_lazy = false;
    if (!XSetLocaleModifiers("@im=none"))
        return;
    g.xim = XOpenIM(g.dpy, NULL, NULL, NULL);
    if (!g.xim)
        return;
    for (BackendWindow *w = g.windows; w; w = w->next)
        im_attach(w);
}

/* The composition changed during this pump: tell the application once. */
static void flush_preedit(BackendWindow *b)
{
    if (!b->preedit_dirty || !b->core)
        return;
    b->preedit_dirty = false;
    Event e = {.type = EVENT_TEXT_EDIT};
    preedit_to_utf8(&b->preedit, e.data.edit.text, (int)sizeof e.data.edit.text, &e.data.edit.cursor);
    core_push_event(b->core, &e);
}

void backend_set_text_input(BackendWindow *b, bool on)
{
    b->text_input = on;
    if (!b->xic)
        return;
    if (on && b->focused)
        XSetICFocus(b->xic);
    else
    {
        XUnsetICFocus(b->xic);
        if (!on)
        {
            char *left = Xutf8ResetIC(b->xic); /* drop what the method was composing */
            if (left)
                XFree(left);
            preedit_clear(&b->preedit);
            b->preedit_dirty = false;
        }
    }
}

void backend_set_text_input_rect(BackendWindow *b, int x, int y, int w, int h)
{
    (void)w;
    /* the spot is where the candidate list goes: just under the caret */
    b->has_spot = true;
    b->spot_x = (short)x;
    b->spot_y = (short)(y + h);
    if (!b->xic)
        return;
    apply_spot(b);
}

/* ---- decorations and window kinds ---- */

static void apply_decorations(BackendWindow *b, bool decorated)
{
    /* _MOTIF_WM_HINTS: flags = MWM_HINTS_DECORATIONS, decorations = all or none */
    long hints[5] = {2, 0, decorated ? 1 : 0, 0, 0};
    XChangeProperty(g.dpy, b->win, g.MOTIF_WM_HINTS, g.MOTIF_WM_HINTS, 32, PropModeReplace,
                    (unsigned char *)hints, 5);
}

static void apply_window_kind(BackendWindow *b, const WindowConfig *cfg)
{
    WindowKind k = cfg->kind;
    if (cfg->undecorated || k == WINDOW_KIND_POPUP || k == WINDOW_KIND_TOOLTIP)
        apply_decorations(b, false);

    if (cfg->parent && cfg->parent->b)
        XSetTransientForHint(g.dpy, b->win, cfg->parent->b->win);

    const char *type = k == WINDOW_KIND_DIALOG    ? "_NET_WM_WINDOW_TYPE_DIALOG"
                       : k == WINDOW_KIND_UTILITY ? "_NET_WM_WINDOW_TYPE_UTILITY"
                       : k == WINDOW_KIND_POPUP   ? "_NET_WM_WINDOW_TYPE_POPUP_MENU"
                       : k == WINDOW_KIND_TOOLTIP ? "_NET_WM_WINDOW_TYPE_TOOLTIP"
                                                  : NULL;
    if (type)
    {
        Atom t = XInternAtom(g.dpy, type, False);
        XChangeProperty(g.dpy, b->win, XInternAtom(g.dpy, "_NET_WM_WINDOW_TYPE", False), XA_ATOM, 32,
                        PropModeReplace, (unsigned char *)&t, 1);
    }
    if (k == WINDOW_KIND_UTILITY || k == WINDOW_KIND_POPUP || k == WINDOW_KIND_TOOLTIP)
    {
        Atom state[2];
        int n = 0;
        state[n++] = XInternAtom(g.dpy, "_NET_WM_STATE_SKIP_TASKBAR", False);
        if (k != WINDOW_KIND_UTILITY)
            state[n++] = g.NET_WM_STATE_ABOVE;
        XChangeProperty(g.dpy, b->win, g.NET_WM_STATE, XA_ATOM, 32, PropModeReplace, (unsigned char *)state, n);
    }
    if (k == WINDOW_KIND_TOOLTIP)
    {
        XWMHints *h = XAllocWMHints(); /* a tooltip must never take the focus */
        if (h)
        {
            h->flags = InputHint;
            h->input = False;
            XSetWMHints(g.dpy, b->win, h);
            XFree(h);
        }
    }
}

void backend_set_decorated(BackendWindow *b, bool on)
{
    apply_decorations(b, on);
    XFlush(g.dpy);
}

BackendWindow *backend_create(const WindowConfig *cfg)
{
    /* Pixel and Vulkan windows take the default TrueColor visual (no GLX involved);
       GL windows take the visual of a chosen framebuffer config. */
    GLXFBConfig fb = NULL;
    EGLConfig eglcfg = NULL;
    XVisualInfo vinfo;
    XVisualInfo *vi;
    if (cfg->render != RENDER_GL)
    {
        vi = &vinfo;
        if (!XMatchVisualInfo(g.dpy, g.screen, DefaultDepth(g.dpy, g.screen), TrueColor, vi))
        {
            error_set("no TrueColor visual");
            return NULL;
        }
    }
    else if (egl_load())
    {
        eglcfg = egl_choose_config(&cfg->gl, &vi);
        if (!eglcfg)
            return NULL;
    }
    else
    {
        fb = choose_fbconfig(&cfg->gl);
        if (!fb)
            return NULL;
        vi = glXGetVisualFromFBConfig(g.dpy, fb);
        if (!vi)
        {
            error_set("the framebuffer configuration has no visual");
            return NULL;
        }
    }

    BackendWindow *b = calloc(1, sizeof *b);
    if (!b)
    {
        if (cfg->render == RENDER_GL)
            XFree(vi);
        return NULL;
    }
    b->warp_x = b->warp_y = -1;
    b->render = cfg->render;

    b->colormap = XCreateColormap(g.dpy, g.root, vi->visual, AllocNone);

    XSetWindowAttributes swa = {0};
    swa.colormap = b->colormap;
    swa.background_pixmap = None;
    swa.bit_gravity = NorthWestGravity;
    swa.border_pixel = 0;
    swa.event_mask = ExposureMask | KeyPressMask | KeyReleaseMask |
                     ButtonPressMask | ButtonReleaseMask | PointerMotionMask |
                     StructureNotifyMask | FocusChangeMask | EnterWindowMask |
                     LeaveWindowMask | PropertyChangeMask;

    int x = (cfg->x == WINDOW_POS_CENTERED || cfg->x == WINDOW_POS_UNDEFINED) ? 0 : cfg->x;
    int y = (cfg->y == WINDOW_POS_CENTERED || cfg->y == WINDOW_POS_UNDEFINED) ? 0 : cfg->y;
    int w = cfg->width > 0 ? cfg->width : 640;
    int h = cfg->height > 0 ? cfg->height : 480;
    if (w > X_SIZE_MAX)
        w = X_SIZE_MAX;
    if (h > X_SIZE_MAX)
        h = X_SIZE_MAX;

    /* On a chosen monitor the window is placed before it is mapped, as a user position: a
       compositor (XWayland under mutter) places a new window by itself and a move made right
       after the map comes too late, so it opened on the primary monitor. */
    bool placed = false;
    MonitorInfo place;
    /* No monitor asked for under XWayland: the compositor places the window (by the real mouse)
       and it is not moved afterwards. */
    const bool wm_places = cfg->monitor < 0 && getenv("WAYLAND_DISPLAY") != NULL;
    if (cfg->monitor >= 0 && backend_monitor_info(cfg->monitor, &place) &&
        (cfg->x == WINDOW_POS_CENTERED || cfg->x == WINDOW_POS_UNDEFINED || cfg->mode != WINDOW_WINDOWED))
    {
        x = place.x + (place.width > w ? (place.width - w) / 2 : 0);
        y = place.y + (place.height > h ? (place.height - h) / 2 : 0);
        placed = true;
    }

    b->win = XCreateWindow(g.dpy, g.root, x, y, (unsigned)w, (unsigned)h, 0,
                           vi->depth, InputOutput, vi->visual,
                           CWColormap | CWEventMask | CWBackPixmap | CWBitGravity | CWBorderPixel, &swa);
    if (cfg->render == RENDER_GL)
        XFree(vi);
    if (!b->win)
    {
        free(b);
        return NULL;
    }

    b->width = w;
    b->height = h;
    b->pos_x = x;
    b->pos_y = y;
    b->mode = cfg->mode;
    b->cursor_mode = MOUSE_MODE_NORMAL;
    b->hit_cursor = -1;

    XSaveContext(g.dpy, b->win, g.ctx, (XPointer)b);
    /* What XSetWMProtocols does, with the atoms already in hand: it asks the server for WM_PROTOCOLS every time. */
    XChangeProperty(g.dpy, b->win, g.WM_PROTOCOLS, XA_ATOM, 32, PropModeReplace, (unsigned char *)&g.WM_DELETE_WINDOW, 1);
    {
        long xdnd_version = XDND_VERSION;
        XChangeProperty(g.dpy, b->win, g.XdndAware, XA_ATOM, 32, PropModeReplace, (unsigned char *)&xdnd_version, 1);
    }
    set_title(b, cfg->title);

    XClassHint *cls = XAllocClassHint();
    if (cls)
    {
        cls->res_name = (char *)(cfg->title ? cfg->title : "platform");
        cls->res_class = (char *)"Platform";
        XSetClassHint(g.dpy, b->win, cls);
        XFree(cls);
    }

    XSizeHints *hints = XAllocSizeHints();
    if (hints)
    {
        if (!cfg->resizable)
        {
            hints->flags |= PMinSize | PMaxSize;
            hints->min_width = hints->max_width = w;
            hints->min_height = hints->max_height = h;
        }
        if (placed)
        {
            hints->flags |= USPosition | PPosition;
            hints->x = x;
            hints->y = y;
        }
        else if (cfg->x != WINDOW_POS_UNDEFINED && cfg->y != WINDOW_POS_UNDEFINED &&
                 !(wm_places && (cfg->x == WINDOW_POS_CENTERED || cfg->y == WINDOW_POS_CENTERED)))
        {
            hints->flags |= PPosition;
            hints->x = x;
            hints->y = y;
        }
        XSetWMNormalHints(g.dpy, b->win, hints);
        XFree(hints);
    }
    /* Full screen from the first frame: the state set before the map makes the window manager
       map it full screen on the monitor it was placed on. */
    if (cfg->mode != WINDOW_WINDOWED)
    {
        Atom state = g.NET_WM_STATE_FULLSCREEN;
        XChangeProperty(g.dpy, b->win, g.NET_WM_STATE, XA_ATOM, 32, PropModeReplace, (unsigned char *)&state, 1);
    }

    b->text_input = true;
    b->xic = create_ic(b);
    b->next = g.windows;
    g.windows = b;

    if (cfg->render == RENDER_PIXELS)
    {
        b->gc = XCreateGC(g.dpy, b->win, 0, NULL);
    }
    else if (cfg->render == RENDER_GL)
    {
        b->gl_cfg = cfg->gl;
        if (g.use_egl)
        {
            b->eglcfg = eglcfg;
            b->eglc = egl_create_context(eglcfg, &cfg->gl, NULL);
            if (b->eglc)
            {
                b->egls = eglCreateWindowSurface(g.egl, eglcfg, (EGLNativeWindowType)b->win, NULL);
                if (b->egls == EGL_NO_SURFACE)
                    error_set("cannot create the EGL window surface (EGL 0x%x)", (unsigned)eglGetError());
            }
            if (!b->eglc || b->egls == EGL_NO_SURFACE)
            {
                backend_destroy(b);
                return NULL;
            }
            eglMakeCurrent(g.egl, b->egls, b->egls, b->eglc);
        }
        else
        {
            b->fb = fb;
            b->glc = create_context(fb, &cfg->gl, NULL);
            if (!b->glc)
            {
                backend_destroy(b);
                return NULL;
            }
            glXMakeCurrent(g.dpy, b->win, b->glc);
        }
    }

    apply_window_kind(b, cfg);
#if ZEN_HAVE_XI2
    if (g.xi_touch)
    {
        unsigned char bits[XIMaskLen(XI_LASTEVENT)];
        memset(bits, 0, sizeof bits);
        XISetMask(bits, XI_TouchBegin);
        XISetMask(bits, XI_TouchUpdate);
        XISetMask(bits, XI_TouchEnd);
        XIEventMask mask = {.deviceid = XIAllMasterDevices, .mask_len = (int)sizeof bits, .mask = bits};
        g.xi_select(g.dpy, b->win, &mask, 1);
    }
#endif

    if (!cfg->hidden)
        XMapWindow(g.dpy, b->win);

    /* Honour cfg->monitor when centering or going fullscreen.
       monitor < 0 means MONITOR_CURRENT – resolve to whichever monitor
       contains the window now (after XMapWindow placed it). */
    int target_monitor = cfg->monitor;
    /* Only centering and full screen need it, and finding it costs several round trips to the server. */
    const bool centering = !wm_places && (cfg->x == WINDOW_POS_CENTERED || cfg->y == WINDOW_POS_CENTERED);
    if (target_monitor < 0 && !wm_places && (centering || cfg->mode != WINDOW_WINDOWED))
    {
        /* Find which monitor the window landed on. */
        int nmon = backend_monitor_count();
        for (int i = 0; i < nmon; i++)
        {
            MonitorInfo mi;
            if (backend_monitor_info(i, &mi))
            {
                if (b->pos_x >= mi.x && b->pos_x < mi.x + mi.width &&
                    b->pos_y >= mi.y && b->pos_y < mi.y + mi.height)
                {
                    target_monitor = i;
                    break;
                }
            }
        }
        if (target_monitor < 0)
            target_monitor = 0;
    }

    if (centering)
    {
        MonitorInfo m;
        if (backend_monitor_info(target_monitor, &m))
        {
            int cx = cfg->x == WINDOW_POS_CENTERED ? m.x + (m.width - w) / 2 : x;
            int cy = cfg->y == WINDOW_POS_CENTERED ? m.y + (m.height - h) / 2 : y;
            XMoveWindow(g.dpy, b->win, cx, cy);
            b->pos_x = cx;
            b->pos_y = cy;
        }
    }
    if (b->render == RENDER_GL)
        backend_set_vsync(b, cfg->vsync); /* the driver's own default is 1 */
    if (cfg->mode != WINDOW_WINDOWED)
        backend_set_mode(b, cfg->mode, target_monitor);

    XFlush(g.dpy);
    return b;
}

void backend_destroy(BackendWindow *b)
{
    if (!b)
        return;
    if (b->grabbed || b->captured)
        XUngrabPointer(g.dpy, CurrentTime);
    if (b->xic)
        XDestroyIC(b->xic);
    if (b->image)
        XDestroyImage(b->image);
    if (b->gc)
        XFreeGC(g.dpy, b->gc);
    if (b->render == RENDER_GL && !g.io_lost && g.use_egl)
    {
        egl_bind(&b->gl_cfg);
        if ((b->eglc && eglGetCurrentContext() == b->eglc) || (b->egls && eglGetCurrentSurface(EGL_DRAW) == b->egls))
            eglMakeCurrent(g.egl, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (b->egls)
            eglDestroySurface(g.egl, b->egls);
        if (b->eglc)
            eglDestroyContext(g.egl, b->eglc);
    }
    else if (b->render == RENDER_GL && !g.io_lost)
    {
        /* Leave another window's context current, unless it draws to this window. */
        if (glXGetCurrentContext() == b->glc || glXGetCurrentDrawable() == b->win)
            glXMakeCurrent(g.dpy, None, NULL);
        if (b->glc)
            glXDestroyContext(g.dpy, b->glc);
    }
    XDeleteContext(g.dpy, b->win, g.ctx);
    for (BackendWindow **pp = &g.windows; *pp; pp = &(*pp)->next)
        if (*pp == b)
        {
            *pp = b->next;
            break;
        }
    free(b->pending);
    xdnd_free_drop(b);
    if (b->hidden_cursor)
        XFreeCursor(g.dpy, b->hidden_cursor);
    XDestroyWindow(g.dpy, b->win);
    XFreeColormap(g.dpy, b->colormap);
    /* Without this the window stays on screen until something else flushes the connection. */
    XFlush(g.dpy);
    free(b);
}

/* ========================================================================== */
/*  event pump                                                                */
/* ========================================================================== */

static void push(BackendWindow *b, Event *e)
{
    core_push_event(b->core, e);
}

/* The key a keycode stands for, from the table (see g.keytab). XLookupKeysym costs some 190 instructions
   with what it calls, on every key event; the table costs one load. */
static int key_of(unsigned keycode)
{
    if (keycode >= 256)
        return translate_keysym(NoSymbol);
    int k = g.keytab[keycode] - 1;
    if (k < 0)
    {
        XKeyEvent probe;
        memset(&probe, 0, sizeof probe);
        probe.display = g.dpy;
        probe.keycode = keycode;
        k = translate_keysym(XLookupKeysym(&probe, 0));
        g.keytab[keycode] = (short)(k + 1);
    }
    return k;
}

/* The keyboard mapping changed (another client, setxkbmap, a layout switch, a keyboard plugged in). */
static void keymap_changed(void)
{
    memset(g.keytab, 0, sizeof g.keytab);
    g.lock_valid = false; /* a keymap that is loaded may move the lock modifiers: ask again */
}

static int lock_flags(unsigned locked_mods)
{
    return ((locked_mods & LockMask) ? KEYMOD_CAPS_LOCK : 0) | ((locked_mods & Mod2Mask) ? KEYMOD_NUM_LOCK : 0);
}

/* One round trip: the locks as the server has them now. */
static void lock_refresh(void)
{
    XkbStateRec st;
    if (XkbGetState(g.dpy, XkbUseCoreKbd, &st) == Success)
    {
        g.lock_state = lock_flags(st.locked_mods);
        g.lock_valid = true;
    }
}

/* Keys already down when the window gets the focus send no press of their own: they are
   read from the server's keymap, so a key held across a focus change keeps working. */
static void press_held_keys(BackendWindow *b)
{
    char keymap[32];
    XQueryKeymap(g.dpy, keymap);
    unsigned mods = 0;
    XkbStateRec st;
    if (XkbGetState(g.dpy, XkbUseCoreKbd, &st) == Success)
        mods = st.mods;
    for (int kc = 8; kc < 256; kc++)
    {
        if (!(keymap[kc / 8] & (1 << (kc % 8))) || b->kc_down[kc])
            continue;
        int key = key_of((unsigned)kc);
        b->kc_down[kc] = true;
        b->kc_gone[kc] = 0;
        b->kc_key[kc] = key;
        Event e = {.type = EVENT_KEY};
        e.data.key.key = key;
        e.data.key.scancode = kc;
        e.data.key.down = true;
        e.data.key.mods = translate_mods(mods);
        push(b, &e);
    }
}

static void key_text(BackendWindow *b, XEvent *ev);

static void handle_key(BackendWindow *b, XEvent *ev, bool down)
{
    Event e = {.type = EVENT_KEY};
    int key = key_of(ev->xkey.keycode);
    e.data.key.key = key;
    if (ev->xkey.keycode < 256)
    {
        b->kc_down[ev->xkey.keycode] = down;
        b->kc_gone[ev->xkey.keycode] = 0;
        b->kc_key[ev->xkey.keycode] = key;
        b->kc_serial[ev->xkey.keycode] = ev->xany.serial;
    }
    e.data.key.scancode = (int)ev->xkey.keycode;
    e.data.key.down = down;
    e.data.key.repeat = down && key > 0 && key < KEY_MAX && b->core->in.key_down[key];
    e.data.key.mods = translate_mods(ev->xkey.state);
    push(b, &e);

    if (down && !b->key_early)
        key_text(b, ev);
}

/* text: feed the IM and decode UTF-8 into codepoints. A key pressed with Ctrl or Super (Mod4) held is a shortcut and types
   nothing (the rule in platform.h): Xlib maps Ctrl+letter to a control character, which is dropped below, but it answers
   Ctrl+1, Ctrl+minus, Ctrl+comma with the plain character and Ctrl+space with a space. AltGr is Mod5, so what a layout
   puts on it is still text, and keycode 0 is the input method putting back what it composed or committed, which is text
   whatever the modifiers of the key that finished it. */
static void key_text(BackendWindow *b, XEvent *ev)
{
    if (ev->xkey.keycode != 0 && (ev->xkey.state & (ControlMask | Mod4Mask)))
        return;
    if (b->xic)
    {
        char buf[64];
        KeySym sym;
        Status status;
        int n = Xutf8LookupString(b->xic, &ev->xkey, buf, sizeof buf - 1, &sym, &status);
        if (n > 0)
        {
            buf[n] = '\0';
            for (const unsigned char *p = (unsigned char *)buf; *p;)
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
                    core_push_char(b->core, cp);
                p += len;
            }
        }
    }
}

static void handle_button(BackendWindow *b, XEvent *ev, bool down)
{
    unsigned int btn = ev->xbutton.button;
    if (btn == Button4 || btn == Button5 || btn == 6 || btn == 7)
    {
        if (!down)
            return;
        Event e = {.type = EVENT_MOUSE_WHEEL};
        if (btn == Button4)
            e.data.wheel.y = 1.0f;
        else if (btn == Button5)
            e.data.wheel.y = -1.0f;
        else if (btn == 6)
            e.data.wheel.x = -1.0f;
        else
            e.data.wheel.x = 1.0f;
        push(b, &e);
        return;
    }

    int mb;
    switch (btn)
    {
    case Button1:
        mb = MOUSE_LEFT;
        break;
    case Button2:
        mb = MOUSE_MIDDLE;
        break;
    case Button3:
        mb = MOUSE_RIGHT;
        break;
    case 8:
        mb = MOUSE_X1;
        break;
    case 9:
        mb = MOUSE_X2;
        break;
    default:
        return;
    }
    Event e = {.type = EVENT_MOUSE_BUTTON};
    e.data.mouse.button = mb;
    e.data.mouse.down = down;
    /* The captured mouse lives in a virtual space of its own (its moves say so); the real pointer sits near the
       centre of the window then, so a button must not report that. */
    e.data.mouse.x = b->cursor_mode == MOUSE_MODE_CAPTURED ? b->virt_x : ev->xbutton.x;
    e.data.mouse.y = b->cursor_mode == MOUSE_MODE_CAPTURED ? b->virt_y : ev->xbutton.y;
    push(b, &e);
}

/* ---- hit test: a custom title bar and resize edges ---- */

static unsigned int cursor_shape(int cursor);

static Cursor shape_cursor(int cursor)
{
    if (cursor < 0 || cursor >= CURSOR_COUNT)
        cursor = CURSOR_DEFAULT;
    if (!g.cursors[cursor])
        g.cursors[cursor] = XCreateFontCursor(g.dpy, cursor_shape(cursor));
    return g.cursors[cursor];
}

/* _NET_WM_MOVERESIZE directions, in HitTestResult order after HIT_DRAG. */
static int hit_direction(HitTestResult r)
{
    switch (r)
    {
    case HIT_RESIZE_TOPLEFT: return 0;
    case HIT_RESIZE_TOP: return 1;
    case HIT_RESIZE_TOPRIGHT: return 2;
    case HIT_RESIZE_RIGHT: return 3;
    case HIT_RESIZE_BOTTOMRIGHT: return 4;
    case HIT_RESIZE_BOTTOM: return 5;
    case HIT_RESIZE_BOTTOMLEFT: return 6;
    case HIT_RESIZE_LEFT: return 7;
    default: return 8; /* _NET_WM_MOVERESIZE_MOVE */
    }
}

static int hit_cursor_for(HitTestResult r)
{
    switch (r)
    {
    case HIT_RESIZE_TOPLEFT:
    case HIT_RESIZE_BOTTOMRIGHT: return CURSOR_RESIZE_NWSE;
    case HIT_RESIZE_TOPRIGHT:
    case HIT_RESIZE_BOTTOMLEFT: return CURSOR_RESIZE_NESW;
    case HIT_RESIZE_TOP:
    case HIT_RESIZE_BOTTOM: return CURSOR_RESIZE_NS;
    case HIT_RESIZE_LEFT:
    case HIT_RESIZE_RIGHT: return CURSOR_RESIZE_EW;
    default: return -1;
    }
}

/* A fixed size is said to the window manager as equal limits. */
static bool can_maximize(BackendWindow *b)
{
    XSizeHints hints;
    long supplied;
    if (!XGetWMNormalHints(g.dpy, b->win, &hints, &supplied))
        return true;
    return !((hints.flags & PMinSize) && (hints.flags & PMaxSize) && hints.min_width == hints.max_width &&
             hints.min_height == hints.max_height);
}

static bool wm_supports(Atom what)
{
    Atom type;
    int format;
    unsigned long count = 0, rest;
    unsigned char *data = NULL;
    bool found = false;
    if (XGetWindowProperty(g.dpy, g.root, XInternAtom(g.dpy, "_NET_SUPPORTED", False), 0, 4096, False, XA_ATOM, &type,
                           &format, &count, &rest, &data) == Success &&
        data && type == XA_ATOM && format == 32)
        for (unsigned long i = 0; i < count && !found; i++)
            found = ((Atom *)data)[i] == what;
    if (data)
        XFree(data);
    return found;
}

/* The window menu, at the pointer. False when the window manager has no way to be asked for it. */
static bool show_window_menu(BackendWindow *b, const XEvent *ev)
{
    Atom show = XInternAtom(g.dpy, "_GTK_SHOW_WINDOW_MENU", False);
    if (!wm_supports(show))
        return false;
    XUngrabPointer(g.dpy, CurrentTime);
    XEvent m;
    memset(&m, 0, sizeof m);
    m.xclient.type = ClientMessage;
    m.xclient.window = b->win;
    m.xclient.message_type = show;
    m.xclient.format = 32;
    m.xclient.data.l[0] = 2; /* the core pointer */
    m.xclient.data.l[1] = ev->xbutton.x_root;
    m.xclient.data.l[2] = ev->xbutton.y_root;
    XSendEvent(g.dpy, g.root, False, SubstructureNotifyMask | SubstructureRedirectMask, &m);
    XFlush(g.dpy);
    return true;
}

/* Returns true when the press was taken by the window manager. A press that came
   from XSendEvent is consumed too but not forwarded: it is not a real button
   press, and the window manager would wait for a release that never comes. */
static bool hit_press(BackendWindow *b, const XEvent *ev)
{
    if (!b->hit_cb || (ev->xbutton.button != Button1 && ev->xbutton.button != Button3))
        return false;
    HitTestResult r = b->hit_cb(b->hit_w, ev->xbutton.x, ev->xbutton.y, b->hit_user);
    if (ev->xbutton.button == Button3)
    {
        title_click_cancel(&b->title_click);
        return b->hit_menu = r == HIT_DRAG && show_window_menu(b, ev);
    }
    if (r != HIT_DRAG)
        title_click_cancel(&b->title_click);
    if (r == HIT_NORMAL)
        return false;
    b->hit_press = true;
    if (r == HIT_DRAG && title_click_press(&b->title_click, (uint32_t)ev->xbutton.time, ev->xbutton.x, ev->xbutton.y) &&
        can_maximize(b))
    {
        if (b->maximized)
            backend_restore(b);
        else
            backend_maximize(b);
        XFlush(g.dpy);
        return true;
    }
    if (ev->xbutton.send_event)
        return true;

    XUngrabPointer(g.dpy, CurrentTime);
    XEvent m;
    memset(&m, 0, sizeof m);
    m.xclient.type = ClientMessage;
    m.xclient.window = b->win;
    m.xclient.message_type = XInternAtom(g.dpy, "_NET_WM_MOVERESIZE", False);
    m.xclient.format = 32;
    m.xclient.data.l[0] = ev->xbutton.x_root;
    m.xclient.data.l[1] = ev->xbutton.y_root;
    m.xclient.data.l[2] = hit_direction(r);
    m.xclient.data.l[3] = Button1;
    m.xclient.data.l[4] = 1; /* a normal application */
    XSendEvent(g.dpy, g.root, False, SubstructureNotifyMask | SubstructureRedirectMask, &m);
    XFlush(g.dpy);
    return true;
}

/* The pointer over a resize edge shows the matching resize cursor. */
static void hit_motion(BackendWindow *b, int x, int y)
{
    if (!b->hit_cb || b->cursor_mode != MOUSE_MODE_NORMAL)
        return;
    int want = hit_cursor_for(b->hit_cb(b->hit_w, x, y, b->hit_user));
    if (want == b->hit_cursor)
        return;
    b->hit_cursor = want;
    XDefineCursor(g.dpy, b->win, want >= 0 ? shape_cursor(want) : (b->active_cursor ? b->active_cursor : None));
    XFlush(g.dpy);
}

void backend_set_hit_test(BackendWindow *b, PlatformWindow *w, HitTestFunc fn, void *user)
{
    b->hit_cb = fn;
    b->hit_w = w;
    b->hit_user = user;
    if (!fn && b->hit_cursor >= 0)
    {
        b->hit_cursor = -1;
        XDefineCursor(g.dpy, b->win, b->active_cursor ? b->active_cursor : None);
        XFlush(g.dpy);
    }
}

/* ---- drag and drop of files into the window (XDND, the protocol file managers use) ---- */

#define XDND_MAX_PATHS 4096
#define XDND_MAX_BYTES (1024 * 1024)
#define XDND_CONVERT_MS 5000 /* a source that never answers the selection cannot block later drags for longer */

static long xdnd_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long)(ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

/* A source that closed its window while dragging makes the server refuse what we
   send it; that is its loss, not a reason for the default X handler to end the app. */
static int xdnd_swallow_error(Display *d, XErrorEvent *e)
{
    (void)d;
    (void)e;
    return 0;
}

static void xdnd_send(Window to, Atom type, long l0, long l1, long l2, long l3, long l4)
{
    XEvent m;
    memset(&m, 0, sizeof m);
    m.xclient.type = ClientMessage;
    m.xclient.window = to;
    m.xclient.message_type = type;
    m.xclient.format = 32;
    m.xclient.data.l[0] = l0;
    m.xclient.data.l[1] = l1;
    m.xclient.data.l[2] = l2;
    m.xclient.data.l[3] = l3;
    m.xclient.data.l[4] = l4;
    XErrorHandler previous = XSetErrorHandler(xdnd_swallow_error);
    XSendEvent(g.dpy, to, False, NoEventMask, &m);
    XSync(g.dpy, False); /* the error of a dead window comes back with the reply */
    XSetErrorHandler(previous);
}

/* Whether the source offers text/uri-list. Up to three types come in the message;
   more than three are listed in the source's XdndTypeList property. */
static bool xdnd_offers_uri(Window src, const long *types, bool more)
{
    for (int i = 0; i < 3; i++)
        if ((Atom)types[i] == g.TEXT_URI_LIST)
            return true;
    if (!more)
        return false;

    Atom type;
    int format;
    unsigned long n, after;
    unsigned char *data = NULL;
    bool found = false;
    if (XGetWindowProperty(g.dpy, src, g.XdndTypeList, 0, 4096, False, XA_ATOM, &type, &format, &n, &after,
                           &data) == Success &&
        type == XA_ATOM && format == 32 && data)
    {
        const Atom *list = (const Atom *)data;
        for (unsigned long i = 0; i < n && !found; i++)
            found = list[i] == g.TEXT_URI_LIST;
    }
    if (data)
        XFree(data);
    return found;
}

/* The whole of a property of format 8, read in pieces. NULL when it is missing or
   too large; the result is NUL-terminated. */
static char *xdnd_read_text(Window w, Atom prop)
{
    size_t cap = 0, n = 0;
    char *buf = NULL;
    long offset = 0; /* in 32-bit units */
    for (;;)
    {
        Atom type;
        int format;
        unsigned long got, after;
        unsigned char *chunk = NULL;
        if (XGetWindowProperty(g.dpy, w, prop, offset, 16384, False, AnyPropertyType, &type, &format, &got, &after,
                               &chunk) != Success ||
            type == None || format != 8 || !chunk)
        {
            if (chunk)
                XFree(chunk);
            free(buf);
            return NULL;
        }
        if (n + got + 1 > cap)
        {
            size_t want = cap ? cap : 4096;
            while (want < n + got + 1)
                want *= 2;
            char *grown = realloc(buf, want);
            if (!grown)
            {
                XFree(chunk);
                free(buf);
                return NULL;
            }
            buf = grown;
            cap = want;
        }
        memcpy(buf + n, chunk, got);
        n += got;
        XFree(chunk);
        if (!after || n >= XDND_MAX_BYTES)
            break;
        offset += (long)(got / 4);
    }
    if (!buf)
        return NULL;
    buf[n] = 0;
    XDeleteProperty(g.dpy, w, prop);
    return buf;
}

static void xdnd_free_drop(BackendWindow *b)
{
    for (int i = 0; i < b->drop_n; i++)
        free(b->drop_paths[i]);
    free(b->drop_paths);
    b->drop_paths = NULL;
    b->drop_n = 0;
}

/* The selection of a drop arrived: read the paths, tell the core, and answer the source. */
static void xdnd_finish_drop(BackendWindow *b, Atom prop)
{
    Window src = b->xdnd_src;
    b->xdnd_src = None;
    b->xdnd_uri = false;
    b->xdnd_converting = false;

    char *paths[XDND_MAX_PATHS];
    int n = 0;
    char *text = prop != None ? xdnd_read_text(b->win, prop) : NULL;
    if (text)
    {
        n = uri_list_parse(text, paths, XDND_MAX_PATHS);
        free(text);
    }

    xdnd_free_drop(b);
    if (n)
    {
        b->drop_paths = malloc((size_t)n * sizeof *b->drop_paths);
        if (b->drop_paths)
        {
            memcpy(b->drop_paths, paths, (size_t)n * sizeof *paths);
            b->drop_n = n;
        }
        else
            for (int i = 0; i < n; i++)
                free(paths[i]);
    }

    if (b->drop_n && b->core)
    {
        Event e = {.type = EVENT_WINDOW_DROP};
        e.data.drop.count = b->drop_n;
        e.data.drop.paths = (const char **)b->drop_paths;
        push(b, &e);
    }
    if (src != None)
        xdnd_send(src, g.XdndFinished, (long)b->win, b->drop_n ? 1 : 0,
                  b->drop_n ? (long)g.XdndActionCopy : (long)None, 0, 0);
}

/* Returns false when the message is not an XDND one. */
static bool xdnd_client_message(BackendWindow *b, XClientMessageEvent *m)
{
    Atom t = m->message_type;
    if (m->format != 32)
        return false; /* the XDND messages are all of format 32: the words below would be other bytes */
    const long *l = m->data.l;
    Window src = (Window)l[0];

    if (t == g.XdndEnter)
    {
        if (b->xdnd_converting)
            return true;
        b->xdnd_src = src;
        b->xdnd_uri = xdnd_offers_uri(src, l + 2, (l[1] & 1) != 0);
        return true;
    }
    if (t == g.XdndPosition)
    {
        if (b->xdnd_converting || src != b->xdnd_src)
            return true;
        /* While something is dragged over the window the server sends no MotionNotify (the source holds the pointer): the place the source reports, in
           root coordinates, is the pointer's place. It is handed on as a pointer move, so that mouse_position() at the EVENT_WINDOW_DROP that follows is
           where the files were let go, and the application can show where they would land while they are still held. */
        if (b->xdnd_uri && b->cursor_mode != MOUSE_MODE_CAPTURED)
        {
            const int rx = (int)(((unsigned long)l[2] >> 16) & 0xffff), ry = (int)((unsigned long)l[2] & 0xffff);
            int wx = 0, wy = 0;
            Window child = None;
            if (XTranslateCoordinates(g.dpy, g.root, b->win, rx, ry, &wx, &wy, &child) && (wx != b->last_x || wy != b->last_y))
            {
                b->last_x = wx;
                b->last_y = wy;
                hit_motion(b, wx, wy);
                Event e = {.type = EVENT_MOUSE_MOVE};
                e.data.mouse.x = wx;
                e.data.mouse.y = wy;
                push(b, &e);
            }
        }
        /* the drop is copy only: the source gets what it asked for when we take it */
        xdnd_send(src, g.XdndStatus, (long)b->win, b->xdnd_uri ? 1 : 0, 0, 0,
                  b->xdnd_uri ? (long)g.XdndActionCopy : (long)None);
        return true;
    }
    if (t == g.XdndLeave)
    {
        if (!b->xdnd_converting && src == b->xdnd_src)
        {
            b->xdnd_src = None;
            b->xdnd_uri = false;
        }
        return true;
    }
    if (t == g.XdndDrop)
    {
        if (b->xdnd_converting || !b->xdnd_uri || src != b->xdnd_src)
            return true;
        b->xdnd_converting = true;
        b->xdnd_since = xdnd_now_ms();
        XConvertSelection(g.dpy, g.XdndSelection, g.TEXT_URI_LIST, g.XDND_DATA, b->win, (Time)l[2]);
        XFlush(g.dpy);
        return true;
    }
    return false;
}

/* MOUSE_MODE_CAPTURED: the pointer is confined to the window and sent back to the
   centre after every frame, so the motion never stops at an edge; relative motion is
   the difference between consecutive positions, and the echo of a warp is skipped. */
static void warp_to_center(BackendWindow *b)
{
    b->warp_x = b->width / 2;
    b->warp_y = b->height / 2;
    XWarpPointer(g.dpy, None, b->win, 0, 0, 0, 0, b->warp_x, b->warp_y);
    XFlush(g.dpy);
}

static void grab_pointer(BackendWindow *b)
{
    if (b->grabbed)
        return;
    int r = XGrabPointer(g.dpy, b->win, True, ButtonPressMask | ButtonReleaseMask | PointerMotionMask,
                         GrabModeAsync, GrabModeAsync, b->win, None, CurrentTime);
    if (r != GrabSuccess)
        return;
    b->grabbed = true;
    Window root, child;
    int rx, ry, wx, wy;
    unsigned mask;
    if (XQueryPointer(g.dpy, b->win, &root, &child, &rx, &ry, &wx, &wy, &mask))
    {
        b->last_x = wx;
        b->last_y = wy;
    }
    warp_to_center(b);
}

static void release_pointer(BackendWindow *b)
{
    if (!b->grabbed)
        return;
    if (!b->captured)
        XUngrabPointer(g.dpy, CurrentTime);
    b->grabbed = false;
    b->warp_x = b->warp_y = -1;
    XFlush(g.dpy);
}

/* An entry the input method never sent back (the local method takes a dead key and composes a new event of its own,
   keycode 0) stays in im_taken; one older than this, in server milliseconds, is dropped so the scan can be skipped. */
#define IM_TAKEN_STALE_MS 10000u

/* im_copy without its bookkeeping: whether the event is the method's copy of a key already reported. */
static bool im_is_copy(const BackendWindow *b, const XEvent *ev)
{
    if (b->im_taken_live)
        for (int i = 0; i < (int)(sizeof b->im_taken / sizeof b->im_taken[0]); i++)
            if (b->im_taken[i].type == ev->type && b->im_taken[i].keycode == ev->xkey.keycode &&
                b->im_taken[i].serial == ev->xany.serial && b->im_taken[i].time == ev->xkey.time)
                return true;
    return ev->xkey.keycode < 256 && (long)(ev->xany.serial - b->kc_serial[ev->xkey.keycode]) < 0;
}

static bool im_copy(BackendWindow *b, const XEvent *ev)
{
    if (b->im_taken_live)
    {
        for (int i = 0; i < (int)(sizeof b->im_taken / sizeof b->im_taken[0]); i++)
        {
            if (!b->im_taken[i].type)
                continue;
            if (b->im_taken[i].type == ev->type && b->im_taken[i].keycode == ev->xkey.keycode &&
                b->im_taken[i].serial == ev->xany.serial && b->im_taken[i].time == ev->xkey.time)
            {
                b->im_taken[i].type = 0;
                b->im_taken_live--;
                return true;
            }
            uint32_t age = (uint32_t)ev->xkey.time - (uint32_t)b->im_taken[i].time;
            if (age > IM_TAKEN_STALE_MS && age < 0x80000000u)
            {
                b->im_taken[i].type = 0;
                b->im_taken_live--;
            }
        }
    }
    return ev->xkey.keycode < 256 && (long)(ev->xany.serial - b->kc_serial[ev->xkey.keycode]) < 0;
}

static void process_event(BackendWindow *b, XEvent *ev);

static void key_early(BackendWindow *b, XEvent *ev)
{
    if (ev->xkey.keycode == 0 || ev->xkey.keycode >= 256)
        return;
    int i = b->im_taken_next;
    b->im_taken_next = (i + 1) % (int)(sizeof b->im_taken / sizeof b->im_taken[0]);
    if (!b->im_taken[i].type)
        b->im_taken_live++;
    b->im_taken[i].type = ev->type;
    b->im_taken[i].keycode = ev->xkey.keycode;
    b->im_taken[i].serial = ev->xany.serial;
    b->im_taken[i].time = ev->xkey.time;
    b->key_early = true;
    process_event(b, ev);
    b->key_early = false;
}

static void process_event(BackendWindow *b, XEvent *ev)
{
    switch (ev->type)
    {
    case ClientMessage:
        if (xdnd_client_message(b, &ev->xclient))
            break;
        /* only the window manager's own message closes the window: WM_PROTOCOLS, format 32, the atom first (any other
           message whose first word happened to be that atom used to) */
        if (ev->xclient.message_type == g.WM_PROTOCOLS && ev->xclient.format == 32 &&
            (Atom)ev->xclient.data.l[0] == g.WM_DELETE_WINDOW)
        {
            Event e = {.type = EVENT_WINDOW_CLOSE};
            push(b, &e);
        }
        break;

    case SelectionNotify:
        /* the answer to our XConvertSelection: the property is the one asked for (XDND_DATA) or the drop is refused;
           another name would make us read, and then delete, any property of the window the sender chose */
        if (ev->xselection.selection == g.XdndSelection && b->xdnd_converting)
            xdnd_finish_drop(b, ev->xselection.property == g.XDND_DATA ? g.XDND_DATA : None);
        break;

    case ConfigureNotify:
    {
        int nw = ev->xconfigure.width, nh = ev->xconfigure.height;
        if (nw != b->width || nh != b->height)
        {
            b->width = nw;
            b->height = nh;
            Event r = {.type = EVENT_WINDOW_RESIZE};
            r.data.resize.w = nw;
            r.data.resize.h = nh;
            push(b, &r);
            Event fbr = {.type = EVENT_WINDOW_FB_RESIZE};
            fbr.data.resize.w = nw; /* X11 has no per-window scaling: fb == size */
            fbr.data.resize.h = nh;
            push(b, &fbr);
        }
        if (ev->xconfigure.x != b->pos_x || ev->xconfigure.y != b->pos_y)
        {
            b->pos_x = ev->xconfigure.x;
            b->pos_y = ev->xconfigure.y;
            Event m = {.type = EVENT_WINDOW_MOVE};
            m.data.move.x = b->pos_x;
            m.data.move.y = b->pos_y;
            push(b, &m);
        }
        break;
    }

    case KeyPress:
        if (ev->xkey.keycode == 0 || (!b->key_early && im_copy(b, ev)))
        {
            /* keycode 0 is what the input method puts back once it has composed a character; one sent by another
               client (XSendEvent) is not that, and Xlib reads a composed string that is not there for it */
            if (ev->xkey.keycode != 0 || !ev->xkey.send_event)
                key_text(b, ev);
            break;
        }
        handle_key(b, ev, true);
        break;
    case KeyRelease:
        if (!b->key_early && im_copy(b, ev))
            break;
        /* swallow the synthetic release of an auto-repeat pair */
        if (!g.detectable_repeat && XEventsQueued(g.dpy, QueuedAfterReading))
        {
            XEvent next;
            XPeekEvent(g.dpy, &next);
            if (next.type == KeyPress && next.xkey.time == ev->xkey.time &&
                next.xkey.keycode == ev->xkey.keycode)
            {
                XNextEvent(g.dpy, &next);
                Event e = {.type = EVENT_KEY};
                e.data.key.key = key_of(next.xkey.keycode);
                e.data.key.scancode = (int)next.xkey.keycode;
                e.data.key.down = true;
                e.data.key.repeat = true;
                e.data.key.mods = translate_mods(next.xkey.state);
                push(b, &e);
                break;
            }
        }
        handle_key(b, ev, false);
        break;

    case ButtonPress:
        /* A new press means the one the window manager took (a title-bar drag) is over, whether or not the release
           ever came back to this window: the flag must not swallow the release of this one. */
        if (ev->xbutton.button == Button1)
            b->hit_press = false;
        else if (ev->xbutton.button == Button3)
            b->hit_menu = false;
        if (hit_press(b, ev))
            break;
        handle_button(b, ev, true);
        break;
    case ButtonRelease:
        if (b->hit_press && ev->xbutton.button == Button1)
        {
            b->hit_press = false; /* the release of a press the window manager took */
            break;
        }
        if (b->hit_menu && ev->xbutton.button == Button3)
        {
            b->hit_menu = false;
            break;
        }
        handle_button(b, ev, false);
        break;

    case MotionNotify:
    {
        const int x = ev->xmotion.x, y = ev->xmotion.y;
        if (b->cursor_mode == MOUSE_MODE_CAPTURED && b->grabbed)
        {
            if (b->reanchor)
                b->reanchor = false;
            else if (x != b->warp_x || y != b->warp_y)
            {
                b->virt_x += x - b->last_x;
                b->virt_y += y - b->last_y;
                Event e = {.type = EVENT_MOUSE_MOVE};
                e.data.mouse.x = b->virt_x;
                e.data.mouse.y = b->virt_y;
                e.data.mouse.dx = x - b->last_x;
                e.data.mouse.dy = y - b->last_y;
                push(b, &e);
            }
            b->last_x = x;
            b->last_y = y;
            break;
        }
        b->last_x = x;
        b->last_y = y;
        if (b->cursor_mode == MOUSE_MODE_CAPTURED)
            break;
        hit_motion(b, x, y);
        Event e = {.type = EVENT_MOUSE_MOVE};
        e.data.mouse.x = x;
        e.data.mouse.y = y;
        push(b, &e);
        break;
    }

    case EnterNotify:
    case LeaveNotify:
    {
        const bool entered = ev->type == EnterNotify;
        if (b->cursor_mode == MOUSE_MODE_CAPTURED)
            b->reanchor = true;
        /* The server also says "left" when a button held outside the window is let go (the implicit grab ends) and
           "entered" when a grab starts with the pointer inside: the window already knew. */
        if (entered == b->hovered)
            break;
        b->hovered = entered;
        Event e = {.type = EVENT_WINDOW_ENTER};
        e.data.enter.entered = b->hovered;
        push(b, &e);
        break;
    }

    case FocusIn:
    case FocusOut:
    {
        /* another client grabbing the keyboard for a moment (a global shortcut, an input
           method) moves the focus away and back while the user never left: keys stay held */
        if (ev->xfocus.mode == NotifyGrab || ev->xfocus.mode == NotifyUngrab)
            break;
        if (ev->type == FocusOut && ev->xfocus.detail == NotifyInferior)
            break;
        b->focused = ev->type == FocusIn;
        if (b->focused && g.lock_valid)
            lock_refresh(); /* a lock changed while no window had the focus is read again: belt and braces over the events */
        if (!b->focused)
            memset(b->kc_down, 0, sizeof b->kc_down); /* the core drops every key on focus loss too */
        if (b->cursor_mode == MOUSE_MODE_CAPTURED)
        {
            if (b->focused)
                grab_pointer(b);
            else
                release_pointer(b);
        }
        if (b->xic)
            (b->focused && b->text_input ? XSetICFocus : XUnsetICFocus)(b->xic);
        Event e = {.type = EVENT_WINDOW_FOCUS};
        e.data.focus.gained = b->focused;
        push(b, &e);
        if (b->focused)
            press_held_keys(b);
        break;
    }

    case MapNotify:
        b->visible = true;
        break;
    case UnmapNotify:
        b->visible = false;
        break;
    case PropertyNotify:
        if (ev->xproperty.atom == g.NET_WM_STATE)
            refresh_wm_state(b);
        break;
    }
}

/* ---- clipboard, serving side: we own the CLIPBOARD or the PRIMARY selection ---- */

static ClipSel *clip_sel_of(Atom selection)
{
    for (int i = 0; i < SEL_COUNT; i++)
        if (g.sel[i].atom == selection)
            return &g.sel[i];
    return NULL;
}

static bool clip_is_text_target(Atom t)
{
    return t == g.UTF8_STRING || t == XA_STRING || t == g.TEXT_PLAIN || t == g.TEXT_PLAIN_UTF8 || t == g.TEXT;
}

static const ClipEntry *clip_find_target(const ClipSel *s, Atom target)
{
    for (int i = 0; i < s->clip_count; i++)
    {
        const ClipEntry *e = &s->clip[i];
        if (clip_mime_equal(e->mime, CLIPBOARD_TEXT) ? clip_is_text_target(target) : e->atom == target)
            return e;
    }
    return NULL;
}

/* X errors from a requestor that died mid-transfer must not kill the process. */
static int clip_swallow_error(Display *d, XErrorEvent *e)
{
    (void)d;
    (void)e;
    return 0;
}

/* The transfers whose data is in the entries of `s`: they point into memory that is about to be freed. */
static void clip_incr_abort(const ClipSel *s)
{
    XErrorHandler previous = XSetErrorHandler(clip_swallow_error);
    for (int i = 0; i < CLIP_INCR_MAX; i++)
        if (g.incr[i].active && &g.sel[g.incr[i].sel] == s)
        {
            XSelectInput(g.dpy, g.incr[i].requestor, NoEventMask);
            g.incr[i].active = false;
        }
    XSync(g.dpy, False);
    XSetErrorHandler(previous);
}

static void clip_free_entries(ClipSel *s)
{
    clip_incr_abort(s);
    for (int i = 0; i < s->clip_count; i++)
    {
        free(s->clip[i].mime);
        free(s->clip[i].data);
    }
    s->clip_count = 0;
}

/* Send the next chunk of an INCR transfer when the requestor has read the last one
   (it deletes the property). A zero-length chunk ends the transfer. Returns true
   if the event belonged to a transfer. */
static bool clip_incr_property_event(const XPropertyEvent *pe)
{
    for (int i = 0; i < CLIP_INCR_MAX; i++)
    {
        IncrOut *t = &g.incr[i];
        if (!t->active || pe->window != t->requestor || pe->atom != t->property)
            continue;
        if (pe->state == PropertyDelete)
        {
            size_t left = t->size - t->offset;
            size_t n = left > CLIP_CHUNK_MAX ? CLIP_CHUNK_MAX : left;
            XErrorHandler previous = XSetErrorHandler(clip_swallow_error);
            XChangeProperty(g.dpy, t->requestor, t->property, t->target, 8, PropModeReplace,
                            t->data + t->offset, (int)n);
            t->offset += n;
            if (n == 0)
            {
                XSelectInput(g.dpy, t->requestor, NoEventMask);
                t->active = false;
            }
            XSync(g.dpy, False);
            XSetErrorHandler(previous);
        }
        return true;
    }
    return false;
}

/* Answer a request for one of our selections (we are the owner). */
static void answer_selection_request(XSelectionRequestEvent *req)
{
    ClipSel *s = clip_sel_of(req->selection);
    XSelectionEvent resp = {0};
    resp.type = SelectionNotify;
    resp.display = req->display;
    resp.requestor = req->requestor;
    resp.selection = req->selection;
    resp.target = req->target;
    resp.time = req->time;
    resp.property = None;

    Atom prop = req->property != None ? req->property : req->target; /* old clients */
    XErrorHandler previous = XSetErrorHandler(clip_swallow_error);

    if (!s)
    {
        /* not ours */
    }
    else if (req->target == g.TARGETS)
    {
        Atom targets[1 + CLIP_MAX * 4];
        int n = 0;
        targets[n++] = g.TARGETS;
        for (int i = 0; i < s->clip_count; i++)
        {
            if (clip_mime_equal(s->clip[i].mime, CLIPBOARD_TEXT))
            {
                targets[n++] = g.UTF8_STRING;
                targets[n++] = g.TEXT_PLAIN_UTF8;
                targets[n++] = g.TEXT_PLAIN;
                targets[n++] = XA_STRING;
            }
            else
                targets[n++] = s->clip[i].atom;
        }
        XChangeProperty(g.dpy, req->requestor, prop, XA_ATOM, 32, PropModeReplace,
                        (unsigned char *)targets, n);
        resp.property = prop;
    }
    else
    {
        const ClipEntry *e = clip_find_target(s, req->target);
        if (e && e->size <= CLIP_CHUNK_MAX)
        {
            XChangeProperty(g.dpy, req->requestor, prop, req->target, 8, PropModeReplace,
                            e->data, (int)e->size);
            resp.property = prop;
        }
        else if (e)
        {
            /* Too big for one property: announce INCR and send chunks as the requestor
               consumes them (clip_incr_property_event). */
            for (int i = 0; i < CLIP_INCR_MAX; i++)
            {
                if (g.incr[i].active)
                    continue;
                g.incr[i] = (IncrOut){true, req->requestor, prop, req->target, e->data, e->size, 0, (int)(s - g.sel)};
                XSelectInput(g.dpy, req->requestor, PropertyChangeMask);
                long total = (long)e->size;
                XChangeProperty(g.dpy, req->requestor, prop, g.INCR, 32, PropModeReplace,
                                (unsigned char *)&total, 1);
                resp.property = prop;
                break;
            }
        }
    }
    XSendEvent(g.dpy, req->requestor, True, NoEventMask, (XEvent *)&resp);
    XSync(g.dpy, False);
    XSetErrorHandler(previous);
}

/* A queued event for a window: an Xlib event or a finger from XInput 2. */
typedef struct PendingX
{
    bool is_touch;
    bool im_taken;
    XEvent ev;
    TouchPhase phase;
    int touch_id;
    float x, y;
} PendingX;

/* All windows share one X connection and one event queue, so a window's pump meets
   events that belong to the others. Each such event is kept on its owner's pending
   list and processed in the owner's own pump: that keeps a window's per-frame input
   (edges, the frame's event list) in step with its own begin_frame. */
#define PENDING_MAX 4096

static bool pending_is_motion(const PendingX *it)
{
    return !it->is_touch && !it->im_taken && it->ev.type == MotionNotify;
}

/* The echo of the warp that sends a captured pointer back to the centre (see MotionNotify in process_event): not
   motion, but the place the pointer is at now. */
static bool pending_is_warp_echo(const BackendWindow *owner, const PendingX *it)
{
    return pending_is_motion(it) && it->ev.xmotion.x == owner->warp_x && it->ev.xmotion.y == owner->warp_y;
}

/* A window nobody pumps for a while (the one under a nested modal loop) still gets the pointer's motion over it, a
   lot of it. When the list is full, a motion directly followed by another motion says nothing the next one does not,
   so those go; every button, key, focus and crossing event stays, in order. Returns how many were removed.
   The captured mouse measures each motion from the one before it, so a motion can only go when the next one measures
   from the same place: the echo of a warp stays, and so does the motion before it (the pointer was moved from there
   by the warp, and what it travelled up to there counts). Without that the first real motion after the echo would be
   measured from before the warp and the virtual pointer would be off by the distance the warp covered. */
static int pending_compact(BackendWindow *owner)
{
    int kept = 0;
    for (int i = 0; i < owner->pending_n; i++)
    {
        const PendingX *it = &owner->pending[i];
        const PendingX *next = i + 1 < owner->pending_n ? &owner->pending[i + 1] : NULL;
        if (pending_is_motion(it) && next && pending_is_motion(next) && !pending_is_warp_echo(owner, it) &&
            !pending_is_warp_echo(owner, next))
            continue;
        owner->pending[kept++] = *it;
    }
    int removed = owner->pending_n - kept;
    owner->pending_n = kept;
    return removed;
}

static void defer_item(BackendWindow *owner, const PendingX *item)
{
    if (owner->pending_n == owner->pending_cap)
    {
        if (owner->pending_cap >= PENDING_MAX)
        {
            if (pending_compact(owner) == 0)
                return; /* a window nobody pumps, and nothing to spare: drop rather than grow without bound */
        }
        else
        {
            int cap = owner->pending_cap ? owner->pending_cap * 2 : 64;
            PendingX *grown = realloc(owner->pending, (size_t)cap * sizeof *grown);
            if (!grown)
                return;
            owner->pending = grown;
            owner->pending_cap = cap;
        }
    }
    owner->pending[owner->pending_n++] = *item;
}

/* A captured window that another window's pump finds the focus change of (the nested modal loop: only the modal
   window is pumped) cannot wait for its own pump to let go of the pointer, or the user could not reach the modal. The
   rest of the focus event is still the owner's to handle, in order, when it pumps. */
static void focus_moves_pointer_grab(BackendWindow *owner, const XEvent *ev)
{
    if (owner->cursor_mode != MOUSE_MODE_CAPTURED)
        return;
    if (ev->xfocus.mode == NotifyGrab || ev->xfocus.mode == NotifyUngrab)
        return;
    if (ev->type == FocusOut && ev->xfocus.detail == NotifyInferior)
        return;
    if (ev->type == FocusIn)
        grab_pointer(owner);
    else
        release_pointer(owner);
}

static void defer_event(BackendWindow *owner, const XEvent *ev)
{
    PendingX item;
    memset(&item, 0, sizeof item);
    item.ev = *ev;
    defer_item(owner, &item);
}

static void process_item(BackendWindow *b, const PendingX *it)
{
    if (it->is_touch)
        core_push_touch(b->core, it->phase, it->touch_id, it->x, it->y, it->phase == TOUCH_UP ? 0.0f : 1.0f);
    else
    {
        XEvent ev = it->ev; /* process_event may touch it */
        if (it->im_taken)
            key_early(b, &ev);
        else
            process_event(b, &ev);
    }
}

#if ZEN_HAVE_XI2
/* One XInput 2 touch event: raise it for the window it landed on. */
static void handle_xi_touch(BackendWindow *b, const XIDeviceEvent *de)
{
    PendingX it;
    memset(&it, 0, sizeof it);
    it.is_touch = true;
    it.touch_id = (int)de->detail;
    it.x = (float)de->event_x;
    it.y = (float)de->event_y;
    it.phase = de->evtype == XI_TouchBegin ? TOUCH_DOWN : de->evtype == XI_TouchUpdate ? TOUCH_MOVE : TOUCH_UP;

    if (de->event == b->win)
    {
        process_item(b, &it);
        return;
    }
    XPointer found = NULL;
    if (XFindContext(g.dpy, de->event, g.ctx, &found) == 0 && found)
        defer_item((BackendWindow *)found, &it);
}
#endif

/* A key release can go missing (an input method that eats it, a grab that ended
   without a FocusIn, a compositor that drops it) and the key then stays down for
   good. The server knows which keys are really held, so compare: a key we think is
   down that the server says is up gets its release. Only when nothing is waiting in
   the queue, so a release that is merely on its way is never anticipated, and only
   after the server has said so for STUCK_KEY_GRACE: an input method re-sends key
   events itself, and a synthetic event (XSendEvent) the server never held at all. */
#define STUCK_KEY_GRACE 0.3
/* The question costs two round trips (XQueryKeymap and XkbGetState), and the frame waits for both answers; while a key
   is held (a game's W, a held arrow) it used to be asked every frame. A third of the grace is as often as it can matter:
   a lost release is believed 0.3 s after the server first says so, and is then found within 0.1 s of that. */
#define STUCK_KEY_INTERVAL 0.1

static Bool see_key_event(Display *display, XEvent *ev, XPointer found)
{
    (void)display;
    if (ev->type == KeyPress || ev->type == KeyRelease)
        *(bool *)found = true;
    return False;
}

static bool key_event_waiting(void)
{
    XPending(g.dpy);
    bool found = false;
    XEvent ev;
    XCheckIfEvent(g.dpy, &ev, see_key_event, (XPointer)&found);
    return found;
}

static void sync_stuck_keys(BackendWindow *b)
{
    if (!b->focused)
        return;
    bool any = false;
    for (int kc = 0; kc < 256 && !any; kc++)
        any = b->kc_down[kc];
    if (!any || key_event_waiting())
        return;
    double asked = time_seconds();
    if (asked < b->stuck_next)
        return;

    char keymap[32];
    XQueryKeymap(g.dpy, keymap);
    if (key_event_waiting()) /* something came in during the round trip: look again next frame */
        return;
    b->stuck_next = asked + STUCK_KEY_INTERVAL;

    unsigned mods = 0;
    XkbStateRec st;
    if (XkbGetState(g.dpy, XkbUseCoreKbd, &st) == Success)
        mods = st.mods;
    double now = time_seconds();
    for (int kc = 0; kc < 256; kc++)
    {
        if (!b->kc_down[kc])
            continue;
        if (keymap[kc / 8] & (1 << (kc % 8)))
        {
            b->kc_gone[kc] = 0;
            continue;
        }
        if (b->kc_gone[kc] == 0)
            b->kc_gone[kc] = now;
        if (now - b->kc_gone[kc] < STUCK_KEY_GRACE)
            continue;
        b->kc_down[kc] = false;
        Event e = {.type = EVENT_KEY};
        e.data.key.key = b->kc_key[kc];
        e.data.key.scancode = kc;
        e.data.key.down = false;
        e.data.key.mods = translate_mods(mods);
        push(b, &e);
    }
}

static void key_taken_by_im(BackendWindow *b, XEvent *ev)
{
    if (ev->xkey.window == b->win)
    {
        key_early(b, ev);
        return;
    }
    XPointer found = NULL;
    if (XFindContext(g.dpy, ev->xkey.window, g.ctx, &found) == 0 && found)
    {
        PendingX item;
        memset(&item, 0, sizeof item);
        item.im_taken = true;
        item.ev = *ev;
        defer_item((BackendWindow *)found, &item);
    }
}

/* ---- sleeping until the server, a gamepad or platform_wake has something (platform_wait_events) ---- */

#define WAIT_PADS 40 /* the descriptors of the gamepads and joysticks, and the one that watches /dev/input */

static inline bool handle_global_event(XEvent *ev) __attribute__((always_inline));

/* How long the pump can wait for work that is not an event: -1 for none. A key held in a focused window is looked at (the
   server is asked whether it really is down) every STUCK_KEY_INTERVAL; a drop that waits for its files gives up
   XDND_CONVERT_MS after it began. */
static int64_t wait_service_ns(void)
{
    int64_t ns = -1;
    for (const BackendWindow *b = g.windows; b; b = b->next)
    {
        if (b->xdnd_converting)
        {
            long left = XDND_CONVERT_MS + 1 - (xdnd_now_ms() - b->xdnd_since); /* the pump gives up when it is more than that */
            int64_t d = left > 0 ? (int64_t)left * 1000000 : 0;
            ns = ns < 0 || d < ns ? d : ns;
        }
        if (b->focused)
        {
            bool any = false;
            for (int kc = 0; kc < 256 && !any; kc++)
                any = b->kc_down[kc];
            if (any)
            {
                int64_t d = (int64_t)(STUCK_KEY_INTERVAL * 1e9);
                ns = ns < 0 || d < ns ? d : ns;
            }
        }
    }
    return ns;
}

/* Whether the pump has something in Xlib's queue (XPending also reads what the server sent). The input method's own
   traffic at the head of the queue (the XIM ClientMessages ibus sends after a key, say) is handed to it here and dropped:
   the pump would only give it to XFilterEvent too and have nothing for the program, and the wait would end in an empty
   frame each time (test_wait_x11 under ibus). Only the head, so the order of what stays does not change; keys always
   stay, the pump has to see which ones the method takes.
   The head comes off the queue BEFORE it is filtered, never after: handling a message of the method (a forwarded key, a
   commit) puts the key it carries back at the head of the queue (XPutBackEvent), and an XNextEvent after the filter took
   that key in the message's place: the key was lost and the message was handled a second time (J15: under ibus a program
   that sleeps here between frames typed almost nothing, test_input_x11 'text while waiting'). What the filter does not
   take goes back where it was.
   The key the method hands back is work, with one exception: its copy of a release already reported. The pump only
   knows it for a copy and drops it (process_event, KeyRelease), so it is dropped the same way here rather than end the
   wait in an empty frame (test_wait_x11 'a key held' under ibus, after the release). A copy of a press is work: it
   carries the text. */
static bool queue_has_work(void)
{
    while (XPending(g.dpy) > 0)
    {
        XEvent ev;
        XPeekEvent(g.dpy, &ev);
        if (ev.type == KeyRelease)
        {
            XPointer found = NULL;
            BackendWindow *b = XFindContext(g.dpy, ev.xkey.window, g.ctx, &found) == 0 ? (BackendWindow *)found : NULL;
            if (!b || !im_is_copy(b, &ev))
                return true;
            XNextEvent(g.dpy, &ev);
            XEvent orig = ev;
            if (XFilterEvent(&ev, None))
            {
                key_taken_by_im(b, &orig); /* what the pump does with it */
                return true;
            }
            process_event(b, &ev);
            continue;
        }
        if (ev.type == KeyPress || ev.type == GenericEvent)
            return true;
        XNextEvent(g.dpy, &ev);
        if (!XFilterEvent(&ev, None))
        {
            XPutBackEvent(g.dpy, &ev);
            return true;
        }
    }
    return false;
}

/* The order is what makes this free of the lost wake-up: XPending first (it flushes our requests, reads what the server has
   sent into Xlib's queue, and also sees events that xcb under Xlib has queued, which XQLength does not), and only when it
   says nothing is there, poll on the socket. Events that something else read off the socket (a reply wait in this
   thread earlier, say) are in that queue and make XPending return them; the socket itself is quiet then and poll would
   sleep through them. The other end of the race, a call in another thread of ours that leaves events in the queue while
   this one is between XPending and poll, is closed where those calls are (the GL worker: wake_if_queued). */
bool backend_wait_events(int64_t timeout_ns)
{
    for (const BackendWindow *b = g.windows; b; b = b->next)
        if (b->pending_n > 0)
            return true; /* read by another window's pump, kept for this one: the pump has it */
    int64_t limit = timeout_ns, service = wait_service_ns();
    if (service >= 0 && (limit < 0 || service < limit))
        limit = service;
    const int64_t start = (int64_t)time_nanos();
    for (;;)
    {
        if (g.io_lost)
            return true;
        if (!g.windows)
        {
            /* No window is left (the program destroyed them all and sleeps until a wake, or a new window): the events that
               are still coming (the ones for the windows that went) have no pump to be read by and would end every wait at
               once, for ever. What is for the clipboard is served, the rest is dropped. */
            while (XPending(g.dpy) > 0)
            {
                XEvent ev;
                XNextEvent(g.dpy, &ev);
                if (!XFilterEvent(&ev, None))
                    handle_global_event(&ev);
            }
        }
        else if (queue_has_work())
            return true;
        int64_t left = -1;
        if (limit >= 0)
        {
            left = limit - ((int64_t)time_nanos() - start);
            if (left < 0)
                left = 0;
        }
        struct pollfd fds[2 + WAIT_PADS];
        int pad_fds[WAIT_PADS], n = 0;
        fds[n++] = (struct pollfd){.fd = ConnectionNumber(g.dpy), .events = POLLIN};
        int wake = core_wake_fd();
        if (wake >= 0)
            fds[n++] = (struct pollfd){.fd = wake, .events = POLLIN};
        const int first_pad = n;
        int pads = gamepad_wait_fds(pad_fds, WAIT_PADS);
        for (int i = 0; i < pads; i++)
            fds[n++] = (struct pollfd){.fd = pad_fds[i], .events = POLLIN};
        int r = poll(fds, (nfds_t)n, (int)core_wait_ms(left));
        if (r < 0)
            return false; /* EINTR: a signal; the caller may have a flag to look at */
        if (r > 0)
        {
            if (fds[0].revents & POLLNVAL)
                return true; /* the connection's descriptor is gone: let the pump find out */
            bool woke = wake >= 0 && (fds[1].revents & POLLIN) && core_wake_take();
            bool pad = false;
            for (int i = first_pad; i < n; i++)
                pad |= fds[i].revents != 0;
            if (woke || pad)
                return true;
        }
        if (limit >= 0 && (int64_t)time_nanos() - start >= limit)
            return g.io_lost || (g.windows && queue_has_work());
    }
}

void backend_wake(void)
{
}

/* After a call another thread made on the connection (the GL worker's, which waits for replies): the replies it waited for
   may have been preceded by events, which Xlib then keeps in its queue while the socket is quiet. The main thread's wait
   would not see them. A wake does. */
static void wake_if_queued(void)
{
    if (XEventsQueued(g.dpy, QueuedAlready) > 0)
        platform_wake();
}

/* The events that belong to no window: the keyboard mapping changing, and the clipboard (the selection is owned through
   the helper window, which no pump of a window has to be told about). True when the event was one of them. */
static inline bool handle_global_event(XEvent *ev)
{
    if (ev->type == MappingNotify)
    {
        if (ev->xmapping.request != MappingPointer)
        {
            XRefreshKeyboardMapping(&ev->xmapping); /* Xlib's own copy, which XLookupKeysym reads */
            keymap_changed();
        }
        return true;
    }
    if (g.xkb_event_base && ev->type == g.xkb_event_base)
    {
        int t = ((const XkbAnyEvent *)ev)->xkb_type;
        if (t == XkbMapNotify || t == XkbNewKeyboardNotify)
            keymap_changed();
        else if (t == XkbStateNotify)
        {
            const XkbStateNotifyEvent *sn = (const XkbStateNotifyEvent *)ev;
            g.lock_state = lock_flags(sn->locked_mods);
            g.lock_valid = true;
        }
        return true;
    }
    if (ev->type == SelectionRequest)
    {
        answer_selection_request(&ev->xselectionrequest);
        return true;
    }
    if (ev->type == SelectionClear)
    {
        /* another program took the selection (CLIPBOARD and PRIMARY alike), or we gave it up: what we offered is not wanted
           any more. The message may be old: the server sent it when the ownership changed, and it waits in the queue until
           this pump, by when the selection can be ours again (clipboard_set after clipboard_set(NULL), or after another
           program took it); the server says who owns it now, and what was just set stays. */
        ClipSel *lost = clip_sel_of(ev->xselectionclear.selection);
        if (lost && XGetSelectionOwner(g.dpy, lost->atom) != g.helper)
        {
            /* only what we still offered is a loss: the program that gave the selection up (clip_set with nothing) has
               freed its entries already, and its own message arrives here late */
            const bool offered = lost->clip_count > 0;
            clip_free_entries(lost);
            if (offered)
                core_selection_lost((int)(lost - g.sel)); /* SEL_CLIPBOARD and SEL_PRIMARY are SELECTION_CLIPBOARD and SELECTION_PRIMARY */
        }
        return true;
    }
    return ev->type == PropertyNotify && clip_incr_property_event(&ev->xproperty);
}

void backend_pump_events(BackendWindow *b, Core *core)
{
    b->core = core;
    if (g.io_lost)
    {
        /* nothing more will come, nothing can be sent: the window is closed, once, through the usual close path */
        if (!b->lost_told)
        {
            b->lost_told = true;
            Event e = {.type = EVENT_WINDOW_CLOSE};
            push(b, &e);
        }
        return;
    }
    if (b->xdnd_converting && xdnd_now_ms() - b->xdnd_since > XDND_CONVERT_MS)
        xdnd_finish_drop(b, None); /* the source never sent the files: answer it as refused */

    /* Older than anything still in the queue, so first. */
    for (int i = 0; i < b->pending_n; i++)
        process_item(b, &b->pending[i]);
    b->pending_n = 0;
    flush_preedit(b);

    /* XQLength is a read of the queue; XPending (a call that takes the display lock and flushes the output buffer, some
       160 instructions) is only needed when the queue has run dry, to read what the server sent meanwhile. */
    while (XQLength(g.dpy) || XPending(g.dpy))
    {
        XEvent ev;
        XNextEvent(g.dpy, &ev);
        if (ev.type == KeyPress || ev.type == KeyRelease)
        {
            if (g.im_lazy)
                im_open_local();
            XEvent orig = ev;
            if (XFilterEvent(&ev, None))
            {
                key_taken_by_im(b, &orig);
                continue;
            }
        }
        else if (XFilterEvent(&ev, None))
            continue;
        if (handle_global_event(&ev))
            continue;
#if ZEN_HAVE_XI2
        if (ev.type == GenericEvent && g.xi_touch && ev.xcookie.extension == g.xi_opcode)
        {
            if (XGetEventData(g.dpy, &ev.xcookie))
            {
                const XIDeviceEvent *de = ev.xcookie.data;
                if (de->evtype == XI_TouchBegin || de->evtype == XI_TouchUpdate || de->evtype == XI_TouchEnd)
                    handle_xi_touch(b, de);
                XFreeEventData(g.dpy, &ev.xcookie);
            }
            continue;
        }
#endif

        if (ev.xany.window == b->win)
        {
            process_event(b, &ev);
            continue;
        }
        XPointer found = NULL;
        if (XFindContext(g.dpy, ev.xany.window, g.ctx, &found) == 0 && found)
        {
            if (ev.type == FocusIn || ev.type == FocusOut)
                focus_moves_pointer_grab((BackendWindow *)found, &ev);
            defer_event((BackendWindow *)found, &ev);
        }
        /* anything else (the clipboard helper, a window already destroyed) is dropped */
    }
    flush_preedit(b); /* the input method may have changed the composition while filtering */
    sync_stuck_keys(b);
    if (b->cursor_mode == MOUSE_MODE_CAPTURED && b->grabbed &&
        (b->last_x != b->width / 2 || b->last_y != b->height / 2))
        warp_to_center(b);
}


/* ========================================================================== */
/*  native handles and Vulkan                                                 */
/* ========================================================================== */

void *backend_native_handle(BackendWindow *b, NativeHandleType type)
{
    switch (type)
    {
    case NATIVE_DISPLAY:
        return g.dpy;
    case NATIVE_WINDOW:
        return (void *)(uintptr_t)b->win;
    case NATIVE_GL_CONTEXT:
        return g.use_egl ? (void *)b->eglc : (void *)b->glc;
    }
    return NULL;
}

const char *const *backend_vulkan_extensions(uint32_t *count)
{
    static const char *const ext[] = {"VK_KHR_surface", "VK_KHR_xlib_surface"};
    *count = 2;
    return ext;
}

typedef struct
{
    int sType;
    const void *pNext;
    uint32_t flags;
    Display *dpy;
    Window window;
} ZenVkXlibSurfaceCreateInfo;

bool backend_vulkan_create_surface(BackendWindow *b, void *instance, const void *allocator, uint64_t *out_surface)
{
    ZenVkXlibSurfaceCreateInfo info = {
        .sType = ZEN_VK_STRUCTURE_TYPE_XLIB_SURFACE_CREATE_INFO_KHR,
        .dpy = g.dpy,
        .window = b->win,
    };
    return vulkan_call_create_surface(instance, "vkCreateXlibSurfaceKHR", &info, allocator, out_surface);
}

/* GLX goes to the server through xcb, not through Xlib's checks for a connection that is gone: on a lost connection it
   makes up an X error, and the default X error handler ends the process. None of these is called then. */
void backend_swap(BackendWindow *b)
{
    if (b->render == RENDER_GL && !g.io_lost)
    {
        if (g.use_egl)
            eglSwapBuffers(g.egl, b->egls);
        else
            glXSwapBuffers(g.dpy, b->win);
    }
}

/* ========================================================================== */
/*  GL context glue                                                           */
/* ========================================================================== */

void backend_make_current(BackendWindow *b)
{
    if (b->render != RENDER_GL || g.io_lost)
        return;
    if (g.use_egl)
    {
        egl_bind(&b->gl_cfg);
        eglMakeCurrent(g.egl, b->egls, b->egls, b->eglc);
    }
    else
        glXMakeCurrent(g.dpy, b->win, b->glc);
}

void backend_make_current_on(BackendWindow *target, BackendWindow *context)
{
    if (target->render != RENDER_GL || context->render != RENDER_GL || g.io_lost)
        return;
    if (g.use_egl)
    {
        egl_bind(&context->gl_cfg);
        eglMakeCurrent(g.egl, target->egls, target->egls, context->eglc);
    }
    else
        glXMakeCurrent(g.dpy, target->win, context->glc);
}

bool backend_frame_ready(BackendWindow *b)
{
    (void)b;
    return true;
}

void backend_set_vsync(BackendWindow *b, bool on)
{
    int interval = on ? 1 : 0;
    if (b->render != RENDER_GL || g.io_lost)
        return;
    if (g.use_egl)
    {
        egl_bind(&b->gl_cfg);
        EGLContext context = eglGetCurrentContext();
        EGLSurface draw = eglGetCurrentSurface(EGL_DRAW), read = eglGetCurrentSurface(EGL_READ);
        bool other = draw != b->egls;
        if (other)
            eglMakeCurrent(g.egl, b->egls, b->egls, b->eglc);
        eglSwapInterval(g.egl, interval);
        if (other)
            eglMakeCurrent(g.egl, draw, read, context);
        return;
    }
    if (g.swap_ext)
    {
        g.swap_ext(g.dpy, b->win, interval);
        return;
    }
    /* SGI cannot turn vsync off: it refuses 0. */
    if (!g.swap_mesa && !(g.swap_sgi && interval > 0))
        return;
    /* MESA and SGI act on the current drawable. */
    GLXContext context = glXGetCurrentContext();
    GLXDrawable draw = glXGetCurrentDrawable();
    bool other = draw != b->win;
    if (other)
        glXMakeCurrent(g.dpy, b->win, b->glc);
    if (g.swap_mesa)
        g.swap_mesa((unsigned)interval);
    else
        g.swap_sgi(interval);
    if (other)
        glXMakeCurrent(g.dpy, draw, context);
}

void *backend_gl_proc_address(const char *name)
{
    if (g.use_egl)
        return (void *)eglGetProcAddress(name);
    return (void *)glXGetProcAddressARB((const GLubyte *)name);
}

struct BackendGLWorker
{
    GLXContext glc;
    GLXPbuffer pbuffer; /* a context needs a drawable to be current; nothing is drawn to it */
    EGLContext eglc;
    EGLSurface egls;
    GLConfig gl_cfg;
};

static BackendGLWorker *egl_worker_create(BackendWindow *b)
{
    EGLint types = 0;
    eglGetConfigAttrib(g.egl, b->eglcfg, EGL_SURFACE_TYPE, &types);
    bool pbuffer = (types & EGL_PBUFFER_BIT) != 0;
    if (!pbuffer && !g.egl_surfaceless)
        return NULL;
    BackendGLWorker *worker = calloc(1, sizeof(*worker));
    if (!worker)
        return NULL;
    worker->gl_cfg = b->gl_cfg;
    worker->eglc = egl_create_context(b->eglcfg, &b->gl_cfg, b->eglc);
    worker->egls = EGL_NO_SURFACE;
    if (worker->eglc && pbuffer)
    {
        const EGLint attribs[] = {EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE};
        worker->egls = eglCreatePbufferSurface(g.egl, b->eglcfg, attribs);
    }
    if (!worker->eglc || (pbuffer && worker->egls == EGL_NO_SURFACE))
    {
        backend_gl_worker_destroy(worker);
        return NULL;
    }
    wake_if_queued();
    return worker;
}

BackendGLWorker *backend_gl_worker_create(BackendWindow *b)
{
    if (g.use_egl)
        return b->render == RENDER_GL && b->eglc ? egl_worker_create(b) : NULL;
    int drawables = 0;
    if (b->render != RENDER_GL || !b->glc ||
        glXGetFBConfigAttrib(g.dpy, b->fb, GLX_DRAWABLE_TYPE, &drawables) != Success ||
        !(drawables & GLX_PBUFFER_BIT))
        return NULL;
    BackendGLWorker *worker = calloc(1, sizeof(*worker));
    if (!worker)
        return NULL;
    worker->glc = create_context(b->fb, &b->gl_cfg, b->glc);
    if (worker->glc)
    {
        const int attribs[] = {GLX_PBUFFER_WIDTH, 1, GLX_PBUFFER_HEIGHT, 1, None};
        worker->pbuffer = glXCreatePbuffer(g.dpy, b->fb, attribs);
    }
    if (!worker->glc || !worker->pbuffer)
    {
        backend_gl_worker_destroy(worker);
        return NULL;
    }
    wake_if_queued();
    return worker;
}

bool backend_gl_worker_make_current(BackendGLWorker *worker, bool current)
{
    if (g.use_egl)
    {
        egl_bind(&worker->gl_cfg);
        EGLBoolean done = current ? eglMakeCurrent(g.egl, worker->egls, worker->egls, worker->eglc)
                                  : eglMakeCurrent(g.egl, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        wake_if_queued();
        return done == EGL_TRUE;
    }
    Bool ok = current ? glXMakeContextCurrent(g.dpy, worker->pbuffer, worker->pbuffer, worker->glc)
                      : glXMakeContextCurrent(g.dpy, None, None, NULL);
    wake_if_queued();
    return ok == True;
}

void backend_gl_worker_destroy(BackendGLWorker *worker)
{
    if (worker->egls)
        eglDestroySurface(g.egl, worker->egls);
    if (worker->eglc)
        eglDestroyContext(g.egl, worker->eglc);
    if (worker->pbuffer)
        glXDestroyPbuffer(g.dpy, worker->pbuffer);
    if (worker->glc)
        glXDestroyContext(g.dpy, worker->glc);
    wake_if_queued();
    free(worker);
}

/* ========================================================================== */
/*  pixel surface (XImage, 32-bit)                                            */
/* ========================================================================== */

bool backend_lock_pixels(BackendWindow *b, Framebuffer *out)
{
    if (b->render != RENDER_PIXELS || !out)
        return false;

    if (!b->image || b->image->width != b->width || b->image->height != b->height)
    {
        if (b->image)
            XDestroyImage(b->image);
        int depth = DefaultDepth(g.dpy, g.screen);
        Visual *visual = DefaultVisual(g.dpy, g.screen);
        uint32_t *data = malloc((size_t)b->width * b->height * 4);
        if (!data)
            return false;
        b->image = XCreateImage(g.dpy, visual, depth, ZPixmap, 0, (char *)data,
                                b->width, b->height, 32, 0);
        if (!b->image)
        {
            free(data);
            return false;
        }
    }

    out->pixels = (uint32_t *)b->image->data;
    out->width = b->image->width;
    out->height = b->image->height;
    out->stride = b->image->bytes_per_line / 4;
    return true;
}

void backend_present_pixels(BackendWindow *b)
{
    if (b->render != RENDER_PIXELS || !b->image)
        return;
    XPutImage(g.dpy, b->win, b->gc, b->image, 0, 0, 0, 0,
              (unsigned)b->image->width, (unsigned)b->image->height);
    XFlush(g.dpy);
}

/* ========================================================================== */
/*  geometry                                                                  */
/* ========================================================================== */

void backend_get_size(BackendWindow *b, int *w, int *h)
{
    if (w)
        *w = b->width;
    if (h)
        *h = b->height;
}

void backend_set_size(BackendWindow *b, int w, int h)
{
    /* The server refuses 0 and anything over 16 bits with BadValue, and Xlib's answer to an error is to end the program. */
    w = w < 1 ? 1 : w > X_SIZE_MAX ? X_SIZE_MAX : w;
    h = h < 1 ? 1 : h > X_SIZE_MAX ? X_SIZE_MAX : h;
    XResizeWindow(g.dpy, b->win, (unsigned)w, (unsigned)h);
}

void backend_get_fb_size(BackendWindow *b, int *w, int *h)
{
    if (w)
        *w = b->width; /* no per-window scaling on X11 */
    if (h)
        *h = b->height;
}

void backend_get_pos(BackendWindow *b, int *x, int *y)
{
    Window child;
    int rx, ry;
    XTranslateCoordinates(g.dpy, b->win, g.root, 0, 0, &rx, &ry, &child);
    if (x)
        *x = rx;
    if (y)
        *y = ry;
}

void backend_set_pos(BackendWindow *b, int x, int y)
{
    XMoveWindow(g.dpy, b->win, x, y);
}

float backend_content_scale(BackendWindow *b)
{
    (void)b;
    return 1.0f;
}

void backend_set_title(BackendWindow *b, const char *title)
{
    set_title(b, title);
}

void backend_set_size_limits(BackendWindow *b, int minw, int minh, int maxw, int maxh)
{
    XSizeHints *hints = XAllocSizeHints();
    if (!hints)
        return;

    hints->flags = 0;

    if (minw > 0 || minh > 0)
    {
        hints->flags |= PMinSize;
        hints->min_width = minw > 0 ? minw : 1;
        hints->min_height = minh > 0 ? minh : 1;
    }

    if (maxw > 0 || maxh > 0)
    {
        hints->flags |= PMaxSize;
        hints->max_width = maxw > 0 ? maxw : 32767;
        hints->max_height = maxh > 0 ? maxh : 32767;
    }

    XSetWMNormalHints(g.dpy, b->win, hints);
    XFree(hints);
}

/* ========================================================================== */
/*  window state                                                              */
/* ========================================================================== */

void backend_minimize(BackendWindow *b)
{
    XIconifyWindow(g.dpy, b->win, g.screen);
}

void backend_maximize(BackendWindow *b)
{
    send_wm_state(b, 1, g.NET_WM_STATE_MAXIMIZED_VERT, g.NET_WM_STATE_MAXIMIZED_HORZ);
}

void backend_restore(BackendWindow *b)
{
    send_wm_state(b, 0, g.NET_WM_STATE_MAXIMIZED_VERT, g.NET_WM_STATE_MAXIMIZED_HORZ);
    XMapWindow(g.dpy, b->win);
}

void backend_show(BackendWindow *b)
{
    XMapWindow(g.dpy, b->win);
}
void backend_hide(BackendWindow *b)
{
    XUnmapWindow(g.dpy, b->win);
}

void backend_focus(BackendWindow *b)
{
    XRaiseWindow(g.dpy, b->win);
    /* The server refuses to give the focus to a window that is not on screen (hidden, or its map not done yet) with
       BadMatch, and Xlib's default answer to an error is to end the program. Such a request is only a request: the
       error is let go, and the round trip is what makes sure it comes while the handler is in place. */
    XErrorHandler previous = XSetErrorHandler(clip_swallow_error);
    XSetInputFocus(g.dpy, b->win, RevertToParent, CurrentTime);
    XSync(g.dpy, False);
    XSetErrorHandler(previous);
}

void backend_request_attention(BackendWindow *b)
{
    send_wm_state(b, 1, g.NET_WM_STATE_DEMANDS_ATTENTION, 0);
}

bool backend_get_flag(BackendWindow *b, int flag)
{
    switch (flag)
    {
    case WIN_FLAG_FOCUSED:
        return b->focused;
    case WIN_FLAG_MINIMIZED:
        return b->minimized;
    case WIN_FLAG_MAXIMIZED:
        return b->maximized;
    case WIN_FLAG_VISIBLE:
        return b->visible;
    case WIN_FLAG_HOVERED:
        return b->hovered;
    default:
        return false;
    }
}

void backend_set_mode(BackendWindow *b, WindowMode mode, int monitor)
{
    bool fs = mode != WINDOW_WINDOWED;

    if (fs && monitor >= 0)
    {
        /* Move to the target monitor before going fullscreen so the WM
           fullscreens on the correct head. */
        MonitorInfo m;
        if (backend_monitor_info(monitor, &m))
        {
            /* Place it roughly centred so it's clearly on that monitor. */
            int cx = m.x + (m.width - b->width) / 2;
            int cy = m.y + (m.height - b->height) / 2;
            XMoveWindow(g.dpy, b->win, cx, cy);
            XFlush(g.dpy);
        }
    }

    send_wm_state(b, fs ? 1 : 0, g.NET_WM_STATE_FULLSCREEN, 0);
    b->mode = mode;
}

WindowMode backend_get_mode(BackendWindow *b)
{
    return b->mode;
}

void backend_set_icon(BackendWindow *b, int w, int h, const uint8_t *rgba)
{
    if (!rgba || w <= 0 || h <= 0)
    {
        XDeleteProperty(g.dpy, b->win, g.NET_WM_ICON);
        return;
    }
    /* _NET_WM_ICON is width, height, then w*h ARGB longs. */
    int n = 2 + w * h;
    long *buf = malloc((size_t)n * sizeof(long));
    if (!buf)
        return;
    buf[0] = w;
    buf[1] = h;
    for (int i = 0; i < w * h; i++)
    {
        const uint8_t *p = rgba + i * 4;
        buf[2 + i] = ((long)p[3] << 24) | ((long)p[0] << 16) | ((long)p[1] << 8) | (long)p[2];
    }
    XChangeProperty(g.dpy, b->win, g.NET_WM_ICON, XA_CARDINAL, 32, PropModeReplace,
                    (unsigned char *)buf, n);
    free(buf);
}

void backend_set_opacity(BackendWindow *b, float a)
{
    if (a < 0.0f)
        a = 0.0f;
    if (a > 1.0f)
        a = 1.0f;
    uint32_t value = (uint32_t)((double)a * 4294967295.0);
    XChangeProperty(g.dpy, b->win, g.NET_WM_WINDOW_OPACITY, XA_CARDINAL, 32,
                    PropModeReplace, (unsigned char *)&value, 1);
}

void backend_set_always_on_top(BackendWindow *b, bool on)
{
    send_wm_state(b, on ? 1 : 0, g.NET_WM_STATE_ABOVE, 0);
}

/* ========================================================================== */
/*  mouse                                                                     */
/* ========================================================================== */

void backend_set_mouse_pos(BackendWindow *b, int x, int y)
{
    if (b->cursor_mode == MOUSE_MODE_CAPTURED)
    {
        b->virt_x = x;
        b->virt_y = y;
        return;
    }
    XWarpPointer(g.dpy, None, b->win, 0, 0, 0, 0, x, y);
    XFlush(g.dpy);
}

static Cursor make_hidden_cursor(BackendWindow *b)
{
    if (b->hidden_cursor)
        return b->hidden_cursor;
    char data[1] = {0};
    Pixmap pm = XCreateBitmapFromData(g.dpy, b->win, data, 1, 1);
    XColor c = {0};
    b->hidden_cursor = XCreatePixmapCursor(g.dpy, pm, pm, &c, &c, 0, 0);
    XFreePixmap(g.dpy, pm);
    return b->hidden_cursor;
}

static unsigned int cursor_shape(int cursor)
{
    switch (cursor)
    {
    case CURSOR_IBEAM:
        return XC_xterm;
    case CURSOR_CROSSHAIR:
        return XC_crosshair;
    case CURSOR_HAND:
        return XC_hand2;
    case CURSOR_RESIZE_EW:
        return XC_sb_h_double_arrow;
    case CURSOR_RESIZE_NS:
        return XC_sb_v_double_arrow;
    case CURSOR_RESIZE_NWSE:
        return XC_top_left_corner;
    case CURSOR_RESIZE_NESW:
        return XC_top_right_corner;
    case CURSOR_RESIZE_ALL:
        return XC_fleur;
    case CURSOR_NOT_ALLOWED:
        return XC_X_cursor;
    default:
        return XC_left_ptr;
    }
}

void backend_set_cursor(BackendWindow *b, int cursor)
{
    if (cursor < 0 || cursor >= CURSOR_COUNT)
        cursor = CURSOR_DEFAULT;
    b->cursor_idx = cursor;
    b->active_cursor = shape_cursor(cursor);
    if (b->cursor_mode == MOUSE_MODE_NORMAL && b->hit_cursor < 0)
    {
        XDefineCursor(g.dpy, b->win, b->active_cursor);
        XFlush(g.dpy);
    }
}

/* ---- cursors from an image (libXcursor, found at run time) ---- */

struct PlatformCursor
{
    Cursor cursor;
};

typedef struct
{
    uint32_t version, size, width, height, xhot, yhot, delay;
    uint32_t *pixels;
} ZenXcursorImage;

static struct
{
    bool tried;
    ZenXcursorImage *(*image_create)(int, int);
    void (*image_destroy)(ZenXcursorImage *);
    Cursor (*image_load)(Display *, const ZenXcursorImage *);
} g_xcursor;

static bool xcursor_load(void)
{
    if (!g_xcursor.tried)
    {
        g_xcursor.tried = true;
        SharedLibrary *lib = library_open("libXcursor.so.1");
        if (lib)
        {
            *(void **)&g_xcursor.image_create = library_symbol(lib, "XcursorImageCreate");
            *(void **)&g_xcursor.image_destroy = library_symbol(lib, "XcursorImageDestroy");
            *(void **)&g_xcursor.image_load = library_symbol(lib, "XcursorImageLoadCursor");
        }
    }
    return g_xcursor.image_create && g_xcursor.image_destroy && g_xcursor.image_load;
}

PlatformCursor *backend_cursor_create(const uint32_t *argb, int w, int h, int hot_x, int hot_y)
{
    if (!xcursor_load())
    {
        error_set("cursors from an image need libXcursor, which is not installed");
        return NULL;
    }
    ZenXcursorImage *img = g_xcursor.image_create(w, h);
    if (!img)
        return NULL;
    img->xhot = (uint32_t)hot_x;
    img->yhot = (uint32_t)hot_y;
    for (int i = 0; i < w * h; i++) /* Xcursor wants premultiplied alpha */
    {
        uint32_t p = argb[i], a = p >> 24;
        uint32_t r = ((p >> 16) & 0xFF) * a / 255, gr = ((p >> 8) & 0xFF) * a / 255, bl = (p & 0xFF) * a / 255;
        img->pixels[i] = (a << 24) | (r << 16) | (gr << 8) | bl;
    }
    Cursor c = g_xcursor.image_load(g.dpy, img);
    g_xcursor.image_destroy(img);
    if (!c)
    {
        error_set("cannot create the cursor");
        return NULL;
    }
    PlatformCursor *pc = malloc(sizeof *pc);
    if (!pc)
    {
        XFreeCursor(g.dpy, c);
        return NULL;
    }
    pc->cursor = c;
    return pc;
}

void backend_cursor_destroy(PlatformCursor *c)
{
    XFreeCursor(g.dpy, c->cursor);
    free(c);
}

void backend_set_cursor_image(BackendWindow *b, PlatformCursor *c)
{
    if (!c)
    {
        backend_set_cursor(b, b->cursor_idx);
        return;
    }
    b->active_cursor = c->cursor;
    if (b->cursor_mode == MOUSE_MODE_NORMAL && b->hit_cursor < 0)
    {
        XDefineCursor(g.dpy, b->win, b->active_cursor);
        XFlush(g.dpy);
    }
}

void backend_set_mouse_mode(BackendWindow *b, int mode)
{
    if (mode == MOUSE_MODE_CAPTURED && b->cursor_mode != MOUSE_MODE_CAPTURED)
    {
        Window root, child;
        int rx, ry, wx, wy;
        unsigned mask;
        if (XQueryPointer(g.dpy, b->win, &root, &child, &rx, &ry, &wx, &wy, &mask))
        {
            b->virt_x = wx;
            b->virt_y = wy;
        }
    }
    b->cursor_mode = mode;
    if (mode == MOUSE_MODE_NORMAL)
    {
        release_pointer(b);
        XDefineCursor(g.dpy, b->win, b->active_cursor ? b->active_cursor : None);
    }
    else
    {
        XDefineCursor(g.dpy, b->win, make_hidden_cursor(b));
        if (mode == MOUSE_MODE_CAPTURED)
        {
            if (b->focused)
                grab_pointer(b);
        }
        else
            release_pointer(b);
    }
    XFlush(g.dpy);
}

void backend_set_live_callback(BackendWindow *b, PlatformWindow *w, FrameCallback cb, void *user)
{
    (void)b, (void)w, (void)cb, (void)user; /* nothing blocks the loop on X11 */
}

int backend_lock_state(void)
{
    if (!g.dpy || g.io_lost)
        return 0;
    if (!g.lock_valid)
        lock_refresh(); /* the first call, or after a keymap change: one round trip, then it is memory */
    return g.lock_valid ? g.lock_state : 0;
}

bool backend_mouse_capture(BackendWindow *b, bool on)
{
    if (on)
    {
        if (b->grabbed || b->captured)
        {
            b->captured = true;
            return true;
        }
        int r = XGrabPointer(g.dpy, b->win, True, ButtonPressMask | ButtonReleaseMask | PointerMotionMask,
                             GrabModeAsync, GrabModeAsync, None, None, CurrentTime);
        b->captured = r == GrabSuccess;
        XFlush(g.dpy);
        return b->captured;
    }
    if (b->captured && !b->grabbed)
        XUngrabPointer(g.dpy, CurrentTime);
    b->captured = false;
    XFlush(g.dpy);
    return false;
}

/* ========================================================================== */
/*  clipboard (CLIPBOARD) and primary selection (PRIMARY)                     */
/* ========================================================================== */

/* Take the selection and offer `items` (copies). count 0 gives the selection up. */
static bool clip_set(ClipSel *s, const ClipboardItem *items, int count)
{
    clip_free_entries(s);
    if (count > CLIP_MAX)
        count = CLIP_MAX;
    for (int i = 0; i < count; i++)
    {
        ClipEntry *e = &s->clip[s->clip_count];
        e->mime = strdup(items[i].mime);
        e->data = malloc(items[i].size + 1);
        if (!e->mime || !e->data)
        {
            free(e->mime);
            free(e->data);
            clip_free_entries(s);
            return error_set("out of memory");
        }
        e->atom = XInternAtom(g.dpy, items[i].mime, False);
        if (items[i].size)
            memcpy(e->data, items[i].data, items[i].size);
        e->data[items[i].size] = 0;
        e->size = items[i].size;
        s->clip_count++;
    }

    if (s->clip_count == 0)
    {
        if (XGetSelectionOwner(g.dpy, s->atom) == g.helper)
            XSetSelectionOwner(g.dpy, s->atom, None, CurrentTime);
        XFlush(g.dpy);
        return true;
    }
    XSetSelectionOwner(g.dpy, s->atom, g.helper, CurrentTime);
    XFlush(g.dpy);
    if (XGetSelectionOwner(g.dpy, s->atom) != g.helper)
    {
        clip_free_entries(s);
        return error_set("cannot take ownership of the %s", s == &g.sel[SEL_PRIMARY] ? "primary selection" : "clipboard");
    }
    return true;
}

static const ClipEntry *clip_find_mime(const ClipSel *s, const char *mime)
{
    for (int i = 0; i < s->clip_count; i++)
        if (clip_mime_equal(s->clip[i].mime, mime))
            return &s->clip[i];
    return NULL;
}

static bool clip_owned(const ClipSel *s)
{
    return XGetSelectionOwner(g.dpy, s->atom) == g.helper;
}

/* Wait for an event of `type` on the helper window, up to the timeout. */
static bool clip_wait_event(int type, XEvent *ev)
{
    struct timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (;;)
    {
        XFlush(g.dpy);
        if (XCheckTypedWindowEvent(g.dpy, g.helper, type, ev))
            return true;
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        long ms = (now.tv_sec - t0.tv_sec) * 1000 + (now.tv_nsec - t0.tv_nsec) / 1000000;
        if (ms >= CLIP_TIMEOUT_MS)
            return false;
        int fd = ConnectionNumber(g.dpy);
        fd_set fds;
        FD_ZERO(&fds);
        FD_SET(fd, &fds);
        struct timeval tv = {0, 5000};
        select(fd + 1, &fds, NULL, NULL, &tv);
        XPending(g.dpy); /* moves what arrived into the queue */
    }
}

/* Read XSEL_DATA off the helper window (deleting it). Bytes come back in a malloc'd
   buffer with a NUL after them; *type and *format describe the property. Format 32
   items are Xlib longs in memory, so a list of atoms is size / sizeof(long) items. */
static bool clip_read_property(Atom *type, int *format, uint8_t **out, size_t *size)
{
    unsigned long n, after;
    unsigned char *data = NULL;
    if (XGetWindowProperty(g.dpy, g.helper, g.XSEL_DATA, 0, (long)(CLIP_READ_LIMIT / 4), True,
                           AnyPropertyType, type, format, &n, &after, &data) != Success)
        return false;
    if (after > 0 || *type == None)
    {
        if (data)
            XFree(data);
        return false;
    }
    size_t unit = *format == 32 ? sizeof(long) : (size_t)*format / 8;
    size_t bytes = (size_t)n * unit;
    *out = malloc(bytes + 1);
    if (*out)
    {
        if (bytes)
            memcpy(*out, data, bytes);
        (*out)[bytes] = 0;
        *size = bytes;
    }
    if (data)
        XFree(data);
    return *out != NULL;
}

static long clip_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* Ask the owner for `target` and collect the answer, following INCR. An owner that
   does not answer at all (hung, or gone without letting go of the selection) costs
   one timeout; for CLIP_DEAD_MS after that it fails at once, so a paste, a "has
   data" per format and a refresh on focus do not each freeze the loop for a second. */
static bool clip_fetch(ClipSel *s, Atom target, Atom *type, uint8_t **out, size_t *size)
{
    XEvent ev;
    while (XCheckTypedWindowEvent(g.dpy, g.helper, SelectionNotify, &ev))
    {
    }
    while (XCheckTypedWindowEvent(g.dpy, g.helper, PropertyNotify, &ev))
    {
    }
    Window owner = XGetSelectionOwner(g.dpy, s->atom);
    if (owner != None && owner == s->dead_owner && clip_now_ms() < s->dead_until)
        return false;
    XDeleteProperty(g.dpy, g.helper, g.XSEL_DATA);
    XConvertSelection(g.dpy, s->atom, target, g.XSEL_DATA, g.helper, CurrentTime);

    if (!clip_wait_event(SelectionNotify, &ev))
    {
        s->dead_owner = owner;
        s->dead_until = clip_now_ms() + CLIP_DEAD_MS;
        return false;
    }
    if (ev.xselection.property == None)
        return false;

    int format;
    if (!clip_read_property(type, &format, out, size))
        return false;
    if (*type != g.INCR)
        return true;

    /* INCR: the property we just read (and so deleted) announced the total size. The
       owner now sends chunks, each signalled by a NewValue on the property; an empty
       chunk ends it. */
    free(*out);
    *out = NULL;
    *size = 0;
    uint8_t *all = malloc(1);
    size_t have = 0;
    if (!all)
        return false;
    const long incr_start = clip_now_ms();
    for (;;)
    {
        if (clip_now_ms() - incr_start > CLIP_INCR_BASE_MS + (long)(have / 256))
        {
            free(all);
            s->dead_owner = owner; /* it is not asked again for a while: not every paste costs the whole wait */
            s->dead_until = clip_now_ms() + CLIP_DEAD_MS;
            return false;
        }
        do
        {
            if (!clip_wait_event(PropertyNotify, &ev))
            {
                free(all);
                return false;
            }
        } while (ev.xproperty.atom != g.XSEL_DATA || ev.xproperty.state != PropertyNewValue);

        /* The owner's own announcement of INCR also raised a NewValue that is still in
           the queue: by now the property is gone, which tells it from a real chunk (a
           chunk, even the empty last one, has a type). Skip it and keep waiting. */
        {
            Atom probe_type;
            int probe_format;
            unsigned long probe_n, probe_after;
            unsigned char *probe = NULL;
            XGetWindowProperty(g.dpy, g.helper, g.XSEL_DATA, 0, 0, False, AnyPropertyType, &probe_type,
                               &probe_format, &probe_n, &probe_after, &probe);
            if (probe)
                XFree(probe);
            if (probe_type == None)
                continue;
        }
        Atom chunk_type;
        uint8_t *chunk = NULL;
        size_t n = 0;
        if (!clip_read_property(&chunk_type, &format, &chunk, &n))
        {
            free(all);
            return false;
        }
        if (n == 0)
        {
            free(chunk);
            break;
        }
        if (have + n > CLIP_READ_LIMIT)
        {
            free(chunk);
            free(all);
            return false;
        }
        uint8_t *grown = realloc(all, have + n + 1);
        if (!grown)
        {
            free(chunk);
            free(all);
            return false;
        }
        all = grown;
        memcpy(all + have, chunk, n);
        have += n;
        free(chunk);
    }
    all[have] = 0;
    *out = all;
    *size = have;
    *type = XA_STRING; /* the real type is the one we asked for; callers know it */
    return true;
}

static bool clip_has(ClipSel *s, const char *mime)
{
    if (clip_owned(s))
        return clip_find_mime(s, mime) != NULL;
    if (XGetSelectionOwner(g.dpy, s->atom) == None)
        return false;

    Atom type;
    uint8_t *list = NULL;
    size_t size = 0;
    if (!clip_fetch(s, g.TARGETS, &type, &list, &size))
        return false;
    bool text = clip_mime_equal(mime, CLIPBOARD_TEXT);
    Atom want = text ? None : XInternAtom(g.dpy, mime, False);
    bool found = false;
    for (size_t i = 0; i + sizeof(Atom) <= size && !found; i += sizeof(Atom))
    {
        Atom a;
        memcpy(&a, list + i, sizeof a);
        found = text ? clip_is_text_target(a) : a == want;
    }
    free(list);
    return found;
}

static void *clip_get(ClipSel *s, const char *mime, size_t *size)
{
    if (clip_owned(s))
    {
        const ClipEntry *e = clip_find_mime(s, mime);
        if (!e)
            return NULL;
        uint8_t *copy = malloc(e->size + 1);
        if (!copy)
            return NULL;
        memcpy(copy, e->data, e->size + 1);
        *size = e->size;
        return copy;
    }
    if (XGetSelectionOwner(g.dpy, s->atom) == None)
        return NULL;

    Atom type;
    uint8_t *data = NULL;
    size_t n = 0;
    if (clip_mime_equal(mime, CLIPBOARD_TEXT))
    {
        if (!clip_fetch(s, g.UTF8_STRING, &type, &data, &n))
        {
            /* Latin-1 only owners: STRING, widened to UTF-8. */
            uint8_t *latin = NULL;
            size_t ln = 0;
            if (!clip_fetch(s, XA_STRING, &type, &latin, &ln))
                return NULL;
            data = malloc(ln * 2 + 1);
            if (!data)
            {
                free(latin);
                return NULL;
            }
            for (size_t i = 0; i < ln; i++)
            {
                if (latin[i] < 0x80)
                    data[n++] = latin[i];
                else
                {
                    data[n++] = (uint8_t)(0xC0 | (latin[i] >> 6));
                    data[n++] = (uint8_t)(0x80 | (latin[i] & 0x3F));
                }
            }
            data[n] = 0;
            free(latin);
        }
    }
    else if (!clip_fetch(s, XInternAtom(g.dpy, mime, False), &type, &data, &n))
        return NULL;
    *size = n;
    return data;
}

bool backend_clipboard_set(const ClipboardItem *items, int count)
{
    return clip_set(&g.sel[SEL_CLIPBOARD], items, count);
}

bool backend_clipboard_has(const char *mime)
{
    return clip_has(&g.sel[SEL_CLIPBOARD], mime);
}

void *backend_clipboard_get(const char *mime, size_t *size)
{
    return clip_get(&g.sel[SEL_CLIPBOARD], mime, size);
}

/* Ours while there are entries to serve: the SelectionClear of another program's takeover frees them (handle_global_event). */
bool backend_selection_owned(int which)
{
    return which >= 0 && which < SEL_COUNT && g.sel[which].clip_count > 0;
}

/* PRIMARY: the text that is selected, pasted by the middle button. Always there on X11. */
bool backend_primary_supported(void)
{
    return true;
}

bool backend_primary_set(const char *utf8, size_t len)
{
    if (!utf8 || len == 0)
        return clip_set(&g.sel[SEL_PRIMARY], NULL, 0);
    const ClipboardItem item = {CLIPBOARD_TEXT, utf8, len};
    return clip_set(&g.sel[SEL_PRIMARY], &item, 1);
}

void *backend_primary_get(size_t *size)
{
    return clip_get(&g.sel[SEL_PRIMARY], CLIPBOARD_TEXT, size);
}

/* ========================================================================== */
/*  monitors (XRandR, one virtual coordinate space)                           */
/* ========================================================================== */

bool backend_mouse_global_position(int *x, int *y)
{
    Window root, child;
    int win_x, win_y;
    unsigned int mask;
    return XQueryPointer(g.dpy, g.root, &root, &child, x, y, &win_x, &win_y, &mask) == True;
}

int backend_monitor_count(void)
{
    int n = 0;
    XRRMonitorInfo *m = XRRGetMonitors(g.dpy, g.root, True, &n);
    if (m)
        XRRFreeMonitors(m);
    return n > 0 ? n : 1;
}

bool backend_monitor_info(int index, MonitorInfo *out)
{
    if (!out)
        return false;
    int n = 0;
    XRRMonitorInfo *m = XRRGetMonitors(g.dpy, g.root, True, &n);
    if (!m || index < 0 || index >= n)
    {
        if (m)
            XRRFreeMonitors(m);
        return false;
    }
    XRRMonitorInfo *mi = &m[index];
    memset(out, 0, sizeof *out);
    out->index = index;
    out->x = mi->x;
    out->y = mi->y;
    out->width = mi->width;
    out->height = mi->height;
    out->work_x = mi->x;
    out->work_y = mi->y;
    out->work_w = mi->width;
    out->work_h = mi->height;
    out->phys_width_mm = mi->mwidth;
    out->phys_height_mm = mi->mheight;
    out->refresh_hz = 60;
    /* content_scale stays 1.0: X11 has no logical/pixel split, fb == window size */
    out->content_scale = 1.0f;
    out->primary = mi->primary != 0;

    /* Refresh from the CRTC mode of the monitor's first output. */
    if (mi->noutput > 0)
    {
        XRRScreenResources *res = XRRGetScreenResourcesCurrent(g.dpy, g.root);
        if (res)
        {
            XRROutputInfo *oi = XRRGetOutputInfo(g.dpy, res, mi->outputs[0]);
            if (oi && oi->crtc)
            {
                XRRCrtcInfo *ci = XRRGetCrtcInfo(g.dpy, res, oi->crtc);
                if (ci)
                {
                    for (int i = 0; i < res->nmode; i++)
                        if (res->modes[i].id == ci->mode)
                        {
                            XRRModeInfo *mode = &res->modes[i];
                            unsigned long total = (unsigned long)mode->hTotal * mode->vTotal;
                            if (total)
                                out->refresh_hz = (int)((double)mode->dotClock / total + 0.5);
                            break;
                        }
                    XRRFreeCrtcInfo(ci);
                }
            }
            if (oi)
                XRRFreeOutputInfo(oi);
            XRRFreeScreenResources(res);
        }
    }
    char *name = XGetAtomName(g.dpy, mi->name);
    static char namebuf[64];
    snprintf(namebuf, sizeof namebuf, "%s", name ? name : "monitor");
    if (name)
        XFree(name);
    out->name = namebuf;
    XRRFreeMonitors(m);
    return true;
}

/* ========================================================================== */
/*  loop                                                                      */
/* ========================================================================== */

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
