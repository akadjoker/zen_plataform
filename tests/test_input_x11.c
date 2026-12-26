#include "platform.h"

#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/XKBlib.h>
#include <X11/keysym.h>
#ifdef HAVE_XTEST
#include <X11/extensions/XTest.h>
#endif

#include <langinfo.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TITLE "test_input_x11"

static int g_pass, g_fail;
static Display *g_dpy;
static Window g_win;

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

static Window find_window(const char *title)
{
    Window root = DefaultRootWindow(g_dpy);
    Window parent;
    Window *kids = NULL;
    unsigned count = 0;
    Window found = None;
    if (!XQueryTree(g_dpy, root, &root, &parent, &kids, &count))
        return None;
    for (unsigned i = 0; i < count && found == None; i++)
    {
        char *name = NULL;
        if (XFetchName(g_dpy, kids[i], &name) && name)
        {
            if (strcmp(name, title) == 0)
                found = kids[i];
            XFree(name);
        }
    }
    if (kids)
        XFree(kids);
    return found;
}

static void send_key(KeyCode code, bool press, unsigned state)
{
    XEvent ev;
    memset(&ev, 0, sizeof ev);
    ev.xkey.type = press ? KeyPress : KeyRelease;
    ev.xkey.display = g_dpy;
    ev.xkey.window = g_win;
    ev.xkey.root = DefaultRootWindow(g_dpy);
    ev.xkey.subwindow = None;
    ev.xkey.time = CurrentTime;
    ev.xkey.same_screen = True;
    ev.xkey.keycode = code;
    ev.xkey.state = state;
    XSendEvent(g_dpy, g_win, False, press ? KeyPressMask : KeyReleaseMask, &ev);
    XSync(g_dpy, False);
}

static void send_focus(bool in)
{
    XEvent ev;
    memset(&ev, 0, sizeof ev);
    ev.xfocus.type = in ? FocusIn : FocusOut;
    ev.xfocus.display = g_dpy;
    ev.xfocus.window = g_win;
    ev.xfocus.mode = NotifyNormal;
    ev.xfocus.detail = NotifyNonlinear;
    XSendEvent(g_dpy, g_win, False, FocusChangeMask, &ev);
    XSync(g_dpy, False);
}

static bool wait_pressed(PlatformWindow *w, int key)
{
    for (int i = 0; i < 500; i++)
    {
        window_begin_frame(w);
        if (key_pressed(w, key))
            return true;
        time_sleep(2);
    }
    return false;
}

static bool wait_released(PlatformWindow *w, int key)
{
    for (int i = 0; i < 500; i++)
    {
        window_begin_frame(w);
        if (key_released(w, key))
            return true;
        time_sleep(2);
    }
    return false;
}

/* The modifier keys held, without the lock states the machine happens to be in. */
static int held_mods(PlatformWindow *w)
{
    return key_mods(w) & ~(KEYMOD_CAPS_LOCK | KEYMOD_NUM_LOCK);
}

static void test_translation(PlatformWindow *w)
{
    static const struct
    {
        KeySym sym;
        int key;
        const char *name;
    } table[] = {
        {XK_KP_0, KEY_KP_0, "KP_0"},
        {XK_KP_1, KEY_KP_1, "KP_1"},
        {XK_KP_2, KEY_KP_2, "KP_2"},
        {XK_KP_3, KEY_KP_3, "KP_3"},
        {XK_KP_4, KEY_KP_4, "KP_4"},
        {XK_KP_5, KEY_KP_5, "KP_5"},
        {XK_KP_6, KEY_KP_6, "KP_6"},
        {XK_KP_7, KEY_KP_7, "KP_7"},
        {XK_KP_8, KEY_KP_8, "KP_8"},
        {XK_KP_9, KEY_KP_9, "KP_9"},
        {XK_KP_Decimal, KEY_KP_DECIMAL, "KP_Decimal"},
        {XK_KP_Divide, KEY_KP_DIVIDE, "KP_Divide"},
        {XK_KP_Multiply, KEY_KP_MULTIPLY, "KP_Multiply"},
        {XK_KP_Subtract, KEY_KP_SUBTRACT, "KP_Subtract"},
        {XK_KP_Add, KEY_KP_ADD, "KP_Add"},
        {XK_KP_Enter, KEY_KP_ENTER, "KP_Enter"},
        {XK_KP_Equal, KEY_KP_EQUAL, "KP_Equal"},
        {XK_Menu, KEY_MENU, "Menu"},
        {XK_Scroll_Lock, KEY_SCROLL_LOCK, "Scroll_Lock"},
        {XK_a, KEY_A, "a"},
        {XK_Return, KEY_ENTER, "Return"},
        {XK_F5, KEY_F5, "F5"},
    };
    for (size_t i = 0; i < sizeof table / sizeof table[0]; i++)
    {
        KeyCode code = XKeysymToKeycode(g_dpy, table[i].sym);
        if (code == 0)
        {
            printf("FAIL no keycode for %s in this keymap\n", table[i].name);
            g_fail++;
            continue;
        }
        send_key(code, true, 0);
        bool pressed = wait_pressed(w, table[i].key);
        if (!pressed)
            printf("  %s did not arrive as key %d\n", table[i].name, table[i].key);
        CHECK(pressed);
        CHECK(key_down(w, table[i].key));
        send_key(code, false, 0);
        CHECK(wait_released(w, table[i].key));
    }
}

static void test_modifiers(PlatformWindow *w)
{
    KeyCode shift = XKeysymToKeycode(g_dpy, XK_Shift_L);
    KeyCode ctrl = XKeysymToKeycode(g_dpy, XK_Control_R);
    KeyCode a = XKeysymToKeycode(g_dpy, XK_a);

    CHECK(held_mods(w) == 0);
    send_key(shift, true, 0);
    CHECK(wait_pressed(w, KEY_LEFT_SHIFT));
    CHECK(held_mods(w) == KEYMOD_SHIFT);
    send_key(ctrl, true, ShiftMask);
    CHECK(wait_pressed(w, KEY_RIGHT_CONTROL));
    CHECK(held_mods(w) == (KEYMOD_SHIFT | KEYMOD_CTRL));

    send_key(a, true, ShiftMask | ControlMask);
    window_begin_frame(w);
    Event ev;
    int mods = -1;
    for (int i = 0; i < 500 && mods < 0; i++)
    {
        while (poll_event(w, &ev))
        {
            if (ev.type == EVENT_KEY && ev.data.key.key == KEY_A && ev.data.key.down)
                mods = ev.data.key.mods;
        }
        if (mods < 0)
        {
            time_sleep(2);
            window_begin_frame(w);
        }
    }
    CHECK(mods == (KEYMOD_SHIFT | KEYMOD_CTRL));

    send_key(a, false, ShiftMask | ControlMask);
    CHECK(wait_released(w, KEY_A));
    send_key(shift, false, ShiftMask | ControlMask);
    CHECK(wait_released(w, KEY_LEFT_SHIFT));
    CHECK(held_mods(w) == KEYMOD_CTRL);
    send_key(ctrl, false, ControlMask);
    CHECK(wait_released(w, KEY_RIGHT_CONTROL));
    CHECK(held_mods(w) == 0);
}

/* A press of a key that is already down is an auto-repeat: the key stays down, it
   is not a new press, and the event says so. */
static void test_repeat(PlatformWindow *w)
{
    KeyCode a = XKeysymToKeycode(g_dpy, XK_a);

    send_key(a, true, 0);
    CHECK(wait_pressed(w, KEY_A));
    Event ev;
    while (poll_event(w, &ev))
    {
    }

    send_key(a, true, 0);
    int repeats = 0;
    int presses = 0;
    for (int i = 0; i < 500 && repeats == 0 && presses == 0; i++)
    {
        window_begin_frame(w);
        CHECK(!key_pressed(w, KEY_A));
        while (poll_event(w, &ev))
        {
            if (ev.type != EVENT_KEY || ev.data.key.key != KEY_A || !ev.data.key.down)
                continue;
            if (ev.data.key.repeat)
                repeats++;
            else
                presses++;
        }
        if (repeats == 0 && presses == 0)
            time_sleep(2);
    }
    CHECK(repeats == 1);
    CHECK(presses == 0);
    CHECK(key_down(w, KEY_A));

    send_key(a, false, 0);
    CHECK(wait_released(w, KEY_A));
    CHECK(!key_down(w, KEY_A));
}

