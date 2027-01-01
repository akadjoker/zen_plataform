/*
 * platform.h - window, input and OpenGL context, cross-platform.
 *
 * One public contract for every backend. The backend pushes normalized events
 * into a queue; the portable core builds per-frame input state from that queue.
 * Geometry uses two spaces: window position and size are in screen coordinates,
 * the framebuffer is in pixels, and content_scale bridges them.
 */
#ifndef PLATFORM_H
#define PLATFORM_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include "platform_export.h"

#ifdef __cplusplus
extern "C"
{
#endif

    /* ========================================================================== */
    /*  Types                                                                     */
    /* ========================================================================== */

    typedef struct PlatformWindow PlatformWindow; /* opaque; defined by the active backend */

    typedef enum
    {
        WINDOW_WINDOWED,
        WINDOW_FULLSCREEN,
        WINDOW_FULLSCREEN_BORDERLESS
    } WindowMode;

    /* What a window is for. A DIALOG, UTILITY, POPUP or TOOLTIP window with a
       WindowConfig.parent stays above that window. POPUP and TOOLTIP have no
       decorations; UTILITY is a tool palette. The window manager is told the kind
       (X11 window types, Win32 owned/tool/no-activate styles), so menus and tooltips
       keep out of the taskbar, and a TOOLTIP never takes the focus. */
    typedef enum
    {
        WINDOW_KIND_NORMAL,
        WINDOW_KIND_DIALOG,
        WINDOW_KIND_UTILITY,
        WINDOW_KIND_POPUP,
        WINDOW_KIND_TOOLTIP
    } WindowKind;

    /* How the window is drawn to. RENDER_GL gives a GL context (window_swap);
       RENDER_PIXELS gives a CPU framebuffer blitted by the backend, no GL at all
       (window_lock_pixels / window_present_pixels); RENDER_VULKAN gives a bare
       window with no GL context, for the application to draw on through a
       VkSurfaceKHR (see Vulkan below; window_swap does nothing). Chosen once, at
       creation. */
    typedef enum
    {
        RENDER_GL,
        RENDER_PIXELS,
        RENDER_VULKAN
    } RenderMode;

#define WINDOW_POS_CENTERED (-1)  /* place centered on the chosen monitor */
#define WINDOW_POS_UNDEFINED (-2) /* let the system choose the position   */
#define MONITOR_CURRENT (-1)      /* the monitor the window is mostly on  */
#define MONITOR_MOUSE (-2)        /* the monitor the mouse pointer is on  */

    typedef enum
    {
        GL_PROFILE_DEFAULT, /* core on desktop, ES on web and android */
        GL_PROFILE_CORE,
        GL_PROFILE_COMPAT,
        GL_PROFILE_ES
    } GLProfile;

    /* Zero means default: 3.3 core on desktop, ES 3.0 on web and android, no MSAA,
       no debug, no alpha channel. The framebuffer has 24-bit depth, 8-bit stencil
       and double buffering, and RGBA8 where alpha is set (X11, Wayland and Android
       ask for the channel only then; the other platforms always have it). A request the platform cannot satisfy makes
       window_create fail (see platform_get_error); it is never downgraded.
       debug is ignored on the web.

       macOS has two kinds of context: the core profile (a request of 3.2 or later, up to
       4.1, gives a 4.1 core context, which is what the hardware has) and the legacy one,
       which is 2.1 (GL_PROFILE_COMPAT with a version of 2.1 or lower). Compatibility
       above 2.1, core above 4.1, GL_PROFILE_ES and debug contexts fail there. */
    typedef struct
    {
        GLProfile profile;
        int major, minor;
        int msaa; /* sample count, 0 to disable */
        bool debug;
        bool alpha; /* an alpha channel in the framebuffer, for a window that blends with the desktop */
    } GLConfig;

    typedef struct
    {
        const char *title;
        int width, height; /* screen coordinates, not pixels; 0 on the web: the canvas as the page lays it out */
        int x, y;          /* WINDOW_POS_CENTERED / _UNDEFINED, or virtual coord */
        int monitor;       /* index, MONITOR_CURRENT or MONITOR_MOUSE */
        WindowMode mode;
        RenderMode render; /* RENDER_GL (default), RENDER_PIXELS or RENDER_VULKAN */
        GLConfig gl;
        bool resizable;
        bool vsync;
        bool undecorated;       /* no title bar or border: draw your own (see window_set_hit_test) */
        bool hidden;            /* create without showing; window_show maps it later. Ignored where a
                                   window only appears with its first frame (Wayland, web, Android) */
        WindowKind kind;        /* WINDOW_KIND_NORMAL by default */
        PlatformWindow *parent; /* the window a dialog, utility, popup or tooltip belongs to, or NULL */
    } WindowConfig;

    typedef struct
    {
        int index;
        const char *name;
        int x, y;                           /* origin in the shared virtual coordinate space */
        int width, height;                  /* resolution in screen coordinates */
        int work_x, work_y, work_w, work_h; /* usable area, excluding taskbars */
        int phys_width_mm, phys_height_mm;
        int refresh_hz;
        float content_scale; /* pixels per screen coordinate for this monitor */
        bool primary;
    } MonitorInfo;

    /* ========================================================================== */
    /*  Events (raw stream, drained once per frame by window_begin_frame)         */
    /* ========================================================================== */

    typedef enum
    {
        EVENT_NONE = 0,

        EVENT_WINDOW_CLOSE,
        EVENT_WINDOW_RESIZE,    /* size in screen coordinates */
        EVENT_WINDOW_FB_RESIZE, /* framebuffer size in pixels */
        EVENT_WINDOW_MOVE,
        EVENT_WINDOW_FOCUS,
        EVENT_WINDOW_MINIMIZE,
        EVENT_WINDOW_MAXIMIZE,
        EVENT_WINDOW_RESTORE,
        EVENT_WINDOW_ENTER,         /* pointer entered or left the window */
        EVENT_WINDOW_SCALE_CHANGED, /* moved to a monitor with a different scale */
        EVENT_WINDOW_DROP,          /* the paths stay valid until the next drop on the window or its destruction (the
                                       poll_event that reads the event comes after the message was handled): copy what
                                       you keep; on the web the files are in the MEMFS under /drop/<name> (see
                                       platform_web_fetch_file) */

        EVENT_KEY,  /* a physical key changed state; data.key.scancode is the system's own code for the key
                       (the X keycode, the Win32 scancode, the macOS virtual key code), also for a key that has
                       no KEY_* (key is then KEY_NULL) */
        EVENT_CHAR, /* text input, one Unicode codepoint; not for a shortcut (Ctrl or Super held): see "Text and shortcuts" below */
        EVENT_MOUSE_MOVE,
        EVENT_MOUSE_BUTTON,
        EVENT_MOUSE_WHEEL,
        EVENT_TOUCH,

        /* The native window is going away or has come back. Only Android raises
           them (the activity loses its window when it goes to the background and
           gets a new one on return); desktop windows keep theirs, so these never
           fire there. SURFACE_LOST: stop drawing and destroy what hangs on the
           window, the swapchain first and then the VkSurfaceKHR (or the EGL
           surface for GL). By the time the application reads the event the system
           may already have released the window, but a Vulkan surface holds its own
           reference, so destroying it then is still valid. SURFACE_READY: a new
           window is there: window_native_handle(NATIVE_WINDOW) is valid again, create
           the surface and swapchain anew, sized by window_get_framebuffer_size. The
           first window, the one that exists when window_create returns, raises
           neither. Between the two, window_is_visible is false. */
        EVENT_WINDOW_SURFACE_LOST,
        EVENT_WINDOW_SURFACE_READY,

        /* A gamepad or joystick appeared or went away; data.device.index is its slot
           (gamepad_*(index), joystick_*(index)). Every window gets them, including one
           for each device already connected at the window's first frame, so a game can
           build its player list from events alone. */
        EVENT_GAMEPAD_CONNECTED,
        EVENT_GAMEPAD_DISCONNECTED,
        EVENT_JOYSTICK_CONNECTED,
        EVENT_JOYSTICK_DISCONNECTED,

        /* An input method (Chinese, Japanese, Korean, dead keys) is composing text that
           is not final yet: data.edit.text is the UTF-8 composition (cut to 63 bytes),
           data.edit.cursor the caret as a byte offset in it. An empty text ends the
           composition, by commit or cancel; what was committed arrives as EVENT_CHAR.
           Draw the composition, underlined, at the text caret. */
        EVENT_TEXT_EDIT,

        /* Another program took the CLIPBOARD or the PRIMARY selection from this one (data.selection.which says which one,
           a SelectionKind): what the program offered with clipboard_set* or clipboard_set_primary is not on offer any more.
           A GUI that marks "my text is the selection" can clear the mark. Every window gets it once, in the frame that
           follows (a window created after the loss does not hear about it). Not raised when the program gives the
           selection up itself (clipboard_set(NULL)) or replaces its own content, and not where there is nothing to lose
           (see "Clipboard" below for the platforms). clipboard_owns asks the same without waiting for the event. */
        EVENT_SELECTION_LOST
    } EventType;

    typedef enum
    {
        SELECTION_CLIPBOARD, /* copy and paste: clipboard_set, clipboard_get and the clipboard_*_data calls */
        SELECTION_PRIMARY    /* what is selected, pasted with the middle button: clipboard_set_primary */
    } SelectionKind;

    typedef enum
    {
        TOUCH_DOWN,
        TOUCH_MOVE,
        TOUCH_UP,
        TOUCH_CANCEL
    } TouchPhase;

    typedef struct
    {
        EventType type;
        bool consumed; /* a higher layer may set this; later handlers skip it */
        union
        {
            struct
            {
                int key;
                int scancode;
                bool down;
                bool repeat;
                int mods;
            } key;
            uint32_t codepoint;
            struct
            {
                int x, y, dx, dy;
                int button;
                bool down;
            } mouse;
            struct
            {
                float x, y;
            } wheel;
            struct
            {
                int id;
                float x, y, pressure;
                TouchPhase phase;
            } touch;
            struct
            {
                int w, h;
            } resize;
            struct
            {
                int x, y;
            } move;
            struct
            {
                bool gained;
            } focus;
            struct
            {
                bool entered;
            } enter;
            struct
            {
                float scale;
            } scale;
            struct
            {
                int count;
                const char **paths;
            } drop;
            struct
            {
                int index;
            } device;
            struct
            {
                char text[64];
                int cursor;
            } edit;
            struct
            {
                int which; /* SelectionKind */
            } selection;
        } data;
    } Event;

    /* ---- Where the input comes from, and driving a window from the program ----
       A window takes its input (keys, text, pointer, wheel, touch, files dropped on it) from one source at a time:
         - INPUT_SOURCE_SYSTEM, the default: what the system reports, the user's own keyboard and mouse. The
           window_inject_* calls do nothing and return false.
         - INPUT_SOURCE_MANUAL: what the program injects with the window_inject_* calls. The system's input events are
           dropped in the core, before they reach the polled state or the event list: EVENT_KEY, EVENT_CHAR,
           EVENT_TEXT_EDIT, EVENT_MOUSE_MOVE, EVENT_MOUSE_BUTTON, EVENT_MOUSE_WHEEL, EVENT_TOUCH, EVENT_WINDOW_DROP and
           EVENT_WINDOW_ENTER. The events of the window itself (close, resize, move, focus, minimize, maximize, restore,
           scale, surface, gamepads) arrive in both sources.
       It is for a program that drives its own window (a script, a test, a tool that clicks and types for the user) the
       same way on every backend. An injected event goes the way a real one does, so key_down, key_pressed, mouse_x,
       mouse_button_released, poll_event, an event hook and whatever is built on them cannot tell it apart.

       The window_inject_* calls queue the event; window_begin_frame delivers the queue in order, before the system's
       events of that frame, so the edges of a frame (key_pressed, mouse_button_released) are those of the events injected
       since the last one. platform_wait_events returns at once while a window has events queued, and app_run_events runs
       a frame for them. Like the rest of the window API they are for the thread that drives the window.

       Changing the source lets go of what the source that leaves held: every key and mouse button down is released, a
       finger cancelled (EVENT_TOUCH) and a composition ended, with the events that say so, delivered by the next
       window_begin_frame, and what was injected and not delivered yet is dropped. The pointer stays where it was until
       the new source moves it. Losing the focus lets go of the held keys and buttons in SYSTEM, as always; in MANUAL it
       does not, because the program pressed them and not the user (EVENT_WINDOW_FOCUS still arrives).

       A call returns false, and queues nothing, when the source is not MANUAL, when an argument cannot be used (a button
       or key out of range, a codepoint that is not a Unicode scalar value, malformed UTF-8, a wheel step that is not
       finite, no paths) and when the queue is full (4096 events: run a frame, then go on). Coordinates are the window's
       screen coordinates, as in EVENT_MOUSE_MOVE, and carry no relative step.
         - window_inject_mouse_button acts where the pointer is when the event is delivered, after the moves queued
           before it.
         - window_inject_key: key is a KEY_* code, mods the KEYMOD_* held, written into the event as given; the scancode
           is 0. A modifier key changes key_mods as a real one does. A key makes no text, whatever its mods: type with
           window_inject_char and window_inject_text (see "Text and shortcuts" below).
         - window_inject_char: one EVENT_CHAR. Also false while window_text_input_stop is in effect, as no text is made then.
         - window_inject_text: UTF-8, one EVENT_CHAR per codepoint, all or none.
         - window_inject_text_edit: one EVENT_TEXT_EDIT with the composition and cursor given (bytes into it), all or none;
           an empty text ends the composition. False for invalid UTF-8, more than 63 bytes, a cursor outside 0..length or
           inside a UTF-8 sequence, and while window_text_input_stop is in effect. A real input method commits by ending it and then typing what it commits:
           window_inject_text_edit(w, "", 0) followed by window_inject_text(w, "..."), no separate call.
         - window_inject_drop: EVENT_WINDOW_DROP with count paths. The strings are copied, and live as those of a real drop
           do: until the next drop delivered on the window or its destruction (two in one frame: the first one's end with
           the second, so send the files of one drop in one call). */
    typedef enum
    {
        INPUT_SOURCE_SYSTEM,
        INPUT_SOURCE_MANUAL
    } InputSource;

    PLATFORM_API void window_set_input_source(PlatformWindow *w, InputSource source);
    PLATFORM_API InputSource window_get_input_source(PlatformWindow *w);
    PLATFORM_API bool window_inject_mouse_move(PlatformWindow *w, int x, int y);
    PLATFORM_API bool window_inject_mouse_button(PlatformWindow *w, int button, bool down);
    PLATFORM_API bool window_inject_wheel(PlatformWindow *w, float dx, float dy);
    PLATFORM_API bool window_inject_key(PlatformWindow *w, int key, bool down, int mods);
    PLATFORM_API bool window_inject_char(PlatformWindow *w, uint32_t codepoint);
    PLATFORM_API bool window_inject_text(PlatformWindow *w, const char *utf8);
    PLATFORM_API bool window_inject_text_edit(PlatformWindow *w, const char *utf8, int cursor);
    PLATFORM_API bool window_inject_drop(PlatformWindow *w, const char *const *paths, int count);

    /* ========================================================================== */
    /*  Lifecycle                                                                 */
    /* ========================================================================== */

    /* Initialize global platform state. Required before monitor queries or window
       creation (window_create returns NULL before it has succeeded, and after
       platform_shutdown). Returns false if the platform could not be brought up;
       a call when it is already up does nothing and returns true. platform_shutdown
       with the platform not up does nothing. */
    PLATFORM_API bool platform_init(void);
    PLATFORM_API void platform_shutdown(void);

    /* Hands the file at path (the MEMFS on the web) to the browser as a download called name: a
       Blob made from the file's bytes, an anchor clicked, the object URL revoked. Web only: on
       the other platforms it does nothing and returns false. Also false when the file cannot be
       read. The page can watch downloads through Module.onDownload(name, size). */
    PLATFORM_API bool platform_web_download(const char *path, const char *name);

#ifdef __EMSCRIPTEN__
    /* Web only. Fetches url into the MEMFS file path (directories are created) and then raises
       EVENT_WINDOW_DROP with that one path, as a dropped file does. The page can show progress by
       setting Module.onFileProgress(name, loaded, total) and Module.onFileError(name, message);
       both are also called for files dropped on the canvas. */
    PLATFORM_API void platform_web_fetch_file(const char *url, const char *path);
#endif

    PLATFORM_API const char *platform_get_error(void);
    PLATFORM_API void platform_clear_error(void);

    /* ========================================================================== */
    /*  Logging                                                                   */
    /* ========================================================================== */

    /* Messages below the current level are dropped (default LOGLEVEL_INFO). The
       default sink prints "[LEVEL] text" to stderr, to logcat on Android, and to
       the debugger output on Windows. log_set_callback replaces it, NULL restores
       it. The platform itself logs the errors it reports through
       platform_get_error at LOGLEVEL_DEBUG. Set the level and callback before
       starting threads; the text is cut at 1023 bytes. */
    typedef enum
    {
        LOGLEVEL_DEBUG,
        LOGLEVEL_INFO,
        LOGLEVEL_WARN,
        LOGLEVEL_ERROR,
        LOGLEVEL_OFF
    } LogLevel;

    typedef void (*LogCallback)(LogLevel level, const char *message, void *user);

#if defined(__MINGW32__) && !defined(__clang__)
#define PLATFORM_PRINTF(f, a) __attribute__((format(gnu_printf, f, a)))
#elif defined(__GNUC__) || defined(__clang__)
#define PLATFORM_PRINTF(f, a) __attribute__((format(printf, f, a)))
#else
#define PLATFORM_PRINTF(f, a)
#endif

    PLATFORM_API void log_set_level(LogLevel level);
    PLATFORM_API LogLevel log_get_level(void);
    PLATFORM_API void log_set_callback(LogCallback cb, void *user);
    PLATFORM_API void log_message(LogLevel level, const char *fmt, ...) PLATFORM_PRINTF(2, 3);

#define log_debug(...) log_message(LOGLEVEL_DEBUG, __VA_ARGS__)
#define log_info(...) log_message(LOGLEVEL_INFO, __VA_ARGS__)
#define log_warn(...) log_message(LOGLEVEL_WARN, __VA_ARGS__)
#define log_error(...) log_message(LOGLEVEL_ERROR, __VA_ARGS__)

    /* Window handles. A window is valid from window_create until window_destroy or platform_shutdown (which destroys the
       windows still open); after that its pointer must not be used, as after free.
       - A NULL window (window_create failed and was not checked) is harmless in every function that takes one: it returns
         a neutral value and does nothing. Neutral means false, 0, NULL, "" for window_text_composition, zeros through
         the out pointers (sizes, positions, mouse, touch, gesture vectors); the exceptions are window_should_close
         (true: a window that does not exist is closed, so a loop on it ends), window_content_scale (1), touch_id and
         monitor_from_window (-1). The dialogs take the window only as a parent and accept NULL for "no parent". The cost
         is one predictable branch per call (tests/test_null_handles.c checks every function of this header).
       - window_destroy on a window already destroyed, or after platform_shutdown, does nothing. In an event hook, a frame
         callback of app_run, a hit test or a live callback it is deferred: the window closes at once (window_should_close
         is true, so the loop ends) and is freed when window_begin_frame or app_run returns, whichever it was called
         from; it can destroy its own window, another one, and create one. platform_shutdown called there waits the same
         way.
       - Without the platform (before platform_init succeeds, after platform_shutdown) window_create returns NULL, the
         monitor, clipboard and cursor functions fail or answer empty (monitor_count 0, clipboard_get ""), and
         platform_init / platform_shutdown called twice in a row do nothing the second time. Window functions are for
         the thread that created the window. */
    PLATFORM_API PlatformWindow *window_create(const WindowConfig *cfg);
    PLATFORM_API void window_destroy(PlatformWindow *w);

    PLATFORM_API bool window_should_close(PlatformWindow *w);
    PLATFORM_API void window_set_should_close(PlatformWindow *w, bool value);

    /* Drain the OS into input state and the per-frame event queue. Call once at the
       top of each frame when driving the loop manually. */
    PLATFORM_API void window_begin_frame(PlatformWindow *w);
    PLATFORM_API void window_swap(PlatformWindow *w);
    /* Whether the display has taken the last frame and wants another: window_swap would not wait. False only with vsync on, where
       the backend knows (Wayland: until the compositor's frame callback; a covered or minimized window gets none, and is ready
       once a second). A loop with other work than drawing asks before it draws, does that work meanwhile, and sleeps in
       platform_wait_events, which returns when the answer changes after a false. Elsewhere always true. */
    PLATFORM_API bool window_frame_ready(PlatformWindow *w);

    /* Frame loop. The callback runs once per frame. On desktop this owns the while
       loop; on platforms where the system owns the loop it registers the callback.
       Use this instead of a manual loop when targeting every platform. */
    typedef void (*FrameCallback)(PlatformWindow *w, void *user);
    PLATFORM_API void app_run(PlatformWindow *w, FrameCallback frame, void *user);

    /* ---- Sleeping until something happens (an application that is idle uses no CPU) ----
       app_run and a loop of window_begin_frame calls run flat out (vsync, if the window has it, is all that slows them).
       A program that draws only when something changed sleeps in platform_wait_events instead:

           while (!window_should_close(w)) {
               platform_wait_events(-1);       // or a timeout in seconds: a blinking caret, a clock
               window_begin_frame(w);          // the events the wait woke for are here
               ... handle input, draw if anything changed ...
           }

       platform_wait_events(timeout_seconds) returns when the OS has events for the application's windows, when platform_wake
       is called, when a gamepad has input, or when the timeout has passed (negative: no limit; 0: look and return, a poll).
       It returns true when something is waiting for the next window_begin_frame (events, a wake, a gamepad) and false when
       the time ran out. It never consumes an event: window_begin_frame and poll_event see them exactly as if the wait had not
       been there, so a loop that calls it before every frame loses nothing. Events that are already waiting (in the
       connection, or read earlier by a call that had to wait for the server) make it return at once, true.
       It may also return false early, before the timeout and with nothing for the application: a signal arrived (EINTR: the
       handler's flag can be looked at; not on macOS, where the sleep is AppKit's run loop and no signal interrupts it: a
       handler that wants the loop to look at its flag calls platform_wake there, which is right everywhere), or the backend has work of its own that only window_begin_frame does and that is due
       (see below). Call window_begin_frame after every return, true or false, and loop: that is the whole contract.
       What the wait does not starve (it returns in time for each, so the next window_begin_frame serves it):
         - a click released in the frame of its press, and a gesture that turns from a tap into a hold or ends (the state
           that only the next window_begin_frame changes): true at once;
         - gamepads and joysticks: on Linux their descriptors are watched (true when one has input or a device comes or goes);
           on Windows XInput and winmm cannot be waited on, so while a pad is plugged in the sleep is at most 8 ms, and with
           none at most one second (the pad scan);
         - a key held, with the window focused (X11 only): false after at most 0.1 s, the time the check for a key release
           the server never sent is due; the keyboard's own auto-repeat arrives as events and needs nothing (Wayland has no
           server-side repeat: the sleep ends in time for each repeat the library makes itself, false);
         - a drag-and-drop whose source never sends the files (X11): false when the five seconds it is given are up;
         - clipboard transfers in progress are served by the events they raise (true; on Wayland what a reader's pipe takes
           is written inside the wait, without returning, and the wait also ends in time for the deadline of a reader that
           stopped reading), a paste in progress is a call that does not return to the loop; input-method pre-edit and cursor shape changes arrive as events or are done by the
           call that asks for them; live resize on Windows runs inside the OS and is served by the live callback (the wait is
           not called then).
       Not waited on, so documented rather than hidden: an input method that talks over a socket of its own instead of the X
       connection (rare; the ones in use go through the connection); another thread of the program that reads the X
       connection itself (a GL or Vulkan driver may take events off it while it waits for its own reply) can leave events in a
       queue while the socket is quiet: call platform_wake after it, or wait with a timeout. On the web there is nothing to
       sleep on (the browser calls the frame): it returns true at once. On Android it sleeps in the looper (events, wake);
       with background_work on and no surface the sleep is 33 ms at most.
       Call it from the thread that drives the windows, not from an event hook, a hit test or a live callback. Before
       platform_init succeeds or after platform_shutdown it sleeps on the wake alone (true only if woken).

       platform_wake() makes a wait that is blocked return true, or the next one if none is blocked now: a wake that finds no
       wait stays pending and ends the next wait at once, once (wakes that come before it count as one). It is for the
       other threads (a worker that finished, a timer, a socket reader: set the data, then wake), and it may be called from any
       thread at any time, also before platform_init and while another thread shuts the platform down. It is async-signal-safe
       once the platform has been initialized or waited on (it is a write to a descriptor that exists), so a signal handler
       can use it. Ten thousand wakes from four threads against a waiting main thread lose none (tests/test_wait.c, run
       under ThreadSanitizer). Nothing is delivered with the wake: it carries no data, the waker's own queue does. */
    PLATFORM_API bool platform_wait_events(double timeout_seconds);
    PLATFORM_API void platform_wake(void);

    /* app_run for programs that draw on demand: the loop sleeps in platform_wait_events and runs the frame callback only when
       events arrived, platform_wake was called, the frame called app_request_frame (an animation going on), or the time
       given to app_request_frame_at has come. The first frame always runs. window_begin_frame still runs on every turn, so
       input state, edges and should_close stay exact; window_swap runs after a frame only. Idle, it uses no CPU: the
       process sleeps in poll(2). On the web the browser paces the frames and this is app_run.

           static void frame(PlatformWindow *w, void *user) {
               draw(w);
               if (animating) app_request_frame();                       // again, now
               else if (caret_blinks) app_request_frame_at(time_seconds() + 0.5);
           }
           ... app_run_events(w, frame, &state);

       app_request_frame and app_request_frame_at are for the thread that runs the loop (from another one, call
       platform_wake: that makes the next frame run too). Of two deadlines the earlier counts, and a frame run clears them. */
    PLATFORM_API void app_run_events(PlatformWindow *w, FrameCallback frame, void *user);
    PLATFORM_API void app_request_frame(void);
    PLATFORM_API void app_request_frame_at(double seconds); /* on the clock of time_seconds() */

    /* Iterate the events collected this frame. Returns false when the queue is
       empty. Does not clear input state, so state queries stay valid in the same
       frame. */
    PLATFORM_API bool poll_event(PlatformWindow *w, Event *out);

    /* A hook sees every event of a window the moment the platform queues it, before
       it reaches the polled state or poll_event. It is the counterpart of
       SDL_AddEventWatch: on Windows, while the user drags a window edge or title bar
       the OS runs its own loop and the application's loop does not, yet the hook
       keeps being called, so a UI layer can still be fed (Dear ImGui's platform
       backend does this). It runs on the thread that drives the window, inside the
       OS callback. Keep it short; do not call window_begin_frame or poll_event from
       it. Pass NULL to remove it. */
    typedef void (*EventHook)(PlatformWindow *w, const Event *e, void *user);
    PLATFORM_API void window_set_event_hook(PlatformWindow *w, EventHook hook, void *user);

    /* While the OS runs a modal loop for the window (Windows: dragging or resizing
       it, a system menu; macOS: dragging or resizing it, an open menu), call cb about
       every 16 ms and on each size change, so the application can redraw instead of
       freezing. Only draw from it (window_swap or window_present_pixels included); do
       not call window_begin_frame. On the other platforms nothing blocks the
       application's loop, so it is never called. */
    PLATFORM_API void window_set_live_callback(PlatformWindow *w, FrameCallback cb, void *user);

    PLATFORM_API void window_set_user_ptr(PlatformWindow *w, void *ptr);
    PLATFORM_API void *window_get_user_ptr(PlatformWindow *w);

    /* ========================================================================== */
    /*  OpenGL context                                                            */
    /* ========================================================================== */

    PLATFORM_API void window_make_current(PlatformWindow *w);
    /* Make the GL context of `context` current, drawing to the surface of
       `target`. One context can then draw to several windows, so every GL object
       stays valid in all of them. Both windows must be RENDER_GL and created
       with the same framebuffer settings. Where there is only one window
       (web, Android) `target` must be `context`. window_swap(target) presents.
       Present a window before moving the context to another one: what was drawn
       and not yet presented may be lost when the context leaves the window. */
    PLATFORM_API void window_make_current_on(PlatformWindow *target, PlatformWindow *context);
    PLATFORM_API void window_set_vsync(PlatformWindow *w, bool on);
    /* Address of a GL function for a loader, or NULL if unavailable. */
    PLATFORM_API void *gl_proc_address(const char *name);

    /* A second GL context for one worker thread. It shares objects (shaders,
       programs, buffers, textures) with the context of `w` and has no surface to
       draw to, so the thread can compile and link while the window's thread keeps
       drawing. Create and destroy it on the window's thread, before the window is
       destroyed. NULL where the backend has no shared contexts (X11 and macOS have
       them) or the context cannot be created: the caller then stays on one thread.
       On macOS what a worker made reaches the window's context after the worker has
       called glFlush (or glFinish), and the window's own context is for the thread of
       the window (an NSOpenGLContext is tied to its view, which is the main thread's). */
    typedef struct GLWorker GLWorker;
    PLATFORM_API GLWorker *gl_worker_create(PlatformWindow *w);
    /* Call on the worker thread: true binds the context to it, false releases it
       before the thread ends. On X11 the connection is locked (XInitThreads), so
       the window's thread may carry on with its own calls meanwhile, and on macOS the
       worker's context is a CGL one that has no view and touches nothing of AppKit; a
       backend that cannot say so would need the window's thread to wait for the worker. */
    PLATFORM_API bool gl_worker_make_current(GLWorker *worker, bool current);
    PLATFORM_API void gl_worker_destroy(GLWorker *worker);

    /* ========================================================================== */
    /*  Dialogs and URLs                                                          */
    /* ========================================================================== */

    /* The system's own dialogs, blocking until the user answers. On Windows they are
       the native ones; on Linux they run zenity or kdialog, whichever is installed
       (-1 or false with an error when neither is); on the web message_box and
       confirm_box are alert() and confirm(). Android has none yet. `parent` (may be
       NULL) is the window the dialog belongs to.

       A dialog the user cancels returns false (or 0) and leaves platform_get_error()
       empty; one that could not be shown also sets the error, so tell them apart
       with platform_get_error()[0]. */
    typedef enum
    {
        MESSAGE_INFO,
        MESSAGE_WARNING,
        MESSAGE_ERROR
    } MessageKind;

    PLATFORM_API bool message_box(PlatformWindow *parent, MessageKind kind, const char *title, const char *message);
    /* 1 for Yes, 0 for No, -1 when the dialog could not be shown. */
    PLATFORM_API int confirm_box(PlatformWindow *parent, const char *title, const char *message);

    /* A filter is a name and its patterns, separated by ';': {"Images", "*.png;*.jpg"}.
       No filters (count 0) shows every file. default_path (may be NULL) is a folder or
       a file to start at. Paths come back in UTF-8, into `out` of `cap` bytes; false if
       the path does not fit. */
    typedef struct
    {
        const char *name;
        const char *patterns;
    } FileFilter;

    PLATFORM_API bool dialog_open_file(PlatformWindow *parent, const char *title, const char *default_path,
                                       const FileFilter *filters, int filter_count, char *out, size_t cap);
    PLATFORM_API bool dialog_save_file(PlatformWindow *parent, const char *title, const char *default_path,
                                       const FileFilter *filters, int filter_count, char *out, size_t cap);
    PLATFORM_API bool dialog_pick_folder(PlatformWindow *parent, const char *title, const char *default_path,
                                         char *out, size_t cap);
    /* Several files: the paths go into `out` one per line ('\n'), and the count is
       returned (0 when cancelled or on failure). */
    PLATFORM_API int dialog_open_files(PlatformWindow *parent, const char *title, const char *default_path,
                                       const FileFilter *filters, int filter_count, char *out, size_t cap);

    /* Open a URL in the user's browser (or the handler for its scheme: mailto:,
       file://). Returns false if it could not be started. A URL that starts with '-'
       or holds control characters is refused. The browser is not waited for. */
    PLATFORM_API bool open_url(const char *url);

    /* ========================================================================== */
    /*  Shared libraries                                                          */
    /* ========================================================================== */

    /* Load a library at run time and look up its symbols (dlopen / LoadLibrary).
       Pass a name the system resolves ("libvulkan.so.1", "vulkan-1.dll") or a
       path (UTF-8). library_open and library_symbol return NULL and set
       platform_get_error() on failure. A function pointer comes back as void*:
       cast it to the right type. Not supported on the web. */
    typedef struct SharedLibrary SharedLibrary;

    PLATFORM_API SharedLibrary *library_open(const char *path);
    PLATFORM_API void *library_symbol(SharedLibrary *lib, const char *name);
    PLATFORM_API void library_close(SharedLibrary *lib);

    /* ========================================================================== */
    /*  Threads                                                                   */
    /* ========================================================================== */

    /* Threads, recursive mutexes and condition variables, over pthreads and the
       Win32 API. Not available on the web (the create functions return NULL).
       The platform's own state is not thread-safe: window, input, clipboard and
       log-level calls belong to the thread that runs the window. log_message and
       the filesystem calls may be used from any thread. */
    typedef struct PlatformThread PlatformThread;
    typedef struct PlatformMutex PlatformMutex;
    typedef struct PlatformCond PlatformCond;
    typedef int (*ThreadFunc)(void *user);

    /* Start a thread running fn(user). name (may be NULL) shows in debuggers; Linux
       keeps its first 15 bytes. NULL on failure (platform_get_error()). */
    PLATFORM_API PlatformThread *create_thread(ThreadFunc fn, void *user, const char *name);
    /* Wait for the thread to end and return fn's result. Frees the handle. */
    PLATFORM_API int join_thread(PlatformThread *t);
    /* Let the thread run to completion on its own. The handle is gone after this. */
    PLATFORM_API void detach_thread(PlatformThread *t);
    PLATFORM_API uint64_t current_thread_id(void);

    /* A mutex may be locked again by the thread that holds it, once per unlock.
       Do not wait on a condition while holding it more than once. */
    PLATFORM_API PlatformMutex *create_mutex(void);
    PLATFORM_API void destroy_mutex(PlatformMutex *m);
    PLATFORM_API void lock_mutex(PlatformMutex *m);
    PLATFORM_API bool try_lock_mutex(PlatformMutex *m); /* true if it got the lock */
    PLATFORM_API void unlock_mutex(PlatformMutex *m);

    /* wait_cond releases the mutex and sleeps until signalled, then takes the
       mutex again; it may wake spuriously, so wait in a loop on your condition. */
    PLATFORM_API PlatformCond *create_cond(void);
    PLATFORM_API void destroy_cond(PlatformCond *c);
    PLATFORM_API void signal_cond(PlatformCond *c);
    PLATFORM_API void broadcast_cond(PlatformCond *c);
    PLATFORM_API void wait_cond(PlatformCond *c, PlatformMutex *m);
    /* false when the time ran out, true when it was signalled (or woke early). */
    PLATFORM_API bool wait_cond_timeout(PlatformCond *c, PlatformMutex *m, uint32_t milliseconds);

    PLATFORM_API int cpu_count(void); /* logical processors, at least 1 */

    /* ========================================================================== */
    /*  Child processes                                                           */
    /* ========================================================================== */

    /* Starts path with args (argc strings, not counting the program name) in a new
       session, without waiting. Returns an id greater than 0, or 0 on failure (see
       platform_get_error). The id is the OS process id. The last 128 children are
       remembered, so the exit code can be read after is_running turns false. Safe
       to call from several threads. */
    PLATFORM_API int64_t process_spawn(const char *path, const char *const *args, int argc, bool open_console);
    /* Like process_spawn (same session and process group, same id rules, same 128 records), but the child's stdout and
       stderr go to one pipe and its stdin is empty (POSIX: /dev/null; Windows: no input handle), with no console window.
       Read the output with process_read, a little each frame: nothing here blocks. The pipe is kept after the child ends,
       until process_read has returned its end or the record is taken over by a newer child, so the last output can
       still be read after process_is_running turns false. cwd is the child's working directory (NULL or "": the parent's); a
       directory that cannot be entered makes the spawn fail on Windows and the child end at once on POSIX (a message in
       its output, exit code 127), as a program that cannot be started does. Returns 0 on failure. */
    PLATFORM_API int64_t process_spawn_capture(const char *path, const char *const *args, int argc, const char *cwd);
    /* Takes up to capacity bytes of the captured output of a child process_spawn_capture started, without waiting.
       Returns the number of bytes (> 0), 0 when there is nothing to read now (the child still has the pipe open), or -1
       when the output is over (every writer has closed the pipe and what was left has been read), the id is unknown, or
       the child was not started by process_spawn_capture. After -1 every call returns -1. */
    PLATFORM_API int process_read(int64_t id, void *buffer, int capacity);
    /* process_spawn_capture with the child's stdin open too: what process_write sends is what the child reads there. */
    PLATFORM_API int64_t process_spawn_pipes(const char *path, const char *const *args, int argc, const char *cwd);
    /* Sends up to size bytes to the stdin of a child process_spawn_pipes started, without waiting. Returns the bytes the
       pipe took (fewer than size when it filled up: send the rest later), 0 when it is full now, or -1 when the child
       closed its stdin or ended, process_close_input was called, or the child was not started by process_spawn_pipes.
       A child that is gone raises no signal in the caller. */
    PLATFORM_API int process_write(int64_t id, const void *data, int size);
    /* The child reads the end of its input once it has read what was sent. False when it has no input open. */
    PLATFORM_API bool process_close_input(int64_t id);
    PLATFORM_API bool process_is_running(int64_t id);
    /* -1 while the process runs or when the id is unknown. An id that no process id can be (0, negative, wider than the
       system's 32 bits) is unknown to every function here, and no process is touched. */
    PLATFORM_API int process_exit_code(int64_t id);
    /* Ends the process and reaps it. An id that process_spawn did not hand out, or whose record is among
       those the table has forgotten, is refused: the number may belong to some other process by now. A child that
       ended is waited for by the next call into these functions, so it does not stay a zombie. */
    PLATFORM_API bool process_kill(int64_t id);
    /* Ends the process and what it started, and reaps it; a second call, or one on a process that ended, succeeds.
       POSIX: SIGKILL to the process group process_spawn made (the process id is its id), so a grandchild that outlived
       the leader is reached too, also after the leader ended and was waited for (the system does not give the number out
       again while a group with it has a member). A child that left the group (setsid, setpgid) is out of reach. Once
       the last member is gone the call does nothing and succeeds: the number may be some other process's group by then,
       and the library does not signal it. (Between two calls into these functions the last member can go and the
       system give the number to a stranger's group; the next call into them is what notices.)
       Windows: the job the process was assigned to, which holds every descendant (none can leave it: the job does not
       allow breakaway), those that outlive it included; where the process could not be put in a job (it was in one that
       does not nest, before Windows 8) only the process is ended. The same rules for unknown ids as process_kill. */
    PLATFORM_API bool process_kill_tree(int64_t id);

    /* ========================================================================== */
    /*  Crash report                                                              */
    /* ========================================================================== */

    /* Called from inside the signal handler, with the report file open as fd: add to the
       report with crash_write. Only functions that are safe in a signal handler may be used
       here (write, ...): no malloc, no printf, no locks. */
    typedef void (*CrashCallback)(int fd, void *user);

    /* Makes the program write a text report to `path` when it dies from SIGSEGV, SIGBUS,
       SIGFPE, SIGILL or SIGABRT (POSIX), and then die as it would have: core dump, exit status
       and debugger are as without it. The report is `header` (text of the program's own, up to
       1023 bytes: its version, when it started), the signal and the address that faulted, what
       `extra` writes (may be NULL), and a backtrace of the crashing thread where the C library
       has one. The folder of `path` has to exist. path and header are copied; a second call
       replaces the first. The handlers run on a stack of their own for the thread that calls
       this and for every thread create_thread starts after it, so a stack overflow there is
       reported too (a thread made some other way has none: sigaltstack is per thread).
       Returns false, and does nothing, where this is not supported (Windows, the web). */
    PLATFORM_API bool crash_handler_install(const char *path, const char *header, CrashCallback extra, void *user);
    /* Puts the handlers that were there before back. */
    PLATFORM_API void crash_handler_remove(void);
    /* Writes text to fd (looping over partial writes), for CrashCallback: safe in a signal handler. */
    PLATFORM_API void crash_write(int fd, const char *text);

    /* ========================================================================== */
    /*  Native handles                                                            */
    /* ========================================================================== */

    /* The OS objects behind a window, for libraries that attach to them (a Dear
       ImGui platform backend, a video player, a Vulkan or Metal layer). Every value
       comes back as a pointer; an integer handle (an X11 Window) is cast to
       uintptr_t and then to void*. NULL when the platform has no such object.
       They belong to the window: do not destroy them, and they are gone after
       window_destroy.

                          NATIVE_DISPLAY       NATIVE_WINDOW      NATIVE_GL_CONTEXT
         X11              Display*             Window             GLXContext
         Wayland          wl_display*          wl_surface*        EGLContext
         Win32            HINSTANCE            HWND               HGLRC
         macOS            NULL                 NSWindow*          NSOpenGLContext*
         Android          EGLDisplay           ANativeWindow*     EGLContext
         Web, fake        NULL                 NULL               NULL

       On macOS the NSWindow's view is [window contentView].

       On Android the window comes and goes with the activity: it is NULL between
       EVENT_WINDOW_SURFACE_LOST and EVENT_WINDOW_SURFACE_READY, so ask again after
       the latter. NATIVE_GL_CONTEXT is NULL unless the window is RENDER_GL. */
    typedef enum
    {
        NATIVE_DISPLAY,
        NATIVE_WINDOW,
        NATIVE_GL_CONTEXT
    } NativeHandleType;

    PLATFORM_API void *window_native_handle(PlatformWindow *w, NativeHandleType type);

    /* ========================================================================== */
    /*  Vulkan                                                                    */
    /* ========================================================================== */

    /* zen_platform does not link Vulkan and does not need its headers. It loads
       the loader at run time (vulkan-1.dll, libvulkan.so.1) and hands you what you
       need to start: the loader entry point, the instance extensions the window
       system requires, and a surface for a RENDER_VULKAN window. Handles are
       opaque here: a VkInstance is a void*, a VkSurfaceKHR a uint64_t.

         if (!vulkan_supported()) { ... fall back to GL ... }
         uint32_t n; const char *const *ext = vulkan_instance_extensions(&n);
         // pass ext/n in VkInstanceCreateInfo, then:
         PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)vulkan_get_proc_addr();
         ... vkCreateInstance ...
         uint64_t surface;
         if (!vulkan_create_surface(w, instance, NULL, &surface)) { platform_get_error(); }

       Size the swapchain from window_get_framebuffer_size. Supported on X11,
       Windows and Android; not on the web or in the fake backend. The surface must
       be destroyed (vkDestroySurfaceKHR) before the instance and the window. On
       Android the window is lost when the app goes to the background: on
       EVENT_WINDOW_SURFACE_LOST destroy the swapchain and then the surface, and on
       EVENT_WINDOW_SURFACE_READY call vulkan_create_surface again and rebuild the
       swapchain. Until then vulkan_create_surface fails. */

    /* True when the Vulkan loader is present and exposes VK_KHR_surface and this
       platform's surface extension. Does not need a window. */
    PLATFORM_API bool vulkan_supported(void);

    /* The loader's vkGetInstanceProcAddr (cast it to PFN_vkGetInstanceProcAddr), or
       NULL when the loader cannot be loaded. */
    PLATFORM_API void *vulkan_get_proc_addr(void);

    /* Instance extensions the window system needs, count in *count. The array is
       static. NULL and 0 on a platform without Vulkan. */
    PLATFORM_API const char *const *vulkan_instance_extensions(uint32_t *count);

    /* Creates the VkSurfaceKHR of a RENDER_VULKAN window on `instance` (a
       VkInstance created with the extensions above). allocator is a
       const VkAllocationCallbacks* or NULL. Returns false and sets
       platform_get_error() on failure. */
    PLATFORM_API bool vulkan_create_surface(PlatformWindow *w, void *instance, const void *allocator,
                                            uint64_t *out_surface);

    /* ========================================================================== */
    /*  Pixel surface (software framebuffer,  RENDER_PIXELS windows only)    */
    /* ========================================================================== */

    typedef struct
    {
        uint32_t *pixels; /* writable; one pixel is 0xAARRGGBB (B,G,R,A in memory) */
        int width, height;
        int stride; /* pixels per row, >= width */
    } Framebuffer;

    /* Acquire the back framebuffer for this frame, sized to the window. Returns
       false on a RENDER_GL window or if no surface is available (e.g. minimized).
       Valid until window_present_pixels. */
    PLATFORM_API bool window_lock_pixels(PlatformWindow *w, Framebuffer *out);
    /* Blit the framebuffer to the window and present it. */
    PLATFORM_API void window_present_pixels(PlatformWindow *w);

    /* Software 2D primitives over any Framebuffer (the one from window_lock_pixels
       or one you allocate). One fixed format, the framebuffer's: a pixel is
       0xAARRGGBB. Every primitive clips to the framebuffer. */

    typedef enum
    {
        BLEND_NONE, /* overwrite */
        BLEND_ALPHA /* source-over, straight alpha: an opaque destination stays opaque, a transparent one takes the
                       source as it is, a translucent one gets alpha sa + da*(1-sa) */
    } BlendMode;

    typedef enum
    {
        SCALE_NEAREST,
        SCALE_BILINEAR
    } ScaleMode;

    /* Optional scissor rect. Pixels outside the clip are silently dropped.
       draw_set_clip enables it; draw_reset_clip disables (default: off). */
    PLATFORM_API void draw_set_clip(int x, int y, int w, int h);
    PLATFORM_API void draw_reset_clip(void);

    PLATFORM_API void draw_clear(Framebuffer *fb, uint32_t color);
    PLATFORM_API void draw_pixel(Framebuffer *fb, int x, int y, uint32_t color, BlendMode blend);
    PLATFORM_API uint32_t draw_get_pixel(const Framebuffer *fb, int x, int y); /* 0 if out of bounds */

    PLATFORM_API void draw_line(Framebuffer *fb, int x0, int y0, int x1, int y1, uint32_t color, BlendMode blend);
    PLATFORM_API void draw_rect(Framebuffer *fb, int x, int y, int w, int h, uint32_t color, BlendMode blend);
    PLATFORM_API void draw_fill_rect(Framebuffer *fb, int x, int y, int w, int h, uint32_t color, BlendMode blend);
    /* Rounded rectangle, radius clamped to half the shorter side. radius <= 0
       falls back to the square versions. */
    PLATFORM_API void draw_round_rect(Framebuffer *fb, int x, int y, int w, int h, int radius, uint32_t color, BlendMode blend);
    PLATFORM_API void draw_fill_round_rect(Framebuffer *fb, int x, int y, int w, int h, int radius, uint32_t color, BlendMode blend);
    PLATFORM_API void draw_circle(Framebuffer *fb, int cx, int cy, int radius, uint32_t color, BlendMode blend);
    PLATFORM_API void draw_fill_circle(Framebuffer *fb, int cx, int cy, int radius, uint32_t color, BlendMode blend);
    PLATFORM_API void draw_fill_triangle(Framebuffer *fb, int x0, int y0, int x1, int y1, int x2, int y2,
                                         uint32_t color, BlendMode blend);
    /* Copy a src region into a dst region, scaling between them. */
    PLATFORM_API void draw_blit(Framebuffer *dst, const Framebuffer *src,
                                int sx, int sy, int sw, int sh,
                                int dx, int dy, int dw, int dh,
                                BlendMode blend, ScaleMode scale);

    /* Owned framebuffers: allocate one (zeroed), wrap a copy of external pixels
       (e.g. a decoded stb_image buffer, already 0xAARRGGBB), or load/save a BMP.
       Release any of these with framebuffer_free. Do NOT free the framebuffer that
       window_lock_pixels hands back - the backend owns that one. */
    PLATFORM_API bool framebuffer_alloc(Framebuffer *fb, int width, int height);
    PLATFORM_API bool framebuffer_from_pixels(Framebuffer *fb, const uint32_t *pixels, int width, int height);
    PLATFORM_API void framebuffer_free(Framebuffer *fb);

    PLATFORM_API bool framebuffer_load_bmp(Framebuffer *fb, const char *path); /* 24/32-bit BI_RGB */
    PLATFORM_API bool framebuffer_save_bmp(const Framebuffer *fb, const char *path);

    /* PNG: load any bit depth or colour type (up to 8192 x 8192) into 0xAARRGGBB, save
       as RGBA8 compressed (per-line filters + deflate). On failure fb is left as it was.
       framebuffer_load_image takes a PNG or a BMP, chosen by the bytes of the file, not
       by its name. framebuffer_encode_png returns a malloc'd PNG (free with free). */
    PLATFORM_API bool framebuffer_load_png(Framebuffer *fb, const char *path);
    PLATFORM_API bool framebuffer_save_png(const Framebuffer *fb, const char *path);
    PLATFORM_API bool framebuffer_load_image(Framebuffer *fb, const char *path);
    PLATFORM_API uint8_t *framebuffer_encode_png(const Framebuffer *fb, size_t *out_size);
    PLATFORM_API bool framebuffer_decode_png(Framebuffer *fb, const void *data, size_t size);

    /* Image transforms over a whole Framebuffer (the scissor of draw_set_clip plays no part). The ones with `out`
       allocate a new packed framebuffer there (free it with framebuffer_free); out may be src itself, and then src's
       old pixels are released, so do that only with an owned framebuffer. On failure out is left as it was. */

    /* The part of the rectangle inside src; false when nothing of it is. */
    PLATFORM_API bool fb_crop(Framebuffer *out, const Framebuffer *src, int x, int y, int w, int h);
    /* Exactly w x h: the rectangle may reach past src, and what lies outside it is `fill` (0 = transparent). */
    PLATFORM_API bool fb_crop_extended(Framebuffer *out, const Framebuffer *src, int x, int y, int w, int h,
                                       uint32_t fill);
    /* SCALE_NEAREST copies texels (pixel art); SCALE_BILINEAR mixes in premultiplied alpha, so a transparent
       pixel's hidden colour does not bleed into its neighbours. */
    PLATFORM_API bool fb_resize(Framebuffer *out, const Framebuffer *src, int width, int height, ScaleMode scale);
    /* Quarter turns clockwise (negative: counter-clockwise); 1 or 3 swaps width and height. */
    PLATFORM_API bool fb_rotate90(Framebuffer *out, const Framebuffer *src, int turns);
    PLATFORM_API void fb_flip_h(Framebuffer *fb); /* in place, mirror left-right */
    PLATFORM_API void fb_flip_v(Framebuffer *fb); /* in place, mirror top-bottom */
    /* The smallest rectangle holding every pixel whose alpha is above alpha_threshold; false when there is none.
       Any of the out pointers may be NULL. */
    PLATFORM_API bool fb_trim_bounds(const Framebuffer *fb, uint8_t alpha_threshold, int *x, int *y, int *w, int *h);
    /* Overwrite (no blending, no scaling) dst at dx,dy with the src rectangle, clipped to both. dst and src may be
       the same framebuffer, the rectangles overlapping. */
    PLATFORM_API void fb_copy_region(Framebuffer *dst, const Framebuffer *src, int sx, int sy, int sw, int sh, int dx,
                                     int dy);

    /* Colour, in place. A tolerance is the largest difference allowed in any one channel (0 = exact). */
    /* Multiply every channel by color's (0xFFFFFFFF changes nothing; its alpha fades the image). */
    PLATFORM_API void fb_tint(Framebuffer *fb, uint32_t color);
    /* Pixels within tolerance of `from` (alpha compared too) become `to`; returns how many. */
    PLATFORM_API size_t fb_replace_color(Framebuffer *fb, uint32_t from, uint32_t to, uint8_t tolerance);
    /* Visible pixels whose RGB is within tolerance of key's become transparent (their RGB is kept); returns how
       many. */
    PLATFORM_API size_t fb_color_key(Framebuffer *fb, uint32_t key, uint8_t tolerance);
    /* Give the pixels with alpha <= alpha_threshold the RGB of the nearest pixel above it, within radius (radius <= 0:
       spread over the whole image). Alpha is not touched: it stops dark fringes when the image is later filtered
       or scaled. False only when memory runs out. */
    PLATFORM_API bool fb_fix_alpha_edges(Framebuffer *fb, uint8_t alpha_threshold, int radius);
    /* Paint `color` on the transparent (alpha 0) pixels up to `thickness` steps from a visible one, stepping to the 4
       side neighbours, or the 8 with diagonals. The image does not grow: pad it first with fb_crop_extended. */
    PLATFORM_API bool fb_outline(Framebuffer *fb, uint32_t color, int thickness, bool diagonals);

    /* Filters into `out` (out may be src). Past an edge the edge pixel repeats. Blurs mix in premultiplied alpha. */
    PLATFORM_API bool fb_blur(Framebuffer *out, const Framebuffer *src, int radius); /* box of 2*radius + 1 */
    /* sigma is the standard deviation in pixels (Pillow's GaussianBlur radius); the kernel reaches 3 sigma. */
    PLATFORM_API bool fb_gaussian_blur(Framebuffer *out, const Framebuffer *src, float sigma);
    /* 3x3 kernels on the colour; alpha is kept. Pixels hidden under alpha 0 count: fb_fix_alpha_edges first. */
    PLATFORM_API bool fb_sharpen(Framebuffer *out, const Framebuffer *src);
    PLATFORM_API bool fb_emboss(Framebuffer *out, const Framebuffer *src);
    /* Height = luma (Rec. 601) times alpha, as opaque grey: transparent is the ground. */
    PLATFORM_API bool fb_heightmap(Framebuffer *out, const Framebuffer *src);
    /* Sobel magnitude of that height, opaque grey. */
    PLATFORM_API bool fb_edge(Framebuffer *out, const Framebuffer *src);
    /* Tangent-space normals from that height, OpenGL convention (green up; flat = 0xFF8080FF). For DirectX
       invert green. */
    PLATFORM_API bool fb_normal_map(Framebuffer *out, const Framebuffer *src, float strength);
    /* How many distinct colours (all of alpha 0 count as one, 0); the first `max` of them, in order of first sight
       (rows top to bottom), go to colors when it is not NULL. 0 only when memory runs out. */
    PLATFORM_API size_t fb_count_colors(const Framebuffer *fb, uint32_t *colors, size_t max);

    /* ========================================================================== */
    /*  Geometry                                                                  */
    /* ========================================================================== */

    PLATFORM_API void window_get_size(PlatformWindow *w, int *width, int *height); /* screen coords */
    PLATFORM_API void window_set_size(PlatformWindow *w, int width, int height);
    PLATFORM_API void window_get_framebuffer_size(PlatformWindow *w, int *width, int *height); /* pixels */
    PLATFORM_API void window_get_position(PlatformWindow *w, int *x, int *y);                  /* virtual space */
    PLATFORM_API void window_set_position(PlatformWindow *w, int x, int y);
    PLATFORM_API void window_set_title(PlatformWindow *w, const char *title);
    PLATFORM_API void window_set_size_limits(PlatformWindow *w, int minw, int minh, int maxw, int maxh);
    PLATFORM_API float window_content_scale(PlatformWindow *w); /* framebuffer / screen ratio */

    PLATFORM_API void window_center_on_monitor(PlatformWindow *w, int monitor);
    PLATFORM_API void window_set_monitor(PlatformWindow *w, int monitor); /* move, keep size */

    /* ========================================================================== */
    /*  PlatformWindow state                                                              */
    /* ========================================================================== */

    PLATFORM_API void window_minimize(PlatformWindow *w);
    PLATFORM_API void window_maximize(PlatformWindow *w);
    PLATFORM_API void window_restore(PlatformWindow *w);
    PLATFORM_API void window_show(PlatformWindow *w);
    PLATFORM_API void window_hide(PlatformWindow *w);
    PLATFORM_API void window_focus(PlatformWindow *w);
    PLATFORM_API void window_request_attention(PlatformWindow *w);

    PLATFORM_API bool window_is_focused(PlatformWindow *w);
    PLATFORM_API bool window_is_minimized(PlatformWindow *w);
    PLATFORM_API bool window_is_maximized(PlatformWindow *w);
    PLATFORM_API bool window_is_visible(PlatformWindow *w);
    PLATFORM_API bool window_is_hovered(PlatformWindow *w);

    PLATFORM_API void window_set_mode(PlatformWindow *w, WindowMode mode, int monitor);
    PLATFORM_API WindowMode window_get_mode(PlatformWindow *w);

    PLATFORM_API void window_set_icon(PlatformWindow *w, int width, int height, const uint8_t *rgba);
    PLATFORM_API void window_set_opacity(PlatformWindow *w, float alpha); /* 0..1 */
    PLATFORM_API void window_set_always_on_top(PlatformWindow *w, bool on);
    /* Show or hide the title bar and border of a window. */
    PLATFORM_API void window_set_decorated(PlatformWindow *w, bool on);

    /* Custom title bars and borders. For a window without decorations (or with them),
       tell the platform which parts of it act as a title bar to drag or as an edge to
       resize by: it calls the function with the pointer position in window
       coordinates, and the answer makes the window manager drag or resize the window
       there. Presses on those parts are not delivered to the application.
       A HIT_DRAG part behaves as the title bar of the system: a double press maximizes
       the window or restores it (when it can be resized), and the right button opens
       the window menu where the system has one to show (elsewhere, some X11 window
       managers and macOS, the right press is delivered as usual).
       HIT_NORMAL (the default) is the ordinary client area. Pass NULL to remove it. */
    typedef enum
    {
        HIT_NORMAL,
        HIT_DRAG,
        HIT_RESIZE_TOPLEFT,
        HIT_RESIZE_TOP,
        HIT_RESIZE_TOPRIGHT,
        HIT_RESIZE_RIGHT,
        HIT_RESIZE_BOTTOMRIGHT,
        HIT_RESIZE_BOTTOM,
        HIT_RESIZE_BOTTOMLEFT,
        HIT_RESIZE_LEFT
    } HitTestResult;
    typedef HitTestResult (*HitTestFunc)(PlatformWindow *w, int x, int y, void *user);
    PLATFORM_API void window_set_hit_test(PlatformWindow *w, HitTestFunc fn, void *user);

    /* ========================================================================== */
    /*  Monitors (all share one virtual coordinate space)                         */
    /* ========================================================================== */

    PLATFORM_API int monitor_count(void);
    PLATFORM_API bool monitor_get_info(int index, MonitorInfo *out);
    PLATFORM_API int monitor_from_window(PlatformWindow *w);
    PLATFORM_API int monitor_from_point(int x, int y); /* -1 if none */
    PLATFORM_API int monitor_from_mouse(void);         /* -1 if the pointer is unknown */

    /* The mouse pointer in the monitors' virtual coordinate space. Needs no
       window. Returns false where the platform has no global pointer (web,
       android); x and y are then set to 0. */
    PLATFORM_API bool mouse_global_position(int *x, int *y);

    /* ========================================================================== */
    /*  Keyboard                                                                  */
    /* ========================================================================== */

    PLATFORM_API bool key_down(PlatformWindow *w, int key);
    PLATFORM_API bool key_up(PlatformWindow *w, int key);
    PLATFORM_API bool key_pressed(PlatformWindow *w, int key);  /* went down this frame */
    PLATFORM_API bool key_released(PlatformWindow *w, int key); /* went up this frame */

    /* Next key from this frame's press queue, in order. 0 when empty. */
    PLATFORM_API int key_get_pressed(PlatformWindow *w);
    /* KEYMOD_* mask of the modifier keys held now, plus the Caps Lock and Num Lock
       states (on the web, where the browser does not say, the locks read as off; a Mac
       has no Num Lock). On macOS the Command keys are the Super keys (KEY_LEFT_SUPER,
       KEY_RIGHT_SUPER, KEYMOD_SUPER), Option is Alt, and the keys a Mac does not have
       are the ones in their place: Help for Insert, Clear for Num Lock, F13 to F15 for
       Print Screen, Scroll Lock and Pause. */
    PLATFORM_API int key_mods(PlatformWindow *w);
    /* Next codepoint from the text-input queue. 0 when empty. Independent of the
       key queue, so it carries layout and composed input correctly. */
    PLATFORM_API uint32_t char_get_pressed(PlatformWindow *w);

    /* Text and shortcuts. EVENT_CHAR is what the user typed, and a shortcut is not typing: a key pressed while Ctrl or Super
       (Meta: the Windows or the Command key) is held gives its EVENT_KEY, with the modifier in mods, and no EVENT_CHAR. Ctrl+A in a
       text field selects, it does not type an "a"; Ctrl+1, Ctrl+minus, Ctrl+space and Super+a type nothing either. It is the same
       on X11, Wayland, Windows, the web, Android and the fake backend of the tests. Shift and Alt do not
       change it: Shift+a is an "A", and Alt+a is an "a" where the platform makes text of it (Windows sends Alt+letter as a system
       key, which makes none). What still types, whatever the modifiers of the key that finished it:
         - AltGr: what a layout puts on its AltGr level is text. X11 and Wayland keep AltGr apart from Ctrl; Windows and the
           browsers report it as Ctrl and Alt together, and there a character that comes with that pair is text (the web
           asks the browser: getModifierState("AltGraph"); a Ctrl+Alt that is not AltGr is a shortcut).
         - dead keys and Compose sequences: the character they compose is text. A shortcut in the middle of one is not part
           of it: on Wayland it cancels the sequence (Ctrl+a after a dead acute is a Ctrl+a, not an a-acute); on X11 the input
           method decides.
         - what an input method commits (EVENT_TEXT_EDIT ends and the text arrives as EVENT_CHAR): X11 and Windows. On the
           web and Android only the on-screen keyboard of window_screen_keyboard is one (a canvas is not editable; on Android
           it needs android/zen/platform/ZenActivity.java); the Wayland backend has no text-input protocol yet.
       The clipboard shortcuts of the old desktops arrive as the key with its modifier, and make no text: Shift+Insert (paste),
       Ctrl+Insert (copy) and Shift+Delete (cut) are KEY_INSERT and KEY_DELETE with KEYMOD_SHIFT or KEYMOD_CTRL in mods, on every
       platform, to be bound next to Ctrl+V, Ctrl+C and Ctrl+X. */

    /* Text input and input methods. On by default: typed characters arrive as
       EVENT_CHAR and an input method may compose first (EVENT_TEXT_EDIT). A game that
       reads keys, not text, can turn it off, so no input method interferes with the
       keys and no EVENT_CHAR is produced; turn it on again for a text field. */
    PLATFORM_API void window_text_input_start(PlatformWindow *w);
    PLATFORM_API void window_text_input_stop(PlatformWindow *w);
    PLATFORM_API bool window_text_input_active(PlatformWindow *w);
    /* Only the keyboard of a touch screen, up or down (Android, the web): text input stays on, so the keys of a real
       keyboard still make text while it is down. Call it again to bring back a keyboard the user closed. What it types
       arrives as EVENT_CHAR, KEY_BACKSPACE and KEY_ENTER; a word still being composed is typed as it grows, and corrected
       with backspaces, so there is no EVENT_TEXT_EDIT. */
    PLATFORM_API void window_screen_keyboard(PlatformWindow *w, bool show);
    /* Where the text fields are, 4 ints each (x, y, width, height, window coordinates). On the web a tap inside one opens
       the keyboard within the browser's own touch event: iOS Safari accepts no other. Ignored elsewhere. */
    PLATFORM_API void window_set_text_input_areas(PlatformWindow *w, const int *xywh, int count);
    /* Height at the bottom of the window under the on-screen keyboard, window coordinates; 0 while hidden and on desktops. */
    PLATFORM_API int window_keyboard_height(PlatformWindow *w);
    /* The rectangle of the text caret in window coordinates: the input method puts its
       candidate list next to it. Call it whenever the caret moves. */
    PLATFORM_API void window_set_text_input_rect(PlatformWindow *w, int x, int y, int width, int height);
    /* The composition being typed now, UTF-8 ("" when none). */
    PLATFORM_API const char *window_text_composition(PlatformWindow *w);

    PLATFORM_API void key_set_exit(PlatformWindow *w, int key); /* sets should_close on press */

    /* ========================================================================== */
    /*  Mouse                                                                     */
    /* ========================================================================== */

    PLATFORM_API bool mouse_button_down(PlatformWindow *w, int button);
    PLATFORM_API bool mouse_button_up(PlatformWindow *w, int button);
    PLATFORM_API bool mouse_button_pressed(PlatformWindow *w, int button);
    PLATFORM_API bool mouse_button_released(PlatformWindow *w, int button);

    PLATFORM_API int mouse_x(PlatformWindow *w);
    PLATFORM_API int mouse_y(PlatformWindow *w);
    PLATFORM_API void mouse_position(PlatformWindow *w, int *x, int *y);
    PLATFORM_API void mouse_delta(PlatformWindow *w, int *dx, int *dy); /* vs previous frame */
    PLATFORM_API float mouse_wheel(PlatformWindow *w);                  /* vertical, this frame; a wheel notch is 1.0, up is positive.
                                                                           On macOS a trackpad's scroll counts as ten points a notch and
                                                                           the system's natural scrolling is already in it */
    PLATFORM_API void mouse_wheel_v(PlatformWindow *w, float *x, float *y);

    PLATFORM_API void mouse_set_position(PlatformWindow *w, int x, int y);
    PLATFORM_API void mouse_set_cursor(PlatformWindow *w, int cursor); /* CURSOR_* shape */

    /* A cursor from an image: 0xAARRGGBB pixels, width and height from 1 to 256, the
       hot spot (the pixel that points) inside it. NULL on failure (X11 needs
       libXcursor at run time; not supported on Android and the web). The image is
       shown pixel for pixel, so on macOS a scale 2 display shows it half its size in
       points. The pixels are
       copied. mouse_set_cursor_image(w, NULL) goes back to the shape chosen with
       mouse_set_cursor. A cursor may be shared by windows; destroy it after they
       stop using it. */
    typedef struct PlatformCursor PlatformCursor;
    PLATFORM_API PlatformCursor *cursor_create(const uint32_t *argb, int width, int height, int hot_x, int hot_y);
    PLATFORM_API void cursor_destroy(PlatformCursor *cursor);
    PLATFORM_API void mouse_set_cursor_image(PlatformWindow *w, PlatformCursor *cursor);
    PLATFORM_API void mouse_set_mode(PlatformWindow *w, int mode); /* MOUSE_MODE_* */
    /* Keep receiving mouse motion and buttons while the pointer is outside the window,
       as when dragging out of it (SDL_CaptureMouse). Turn it off when the drag ends.
       Returns whether the capture is in effect; another program may hold a grab. On
       macOS a drag is followed out of the window by the system anyway, and the capture
       adds the pointer that moves outside the application with no button down (the
       clicks outside also go to the application they are over). */
    PLATFORM_API bool mouse_capture(PlatformWindow *w, bool on);

    /* ========================================================================== */
    /*  Touch (multitouch)                                                        */
    /* ========================================================================== */

    PLATFORM_API int touch_count(PlatformWindow *w);
    /* True when the last pointer that went down was a finger, not a mouse. */
    PLATFORM_API bool touch_is_last_pointer(PlatformWindow *w);
    PLATFORM_API int touch_x(PlatformWindow *w, int index);
    PLATFORM_API int touch_y(PlatformWindow *w, int index);
    PLATFORM_API void touch_position(PlatformWindow *w, int index, float *x, float *y);
    PLATFORM_API int touch_id(PlatformWindow *w, int index); /* stable across down..up */

    /* Desktop backends report no touch. With emulation on, the left mouse button is
       one finger: it raises EVENT_TOUCH (id TOUCH_ID_MOUSE) and shows up in
       touch_count/touch_position and in the gestures, like a real touch. Off by
       default, so an app that handles both mouse and touch does not see the click
       twice. Real touches that are active take priority over the mouse. */
#define TOUCH_ID_MOUSE (-2)
    PLATFORM_API void touch_set_mouse_emulation(PlatformWindow *w, bool on);

    /* ========================================================================== */
    /*  Gestures (built on the touch points)                                      */
    /* ========================================================================== */

    /* Detection follows raylib's rgestures: window_begin_frame updates it, and
       gesture_detected returns the gesture of the moment, or GESTURE_NONE. TAP and
       DOUBLETAP turn into HOLD on the next frame; a SWIPE lasts a single frame. */
    typedef enum
    {
        GESTURE_NONE = 0,
        GESTURE_TAP = 1,
        GESTURE_DOUBLETAP = 2,
        GESTURE_HOLD = 4,
        GESTURE_DRAG = 8,
        GESTURE_SWIPE_RIGHT = 16,
        GESTURE_SWIPE_LEFT = 32,
        GESTURE_SWIPE_UP = 64,
        GESTURE_SWIPE_DOWN = 128,
        GESTURE_PINCH_IN = 256,
        GESTURE_PINCH_OUT = 512,
        GESTURE_ALL = 1023
    } Gesture;

    PLATFORM_API void gesture_set_enabled(PlatformWindow *w, unsigned flags); /* GESTURE_* mask, default all */
    PLATFORM_API unsigned gesture_detected(PlatformWindow *w);
    PLATFORM_API bool gesture_is_detected(PlatformWindow *w, unsigned gesture);
    PLATFORM_API float gesture_hold_duration(PlatformWindow *w);                   /* seconds, while HOLD */
    PLATFORM_API void gesture_drag_vector(PlatformWindow *w, float *x, float *y);  /* pixels, from the touch-down point */
    PLATFORM_API float gesture_drag_angle(PlatformWindow *w);                      /* degrees, set on a swipe; 0 = right, counterclockwise */
    PLATFORM_API void gesture_pinch_vector(PlatformWindow *w, float *x, float *y); /* pixels, first to second finger */
    PLATFORM_API float gesture_pinch_angle(PlatformWindow *w);                     /* degrees, like the drag angle */

    /* ========================================================================== */
    /*  Gamepads                                                                  */
    /* ========================================================================== */

    /* Polled like the keyboard. Devices are detected by platform_init and while
       the application runs; window_begin_frame refreshes the state. The layout is
       SDL_GameController's: a pad that does not follow the standard layout is not
       listed. Index 0..GAMEPAD_MAX-1 is a slot that stays taken while the device
       is connected. */
    enum
    {
        GAMEPAD_MAX = 4
    };

    typedef enum
    {
        GAMEPAD_BUTTON_A,
        GAMEPAD_BUTTON_B,
        GAMEPAD_BUTTON_X,
        GAMEPAD_BUTTON_Y,
        GAMEPAD_BUTTON_BACK,
        GAMEPAD_BUTTON_GUIDE,
        GAMEPAD_BUTTON_START,
        GAMEPAD_BUTTON_LEFT_STICK,
        GAMEPAD_BUTTON_RIGHT_STICK,
        GAMEPAD_BUTTON_LEFT_SHOULDER,
        GAMEPAD_BUTTON_RIGHT_SHOULDER,
        GAMEPAD_BUTTON_DPAD_UP,
        GAMEPAD_BUTTON_DPAD_DOWN,
        GAMEPAD_BUTTON_DPAD_LEFT,
        GAMEPAD_BUTTON_DPAD_RIGHT,
        GAMEPAD_BUTTON_COUNT
    } GamepadButton;

    /* Sticks are -1..1 with Y growing downwards; triggers are 0..1. No deadzone. */
    typedef enum
    {
        GAMEPAD_AXIS_LEFT_X,
        GAMEPAD_AXIS_LEFT_Y,
        GAMEPAD_AXIS_RIGHT_X,
        GAMEPAD_AXIS_RIGHT_Y,
        GAMEPAD_AXIS_TRIGGER_LEFT,
        GAMEPAD_AXIS_TRIGGER_RIGHT,
        GAMEPAD_AXIS_COUNT
    } GamepadAxis;

    PLATFORM_API bool gamepad_connected(int index);
    PLATFORM_API const char *gamepad_name(int index); /* NULL when not connected */
    PLATFORM_API bool gamepad_button_down(int index, int button);
    PLATFORM_API float gamepad_axis(int index, int axis);

    /* Vibration. strong drives the low-frequency (heavy) motor and weak the
       high-frequency one, each 0..1; the pad stops after `milliseconds` (0 stops it
       now, and a new call replaces the one running). Returns false when the pad is
       not connected or cannot vibrate (on Linux the device node must be writable). */
    PLATFORM_API bool gamepad_rumble(int index, float strong, float weak, uint32_t milliseconds);

    /* ========================================================================== */
    /*  Joysticks (every game controller, as the device reports it)               */
    /* ========================================================================== */

    /* For what does not follow the standard gamepad layout: flight sticks, racing
       wheels, arcade encoders, odd pads. Axes, buttons and hats come in the device's
       own order, with no mapping. A standard gamepad is listed here too; use
       joystick_gamepad_index to find its gamepad slot. */
    enum
    {
        JOYSTICK_MAX = 8,
        JOYSTICK_MAX_AXES = 16,
        JOYSTICK_MAX_BUTTONS = 64,
        JOYSTICK_MAX_HATS = 4
    };

    /* joystick_hat is a mask of these. */
    enum
    {
        JOYHAT_UP = 1,
        JOYHAT_RIGHT = 2,
        JOYHAT_DOWN = 4,
        JOYHAT_LEFT = 8
    };

    PLATFORM_API bool joystick_connected(int index);
    PLATFORM_API const char *joystick_name(int index); /* NULL when not connected */
    PLATFORM_API int joystick_axis_count(int index);
    PLATFORM_API int joystick_button_count(int index);
    PLATFORM_API int joystick_hat_count(int index);
    PLATFORM_API float joystick_axis(int index, int axis); /* -1..1, no deadzone */
    PLATFORM_API bool joystick_button(int index, int button);
    PLATFORM_API int joystick_hat(int index, int hat);  /* JOYHAT_* mask, 0 centred */
    PLATFORM_API int joystick_gamepad_index(int index); /* the gamepad slot of this joystick, or -1 */

    /* ========================================================================== */
    /*  Time                                                                      */
    /* ========================================================================== */

    /* Monotonic, from zero at the first platform_init of the process, or at the first read of the clock if that came earlier
       (it never jumps back: not at platform_init, not after a platform_shutdown and another init). */
    PLATFORM_API double time_seconds(void);
    PLATFORM_API uint64_t time_nanos(void);
    PLATFORM_API void time_sleep(uint32_t milliseconds);

    /* ========================================================================== */
    /*  Clipboard                                                                 */
    /* ========================================================================== */

    /* Text. clipboard_set(NULL) clears. clipboard_get never returns NULL: it gives
       "" when the clipboard holds no text. The string belongs to the platform and
       is valid until the next clipboard_get. */
    PLATFORM_API void clipboard_set(const char *text);
    PLATFORM_API const char *clipboard_get(void);

    /* Anything else, by MIME type. A clipboard entry is one content offered in
       several representations; a paste picks the one it understands. The types
       every platform maps to its own formats are:

         CLIPBOARD_TEXT  "text/plain"     UTF-8 text
         CLIPBOARD_PNG   "image/png"      an image
         CLIPBOARD_URIS  "text/uri-list"  file:// URIs, one per line (copied files)

       Any other string is passed through as a custom type: on X11 it is the
       selection target, on Windows a registered clipboard format. Types other than
       text are not supported on Android and the web, where the data stays inside the
       app. The platform keeps its own copy of what you set. Reading blocks while
       another application answers (X11 and Wayland wait up to one second per step, and 10 s and 4 ms
       for every KB for a whole transfer; an owner that did not answer is not asked again for 10 s);
       the owner must keep running its event loop (window_begin_frame, or platform_wait_events)
       for others to be able to paste.

       Wayland (wl_data_device, and zwp_primary_selection for PRIMARY; one code serves both):
         - Types. Text is offered as text/plain;charset=utf-8, text/plain, UTF8_STRING, TEXT (UTF-8 all four) and
           STRING (Latin-1, ? for what does not fit), and read from the first of these an owner lists
           (a text/plain;charset=iso-8859-1 is not text). Any other type is offered and read under its own name; at
           most 8 items, names up to 255 bytes. clipboard_has_data needs no round trip.
         - The selection is a source tied to the connection, not to a window: destroying the window that was
           in focus when the program copied keeps the content on offer, and a program that has no window left but
           waits for events (platform_wait_events) still serves it. It goes with platform_shutdown or the end of
           the process: the protocol has nothing like a clipboard manager that could keep it, so a program that wants
           its text to outlive it must hand it to a helper (wl-copy, or a manager with wlr-data-control) itself.
         - A compositor takes a selection only for the client whose window has the keyboard focus, on the serial of a
           recent key press, button press or focus change of this program (the library quotes the last one it
           saw). Without them the request is ignored (GNOME) or the source is cancelled at once (wlroots, KDE, which
           raises EVENT_SELECTION_LOST); the call has returned true by then, for the protocol has no answer to a
           request. The program still reads its own text back, as the owner does, and other programs do not see it:
           call clipboard_set from the handling of the key or button that asked for the copy.
         - What other programs offer reaches only a program with the keyboard focus (the compositor sends it
           when the focus arrives): a program that never had the focus reads "".
         - Writing: what other programs read from us is written from the event loop into pipes that never block. A
           reader that stops reading does not hold the program up (its transfer is dropped after 10 s and 4 ms for every
           KB, the same as a read), up to 16 readers at a time, and a reader that closes its pipe raises no SIGPIPE.
         - Reading: the end of the data is the owner closing the pipe. An owner that dies in the middle leaves a
           shorter text and nothing says so (a PNG that was cut fails to decode); a read gives up on an owner
           that sends nothing for a second, or whose whole transfer takes more than 10 s and 4 ms for every KB.
         - clipboard_owns and EVENT_SELECTION_LOST: true from a set until another program takes the selection (the
           compositor cancels the source). A compositor that ignores a set silently leaves it true.
       X11: the owner is a hidden window, so the content survives the window; clipboard_owns and the event follow the
       SelectionClear another program causes. The fake backend of the tests has fake_selection_taken. Windows, Android and
       the web cannot tell that a selection was taken: no event, clipboard_owns false.

       The web: a page cannot read the clipboard at will, and the asynchronous API (navigator.clipboard) is not there on a page
       opened over plain http. clipboard_get returns what the program put there, or the text the browser handed the page in a
       paste event. Ctrl or Meta with V, C, X, and Shift+Insert, Ctrl+Insert, Shift+Delete are not swallowed by the page, so the
       browser fires its paste, copy and cut events:
         - paste (a key, or the browser's menu): the text becomes the clipboard content, and then the paste key reaches the
           program (for a paste from the menu, which has no key, a Ctrl+V, Meta+V on a Mac), so clipboard_get in the handling of
           the key returns what was pasted. A paste that holds no text (an image, files) leaves the content as it was.
         - copy and cut: the program's frame runs once, inside the browser's event, right after the key is queued (the program
           has not seen the key before this): what it sets with clipboard_set in answer goes to the browser's clipboard in that
           very event, and a program that sets nothing (nothing selected) leaves the browser's clipboard alone.
         - clipboard_set at any other time (a Copy button): navigator.clipboard when the page has it, else a hidden textarea
           and document.execCommand("copy"); a browser that refuses outside of a gesture gets the text again at the next
           mouse, touch or key event of the page.
       A field of the page itself (an <input>) keeps its own paste, copy and cut. A build with the program on a worker
       (PROXY_TO_PTHREAD) cannot run its frame inside the event: a copy or cut gets the text the program had set already, and
       otherwise the text set a frame later is written through navigator.clipboard (such a build needs a secure context, where
       it exists). */
#define CLIPBOARD_TEXT "text/plain"
#define CLIPBOARD_PNG "image/png"
#define CLIPBOARD_URIS "text/uri-list"

    typedef struct
    {
        const char *mime;
        const void *data;
        size_t size;
    } ClipboardItem;

    /* Replace the clipboard with these representations of one content. count 0
       clears it. Returns false if it could not be set (platform_get_error()). */
    PLATFORM_API bool clipboard_set_items(const ClipboardItem *items, int count);
    PLATFORM_API bool clipboard_set_data(const char *mime, const void *data, size_t size);
    PLATFORM_API bool clipboard_has_data(const char *mime);
    /* Copy of the data, or NULL if the clipboard has none of that type. Free it
       with fs_free. It is followed by a NUL byte that size does not count, so text
       can be used as a C string. */
    PLATFORM_API void *clipboard_get_data(const char *mime, size_t *out_size);

    /* An image as PNG, from and to a Framebuffer (0xAARRGGBB). clipboard_get_image
       allocates out; free it with framebuffer_free. Other image formats a paste
       source offers are not read. */
    PLATFORM_API bool clipboard_set_image(const Framebuffer *fb);
    PLATFORM_API bool clipboard_get_image(Framebuffer *out);

    /* The primary selection: the text that is selected in a program, which a click of the middle mouse button pastes into
       another one. It is a second place for text, independent of the clipboard: it changes when the user selects, not when
       they copy, and setting one does not touch the other. Only X11 and Wayland have it; on Windows, Android and the web
       there is no such thing (the middle button pastes nothing), and the fake backend of the tests has a second in-memory
       buffer.

       clipboard_has_primary_support: true when there is a primary selection to set and get: X11 always, Wayland when the
       compositor offers zwp_primary_selection_device_manager_v1 and there is a seat (GNOME, KDE and wlroots do), the fake
       backend. False before platform_init.

       clipboard_set_primary(utf8): this program offers the UTF-8 text as the primary selection (the platform keeps its
       own copy, as clipboard_set does) and becomes its owner, which makes the program that owned it before lose it. NULL or
       "" gives the selection up: ownership is released if this program has it, and a selection another program owns is
       left alone (an empty selection is not one). Returns true when the selection was taken or given up. Returns false,
       and sets no error, where there is no primary selection; false with platform_get_error() when it could not be set
       (out of memory, no ownership on X11; on Wayland the compositor accepts a selection only from the window that has
       the keyboard focus, on the strength of its last key or button press: call it while the window is focused, from the
       handling of the mouse button or key that made the selection; the same rules as for the clipboard, see above). The text
       is served while the program runs its event loop (window_begin_frame), as the clipboard is, and it is gone when the
       program ends: nothing keeps the primary selection after its owner. Text goes out under the same names as the
       clipboard's.

       clipboard_get_primary: the text of the primary selection, ours or another program's; "" when nobody owns it, it holds no
       text, a read failed, or there is none on this platform: it never returns NULL. The string belongs to the platform and
       is valid until the next clipboard_get_primary. Reading from another program blocks as clipboard_get does and has the same
       protections: one second per step on X11 and Wayland, a deadline for the whole of a transfer (INCR on X11, the pipe on Wayland), a limit on the size, an owner that
       did not answer is not asked again for a while. A click of the middle button is the moment to read it (EVENT_MOUSE_BUTTON,
       MOUSE_MIDDLE), not every frame. */
    PLATFORM_API bool clipboard_has_primary_support(void);

    /* True while this program is the owner of the selection: it set content (clipboard_set, clipboard_set_items, ...,
       clipboard_set_primary) and has not given it up, and no other program has taken the selection since. A local read, no
       round trip. The program learns of the loss in the same frame as EVENT_SELECTION_LOST, and this answers false from then on.
       See "Clipboard" for what each platform knows. */
    PLATFORM_API bool clipboard_owns(SelectionKind which);
    PLATFORM_API bool clipboard_set_primary(const char *utf8);
    PLATFORM_API const char *clipboard_get_primary(void);

    /* ========================================================================== */
    /*  Shared storage and screen                                                 */
    /* ========================================================================== */

    /* All from the thread that runs main(). For programs that work on the user's own files (a file manager, a sync tool).
       Android keeps them behind "all files access" (MANAGE_EXTERNAL_STORAGE in the manifest; READ and
       WRITE_EXTERNAL_STORAGE up to Android 10) and needs ZenActivity for it. Elsewhere there is nothing to ask:
       granted is true, the request does nothing, and there are no shared storages to list. */
#define PLATFORM_HAS_SHARED_STORAGE 1
    PLATFORM_API bool storage_all_files_granted(void);
    /* Opens the system page (or, up to Android 10, the dialog) where the user grants it; false when nothing was opened.
       Ask storage_all_files_granted() again when the window gets the focus back. */
    PLATFORM_API bool storage_all_files_request(void);
    /* The roots of the shared storages, the internal one first, then SD cards, one per line. Returns how many; out is
       always terminated, and a root that does not fit whole is left out. */
    PLATFORM_API int storage_shared_roots(char *out, size_t size);
    /* The screen does not turn off by itself while on. Android only. */
    PLATFORM_API void screen_keep_on(bool on);

    /* ========================================================================== */
    /*  Background work                                                           */
    /* ========================================================================== */

    /* From the thread that runs main(). For work that goes on while another app is in front (a file transfer): Android
       stops the loop of an app that leaves the screen, and may kill it.

       On: a foreground service of type dataSync with a notification (title and text, UTF-8, NULL is empty; a tap opens
       the app), a partial wake lock and a Wi-Fi lock. Calling it again while on changes the text. Call it while the app
       is on the screen: Android 12 and later refuse to start it from the background. The notification needs no
       permission to keep the work going; without POST_NOTIFICATIONS (Android 13) it is just not in the drawer.
       Returns whether Android accepted the start; turning it off returns true on Android. If it refuses the service
       right after that, background_work_active() turns false.

       While it is on and there is no window surface, the loop of window_begin_frame calls keeps turning, about 30 times
       a second (window_begin_frame waits; platform_wait_events returns false after 33 ms at most), and window_swap shows
       nothing. With it off, a loop with no surface sleeps until there is one again. app_run_events goes on calling its
       frame only for events, platform_wake and app_request_frame(_at).

       It also goes off by itself: the app is swiped away from the recent apps, its activity is destroyed, or Android 15
       reaches the time limit of dataSync services (6 hours in 24 in the background): ask background_work_active().
       The Wi-Fi lock keeps Wi-Fi out of power save up to Android 13; Android 14 and later honour it only while the app
       is on the screen.

       Android needs ZenActivity, ZenWorkService and in the manifest the permissions FOREGROUND_SERVICE,
       FOREGROUND_SERVICE_DATA_SYNC and WAKE_LOCK and, in <application>,
           <service android:name="zen.platform.ZenWorkService" android:exported="false"
                    android:foregroundServiceType="dataSync" />
       Without the service in the manifest, and on every other system, it does nothing and returns false. */
#define PLATFORM_HAS_BACKGROUND_WORK 1
    PLATFORM_API bool background_work(bool on, const char *title, const char *text);
    PLATFORM_API bool background_work_active(void);

#ifdef __ANDROID__
    /* ========================================================================== */
    /*  Android only                                                              */
    /* ========================================================================== */

    /* All from the thread that runs main(). */
    PLATFORM_API void android_set_keep_screen_on(bool on);
    PLATFORM_API void android_move_to_background(void); /* Activity.moveTaskToBack */
    /* Pixels at the bottom of the window under the soft keyboard; 0 while it is hidden. */
    PLATFORM_API int android_keyboard_height(void);
    /* A string extra of the intent that started the activity; false when there is none or it does not fit. */
    PLATFORM_API bool android_intent_string(const char *name, char *out, size_t size);
    PLATFORM_API const char *android_data_dir(void);     /* the app's private files */
    PLATFORM_API const char *android_external_dir(void); /* its files on shared storage, where adb can write */

#endif

    /* ========================================================================== */
    /*  OS / filesystem                                                           */
    /* ========================================================================== */

    /* Reads and writes are separate namespaces (see ARCHITECTURE section 9).
       asset_ is read-only and routed through the backend on platforms where
       shipped resources are not real files (Android = AAssetManager); file_ and
       dir_ work on real, writable paths. asset and file read results are
       heap-allocated; release them with fs_free. */

    typedef struct IoStream IoStream;

    typedef enum
    {
        IO_SEEK_SET,
        IO_SEEK_CUR,
        IO_SEEK_END
    } IoWhence;

    /* mode as fopen: "r" "w" "a", optional '+', 'b' ignored. On Android a relative
       path is tried under the internal data dir, then (read-only) in the APK assets. */
    PLATFORM_API IoStream *io_open_file(const char *path, const char *mode);
    PLATFORM_API IoStream *io_open_asset(const char *path);
    PLATFORM_API IoStream *io_open_memory(const void *mem, size_t size);
    /* As io_open_memory, but the stream owns mem: io_close hands it to release
       (fs_free when release is NULL). If the call fails, mem is still the caller's. */
    PLATFORM_API IoStream *io_open_memory_owned(void *mem, size_t size, void (*release)(void *mem));
    PLATFORM_API size_t io_read(IoStream *s, void *dst, size_t n);
    PLATFORM_API size_t io_write(IoStream *s, const void *src, size_t n);
    PLATFORM_API int64_t io_seek(IoStream *s, int64_t offset, IoWhence whence);
    PLATFORM_API int64_t io_tell(IoStream *s);
    PLATFORM_API int64_t io_size(IoStream *s);
    PLATFORM_API bool io_eof(IoStream *s);
    PLATFORM_API bool io_flush(IoStream *s);
    PLATFORM_API bool io_close(IoStream *s);
    /* Whole-stream loads are NUL-terminated (size excludes it); free with fs_free. */
    PLATFORM_API void *io_load(IoStream *s, size_t *out_size, bool close);
    PLATFORM_API void *io_load_file(const char *path, size_t *out_size);
    /* Writes a temporary file of its own beside the target, syncs it and renames it over the target, so a crash
       leaves the old file or the new one, and saves of one path from several threads or programs do not step on
       each other. An existing file keeps its permissions, and a symbolic link at path is followed: the file it
       leads to is the one replaced (POSIX; on Windows a link is replaced). */
    PLATFORM_API bool io_save_file(const char *path, const void *data, size_t size);

    /* zlib streams (RFC 1950). zlib_compress returns a heap block of *out_size bytes (free with fs_free), or NULL
       when out of memory; it uses the fixed Huffman codes only (fast, about a tenth larger than the best level).
       zlib_decompress inflates into exactly out_size bytes of out and checks the Adler-32: false when the stream is
       damaged or holds another number of bytes. */
    PLATFORM_API void *zlib_compress(const void *data, size_t size, size_t *out_size);
    PLATFORM_API bool zlib_decompress(const void *data, size_t size, void *out, size_t out_size);

    PLATFORM_API uint8_t *asset_read(const char *path, size_t *out_size);
    PLATFORM_API char *asset_read_text(const char *path); /* NUL-terminated */
    PLATFORM_API bool asset_exists(const char *path);
    /* Root that asset_* reads from until a backend routes them. Defaults to the
       application directory. */
    PLATFORM_API void asset_set_root(const char *path);

    PLATFORM_API uint8_t *file_read(const char *path, size_t *out_size);
    PLATFORM_API char *file_read_text(const char *path);
    PLATFORM_API bool file_write(const char *path, const void *data, size_t size);
    PLATFORM_API bool file_write_text(const char *path, const char *text);
    PLATFORM_API void fs_free(void *data);

    PLATFORM_API bool file_exists(const char *path);
    PLATFORM_API bool dir_exists(const char *path);
    PLATFORM_API int64_t file_size(const char *path);     /* -1 if unknown */
    PLATFORM_API int64_t file_mod_time(const char *path); /* unix seconds, -1 if unknown */

    /* Path string helpers, no I/O. Returned pointers into path are valid as long
       as path is. */
    PLATFORM_API const char *path_filename(const char *path);                  /* "a/b/c.txt" -> "c.txt" */
    PLATFORM_API const char *path_extension(const char *path);                 /* -> ".txt", "" if none */
    PLATFORM_API void path_directory(const char *path, char *out, size_t cap); /* -> "a/b" */
    PLATFORM_API bool path_has_extension(const char *path, const char *ext);   /* case-insensitive */

    PLATFORM_API bool path_is_absolute(const char *path);
    PLATFORM_API bool path_join(char *out, size_t cap, const char *a, const char *b);
    PLATFORM_API bool path_normalize(char *out, size_t cap, const char *path);
    PLATFORM_API bool path_absolute(char *out, size_t cap, const char *path);
    PLATFORM_API bool path_relative(char *out, size_t cap, const char *path, const char *base);

    typedef enum
    {
        PATH_TYPE_NONE,
        PATH_TYPE_FILE,
        PATH_TYPE_DIRECTORY,
        PATH_TYPE_OTHER
    } PathType;

    typedef struct
    {
        PathType type;
        int64_t size;
        int64_t modify_time_ns; /* unix epoch */
    } PathInfo;

    /* Return false and set platform_get_error() on failure. Symlinks are followed
       by fs_get_path_info and not by fs_remove_path. */
    PLATFORM_API bool fs_get_path_info(const char *path, PathInfo *out); /* out may be NULL */
    PLATFORM_API bool fs_create_directory(const char *path);             /* recursive, idempotent */
    PLATFORM_API bool fs_remove_path(const char *path);                  /* a file or an empty directory */
    PLATFORM_API bool fs_rename_path(const char *from, const char *to);  /* replaces an existing file */

    /* Calls cb with the full path of every entry; returning false from cb stops
       early and is not an error. Recursion does not follow symlinks. */
    typedef bool (*FsEnumCallback)(const char *path, PathType type, void *user);
    PLATFORM_API bool fs_enumerate_directory(const char *path, bool recursive, FsEnumCallback cb, void *user);

    /* Executable directory and per-user writable directory (created), both ending
       in '/'. The temp directory has no trailing '/'. */
    PLATFORM_API bool fs_get_base_path(char *out, size_t cap);
    PLATFORM_API bool fs_get_pref_path(char *out, size_t cap, const char *org, const char *app);
    PLATFORM_API bool fs_get_temp_path(char *out, size_t cap);

    /* Full path of the running executable, '/' separators. */
    PLATFORM_API bool fs_get_executable_path(char *out, size_t cap);
    /* Gives a file the execute permission where the OS has one; a no-op elsewhere. */
    PLATFORM_API bool fs_make_executable(const char *path);

    /* Directories, raylib-style cursor over the process cwd. The dir_* string
       getters return a pointer to internal storage, valid until the next call. */
    PLATFORM_API const char *dir_current(void); /* working directory */
    PLATFORM_API const char *dir_app(void);     /* the executable's directory */
    PLATFORM_API const char *dir_data(void);    /* writable per-app dir */
    PLATFORM_API bool dir_change(const char *path);
    PLATFORM_API bool dir_make(const char *path); /* recursive */

    typedef struct
    {
        char **paths;
        int count;
    } DirList;

    PLATFORM_API bool dir_list(const char *path, DirList *out);
    PLATFORM_API void dir_list_free(DirList *list);

    /* ========================================================================== */
    /*  Constants                                                                 */
    /* ========================================================================== */

    enum
    {
        KEY_NULL = 0,
        KEY_SPACE = 32,
        KEY_APOSTROPHE = 39,
        KEY_COMMA = 44,
        KEY_MINUS,
        KEY_PERIOD,
        KEY_SLASH,
        KEY_ZERO = 48,
        KEY_ONE,
        KEY_TWO,
        KEY_THREE,
        KEY_FOUR,
        KEY_FIVE,
        KEY_SIX,
        KEY_SEVEN,
        KEY_EIGHT,
        KEY_NINE,
        KEY_SEMICOLON = 59,
        KEY_EQUAL = 61,
        KEY_A = 65,
        KEY_B,
        KEY_C,
        KEY_D,
        KEY_E,
        KEY_F,
        KEY_G,
        KEY_H,
        KEY_I,
        KEY_J,
        KEY_K,
        KEY_L,
        KEY_M,
        KEY_N,
        KEY_O,
        KEY_P,
        KEY_Q,
        KEY_R,
        KEY_S,
        KEY_T,
        KEY_U,
        KEY_V,
        KEY_W,
        KEY_X,
        KEY_Y,
        KEY_Z,
        KEY_LEFT_BRACKET = 91,
        KEY_BACKSLASH,
        KEY_RIGHT_BRACKET,
        KEY_GRAVE = 96,

        KEY_ESCAPE = 256,
        KEY_ENTER,
        KEY_TAB,
        KEY_BACKSPACE,
        KEY_INSERT,
        KEY_DELETE,
        KEY_RIGHT,
        KEY_LEFT,
        KEY_DOWN,
        KEY_UP,
        KEY_PAGE_UP,
        KEY_PAGE_DOWN,
        KEY_HOME,
        KEY_END,
        KEY_CAPS_LOCK = 280,
        KEY_NUM_LOCK,
        KEY_PRINT_SCREEN,
        KEY_PAUSE,
        KEY_F1 = 290,
        KEY_F2,
        KEY_F3,
        KEY_F4,
        KEY_F5,
        KEY_F6,
        KEY_F7,
        KEY_F8,
        KEY_F9,
        KEY_F10,
        KEY_F11,
        KEY_F12,
        KEY_KP_0 = 320,
        KEY_KP_1,
        KEY_KP_2,
        KEY_KP_3,
        KEY_KP_4,
        KEY_KP_5,
        KEY_KP_6,
        KEY_KP_7,
        KEY_KP_8,
        KEY_KP_9,
        KEY_KP_DECIMAL,
        KEY_KP_DIVIDE,
        KEY_KP_MULTIPLY,
        KEY_KP_SUBTRACT,
        KEY_KP_ADD,
        KEY_KP_ENTER,
        KEY_KP_EQUAL,
        KEY_LEFT_SHIFT = 340,
        KEY_LEFT_CONTROL,
        KEY_LEFT_ALT,
        KEY_LEFT_SUPER,
        KEY_RIGHT_SHIFT,
        KEY_RIGHT_CONTROL,
        KEY_RIGHT_ALT,
        KEY_RIGHT_SUPER,
        KEY_MENU,
        KEY_SCROLL_LOCK,
        KEY_MAX
    };

    enum
    {
        KEYMOD_SHIFT = 1,
        KEYMOD_CTRL = 2,
        KEYMOD_ALT = 4,
        KEYMOD_SUPER = 8,
        KEYMOD_CAPS_LOCK = 16, /* a lock that is on, not a key held down */
        KEYMOD_NUM_LOCK = 32
    };

    enum
    {
        MOUSE_LEFT = 0,
        MOUSE_RIGHT,
        MOUSE_MIDDLE,
        MOUSE_X1,
        MOUSE_X2,
        MOUSE_BUTTON_MAX = 8
    };

    enum
    {
        CURSOR_DEFAULT = 0,
        CURSOR_ARROW,
        CURSOR_IBEAM,
        CURSOR_CROSSHAIR,
        CURSOR_HAND,
        CURSOR_RESIZE_EW,
        CURSOR_RESIZE_NS,
        CURSOR_NOT_ALLOWED,
        CURSOR_RESIZE_NWSE,
        CURSOR_RESIZE_NESW,
        CURSOR_RESIZE_ALL,
        CURSOR_COUNT
    };

    enum
    {
        MOUSE_MODE_NORMAL = 0, /* visible, free */
        MOUSE_MODE_HIDDEN,     /* hidden, free */
        MOUSE_MODE_CAPTURED    /* hidden and locked, relative motion only */
    };

#define MAX_TOUCH_POINTS 10

#ifdef __cplusplus
}
#endif

#endif /* PLATFORM_H */
