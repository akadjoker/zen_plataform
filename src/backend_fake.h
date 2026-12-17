/*
 * backend_fake.h - test-only injection API for backend_fake.c. Lets a test feed
 * events into a window as if the OS had produced them, with no display. Not part
 * of the public contract; never shipped to consumers.
 */
#ifndef BACKEND_FAKE_H
#define BACKEND_FAKE_H

#include "platform.h"

/* Queue a raw item; delivered to the core on the next window_begin_frame. */
void fake_inject_event(PlatformWindow *w, const Event *ev);
void fake_inject_char(PlatformWindow *w, uint32_t codepoint);

/* Convenience builders for the common cases. */
void fake_key(PlatformWindow *w, int key, bool down, bool repeat);
/* A key press that types codepoint, as a keyboard does: the EVENT_KEY down for key, with the modifiers held before it, and
   then the EVENT_CHAR, unless the rule of platform.h says the key types nothing (Ctrl or Super held; Ctrl and Alt together
   are AltGr and do type). The release is a fake_key. */
void fake_key_text(PlatformWindow *w, int key, uint32_t codepoint);
void fake_mouse_move(PlatformWindow *w, int x, int y);
void fake_mouse_button(PlatformWindow *w, int button, bool down);
/* A button at x, y: the pointer goes there first (an EVENT_MOUSE_MOVE, unless it is there already), as a real pointer must,
   and the event carries x, y. The click of a script that never moved the pointer. */
void fake_mouse_button_at(PlatformWindow *w, int x, int y, int button, bool down);
void fake_wheel(PlatformWindow *w, float x, float y);
void fake_touch(PlatformWindow *w, int id, float x, float y, TouchPhase phase);
void fake_set_lock_state(int mask); /* KEYMOD_CAPS_LOCK | KEYMOD_NUM_LOCK, read back by key_mods */
HitTestResult fake_hit_test(PlatformWindow *w, int x, int y); /* what the window's hit-test function says */
bool fake_is_decorated(PlatformWindow *w);
PlatformCursor *fake_cursor_image(PlatformWindow *w); /* the cursor image set last, or NULL */
void fake_real_touch(PlatformWindow *w, int id, float x, float y, TouchPhase phase); /* as a desktop touch screen: also drives the mouse */
void fake_text_edit(PlatformWindow *w, const char *utf8, int cursor); /* an input method composing */
bool fake_text_input_on(PlatformWindow *w);
void fake_text_input_rect(PlatformWindow *w, int out[4]);
void fake_resize(PlatformWindow *w, int width, int height);    /* EVENT_WINDOW_RESIZE, screen coords */
void fake_fb_resize(PlatformWindow *w, int width, int height); /* EVENT_WINDOW_FB_RESIZE, pixels */

/* Another program takes the selection (SELECTION_CLIPBOARD or SELECTION_PRIMARY) from the program: what it offered is gone and
   every window gets EVENT_SELECTION_LOST at its next frame. Nothing happens when the program owns nothing of that kind. */
void fake_selection_taken(int which);

/* Number of swaps performed so far; used to confirm the app_run frame cycle. */
int fake_swap_count(PlatformWindow *w);

#endif /* BACKEND_FAKE_H */