static void test_focus_loss(PlatformWindow *w)
{
    KeyCode alt = XKeysymToKeycode(g_dpy, XK_Alt_L);
    KeyCode a = XKeysymToKeycode(g_dpy, XK_a);

    send_key(alt, true, 0);
    CHECK(wait_pressed(w, KEY_LEFT_ALT));
    send_key(a, true, Mod1Mask);
    CHECK(wait_pressed(w, KEY_A));
    CHECK(held_mods(w) == KEYMOD_ALT);

    send_focus(false);
    CHECK(wait_released(w, KEY_LEFT_ALT));
    CHECK(!key_down(w, KEY_A));
    CHECK(!key_down(w, KEY_LEFT_ALT));
    CHECK(held_mods(w) == 0);
    CHECK(!window_is_focused(w));

    send_focus(true); /* the real focus never left */
    for (int i = 0; i < 50 && !window_is_focused(w); i++)
    {
        window_begin_frame(w);
        time_sleep(2);
    }
    CHECK(window_is_focused(w));
}

/* A key the server never held (sent with XSendEvent) looks to the sync against the
   server's keymap like a release that went missing: it must let go by itself. */
static void test_lost_release_heals(PlatformWindow *w)
{
    KeyCode z = XKeysymToKeycode(g_dpy, XK_z);
    send_key(z, true, 0);
    CHECK(wait_pressed(w, KEY_Z));
    CHECK(key_down(w, KEY_Z));
    CHECK(wait_released(w, KEY_Z)); /* no release was ever sent */
    CHECK(!key_down(w, KEY_Z));
}

static void test_late_copy(PlatformWindow *w)
{
    KeyCode q = XKeysymToKeycode(g_dpy, XK_q);
    Display *wd = window_native_handle(w, NATIVE_DISPLAY);
    window_text_input_stop(w);
    send_key(q, true, 0);
    CHECK(wait_pressed(w, KEY_Q));
    send_key(q, false, 0);
    CHECK(wait_released(w, KEY_Q));

    XEvent copy;
    memset(&copy, 0, sizeof copy);
    copy.xkey.type = KeyPress;
    copy.xkey.serial = 1;
    copy.xkey.display = wd;
    copy.xkey.window = g_win;
    copy.xkey.root = DefaultRootWindow(wd);
    copy.xkey.same_screen = True;
    copy.xkey.keycode = q;
    XPutBackEvent(wd, &copy);
    int presses = 0;
    Event ev;
    for (int i = 0; i < 10; i++)
    {
        window_begin_frame(w);
        while (poll_event(w, &ev))
            presses += ev.type == EVENT_KEY && ev.data.key.down;
        time_sleep(2);
    }
    CHECK(presses == 0);
    CHECK(!key_down(w, KEY_Q));
    window_text_input_start(w);
}

#ifdef HAVE_XTEST
static void fake_key(Display *d, KeyCode code, bool press)
{
    XTestFakeKeyEvent(d, code, press, 0);
    XSync(d, False);
}

static bool take_focus(PlatformWindow *w)
{
    for (int i = 0; i < 100; i++)
    {
        Window focus;
        int revert;
        XGetInputFocus(g_dpy, &focus, &revert);
        if (focus == g_win && window_is_focused(w))
            return true;
        if (i % 25 == 0)
        {
            XSetInputFocus(g_dpy, g_win, RevertToParent, CurrentTime);
            XSync(g_dpy, False);
        }
        window_begin_frame(w);
        time_sleep(5);
    }
    return false;
}

static void drain(PlatformWindow *w)
{
    Event ev;
    for (int i = 0; i < 10; i++)
    {
        window_begin_frame(w);
        while (poll_event(w, &ev))
        {
        }
        time_sleep(5);
    }
}

/* What a frame costs the server. An idle frame sends no request at all. A key held down is the case that used to cost
   two round trips (XQueryKeymap and XkbGetState, to find a release that was lost) every frame, and the program waited
   for the server's answer to both each time; the check for a lost release now runs a few times a second, which is as
   quick as it ever found one (it waits 0.3 s before it believes the server). The number of requests the window's own
   connection sent is the count: XNextRequest. */
static void test_requests_per_frame(PlatformWindow *w)
{
    Display *wd = window_native_handle(w, NATIVE_DISPLAY);
    KeyCode a = XKeysymToKeycode(g_dpy, XK_a);
    XAutoRepeatOff(g_dpy); /* a repeat is an event, and a frame with an event waiting does not ask the server anything */
    XSync(g_dpy, False);
    drain(w);

    unsigned long before = XNextRequest(wd);
    for (int i = 0; i < 20; i++)
    {
        window_begin_frame(w);
        time_sleep(4);
    }
    CHECK(XNextRequest(wd) == before); /* an idle frame sends nothing */

    fake_key(g_dpy, a, true);
    CHECK(wait_pressed(w, KEY_A));
    drain(w);
    double t0 = time_seconds();
    before = XNextRequest(wd);
    for (int i = 0; i < 40; i++)
    {
        window_begin_frame(w);
        time_sleep(12);
    }
    double elapsed = time_seconds() - t0;
    unsigned long used = XNextRequest(wd) - before;
    /* two requests each time the check runs, which is once in 0.1 s at most (and once in a frame at most) */
    double allowed = 2.0 * (elapsed / 0.1 + 2.0);
    printf("  a key held for %.2f s, 40 frames: %lu requests (at most %.0f)\n", elapsed, used, allowed);
    CHECK((double)used <= allowed);
    CHECK(key_down(w, KEY_A));
    fake_key(g_dpy, a, false);
    CHECK(wait_released(w, KEY_A));
    XAutoRepeatOn(g_dpy);
    XSync(g_dpy, False);
}

static void test_same_frame(PlatformWindow *w)
{
    static const KeySym keys[] = {XK_a, XK_s, XK_d, XK_Up, XK_Left, XK_space, XK_Shift_L, XK_Return};
    const int n = (int)(sizeof keys / sizeof keys[0]);
    const int map[] = {KEY_A, KEY_S, KEY_D, KEY_UP, KEY_LEFT, KEY_SPACE, KEY_LEFT_SHIFT, KEY_ENTER};
    drain(w);
    int late = 0;
    for (int i = 0; i < n; i++)
    {
        KeyCode code = XKeysymToKeycode(g_dpy, keys[i]);
        fake_key(g_dpy, code, true);
        window_begin_frame(w);
        late += !key_pressed(w, map[i]);
        fake_key(g_dpy, code, false);
        window_begin_frame(w);
        late += !key_released(w, map[i]);
    }
    if (late)
        printf("  %d of %d key events came a frame late\n", late, 2 * n);
    CHECK(late == 0);

    int extra = 0;
    Event ev;
    for (int i = 0; i < 20; i++)
    {
        time_sleep(5);
        window_begin_frame(w);
        while (poll_event(w, &ev))
            extra += ev.type == EVENT_KEY;
    }
    CHECK(extra == 0);
}

static void test_text_once(PlatformWindow *w)
{
    static const KeySym word[] = {XK_h, XK_i, XK_space, XK_o, XK_o};
    if (!XSupportsLocale())
    {
        printf("SKIP text: Xlib does not support the locale\n");
        return;
    }
    drain(w);
    for (size_t i = 0; i < sizeof word / sizeof word[0]; i++)
    {
        KeyCode code = XKeysymToKeycode(g_dpy, word[i]);
        XTestFakeKeyEvent(g_dpy, code, True, 0);
        XTestFakeKeyEvent(g_dpy, code, False, 0);
    }
    XSync(g_dpy, False);
    char text[32] = "";
    int len = 0, presses = 0, releases = 0;
    Event ev;
    for (int i = 0; i < 40; i++)
    {
        window_begin_frame(w);
        while (poll_event(w, &ev))
        {
            if (ev.type == EVENT_CHAR && len < 31)
                text[len++] = (char)ev.data.codepoint;
            if (ev.type == EVENT_KEY && ev.data.key.down)
                presses++;
            else if (ev.type == EVENT_KEY)
                releases++;
        }
        time_sleep(5);
    }
    if (strcmp(text, "hi oo") != 0)
        printf("  typed \"hi oo\", got \"%s\"\n", text);
    CHECK(strcmp(text, "hi oo") == 0);
    CHECK(presses == 5);
    CHECK(releases == 5);
}

/* Typing into a program that sleeps in platform_wait_events between frames (an editor that draws only when something
   changed). The input method answers a key with a message that comes while the program sleeps; the wait hands that
   message to the method and the key it puts back must stay in the queue for the pump. J15: the wait took the key off the
   queue in the message's place, so under ibus half the keys typed nothing and messages were handled twice. */
