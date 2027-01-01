/*
 * core_internal.h - structures shared between core.c and the backends.
 * Not part of the public contract. Public names live in platform.h.
 */
#ifndef CORE_INTERNAL_H
#define CORE_INTERNAL_H

#include "platform.h"
#include "gesture_internal.h"

typedef struct BackendWindow BackendWindow;

/* PlatformWindow flags queried through backend_get_flag. */
enum
{
    WIN_FLAG_FOCUSED = 0,
    WIN_FLAG_MINIMIZED,
    WIN_FLAG_MAXIMIZED,
    WIN_FLAG_VISIBLE,
    WIN_FLAG_HOVERED
};

#define KEYCODE_QUEUE_LEN 16
#define CHAR_QUEUE_LEN 32
#define FRAME_EVENT_MAX 256

typedef struct
{
    bool key_down[KEY_MAX];
    bool key_prev[KEY_MAX]; /* previous-frame snapshot, drives edges */
    bool mouse_down[MOUSE_BUTTON_MAX];
    bool mouse_prev[MOUSE_BUTTON_MAX];
    /* A release that came in the same frame as its press waits here: mouse_down stays true until the next
       window_begin_frame, so a program that samples the state once per frame still sees the click. */
    bool mouse_release_pending[MOUSE_BUTTON_MAX];
    int mouse_x, mouse_y, mouse_px, mouse_py;
    bool mouse_anchored;
    bool mouse_captured;
    float wheel_x, wheel_y;

    int keycode_q[KEYCODE_QUEUE_LEN];
    int kq_head, kq_tail;
    uint32_t char_q[CHAR_QUEUE_LEN];
    int cq_head, cq_tail;

    Event frame_events[FRAME_EVENT_MAX];
    int fe_count;
    int fe_cursor;
    /* Once the list is full: an upper bound on the events in it that can be pushed out (pointer, size and position
       ones), valid when fe_movers_ok. A full list with none left drops what comes without looking through it. */
    int fe_movers;
    bool fe_movers_ok;

    /* Active points kept dense in [0, touch_count); matched by OS id. */
    struct
    {
        int id;
        float x, y, pressure;
    } touch[MAX_TOUCH_POINTS];
    int touch_count;

    bool text_input_off;       /* window_text_input_stop was called */
    char composition[64];      /* the input method's current composition, UTF-8 */

    GestureState gesture;

    /* which gamepads and joysticks this window has been told about (and which device
       generation), so connect and disconnect events are per window */
    unsigned pad_seen[GAMEPAD_MAX], joy_seen[JOYSTICK_MAX]; /* 0 = not seen, else generation */
    unsigned dev_epoch; /* gamepad_internal_epoch when the slots were last compared with those */
    unsigned sel_lost_seen[2], sel_lost_total; /* the selection losses this window has been told about (core_selection_lost), per SelectionKind */
    /* Real touches on a desktop (XInput2, WM_TOUCH). The first finger also drives the
       mouse, and while any finger is down the system's own mouse events for it are
       dropped, so a touch is never delivered twice. */
    int real_touch;       /* fingers down that came through core_push_touch */
    int primary_touch;    /* the id of the finger acting as the mouse */
    bool primary_active;
    bool synth;           /* core_push_touch is pushing its own mouse events */
    bool last_touch;      /* the last button that went down was a finger's */
    bool mouse_touch;      /* left button emulates one finger */
    bool mouse_touch_down; /* ... and that finger is down now */

    bool close_request; /* set by EVENT_WINDOW_CLOSE, drained into should_close */
    int exit_key;
    InputSource source; /* where the input events come from: the system's, or the program's (window_inject_*) */
} InputState;

typedef struct Core
{
    InputState in;
    PlatformWindow *owner; /* the window this core belongs to, for the hook */
    EventHook hook;
    void *hook_user;
} Core;

struct PlatformWindow
{
    Core core;
    BackendWindow *b;
    bool should_close;
    void *user;
    WindowConfig cfg;
    PlatformWindow *next; /* the list of live windows (core.c) */
    bool dead;            /* window_destroy was called from application code: freed when that returns */
    /* What window_inject_* (and a change of source) queued, for the next window_begin_frame. A drop in it owns the block
       that its paths point into; once delivered the block is drop_held, which lives until the next one comes. */
    Event *inject_q;
    int inject_n, inject_cap;
    void *drop_held;
};

/* Whether platform_init has succeeded and platform_shutdown has not run since. */
bool core_platform_ready(void);

/* The scope that defers window_destroy (core.c, g_depth): a backend whose frames are called by the system and not by a loop
   inside app_run (the browser: the loop never returns to app_run) wraps each frame in these, and a window the application
   destroyed in it is freed at core_scope_leave. core_window_count is for tests: the windows still allocated. */
void core_scope_enter(void);
void core_scope_leave(void);
int core_window_count(void);

/* A backend says that another program took the selection `which` (a SelectionKind) from this one. Every window gets an
   EVENT_SELECTION_LOST for it at its next window_begin_frame (a window created later is not told). Main thread. */
void core_selection_lost(int which);

/* Backend -> core. core_push_event fills the state arrays and the per-frame
   event list in one call; core_push_char only touches the text queue. With the
   window's input source on MANUAL the system's input events (and a touch from
   core_push_touch) are dropped here, the one place that does it: what the program
   injects enters core.c by another way, past this filter. */
void core_push_event(Core *core, const Event *ev);
void core_push_char(Core *core, uint32_t codepoint);
void core_mouse_reanchor(Core *core);

/* ---- platform_wake: what a backend's wait sleeps on besides the OS's own events (core.c) ----
   One object for the life of the process, made at the first use and never closed (a thread may call platform_wake while the
   main one shuts the platform down; a descriptor closed and reused under it would be written to). A wake stays pending until a
   wait takes it, so one posted before the wait returns at once, and many posted before it count as one. */
#if defined(_WIN32)
void *core_wake_handle(void); /* an auto-reset event: a wait that ends on it has taken the wake. NULL if there is none */
#else
int core_wake_fd(void); /* readable while a wake is pending; -1 if the system gave none (and on the web, which has no wait) */
#endif
bool core_wake_take(void);            /* takes the pending wake, if any: true if there was one */
int64_t core_wait_ms(int64_t ns);     /* a timeout in nanoseconds (negative: none) as a poll / Win32 one in ms, rounded up; -1 / INFINITE-like: none */
bool core_wake_only_wait(int64_t ns); /* the wait of a platform that is not up: sleeps on the wake alone; true if woken */

/* A finger from a touch screen on a desktop backend (the system gave no mouse
   events for it, or gave ones that must not be counted twice). Raises EVENT_TOUCH
   and lets the first finger act as the left mouse button. Backends with their own
   touch model (Android, web) push EVENT_TOUCH through core_push_event instead. */
void core_push_touch(Core *core, TouchPhase phase, int id, float x, float y, float pressure);

#endif /* CORE_INTERNAL_H */