static void test_text_while_waiting(PlatformWindow *w)
{
    static const KeySym word[] = {XK_d, XK_f, XK_g, XK_h, XK_j, XK_k, XK_a, XK_s, XK_d, XK_f,
                                  XK_q, XK_w, XK_e, XK_r, XK_t, XK_y, XK_u, XK_i, XK_o, XK_p};
    static const char want[] = "dfghjkasdfqwertyuiop";
    if (!XSupportsLocale())
    {
        printf("SKIP text while waiting: Xlib does not support the locale\n");
        return;
    }
    window_text_input_start(w);
    drain(w);
    char text[64] = "";
    int len = 0, presses = 0, releases = 0;
    Event ev;
    for (size_t k = 0; k < sizeof word / sizeof word[0]; k++)
    {
        KeyCode code = XKeysymToKeycode(g_dpy, word[k]);
        XTestFakeKeyEvent(g_dpy, code, True, 0);
        XSync(g_dpy, False);
        for (int i = 0; i < 2; i++)
        {
            double t0 = time_seconds();
            while (time_seconds() - t0 < 0.06)
            {
                platform_wait_events(0.06);
                window_begin_frame(w);
                while (poll_event(w, &ev))
                {
                    if (ev.type == EVENT_CHAR && len < 63)
                        text[len++] = (char)ev.data.codepoint;
                    if (ev.type == EVENT_KEY && ev.data.key.down && !ev.data.key.repeat)
                        presses++;
                    else if (ev.type == EVENT_KEY && !ev.data.key.down)
                        releases++;
                }
            }
            if (i == 0)
            {
                XTestFakeKeyEvent(g_dpy, code, False, 0);
                XSync(g_dpy, False);
            }
        }
    }
    text[len] = '\0';
    if (strcmp(text, want) != 0)
        printf("  typed \"%s\" one key at a time, sleeping in platform_wait_events, got \"%s\"\n", want, text);
    CHECK(strcmp(text, want) == 0);
    CHECK(presses == (int)(sizeof word / sizeof word[0]));
    CHECK(releases == (int)(sizeof word / sizeof word[0]));
}

static void test_grab_keeps_keys(PlatformWindow *w)
{
    KeyCode up = XKeysymToKeycode(g_dpy, XK_Up);
    Window root = DefaultRootWindow(g_dpy);
    drain(w);
    fake_key(g_dpy, up, true);
    CHECK(wait_pressed(w, KEY_UP));
    int dropped = 0, focus_events = 0;
    Event ev;
    for (int round = 0; round < 3; round++)
    {
        XGrabKeyboard(g_dpy, root, False, GrabModeAsync, GrabModeAsync, CurrentTime);
        XSync(g_dpy, False);
        for (int i = 0; i < 5; i++)
        {
            time_sleep(5);
            window_begin_frame(w);
            dropped += !key_down(w, KEY_UP);
            while (poll_event(w, &ev))
                focus_events += ev.type == EVENT_WINDOW_FOCUS;
        }
        XUngrabKeyboard(g_dpy, CurrentTime);
        XSync(g_dpy, False);
        for (int i = 0; i < 5; i++)
        {
            time_sleep(5);
            window_begin_frame(w);
            dropped += !key_down(w, KEY_UP);
            while (poll_event(w, &ev))
                focus_events += ev.type == EVENT_WINDOW_FOCUS;
        }
    }
    CHECK(dropped == 0);
    CHECK(focus_events == 0);
    CHECK(window_is_focused(w));

    XGrabKeyboard(g_dpy, root, False, GrabModeAsync, GrabModeAsync, CurrentTime);
    fake_key(g_dpy, up, false);
    XUngrabKeyboard(g_dpy, CurrentTime);
    XSync(g_dpy, False);
    CHECK(wait_released(w, KEY_UP));
    CHECK(!key_down(w, KEY_UP));
}

static void test_dead_key(PlatformWindow *w)
{
    const char *codeset = nl_langinfo(CODESET);
    if (!XSupportsLocale() || strcmp(codeset, "UTF-8") != 0)
    {
        printf("SKIP dead key: the locale is not UTF-8 (%s)\n", codeset);
        return;
    }
    int min, max;
    XDisplayKeycodes(g_dpy, &min, &max);
    KeyCode spare = 0;
    for (int kc = max; kc >= min && !spare; kc--)
    {
        if (XkbKeycodeToKeysym(g_dpy, (KeyCode)kc, 0, 0) == NoSymbol)
            spare = (KeyCode)kc;
    }
    if (!spare)
    {
        printf("SKIP dead key: no spare keycode\n");
        return;
    }
    KeySym sym = XK_dead_acute;
    XChangeKeyboardMapping(g_dpy, spare, 1, &sym, 1);
    XSync(g_dpy, False);
    drain(w);

    KeyCode e = XKeysymToKeycode(g_dpy, XK_e);
    fake_key(g_dpy, spare, true);
    fake_key(g_dpy, spare, false);
    fake_key(g_dpy, e, true);
    fake_key(g_dpy, e, false);
    uint32_t text[8];
    int len = 0, commits = 0;
    Event ev;
    for (int i = 0; i < 40; i++)
    {
        window_begin_frame(w);
        while (poll_event(w, &ev))
        {
            if (ev.type == EVENT_CHAR && len < 8)
                text[len++] = ev.data.codepoint;
            if (ev.type == EVENT_KEY && ev.data.key.scancode == 0)
                commits++;
        }
        time_sleep(5);
    }
    if (len != 1 || text[0] != 0xE9)
        printf("  dead acute + e gave %d characters, the first U+%04X\n", len, len ? (unsigned)text[0] : 0u);
    CHECK(len == 1 && text[0] == 0xE9);
    CHECK(commits == 0);
    CHECK(!key_down(w, KEY_E));

    sym = NoSymbol;
    XChangeKeyboardMapping(g_dpy, spare, 1, &sym, 1);
    XSync(g_dpy, False);
    drain(w);
}

/* The keys that make `ks` on the keyboard now loaded: the keycode, and the modifiers (Shift, AltGr) that bring the level
   it sits on. Returns false when no key makes it. */
static bool keys_for(KeySym ks, KeyCode *code, KeyCode mods[2], int *nmods)
{
    int min, max;
    XDisplayKeycodes(g_dpy, &min, &max);
    for (int kc = min; kc <= max; kc++)
        for (int level = 0; level < 4; level++)
            if (XkbKeycodeToKeysym(g_dpy, (KeyCode)kc, 0, level) == ks)
            {
                *code = (KeyCode)kc;
                *nmods = 0;
                if (level & 1)
                    mods[(*nmods)++] = XKeysymToKeycode(g_dpy, XK_Shift_L);
                if (level & 2)
                    mods[(*nmods)++] = XKeysymToKeycode(g_dpy, XK_ISO_Level3_Shift);
                return true;
            }
    return false;
}

static bool type_keysym(KeySym ks)
{
    KeyCode code, mods[2];
    int n;
    if (!keys_for(ks, &code, mods, &n))
        return false;
    for (int i = 0; i < n; i++)
        XTestFakeKeyEvent(g_dpy, mods[i], True, 0);
    XTestFakeKeyEvent(g_dpy, code, True, 0);
    XTestFakeKeyEvent(g_dpy, code, False, 0);
    for (int i = n - 1; i >= 0; i--)
        XTestFakeKeyEvent(g_dpy, mods[i], False, 0);
    return true;
}

/* The owner types Portuguese: the accents of the Portuguese keyboard (dead tilde, acute, grave and circumflex followed by
   a letter, and the cedilla key) come out as one character each, once, in the order they were typed, and no key event
   is made for the character they compose. */
static void test_portuguese_text(PlatformWindow *w)
{
    const char *codeset = nl_langinfo(CODESET);
    if (!XSupportsLocale() || strcmp(codeset, "UTF-8") != 0)
    {
        printf("SKIP portuguese: the locale is not UTF-8 (%s)\n", codeset);
        return;
    }
    if (!getenv("ZP_PRIVATE_X")) /* set by tools/xvfb_run.sh: setxkbmap changes the layout of the whole server */
    {
        printf("SKIP portuguese: not on a private X server (run through tools/xvfb_run.sh)\n");
        return;
    }
    if (system("setxkbmap pt 2> /dev/null") != 0)
    {
        printf("SKIP portuguese: setxkbmap pt did not work\n");
        return;
    }
    XSync(g_dpy, False);
    drain(w);
    static const struct
    {
        KeySym keys[2];
        uint32_t result;
    } typed[] = {
        {{XK_a, 0}, 'a'},
        {{XK_dead_tilde, XK_a}, 0xE3},      /* ã */
        {{XK_dead_acute, XK_e}, 0xE9},      /* é */
        {{XK_dead_grave, XK_a}, 0xE0},      /* à */
        {{XK_dead_circumflex, XK_e}, 0xEA}, /* ê */
        {{XK_ccedilla, 0}, 0xE7},           /* ç */
        {{XK_dead_tilde, XK_o}, 0xF5},      /* õ */
        {{XK_dead_diaeresis, XK_u}, 0xFC},  /* ü */
        {{XK_dead_acute, XK_A}, 0xC1},      /* Á */
        {{XK_o, 0}, 'o'},
    };
    uint32_t want[16];
    int nwant = 0;
    bool all_keys = true;
    for (size_t i = 0; i < sizeof typed / sizeof typed[0]; i++)
    {
        for (int k = 0; k < 2 && typed[i].keys[k]; k++)
            all_keys &= type_keysym(typed[i].keys[k]);
        want[nwant++] = typed[i].result;
    }
    XSync(g_dpy, False);
    CHECK(all_keys);
    uint32_t got[32];
    int ngot = 0;
    Event ev;
    for (int i = 0; i < 60; i++)
    {
        window_begin_frame(w);
        while (poll_event(w, &ev))
            if (ev.type == EVENT_CHAR && ngot < 32)
                got[ngot++] = ev.data.codepoint;
        time_sleep(4);
    }
    bool same = ngot == nwant;
    for (int i = 0; same && i < nwant; i++)
        same = got[i] == want[i];
    if (!same)
    {
        printf("  typed %d Portuguese characters, got %d:", nwant, ngot);
        for (int i = 0; i < ngot; i++)
            printf(" U+%04X", (unsigned)got[i]);
        printf("\n  expected:");
        for (int i = 0; i < nwant; i++)
            printf(" U+%04X", (unsigned)want[i]);
        printf("\n");
    }
    CHECK(same);
    CHECK(system("setxkbmap us 2> /dev/null") == 0);
    XSync(g_dpy, False);
    drain(w);
}

/* ---- text and shortcuts ---- */

typedef struct
{
    uint32_t chars[16];
    int nchars;
    int keys[16];
    int mods[16];
    bool down[16];
    int nkeys;
} Got;

static void gather(PlatformWindow *w, Got *g)
{
    Event ev;
    memset(g, 0, sizeof *g);
    for (int i = 0; i < 25; i++)
    {
        window_begin_frame(w);
        while (poll_event(w, &ev))
        {
            if (ev.type == EVENT_CHAR && g->nchars < 16)
                g->chars[g->nchars++] = ev.data.codepoint;
            else if (ev.type == EVENT_KEY && g->nkeys < 16)
            {
                g->keys[g->nkeys] = ev.data.key.key;
                g->mods[g->nkeys] = ev.data.key.mods;
                g->down[g->nkeys] = ev.data.key.down;
                g->nkeys++;
            }
        }
        time_sleep(3);
    }
}

/* the press of `key` with the keys of `held` down before it, in order; released after, in the opposite order */
static void chord(KeySym key, const KeySym *held, int nheld)
{
    for (int i = 0; i < nheld; i++)
        XTestFakeKeyEvent(g_dpy, XKeysymToKeycode(g_dpy, held[i]), True, 0);
    XTestFakeKeyEvent(g_dpy, XKeysymToKeycode(g_dpy, key), True, 0);
    XTestFakeKeyEvent(g_dpy, XKeysymToKeycode(g_dpy, key), False, 0);
    for (int i = nheld - 1; i >= 0; i--)
        XTestFakeKeyEvent(g_dpy, XKeysymToKeycode(g_dpy, held[i]), False, 0);
    XSync(g_dpy, False);
}

/* The rule (platform.h): a key pressed while Ctrl or Super is held is a shortcut and types nothing. Xlib answers Ctrl+1,
   Ctrl+minus, Ctrl+comma with the plain character and Ctrl+space with a space, so those used to be typed. */
static void test_chord_text(PlatformWindow *w)
{
    if (!XSupportsLocale())
    {
        printf("SKIP chord text: Xlib does not support the locale\n");
        return;
    }
    drain(w);
    static const KeySym ctrl[] = {XK_Control_L}, ctrl_shift[] = {XK_Control_L, XK_Shift_L}, super_[] = {XK_Super_L},
                        ctrl_alt[] = {XK_Control_L, XK_Alt_L}, shift[] = {XK_Shift_L};
    static const struct
    {
        const char *name;
        KeySym key;
        const KeySym *held;
        int nheld;
        int key_mods;
    } chords[] = {
        {"Ctrl+a", XK_a, ctrl, 1, KEYMOD_CTRL},
        {"Ctrl+Shift+a", XK_a, ctrl_shift, 2, KEYMOD_CTRL | KEYMOD_SHIFT},
        {"Ctrl+1", XK_1, ctrl, 1, KEYMOD_CTRL},
        {"Ctrl+minus", XK_minus, ctrl, 1, KEYMOD_CTRL},
        {"Ctrl+comma", XK_comma, ctrl, 1, KEYMOD_CTRL},
        {"Ctrl+space", XK_space, ctrl, 1, KEYMOD_CTRL},
        {"Ctrl+Alt+e", XK_e, ctrl_alt, 2, KEYMOD_CTRL | KEYMOD_ALT},
        {"Super+a", XK_a, super_, 1, KEYMOD_SUPER},
        {"Super+1", XK_1, super_, 1, KEYMOD_SUPER},
    };
    for (size_t i = 0; i < sizeof chords / sizeof chords[0]; i++)
    {
        chord(chords[i].key, chords[i].held, chords[i].nheld);
        Got g;
        gather(w, &g);
        int pressed_mods = -1;
        for (int k = 0; k < g.nkeys; k++)
            if (g.down[k] && g.keys[k] != KEY_LEFT_CONTROL && g.keys[k] != KEY_LEFT_SHIFT && g.keys[k] != KEY_LEFT_SUPER &&
                g.keys[k] != KEY_LEFT_ALT)
                pressed_mods = g.mods[k];
        if (g.nchars)
            printf("  %s typed %d characters, the first U+%04X\n", chords[i].name, g.nchars, (unsigned)g.chars[0]);
        CHECK(g.nchars == 0);
        CHECK(pressed_mods == chords[i].key_mods);
    }
    /* the same keys without the modifier type */
    static const struct
    {
        KeySym key;
        const KeySym *held;
        int nheld;
        uint32_t text;
    } plain[] = {{XK_a, NULL, 0, 'a'}, {XK_1, NULL, 0, '1'}, {XK_a, shift, 1, 'A'}, {XK_space, NULL, 0, ' '}};
    for (size_t i = 0; i < sizeof plain / sizeof plain[0]; i++)
    {
        chord(plain[i].key, plain[i].held, plain[i].nheld);
        Got g;
        gather(w, &g);
        CHECK(g.nchars == 1 && g.chars[0] == plain[i].text);
    }
}

/* AltGr is a level of the key, not Ctrl: what the layout puts there is text, and the event says no Ctrl. The Portuguese
   layout has '@' on AltGr+2. */
static void test_altgr_text(PlatformWindow *w)
{
    if (!XSupportsLocale() || strcmp(nl_langinfo(CODESET), "UTF-8") != 0 || !getenv("ZP_PRIVATE_X") ||
        system("setxkbmap pt 2> /dev/null") != 0)
    {
        printf("SKIP altgr: needs a UTF-8 locale, a private X server and setxkbmap\n");
        return;
    }
    XSync(g_dpy, False);
    drain(w);
    CHECK(type_keysym(XK_at));
    CHECK(type_keysym(XK_EuroSign));
    XSync(g_dpy, False);
    Got g;
    gather(w, &g);
    CHECK(g.nchars == 2 && g.chars[0] == '@' && g.chars[1] == 0x20AC);
    for (int k = 0; k < g.nkeys; k++)
        CHECK(!(g.mods[k] & KEYMOD_CTRL));
    CHECK(system("setxkbmap us 2> /dev/null") == 0);
    XSync(g_dpy, False);
    drain(w);
}

/* The clipboard shortcuts of the old desktops arrive as the key with its modifier: a GUI binds them to paste, copy and
   cut next to Ctrl+V, Ctrl+C and Ctrl+X. None of them types anything. */
static void test_clipboard_shortcuts(PlatformWindow *w)
{
    drain(w);
    static const KeySym shift[] = {XK_Shift_L}, ctrl[] = {XK_Control_L};
    static const struct
    {
        const char *name;
        KeySym key;
        const KeySym *held;
        int want_key, want_mods;
    } k[] = {
        {"Shift+Insert", XK_Insert, shift, KEY_INSERT, KEYMOD_SHIFT},
        {"Ctrl+Insert", XK_Insert, ctrl, KEY_INSERT, KEYMOD_CTRL},
        {"Shift+Delete", XK_Delete, shift, KEY_DELETE, KEYMOD_SHIFT},
    };
    for (size_t i = 0; i < 3; i++)
    {
        chord(k[i].key, k[i].held, 1);
        Got g;
        gather(w, &g);
        int found = -1;
        for (int j = 0; j < g.nkeys; j++)
            if (g.down[j] && g.keys[j] == k[i].want_key)
                found = g.mods[j];
        if (found != k[i].want_mods)
            printf("  %s arrived with modifiers %d, wanted %d\n", k[i].name, found, k[i].want_mods);
        CHECK(found == k[i].want_mods);
        CHECK(g.nchars == 0);
    }
}


static void test_key_sweep(PlatformWindow *w)
{
    static const struct
    {
        KeySym sym;
        int key;
    } keys[] = {
        {XK_space, KEY_SPACE},
        {XK_apostrophe, KEY_APOSTROPHE},
        {XK_comma, KEY_COMMA},
        {XK_minus, KEY_MINUS},
        {XK_period, KEY_PERIOD},
        {XK_slash, KEY_SLASH},
        {XK_semicolon, KEY_SEMICOLON},
        {XK_equal, KEY_EQUAL},
        {XK_bracketleft, KEY_LEFT_BRACKET},
        {XK_backslash, KEY_BACKSLASH},
        {XK_bracketright, KEY_RIGHT_BRACKET},
        {XK_grave, KEY_GRAVE},
        {XK_Escape, KEY_ESCAPE},
        {XK_Return, KEY_ENTER},
        {XK_Tab, KEY_TAB},
        {XK_BackSpace, KEY_BACKSPACE},
        {XK_Insert, KEY_INSERT},
        {XK_Delete, KEY_DELETE},
        {XK_Right, KEY_RIGHT},
        {XK_Left, KEY_LEFT},
        {XK_Down, KEY_DOWN},
        {XK_Up, KEY_UP},
        {XK_Prior, KEY_PAGE_UP},
        {XK_Next, KEY_PAGE_DOWN},
        {XK_Home, KEY_HOME},
        {XK_End, KEY_END},
        {XK_Print, KEY_PRINT_SCREEN},
        {XK_Pause, KEY_PAUSE},
        {XK_KP_Decimal, KEY_KP_DECIMAL},
        {XK_KP_Divide, KEY_KP_DIVIDE},
        {XK_KP_Multiply, KEY_KP_MULTIPLY},
        {XK_KP_Subtract, KEY_KP_SUBTRACT},
        {XK_KP_Add, KEY_KP_ADD},
        {XK_KP_Enter, KEY_KP_ENTER},
        {XK_Shift_L, KEY_LEFT_SHIFT},
        {XK_Control_L, KEY_LEFT_CONTROL},
        {XK_Alt_L, KEY_LEFT_ALT},
        {XK_Super_L, KEY_LEFT_SUPER},
        {XK_Shift_R, KEY_RIGHT_SHIFT},
        {XK_Control_R, KEY_RIGHT_CONTROL},
        {XK_Super_R, KEY_RIGHT_SUPER},
        {XK_Menu, KEY_MENU},
    };
    KeySym all[128];
    int want[128];
    int n = 0;
    for (size_t i = 0; i < sizeof keys / sizeof keys[0]; i++, n++)
    {
        all[n] = keys[i].sym;
        want[n] = keys[i].key;
    }
    for (int i = 0; i < 26; i++, n++)
    {
        all[n] = XK_a + i;
        want[n] = KEY_A + i;
    }
    for (int i = 0; i < 10; i++, n++)
    {
        all[n] = XK_0 + i;
        want[n] = KEY_ZERO + i;
        all[++n] = XK_KP_0 + i;
        want[n] = KEY_KP_0 + i;
    }
    for (int i = 0; i < 12; i++, n++)
    {
        all[n] = XK_F1 + i;
        want[n] = KEY_F1 + i;
    }
    drain(w);
    int wrong = 0;
    for (int i = 0; i < n; i++)
    {
        KeyCode code = XKeysymToKeycode(g_dpy, all[i]);
        if (!code)
            continue;
        fake_key(g_dpy, code, true);
        window_begin_frame(w);
        int others = 0;
        for (int k = 0; k < KEY_MAX; k++)
            others += k != want[i] && key_down(w, k);
        bool ok = key_pressed(w, want[i]) && others == 0;
        fake_key(g_dpy, code, false);
        window_begin_frame(w);
        ok = ok && key_released(w, want[i]);
        if (!ok)
        {
            printf("  %s (keycode %d) is not key %d alone in its frame:", XKeysymToString(all[i]), code, want[i]);
            for (int k = 0; k < KEY_MAX; k++)
                if (key_down(w, k))
                    printf(" %d down", k);
            printf("\n");
            wrong++;
        }
    }
    CHECK(wrong == 0);
}

static void test_keys_together(PlatformWindow *w)
{
    static const KeySym held[] = {XK_w, XK_a, XK_space, XK_Shift_L, XK_Up};
    static const int key[] = {KEY_W, KEY_A, KEY_SPACE, KEY_LEFT_SHIFT, KEY_UP};
    const int n = 5;
    drain(w);
    for (int i = 0; i < n; i++)
        fake_key(g_dpy, XKeysymToKeycode(g_dpy, held[i]), true);
    window_begin_frame(w);
    int down = 0;
    for (int i = 0; i < n; i++)
        down += key_down(w, key[i]);
    CHECK(down == n);
    for (int f = 0; f < 10; f++)
    {
        time_sleep(10);
        window_begin_frame(w);
        for (int i = 0; i < n; i++)
            CHECK(key_down(w, key[i]));
    }
    static const int order[] = {2, 0, 4, 1, 3};
    for (int i = 0; i < n; i++)
    {
        fake_key(g_dpy, XKeysymToKeycode(g_dpy, held[order[i]]), false);
        window_begin_frame(w);
        CHECK(key_released(w, key[order[i]]));
        for (int j = i + 1; j < n; j++)
            CHECK(key_down(w, key[order[j]]));
    }
}

static Window g_other;

static void focus_to(PlatformWindow *w, Window to)
{
    XSetInputFocus(g_dpy, to, RevertToParent, CurrentTime);
    XSync(g_dpy, False);
    for (int i = 0; i < 20; i++)
    {
        window_begin_frame(w);
        if (window_is_focused(w) == (to == g_win))
            break;
        time_sleep(5);
    }
}

static int down_frames(PlatformWindow *w, int key, int frames)
{
    int n = 0;
    for (int i = 0; i < frames; i++)
    {
        time_sleep(5);
        window_begin_frame(w);
        n += key_down(w, key);
    }
    return n;
}

static void test_focus_away_held(PlatformWindow *w)
{
    KeyCode kw = XKeysymToKeycode(g_dpy, XK_w), ks = XKeysymToKeycode(g_dpy, XK_s);
    drain(w);
    fake_key(g_dpy, kw, true);
    window_begin_frame(w);
    CHECK(key_down(w, KEY_W));
    focus_to(w, g_other);
    CHECK(!window_is_focused(w));
    CHECK(!key_down(w, KEY_W));
    focus_to(w, g_win);
    CHECK(window_is_focused(w));
    CHECK(key_down(w, KEY_W));
    CHECK(down_frames(w, KEY_W, 10) == 10);

    focus_to(w, g_other);
    fake_key(g_dpy, kw, false);
    fake_key(g_dpy, ks, true);
    focus_to(w, g_win);
    CHECK(down_frames(w, KEY_W, 30) == 0);
    CHECK(down_frames(w, KEY_S, 10) == 10);
    fake_key(g_dpy, ks, false);
    window_begin_frame(w);
    CHECK(key_released(w, KEY_S));
    CHECK(down_frames(w, KEY_S, 30) == 0);
}

/* A press that reaches the pump after the window lost the focus (the input method handing a key back late, one it was
   not recognised as a copy of) must not put the key down: nothing would ever release it. */
static void test_late_press_unfocused(PlatformWindow *w)
{
    KeyCode kw = XKeysymToKeycode(g_dpy, XK_w);
    Display *wd = window_native_handle(w, NATIVE_DISPLAY);
    window_text_input_stop(w);
    drain(w);
    fake_key(g_dpy, kw, true);
    window_begin_frame(w);
    CHECK(key_down(w, KEY_W));
    focus_to(w, g_other);
    drain(w);
    CHECK(!key_down(w, KEY_W));

    XEvent late;
    memset(&late, 0, sizeof late);
    late.xkey.type = KeyPress;
    late.xkey.serial = LastKnownRequestProcessed(wd);
    late.xkey.display = wd;
    late.xkey.window = g_win;
    late.xkey.root = DefaultRootWindow(wd);
    late.xkey.same_screen = True;
    late.xkey.keycode = kw;
    XPutBackEvent(wd, &late);
    CHECK(down_frames(w, KEY_W, 30) == 0);
    CHECK(!window_is_focused(w));

    focus_to(w, g_win);
    CHECK(down_frames(w, KEY_W, 10) == 10); /* still held: the server's keymap says so */
    fake_key(g_dpy, kw, false);
    window_begin_frame(w);
    CHECK(key_released(w, KEY_W));
    focus_to(w, g_other);
    drain(w);
    CHECK(!key_down(w, KEY_W));
    focus_to(w, g_win);
    window_text_input_start(w);
}

/* A long frame with a lot of typing in it and the focus gone at its end: the input method sends all those keys back
   after the loss. Each one is reported once, and none of them stays down. */
static void test_long_frame_then_focus_away(PlatformWindow *w)
{
    enum
    {
        TAPS = 70
    };
    KeyCode kw = XKeysymToKeycode(g_dpy, XK_w), ks = XKeysymToKeycode(g_dpy, XK_s);
    window_text_input_start(w);
    drain(w);
    fake_key(g_dpy, ks, true); /* held, and pressed before every other key of the frame */
    for (int i = 0; i < TAPS; i++)
    {
        XTestFakeKeyEvent(g_dpy, kw, True, 0);
        XTestFakeKeyEvent(g_dpy, kw, False, 0);
    }
    XSync(g_dpy, False);
    time_sleep(200);
    XSetInputFocus(g_dpy, g_other, RevertToParent, CurrentTime);
    XSync(g_dpy, False);
    int presses = 0, chars = 0, stuck = 0;
    Event ev;
    for (int quiet = 0; quiet < 60; quiet++) /* until the input method has nothing more to send back */
    {
        window_begin_frame(w);
        while (poll_event(w, &ev))
        {
            quiet = 0;
            presses += ev.type == EVENT_KEY && ev.data.key.down && ev.data.key.key == KEY_W;
            chars += ev.type == EVENT_CHAR && ev.data.codepoint == 'w';
        }
        if (!window_is_focused(w))
            stuck += key_down(w, KEY_W) || key_down(w, KEY_S);
        time_sleep(5);
    }
    if (presses != TAPS || chars != TAPS || stuck)
        printf("  %d taps in one frame: %d presses, %d characters, a key down in %d unfocused frames\n", TAPS, presses,
               chars, stuck);
    CHECK(!window_is_focused(w));
    CHECK(presses == TAPS);
    CHECK(chars == TAPS);
    CHECK(stuck == 0);
    fake_key(g_dpy, ks, false);
    focus_to(w, g_win);
    CHECK(down_frames(w, KEY_S, 10) == 0);
}

static void test_held_through_changes(PlatformWindow *w)
{
    KeyCode up = XKeysymToKeycode(g_dpy, XK_Up);
    drain(w);
    fake_key(g_dpy, up, true);
    window_begin_frame(w);
    CHECK(key_down(w, KEY_UP));
    int lost = 0;
    for (int step = 0; step < 9; step++)
    {
        switch (step)
        {
        case 0:
            window_set_title(w, "held");
            break;
        case 1:
            window_set_size(w, 96, 80);
            break;
        case 2:
            window_set_size(w, 64, 64);
            break;
        case 3:
            mouse_set_mode(w, MOUSE_MODE_CAPTURED);
            break;
        case 4:
            mouse_set_mode(w, MOUSE_MODE_NORMAL);
            break;
        case 5:
            window_text_input_stop(w);
            break;
        case 6:
            window_text_input_start(w);
            break;
        case 7:
            mouse_set_mode(w, MOUSE_MODE_HIDDEN);
            break;
        case 8:
            mouse_set_mode(w, MOUSE_MODE_NORMAL);
            break;
        }
        lost += 5 - down_frames(w, KEY_UP, 5);
    }
    if (lost)
        printf("  a held key was up in %d frames while the window changed\n", lost);
    CHECK(lost == 0);
    fake_key(g_dpy, up, false);
    window_begin_frame(w);
    CHECK(key_released(w, KEY_UP));
}

static void test_many_and_long(PlatformWindow *w)
{
    static const KeySym syms[] = {XK_q, XK_w, XK_e, XK_r, XK_t, XK_a, XK_s, XK_d, XK_f, XK_g};
    static const int keys[] = {KEY_Q, KEY_W, KEY_E, KEY_R, KEY_T, KEY_A, KEY_S, KEY_D, KEY_F, KEY_G};
    drain(w);
    while (key_get_pressed(w))
    {
    }
    for (int i = 0; i < 10; i++)
        fake_key(g_dpy, XKeysymToKeycode(g_dpy, syms[i]), true);
    window_begin_frame(w);
    int down = 0;
    for (int i = 0; i < 10; i++)
        down += key_down(w, keys[i]);
    CHECK(down == 10);
    int order = 0;
    for (int i = 0; i < 10; i++)
        order += key_get_pressed(w) == keys[i];
    CHECK(order == 10);
    for (int i = 0; i < 10; i++)
        fake_key(g_dpy, XKeysymToKeycode(g_dpy, syms[i]), false);
    window_begin_frame(w);
    down = 0;
    for (int i = 0; i < 10; i++)
        down += key_down(w, keys[i]);
    CHECK(down == 0);

    KeyCode kw = XKeysymToKeycode(g_dpy, XK_w);
    fake_key(g_dpy, kw, true);
    int frames = 0, held = 0;
    double end = time_seconds() + 2.0;
    while (time_seconds() < end)
    {
        time_sleep(16);
        window_begin_frame(w);
        frames++;
        held += key_down(w, KEY_W);
    }
    if (held != frames)
        printf("  W held 2 s: down in %d of %d frames\n", held, frames);
    CHECK(held == frames);
    fake_key(g_dpy, kw, false);
    window_begin_frame(w);
    CHECK(key_released(w, KEY_W));
}

static void pointer_to(int x, int y)
{
    int rx, ry;
    Window child;
    XTranslateCoordinates(g_dpy, g_win, DefaultRootWindow(g_dpy), x, y, &rx, &ry, &child);
    XTestFakeMotionEvent(g_dpy, -1, rx, ry, 0);
    XSync(g_dpy, False);
}

static void test_mouse_buttons(PlatformWindow *w)
{
    static const struct
    {
        unsigned xbutton;
        int button;
    } map[] = {{1, MOUSE_LEFT}, {2, MOUSE_MIDDLE}, {3, MOUSE_RIGHT}, {8, MOUSE_X1}, {9, MOUSE_X2}};
    pointer_to(10, 20);
    drain(w);
    for (size_t i = 0; i < sizeof map / sizeof map[0]; i++)
    {
        XTestFakeButtonEvent(g_dpy, map[i].xbutton, True, 0);
        XSync(g_dpy, False);
        window_begin_frame(w);
        bool pressed = mouse_button_pressed(w, map[i].button);
        if (!pressed)
            printf("  X button %u did not arrive as button %d in its frame\n", map[i].xbutton, map[i].button);
        CHECK(pressed);
        Event ev;
        int at = 0;
        while (poll_event(w, &ev))
            at += ev.type == EVENT_MOUSE_BUTTON && ev.data.mouse.x == 10 && ev.data.mouse.y == 20;
        CHECK(at == 1);
        XTestFakeButtonEvent(g_dpy, map[i].xbutton, False, 0);
        XSync(g_dpy, False);
        window_begin_frame(w);
        CHECK(mouse_button_released(w, map[i].button));
    }
}

static void test_mouse_wheel(PlatformWindow *w)
{
    static const struct
    {
        unsigned xbutton;
        float x, y;
    } notch[] = {{4, 0, 1}, {5, 0, -1}, {6, -1, 0}, {7, 1, 0}};
    drain(w);
    for (size_t i = 0; i < sizeof notch / sizeof notch[0]; i++)
    {
        XTestFakeButtonEvent(g_dpy, notch[i].xbutton, True, 0);
        XTestFakeButtonEvent(g_dpy, notch[i].xbutton, False, 0);
        XSync(g_dpy, False);
        window_begin_frame(w);
        float x, y;
        mouse_wheel_v(w, &x, &y);
        if (x != notch[i].x || y != notch[i].y)
            printf("  X button %u gave the wheel %g,%g\n", notch[i].xbutton, x, y);
        CHECK(x == notch[i].x && y == notch[i].y);
        for (int b = 0; b < MOUSE_BUTTON_MAX; b++)
            CHECK(!mouse_button_down(w, b));
        window_begin_frame(w);
        mouse_wheel_v(w, &x, &y);
        CHECK(x == 0 && y == 0);
    }
}

static void test_mouse_motion(PlatformWindow *w)
{
    pointer_to(5, 6);
    drain(w);
    CHECK(mouse_x(w) == 5 && mouse_y(w) == 6);
    pointer_to(40, 30);
    window_begin_frame(w);
    int dx, dy;
    mouse_delta(w, &dx, &dy);
    if (mouse_x(w) != 40 || mouse_y(w) != 30 || dx != 35 || dy != 24)
        printf("  pointer at %d,%d delta %d,%d, expected 40,30 and 35,24\n", mouse_x(w), mouse_y(w), dx, dy);
    CHECK(mouse_x(w) == 40 && mouse_y(w) == 30);
    CHECK(dx == 35 && dy == 24);
    window_begin_frame(w);
    mouse_delta(w, &dx, &dy);
    CHECK(dx == 0 && dy == 0);

    Event ev;
    int left = 0, entered = 0;
    pointer_to(200, 200);
    for (int i = 0; i < 10; i++)
    {
        window_begin_frame(w);
        while (poll_event(w, &ev))
        {
            entered += ev.type == EVENT_WINDOW_ENTER && ev.data.enter.entered;
            left += ev.type == EVENT_WINDOW_ENTER && !ev.data.enter.entered;
        }
        time_sleep(2);
    }
    pointer_to(30, 30);
    for (int i = 0; i < 10; i++)
    {
        window_begin_frame(w);
        while (poll_event(w, &ev))
        {
            entered += ev.type == EVENT_WINDOW_ENTER && ev.data.enter.entered;
            left += ev.type == EVENT_WINDOW_ENTER && !ev.data.enter.entered;
        }
        time_sleep(2);
    }
    CHECK(left == 1 && entered == 1);
    CHECK(mouse_x(w) == 30 && mouse_y(w) == 30);

    mouse_set_position(w, 12, 50);
    drain(w);
    Window root, child;
    int rx, ry, wx = -1, wy = -1;
    unsigned mask;
    XQueryPointer(g_dpy, g_win, &root, &child, &rx, &ry, &wx, &wy, &mask);
    CHECK(wx == 12 && wy == 50);
    CHECK(mouse_x(w) == 12 && mouse_y(w) == 50);
}

static void test_mouse_drag_and_bursts(PlatformWindow *w)
{
    window_set_position(w, 100, 100);
    drain(w);
    pointer_to(10, 10);
    drain(w);
    XTestFakeButtonEvent(g_dpy, 1, True, 0);
    XSync(g_dpy, False);
    window_begin_frame(w);
    CHECK(mouse_button_pressed(w, MOUSE_LEFT));
    pointer_to(200, 150);
    window_begin_frame(w);
    CHECK(mouse_x(w) == 200 && mouse_y(w) == 150);
    CHECK(mouse_button_down(w, MOUSE_LEFT));
    pointer_to(-30, -20);
    window_begin_frame(w);
    CHECK(mouse_x(w) == -30 && mouse_y(w) == -20);
    XTestFakeButtonEvent(g_dpy, 1, False, 0);
    XSync(g_dpy, False);
    window_begin_frame(w);
    CHECK(mouse_button_released(w, MOUSE_LEFT));
    pointer_to(30, 30);
    drain(w);
    CHECK(!mouse_button_down(w, MOUSE_LEFT));

    for (int i = 0; i < 5; i++)
    {
        XTestFakeButtonEvent(g_dpy, 5, True, 0);
        XTestFakeButtonEvent(g_dpy, 5, False, 0);
    }
    XSync(g_dpy, False);
    window_begin_frame(w);
    CHECK(mouse_wheel(w) == -5);

    for (int i = 0; i < 50; i++)
    {
        int rx, ry;
        Window child;
        XTranslateCoordinates(g_dpy, g_win, DefaultRootWindow(g_dpy), i % 60, (i * 7) % 60, &rx, &ry, &child);
        XTestFakeMotionEvent(g_dpy, -1, rx, ry, 0);
    }
    XSync(g_dpy, False);
    window_begin_frame(w);
    int dx, dy;
    mouse_delta(w, &dx, &dy);
    CHECK(mouse_x(w) == 49 && mouse_y(w) == (49 * 7) % 60);
    CHECK(dx == 49 - 30 && dy == (49 * 7) % 60 - 30);
}

static void test_mouse_captured_focus(PlatformWindow *w)
{
    pointer_to(20, 20);
    drain(w);
    mouse_set_mode(w, MOUSE_MODE_CAPTURED);
    drain(w);
    int sum = 0, worst = 0;
    for (int phase = 0; phase < 3; phase++)
    {
        if (phase == 1)
            focus_to(w, g_other);
        if (phase == 2)
            focus_to(w, g_win);
        for (int i = 0; i < 20; i++)
        {
            XTestFakeRelativeMotionEvent(g_dpy, 3, 0, 0);
            XSync(g_dpy, False);
            time_sleep(2);
            window_begin_frame(w);
            int dx, dy;
            mouse_delta(w, &dx, &dy);
            sum += dx;
            if (abs(dx) > worst)
                worst = abs(dx);
            if (abs(dy) > worst)
                worst = abs(dy);
        }
    }
    if (worst > 3 || sum != 120)
        printf("  captured across a focus change: largest step %d, summed %d (expected 3 and 120)\n", worst, sum);
    CHECK(worst <= 3);
    CHECK(sum == 120);

    for (int i = 0; i < 20; i++)
    {
        mouse_set_mode(w, i % 2 ? MOUSE_MODE_NORMAL : MOUSE_MODE_CAPTURED);
        XTestFakeRelativeMotionEvent(g_dpy, 1, 1, 0);
        XSync(g_dpy, False);
        window_begin_frame(w);
    }
    mouse_set_mode(w, MOUSE_MODE_NORMAL);
    drain(w);
    int r = XGrabPointer(g_dpy, g_other, False, ButtonPressMask, GrabModeAsync, GrabModeAsync, None, None, CurrentTime);
    CHECK(r == GrabSuccess);
    XUngrabPointer(g_dpy, CurrentTime);
    XSync(g_dpy, False);

    XTestFakeButtonEvent(g_dpy, 3, True, 0);
    XSync(g_dpy, False);
    window_begin_frame(w);
    CHECK(mouse_button_down(w, MOUSE_RIGHT));
    mouse_set_mode(w, MOUSE_MODE_CAPTURED);
    drain(w);
    CHECK(mouse_button_down(w, MOUSE_RIGHT));
    XTestFakeButtonEvent(g_dpy, 3, False, 0);
    XSync(g_dpy, False);
    window_begin_frame(w);
    CHECK(mouse_button_released(w, MOUSE_RIGHT));
    mouse_set_mode(w, MOUSE_MODE_NORMAL);
    drain(w);
}

/* A slow frame behind a fast mouse: thousands of moves and, among them, a click, keys and wheel steps. The list of events
   of a frame holds 256, and the moves are what it folds; what a program needs from the frame is all there: every button and
   key edge once and in order, every wheel step, the last position, the moves' deltas adding up. */
static void test_storm_keeps_edges(PlatformWindow *w)
{
    static const KeySym keys[] = {XK_a, XK_s, XK_d, XK_f, XK_g};
    const int moves = 4000;
    window_set_position(w, 100, 100);
    drain(w);
    pointer_to(10, 10);
    drain(w);
    int last_x = 0, last_y = 0;
    for (int i = 0; i < moves; i++)
    {
        last_x = 2 + (i * 7) % 58; /* inside the window, which is 64 by 64 */
        last_y = 2 + (i * 3) % 58;
        int rx, ry;
        Window child;
        XTranslateCoordinates(g_dpy, g_win, DefaultRootWindow(g_dpy), last_x, last_y, &rx, &ry, &child);
        XTestFakeMotionEvent(g_dpy, -1, rx, ry, 0);
        if (i == moves / 4)
            XTestFakeButtonEvent(g_dpy, 1, True, 0);
        if (i == 3 * moves / 4)
            XTestFakeButtonEvent(g_dpy, 1, False, 0);
        if (i % 400 == 0)
        {
            KeyCode code = XKeysymToKeycode(g_dpy, keys[(i / 400) % 5]);
            XTestFakeKeyEvent(g_dpy, code, True, 0);
            XTestFakeKeyEvent(g_dpy, code, False, 0);
            XTestFakeButtonEvent(g_dpy, 4, True, 0);
            XTestFakeButtonEvent(g_dpy, 4, False, 0);
        }
        if (i % 500 == 0)
            XFlush(g_dpy); /* the server works while the test is still sending */
    }
    XSync(g_dpy, False);
    XSync((Display *)window_native_handle(w, NATIVE_DISPLAY), False);

    window_begin_frame(w);
    int downs = 0, ups = 0, key_downs = 0, key_ups = 0, wheel = 0, nmoves = 0, order_ok = 1, in_order_x = -1, in_order_y = -1;
    int press_pos = -1;
    Event ev;
    for (int n = 0; poll_event(w, &ev); n++)
    {
        switch (ev.type)
        {
        case EVENT_MOUSE_BUTTON:
            if (ev.data.mouse.down)
                downs++, press_pos = n;
            else
                ups++, order_ok &= press_pos >= 0 && n > press_pos;
            break;
        case EVENT_KEY:
            if (ev.data.key.down)
                key_downs++;
            else
                key_ups++;
            break;
        case EVENT_MOUSE_WHEEL:
            wheel += (int)ev.data.wheel.y;
            break;
        case EVENT_MOUSE_MOVE:
            nmoves++;
            in_order_x = ev.data.mouse.x;
            in_order_y = ev.data.mouse.y;
            break;
        default:
            break;
        }
    }
    const int steps = (moves + 399) / 400;
    printf("  one frame with %d moves: %d move events, %d button down %d up, %d key down %d up, wheel %d of %d\n", moves,
           nmoves, downs, ups, key_downs, key_ups, wheel, steps);
    CHECK(downs == 1 && ups == 1 && order_ok);
    CHECK(key_downs == steps && key_ups == steps);
    CHECK(wheel == steps);
    CHECK(mouse_wheel(w) == (float)steps);
    CHECK(in_order_x == last_x && in_order_y == last_y);
    CHECK(mouse_x(w) == last_x && mouse_y(w) == last_y);
    CHECK(nmoves <= 256);
    CHECK(mouse_button_pressed(w, MOUSE_LEFT)); /* press and release in one frame: the state still shows the click ... */
    drain(w);
    CHECK(!mouse_button_down(w, MOUSE_LEFT)); /* ... and lets go of it in the next */
}

static void test_mouse_captured(PlatformWindow *w)
{
    pointer_to(20, 20);
    drain(w);
    mouse_set_mode(w, MOUSE_MODE_CAPTURED);
    drain(w);
    int sum_dx = 0, sum_dy = 0, ev_dx = 0, ev_dy = 0;
    Event ev;
    for (int i = 0; i < 60; i++)
    {
        if (i < 40)
        {
            XTestFakeRelativeMotionEvent(g_dpy, 7, -3, 0);
            XSync(g_dpy, False);
        }
        window_begin_frame(w);
        int dx, dy;
        mouse_delta(w, &dx, &dy);
        sum_dx += dx;
        sum_dy += dy;
        while (poll_event(w, &ev))
        {
            if (ev.type == EVENT_MOUSE_MOVE)
            {
                ev_dx += ev.data.mouse.dx;
                ev_dy += ev.data.mouse.dy;
            }
        }
        time_sleep(2);
    }
    if (sum_dx != 280 || sum_dy != -120 || ev_dx != 280 || ev_dy != -120)
        printf("  captured: moved 280,-120; mouse_delta summed %d,%d, the events %d,%d\n", sum_dx, sum_dy, ev_dx, ev_dy);
    CHECK(sum_dx == 280 && sum_dy == -120);
    CHECK(ev_dx == 280 && ev_dy == -120);

    sum_dx = sum_dy = 0;
    mouse_set_position(w, 5, 5);
    for (int i = 0; i < 10; i++)
    {
        window_begin_frame(w);
        int dx, dy;
        mouse_delta(w, &dx, &dy);
        sum_dx += dx;
        sum_dy += dy;
        time_sleep(2);
    }
    CHECK(sum_dx == 0 && sum_dy == 0);
    mouse_set_mode(w, MOUSE_MODE_NORMAL);
    drain(w);
}

static void test_real_keys(PlatformWindow *w)
{
    KeyCode shift = XKeysymToKeycode(g_dpy, XK_Shift_L);

    fake_key(g_dpy, shift, true);
    CHECK(wait_pressed(w, KEY_LEFT_SHIFT));
    CHECK(key_mods(w) == KEYMOD_SHIFT);
    time_sleep(400); /* held longer than the grace of the lost-release check: it must stay down */
    window_begin_frame(w);
    window_begin_frame(w);
    CHECK(key_down(w, KEY_LEFT_SHIFT));
    fake_key(g_dpy, shift, false);
    CHECK(wait_released(w, KEY_LEFT_SHIFT));
    CHECK(key_mods(w) == 0);

    /* Lose the release: the window stops listening for it while the key goes up. */
    Display *wd = window_native_handle(w, NATIVE_DISPLAY);
    XWindowAttributes attr;
    XGetWindowAttributes(wd, g_win, &attr);
    fake_key(g_dpy, shift, true);
    CHECK(wait_pressed(w, KEY_LEFT_SHIFT));
    XSelectInput(wd, g_win, attr.your_event_mask & ~KeyReleaseMask);
    XSync(wd, False);
    fake_key(g_dpy, shift, false);
    XSync(wd, False);
    XSelectInput(wd, g_win, attr.your_event_mask);
    XSync(wd, False);
    CHECK(wait_released(w, KEY_LEFT_SHIFT)); /* found stuck by the sync, not by an event */
    CHECK(!key_down(w, KEY_LEFT_SHIFT));
    CHECK(key_mods(w) == 0);
}
#endif

static void test_cursors(PlatformWindow *w)
{
    for (int round = 0; round < 3; round++)
    {
        for (int c = -2; c < CURSOR_COUNT + 3; c++)
            mouse_set_cursor(w, c);
    }
    mouse_set_mode(w, MOUSE_MODE_HIDDEN);
    mouse_set_cursor(w, CURSOR_RESIZE_NWSE);
    mouse_set_mode(w, MOUSE_MODE_NORMAL);

    WindowConfig cfg = {.title = "test_input_x11_second", .width = 32, .height = 32, .render = RENDER_PIXELS};
    PlatformWindow *w2 = window_create(&cfg);
    CHECK(w2 != NULL);
    if (w2)
    {
        mouse_set_cursor(w2, CURSOR_RESIZE_ALL);
        window_destroy(w2);
    }
    mouse_set_cursor(w, CURSOR_RESIZE_ALL);
    mouse_set_cursor(w, CURSOR_RESIZE_NESW);
    window_begin_frame(w);
    CHECK(true);
}

int main(void)
{
    if (!platform_init())
    {
        printf("SKIP %s\n", platform_get_error());
        return 77;
    }
    CHECK(platform_get_error()[0] == '\0');
    g_dpy = XOpenDisplay(NULL);
    WindowConfig cfg = {.title = TITLE, .width = 64, .height = 64, .render = RENDER_PIXELS};
    PlatformWindow *w = window_create(&cfg);
    if (!g_dpy || !w)
    {
        printf("FAIL setup\n");
        return 1;
    }
    for (int i = 0; i < 50 && !g_win; i++)
    {
        window_begin_frame(w);
        g_win = find_window(TITLE);
        time_sleep(2);
    }
    CHECK(g_win != None);

    if (g_win)
    {
        test_translation(w);
        test_modifiers(w);
        test_repeat(w);
        test_focus_loss(w);
        test_lost_release_heals(w);
        test_late_copy(w);
#ifdef HAVE_XTEST
        int xt_event, xt_error, xt_major, xt_minor;
        if (!XTestQueryExtension(g_dpy, &xt_event, &xt_error, &xt_major, &xt_minor))
            printf("SKIP real keys: no XTEST\n");
        else if (!take_focus(w))
            printf("SKIP real keys: the window never got the focus\n");
        else
        {
            g_other = XCreateSimpleWindow(g_dpy, DefaultRootWindow(g_dpy), 300, 300, 32, 32, 0, 0, 0);
            XMapWindow(g_dpy, g_other);
            XSync(g_dpy, False);
            test_real_keys(w);
            test_requests_per_frame(w);
            test_same_frame(w);
            test_text_once(w);
            test_text_while_waiting(w);
            test_dead_key(w);
            test_portuguese_text(w);
            test_chord_text(w);
            test_altgr_text(w);
            test_clipboard_shortcuts(w);
            test_grab_keeps_keys(w);
            test_key_sweep(w);
            test_keys_together(w);
            test_mouse_buttons(w);
            test_mouse_wheel(w);
            test_mouse_motion(w);
            test_mouse_captured(w);
            test_focus_away_held(w);
            test_late_press_unfocused(w);
            test_long_frame_then_focus_away(w);
            test_held_through_changes(w);
            test_many_and_long(w);
            test_mouse_drag_and_bursts(w);
            test_storm_keeps_edges(w);
            test_mouse_captured_focus(w);
            XDestroyWindow(g_dpy, g_other);
        }
#endif
        test_cursors(w);
    }

    window_destroy(w);
    XCloseDisplay(g_dpy);
    platform_shutdown();
    printf("%d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
