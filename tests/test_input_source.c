/*
 * test_input_source.c - the input source of a window (system or manual) and the window_inject_* calls, over the fake
 * backend. There fake_key, fake_mouse_move and the rest play the system's own keyboard and mouse: on MANUAL they must do
 * nothing, and what window_inject_* does must land in the state and in the frame's events as a real event would.
 */
#include "platform.h"
#include "backend_fake.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

static int g_pass, g_fail;

#define CHECK(cond)                                                \
    do                                                             \
    {                                                              \
        if (cond)                                                  \
            g_pass++;                                              \
        else                                                       \
        {                                                          \
            g_fail++;                                              \
            printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); \
        }                                                          \
    } while (0)

static PlatformWindow *make(void)
{
    WindowConfig cfg = {.title = "t", .width = 320, .height = 200, .x = WINDOW_POS_UNDEFINED, .y = WINDOW_POS_UNDEFINED};
    return window_create(&cfg);
}

#define FRAME_MAX 512

/* A frame, and its events */
typedef struct
{
    Event e[FRAME_MAX];
    int n;
} Frame;

static void frame(PlatformWindow *w, Frame *f)
{
    window_begin_frame(w);
    f->n = 0;
    Event e;
    while (poll_event(w, &e) && f->n < FRAME_MAX)
        f->e[f->n++] = e;
}

static int count(const Frame *f, EventType type)
{
    int n = 0;
    for (int i = 0; i < f->n; i++)
        n += f->e[i].type == type;
    return n;
}

/* The index of the first event of this kind, or -1 */
static int find(const Frame *f, EventType type)
{
    for (int i = 0; i < f->n; i++)
        if (f->e[i].type == type)
            return i;
    return -1;
}

static int key_events(const Frame *f, int key, bool down)
{
    int n = 0;
    for (int i = 0; i < f->n; i++)
        n += f->e[i].type == EVENT_KEY && f->e[i].data.key.key == key && f->e[i].data.key.down == down;
    return n;
}

static int button_events(const Frame *f, int button, bool down)
{
    int n = 0;
    for (int i = 0; i < f->n; i++)
        n += f->e[i].type == EVENT_MOUSE_BUTTON && f->e[i].data.mouse.button == button && f->e[i].data.mouse.down == down;
    return n;
}

static void focus(PlatformWindow *w, bool gained)
{
    Event e = {.type = EVENT_WINDOW_FOCUS};
    e.data.focus.gained = gained;
    fake_inject_event(w, &e);
}

/* ---- SYSTEM, the default ---- */

static void test_system_default(void)
{
    PlatformWindow *w = make();
    Frame f;
    CHECK(window_get_input_source(w) == INPUT_SOURCE_SYSTEM);

    /* nothing can be injected, and nothing changes */
    const char *paths[] = {"/tmp/a"};
    CHECK(!window_inject_mouse_move(w, 5, 6));
    CHECK(!window_inject_mouse_button(w, MOUSE_LEFT, true));
    CHECK(!window_inject_wheel(w, 0, 1));
    CHECK(!window_inject_key(w, KEY_A, true, 0));
    CHECK(!window_inject_char(w, 'a'));
    CHECK(!window_inject_text(w, "abc"));
    CHECK(!window_inject_text_edit(w, "a", 1));
    CHECK(!window_inject_drop(w, paths, 1));
    CHECK(!platform_wait_events(0.02)); /* nothing is waiting for a frame */
    frame(w, &f);
    CHECK(f.n == 0);
    CHECK(!key_down(w, KEY_A) && !mouse_button_down(w, MOUSE_LEFT) && mouse_x(w) == 0 && mouse_y(w) == 0);
    CHECK(char_get_pressed(w) == 0 && mouse_wheel(w) == 0);

    /* and the system works as it always did */
    fake_key(w, KEY_A, true, false);
    fake_mouse_move(w, 11, 12);
    fake_mouse_button(w, MOUSE_LEFT, true);
    frame(w, &f);
    CHECK(key_down(w, KEY_A) && key_pressed(w, KEY_A));
    CHECK(mouse_x(w) == 11 && mouse_y(w) == 12 && mouse_button_pressed(w, MOUSE_LEFT));
    CHECK(count(&f, EVENT_KEY) == 1 && count(&f, EVENT_MOUSE_MOVE) == 1 && count(&f, EVENT_MOUSE_BUTTON) == 1);

    /* a source that is not one is refused, a change to the one in use is nothing */
    window_set_input_source(w, (InputSource)7);
    CHECK(window_get_input_source(w) == INPUT_SOURCE_SYSTEM);
    window_set_input_source(w, INPUT_SOURCE_SYSTEM);
    frame(w, &f);
    CHECK(f.n == 0 && key_down(w, KEY_A));
    window_destroy(w);
}

/* ---- MANUAL: the system's input is thrown away, whatever kind it is ---- */

static void test_manual_drops_the_system(void)
{
    PlatformWindow *w = make();
    Frame f;
    window_set_input_source(w, INPUT_SOURCE_MANUAL);
    CHECK(window_get_input_source(w) == INPUT_SOURCE_MANUAL);
    frame(w, &f);

    const char *paths[] = {"/tmp/a"};
    Event drop = {.type = EVENT_WINDOW_DROP};
    drop.data.drop.count = 1;
    drop.data.drop.paths = paths;
    Event enter = {.type = EVENT_WINDOW_ENTER};
    enter.data.enter.entered = true;

    fake_key(w, KEY_A, true, false);
    fake_key_text(w, KEY_B, 'b');
    fake_inject_char(w, 'c');
    fake_text_edit(w, "ab", 2);
    fake_mouse_move(w, 40, 50);
    fake_mouse_button(w, MOUSE_LEFT, true);
    fake_wheel(w, 1, 2);
    fake_touch(w, 1, 5, 5, TOUCH_DOWN);
    fake_real_touch(w, 2, 6, 6, TOUCH_DOWN);
    fake_inject_event(w, &drop);
    fake_inject_event(w, &enter);
    frame(w, &f);

    CHECK(f.n == 0); /* not in the list */
    CHECK(!key_down(w, KEY_A) && !key_down(w, KEY_B) && key_get_pressed(w) == 0);
    CHECK(char_get_pressed(w) == 0);
    CHECK(window_text_composition(w)[0] == 0);
    CHECK(mouse_x(w) == 0 && mouse_y(w) == 0 && !mouse_button_down(w, MOUSE_LEFT));
    CHECK(mouse_wheel(w) == 0);
    CHECK(touch_count(w) == 0);

    /* the same pointer, in the frames that follow */
    fake_mouse_move(w, 70, 80);
    fake_key(w, KEY_A, false, false);
    frame(w, &f);
    CHECK(f.n == 0 && mouse_x(w) == 0);
    window_destroy(w);
}

/* ---- MANUAL: what is injected lands in the state and the events as a real one ---- */

static void test_inject_pointer_and_wheel(void)
{
    PlatformWindow *w = make();
    Frame f;
    window_set_input_source(w, INPUT_SOURCE_MANUAL);
    frame(w, &f);

    /* a move and a click at where the move went, in one frame, in order */
    CHECK(window_inject_mouse_move(w, 30, 40));
    CHECK(window_inject_mouse_button(w, MOUSE_LEFT, true));
    CHECK(mouse_x(w) == 0 && !mouse_button_down(w, MOUSE_LEFT)); /* delivered by the frame, not before */
    frame(w, &f);
    CHECK(mouse_x(w) == 30 && mouse_y(w) == 40);
    CHECK(mouse_button_down(w, MOUSE_LEFT) && mouse_button_pressed(w, MOUSE_LEFT));
    CHECK(f.n == 2 && f.e[0].type == EVENT_MOUSE_MOVE && f.e[1].type == EVENT_MOUSE_BUTTON);
    CHECK(f.e[0].data.mouse.x == 30 && f.e[0].data.mouse.y == 40);
    CHECK(f.e[1].data.mouse.down && f.e[1].data.mouse.button == MOUSE_LEFT && f.e[1].data.mouse.x == 30 &&
          f.e[1].data.mouse.y == 40);

    /* it stays down, the edge is of one frame */
    frame(w, &f);
    CHECK(mouse_button_down(w, MOUSE_LEFT) && !mouse_button_pressed(w, MOUSE_LEFT) && f.n == 0);

    /* a drag, then the release where it ended; the delta is that of the frame */
    CHECK(window_inject_mouse_move(w, 100, 90));
    frame(w, &f);
    int dx, dy;
    mouse_delta(w, &dx, &dy);
    CHECK(dx == 70 && dy == 50);
    CHECK(window_inject_mouse_button(w, MOUSE_LEFT, false));
    frame(w, &f);
    CHECK(!mouse_button_down(w, MOUSE_LEFT) && mouse_button_released(w, MOUSE_LEFT));
    CHECK(f.n == 1 && !f.e[0].data.mouse.down && f.e[0].data.mouse.x == 100 && f.e[0].data.mouse.y == 90);
    frame(w, &f);
    CHECK(!mouse_button_released(w, MOUSE_LEFT));

    /* a click that is released in the frame of its press is seen, as a real one is */
    window_inject_mouse_button(w, MOUSE_RIGHT, true);
    window_inject_mouse_button(w, MOUSE_RIGHT, false);
    frame(w, &f);
    CHECK(mouse_button_down(w, MOUSE_RIGHT) && mouse_button_pressed(w, MOUSE_RIGHT));
    CHECK(platform_wait_events(5.0)); /* the release is a frame due */
    frame(w, &f);
    CHECK(!mouse_button_down(w, MOUSE_RIGHT) && mouse_button_released(w, MOUSE_RIGHT));

    /* the wheel adds up inside the frame and is gone after it */
    CHECK(window_inject_wheel(w, 1.0f, 2.0f));
    CHECK(window_inject_wheel(w, 0.5f, -0.5f));
    frame(w, &f);
    float wx, wy;
    mouse_wheel_v(w, &wx, &wy);
    CHECK(wx == 1.5f && wy == 1.5f && mouse_wheel(w) == 1.5f);
    CHECK(count(&f, EVENT_MOUSE_WHEEL) == 2);
    frame(w, &f);
    CHECK(mouse_wheel(w) == 0);

    /* the other buttons, and the ends of the range */
    CHECK(window_inject_mouse_button(w, MOUSE_X2, true));
    CHECK(window_inject_mouse_button(w, MOUSE_BUTTON_MAX - 1, true));
    frame(w, &f);
    CHECK(mouse_button_down(w, MOUSE_X2) && mouse_button_down(w, MOUSE_BUTTON_MAX - 1));
    CHECK(window_inject_mouse_move(w, -20, 5000)); /* a drag may leave the window */
    frame(w, &f);
    CHECK(mouse_x(w) == -20 && mouse_y(w) == 5000);
    window_destroy(w);
}

static void test_inject_keys_and_text(void)
{
    PlatformWindow *w = make();
    Frame f;
    window_set_input_source(w, INPUT_SOURCE_MANUAL);
    frame(w, &f);

    CHECK(window_inject_key(w, KEY_A, true, 0));
    CHECK(!key_down(w, KEY_A));
    frame(w, &f);
    CHECK(key_down(w, KEY_A) && key_pressed(w, KEY_A) && !key_released(w, KEY_A));
    CHECK(f.n == 1 && f.e[0].type == EVENT_KEY && f.e[0].data.key.key == KEY_A && f.e[0].data.key.down &&
          !f.e[0].data.key.repeat && f.e[0].data.key.scancode == 0 && f.e[0].data.key.mods == 0);
    CHECK(key_get_pressed(w) == KEY_A && key_get_pressed(w) == 0);
    CHECK(char_get_pressed(w) == 0); /* a key makes no text */
    frame(w, &f);
    CHECK(key_down(w, KEY_A) && !key_pressed(w, KEY_A) && f.n == 0);
    CHECK(window_inject_key(w, KEY_A, false, 0));
    frame(w, &f);
    CHECK(!key_down(w, KEY_A) && key_released(w, KEY_A));
    frame(w, &f);
    CHECK(!key_released(w, KEY_A));

    /* a shortcut: Ctrl, then the key with Ctrl in mods; no text comes with it, and the modifier is in key_mods */
    CHECK(key_mods(w) == 0);
    CHECK(window_inject_key(w, KEY_LEFT_CONTROL, true, 0));
    CHECK(window_inject_key(w, KEY_S, true, KEYMOD_CTRL));
    frame(w, &f);
    CHECK((key_mods(w) & KEYMOD_CTRL) && !(key_mods(w) & KEYMOD_SHIFT));
    CHECK(f.n == 2 && f.e[1].data.key.key == KEY_S && f.e[1].data.key.mods == KEYMOD_CTRL);
    CHECK(count(&f, EVENT_CHAR) == 0 && char_get_pressed(w) == 0);
    window_inject_key(w, KEY_S, false, KEYMOD_CTRL);
    window_inject_key(w, KEY_LEFT_CONTROL, false, KEYMOD_CTRL);
    window_inject_key(w, KEY_RIGHT_SHIFT, true, 0);
    window_inject_key(w, KEY_LEFT_ALT, true, KEYMOD_SHIFT);
    window_inject_key(w, KEY_RIGHT_SUPER, true, 0);
    frame(w, &f);
    CHECK(key_mods(w) == (KEYMOD_SHIFT | KEYMOD_ALT | KEYMOD_SUPER));
    window_inject_key(w, KEY_RIGHT_SHIFT, false, 0);
    window_inject_key(w, KEY_LEFT_ALT, false, 0);
    window_inject_key(w, KEY_RIGHT_SUPER, false, 0);
    frame(w, &f);
    CHECK(key_mods(w) == 0);

    /* text: one EVENT_CHAR for each codepoint, 1 to 4 bytes of UTF-8 */
    CHECK(window_inject_text(w, "a\xC3\xA9\xE2\x82\xAC\xF0\x9F\x98\x80"));
    frame(w, &f);
    const uint32_t want[] = {0x61, 0xE9, 0x20AC, 0x1F600};
    CHECK(f.n == 4);
    for (int i = 0; i < 4 && i < f.n; i++)
        CHECK(f.e[i].type == EVENT_CHAR && f.e[i].data.codepoint == want[i]);
    for (int i = 0; i < 4; i++)
        CHECK(char_get_pressed(w) == want[i]);
    CHECK(char_get_pressed(w) == 0);
    CHECK(window_inject_char(w, 0x10FFFF) && window_inject_char(w, 'z'));
    frame(w, &f);
    CHECK(count(&f, EVENT_CHAR) == 2 && char_get_pressed(w) == 0x10FFFF && char_get_pressed(w) == 'z');
    CHECK(window_inject_text(w, "")); /* nothing to type is not a failure, and not a frame */
    CHECK(!platform_wait_events(0.02));

    /* text that is not text is refused as a whole */
    CHECK(!window_inject_text(w, "ab\xFF"));
    CHECK(!window_inject_text(w, "a\xC0\x80"));            /* overlong NUL */
    CHECK(!window_inject_text(w, "\xC1\xBF"));             /* overlong 2 bytes */
    CHECK(!window_inject_text(w, "\xE0\x80\xAF"));         /* overlong 3 bytes */
    CHECK(!window_inject_text(w, "\xED\xA0\x80"));         /* a surrogate */
    CHECK(!window_inject_text(w, "\xF4\x90\x80\x80"));     /* past U+10FFFF */
    CHECK(!window_inject_text(w, "\xF8\x88\x80\x80\x80")); /* five bytes */
    CHECK(!window_inject_text(w, "x\xE2\x82"));            /* cut short */
    CHECK(!window_inject_text(w, "\x80"));                 /* a continuation byte alone */
    CHECK(!window_inject_text(w, NULL));
    CHECK(!window_inject_char(w, 0));
    CHECK(!window_inject_char(w, 0xD800) && !window_inject_char(w, 0xDFFF) && !window_inject_char(w, 0x110000));
    CHECK(!platform_wait_events(0.02));
    frame(w, &f);
    CHECK(f.n == 0);

    /* a window that takes no text takes none */
    window_text_input_stop(w);
    CHECK(!window_inject_char(w, 'a') && !window_inject_text(w, "abc"));
    CHECK(window_inject_key(w, KEY_A, true, 0)); /* keys are not text */
    window_inject_key(w, KEY_A, false, 0);
    frame(w, &f);
    CHECK(count(&f, EVENT_CHAR) == 0 && key_events(&f, KEY_A, true) == 1);
    window_text_input_start(w);
    CHECK(window_inject_char(w, 'a'));
    window_text_input_stop(w); /* stopped after the call, before the frame: the frame has no text */
    frame(w, &f);
    CHECK(count(&f, EVENT_CHAR) == 0);

    /* a key that does not exist */
    CHECK(!window_inject_key(w, 0, true, 0) && !window_inject_key(w, -1, true, 0));
    CHECK(!window_inject_key(w, KEY_MAX, true, 0) && !window_inject_key(w, 1 << 20, true, 0));
    CHECK(window_inject_key(w, KEY_MAX - 1, true, 0));
    window_inject_key(w, KEY_MAX - 1, false, 0);
    window_destroy(w);
}

static void test_inject_text_edit(void)
{
    PlatformWindow *w = make();
    Frame f;
    window_set_input_source(w, INPUT_SOURCE_MANUAL);
    frame(w, &f);

    /* a composition goes with the rest, in order, and an empty one ends it before the commit */
    CHECK(window_inject_key(w, KEY_A, true, 0));
    CHECK(window_inject_text(w, "ab"));
    CHECK(window_inject_text_edit(w, "ni", 2));
    CHECK(window_inject_text_edit(w, "", 0));
    CHECK(window_inject_text(w, "\xE6\x97\xA5\xE6\x9C\xAC"));
    frame(w, &f);
    CHECK(f.n == 7);
    CHECK(f.e[0].type == EVENT_KEY);
    CHECK(f.e[1].type == EVENT_CHAR && f.e[1].data.codepoint == 'a');
    CHECK(f.e[2].type == EVENT_CHAR && f.e[2].data.codepoint == 'b');
    CHECK(f.e[3].type == EVENT_TEXT_EDIT && strcmp(f.e[3].data.edit.text, "ni") == 0 && f.e[3].data.edit.cursor == 2);
    CHECK(f.e[4].type == EVENT_TEXT_EDIT && f.e[4].data.edit.text[0] == 0 && f.e[4].data.edit.cursor == 0);
    CHECK(f.e[5].type == EVENT_CHAR && f.e[5].data.codepoint == 0x65E5);
    CHECK(f.e[6].type == EVENT_CHAR && f.e[6].data.codepoint == 0x672C);
    CHECK(window_text_composition(w)[0] == 0);
    CHECK(char_get_pressed(w) == 'a' && char_get_pressed(w) == 'b' && char_get_pressed(w) == 0x65E5 &&
          char_get_pressed(w) == 0x672C && char_get_pressed(w) == 0);
    window_inject_key(w, KEY_A, false, 0);
    frame(w, &f);

    /* the text and the cursor arrive intact, the cursor in bytes */
    static const struct
    {
        const char *text;
        int cursor;
    } cases[] = {
        {"", 0},
        {"abc", 0},
        {"abc", 3},
        {"caf\xC3\xA9", 5},                          /* the caret after the two bytes of e-acute */
        {"\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E", 6}, /* Japanese, the caret after the second */
        {"\xF0\x9F\x91\x8D\xF0\x9F\x8F\xBD", 8},     /* an emoji and its skin-tone modifier */
    };
    for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; i++)
    {
        CHECK(window_inject_text_edit(w, cases[i].text, cases[i].cursor));
        frame(w, &f);
        CHECK(f.n == 1 && f.e[0].type == EVENT_TEXT_EDIT);
        CHECK(strcmp(f.e[0].data.edit.text, cases[i].text) == 0 && f.e[0].data.edit.cursor == cases[i].cursor);
        CHECK(strcmp(window_text_composition(w), cases[i].text) == 0);
    }

    /* 63 bytes fit, 64 do not */
    char text[65];
    memset(text, 'a', 64);
    text[64] = 0;
    CHECK(!window_inject_text_edit(w, text, 64) && !window_inject_text_edit(w, text, 63));
    text[63] = 0;
    CHECK(window_inject_text_edit(w, text, 63));
    frame(w, &f);
    CHECK(f.n == 1 && strcmp(f.e[0].data.edit.text, text) == 0 && f.e[0].data.edit.cursor == 63);

    /* a caret may only sit between codepoints, and what is not text is refused as a whole */
    frame(w, &f);
    CHECK(!window_inject_text_edit(w, "caf\xC3\xA9", 4)); /* inside e-acute */
    CHECK(!window_inject_text_edit(w, "\xE6\x97\xA5\xE6\x9C\xAC", 1));
    CHECK(!window_inject_text_edit(w, "\xE6\x97\xA5\xE6\x9C\xAC", 4));
    CHECK(!window_inject_text_edit(w, "abc", -1));
    CHECK(!window_inject_text_edit(w, "abc", 4));
    CHECK(!window_inject_text_edit(w, "", 1));
    CHECK(!window_inject_text_edit(w, NULL, 0));
    CHECK(!window_inject_text_edit(w, "ab\xFF", 2));
    CHECK(!window_inject_text_edit(w, "\xE0\x80\xAF", 0));
    CHECK(!window_inject_text_edit(w, "\xED\xA0\x80", 0));
    CHECK(!window_inject_text_edit(w, "x\xE2\x82", 1));
    CHECK(!window_inject_text_edit(w, "\x80", 0));
    CHECK(!platform_wait_events(0.02));
    frame(w, &f);
    CHECK(f.n == 0 && strcmp(window_text_composition(w), text) == 0); /* nothing moved */

    /* no text, no composition; and it comes back with the text */
    window_text_input_stop(w);
    CHECK(!window_inject_text_edit(w, "ni", 2));
    CHECK(!window_inject_text_edit(w, "", 0));
    frame(w, &f);
    CHECK(f.n == 0 && window_text_composition(w)[0] == 0);
    window_text_input_start(w);
    CHECK(window_inject_text_edit(w, "ni", 2));
    frame(w, &f);
    CHECK(f.n == 1 && strcmp(window_text_composition(w), "ni") == 0);

    /* stopped after the call, before the frame: the composition is not delivered */
    CHECK(window_inject_text_edit(w, "ab", 2));
    window_text_input_stop(w);
    frame(w, &f);
    CHECK(count(&f, EVENT_TEXT_EDIT) == 0 && window_text_composition(w)[0] == 0);
    window_text_input_start(w);

    /* the system's source takes no composition */
    frame(w, &f);
    window_set_input_source(w, INPUT_SOURCE_SYSTEM);
    frame(w, &f);
    CHECK(!window_inject_text_edit(w, "ni", 2));
    CHECK(!window_inject_text_edit(w, "", 0));
    CHECK(!platform_wait_events(0.02));
    frame(w, &f);
    CHECK(f.n == 0);
    window_set_input_source(w, INPUT_SOURCE_MANUAL);
    frame(w, &f);

    /* a change of source ends a composition still in the queue */
    CHECK(window_inject_text_edit(w, "ni", 2));
    window_set_input_source(w, INPUT_SOURCE_SYSTEM);
    CHECK(platform_wait_events(5.0));
    frame(w, &f);
    CHECK(f.n == 1 && f.e[0].type == EVENT_TEXT_EDIT && f.e[0].data.edit.text[0] == 0);
    CHECK(window_text_composition(w)[0] == 0);

    /* and one already delivered */
    window_set_input_source(w, INPUT_SOURCE_MANUAL);
    frame(w, &f);
    CHECK(window_inject_text_edit(w, "ab", 2));
    frame(w, &f);
    CHECK(strcmp(window_text_composition(w), "ab") == 0);
    window_set_input_source(w, INPUT_SOURCE_SYSTEM);
    frame(w, &f);
    CHECK(f.n == 1 && f.e[0].type == EVENT_TEXT_EDIT && f.e[0].data.edit.text[0] == 0);
    CHECK(window_text_composition(w)[0] == 0);
    window_destroy(w);
}

static void test_inject_bad_arguments(void)
{
    PlatformWindow *w = make();
    Frame f;
    window_set_input_source(w, INPUT_SOURCE_MANUAL);
    frame(w, &f);
    CHECK(!window_inject_mouse_button(w, -1, true) && !window_inject_mouse_button(w, MOUSE_BUTTON_MAX, true));
    CHECK(!window_inject_wheel(w, NAN, 0) && !window_inject_wheel(w, 0, NAN));
    CHECK(!window_inject_wheel(w, INFINITY, 0) && !window_inject_wheel(w, 0, -INFINITY));
    CHECK(window_inject_wheel(w, 0, 0) && window_inject_wheel(w, 1e30f, -1e30f));
    CHECK(!window_inject_drop(w, NULL, 1));
    const char *none[] = {"/tmp/a"};
    CHECK(!window_inject_drop(w, none, 0) && !window_inject_drop(w, none, -1));
    const char *hole[] = {"/tmp/a", NULL};
    CHECK(!window_inject_drop(w, hole, 2));
    frame(w, &f);
    CHECK(count(&f, EVENT_WINDOW_DROP) == 0 && count(&f, EVENT_MOUSE_BUTTON) == 0 && count(&f, EVENT_MOUSE_WHEEL) == 2);

    /* the queue has a limit, and says so; a frame empties it. Text takes all of its room or none */
    int taken = 0;
    while (taken < 100000 && window_inject_mouse_move(w, taken, taken))
        taken++;
    CHECK(taken == 4096);
    CHECK(!window_inject_key(w, KEY_A, true, 0) && !window_inject_text(w, "a") && !window_inject_char(w, 'a'));
    frame(w, &f);
    CHECK(mouse_x(w) == 4095 && !key_down(w, KEY_A)); /* every move was delivered, the key never was */
    for (int i = 0; i < 4090; i++)
        window_inject_mouse_move(w, 1, 1);
    CHECK(!window_inject_text(w, "1234567")); /* 7 chars, room for 6 */
    CHECK(window_inject_text(w, "123456"));
    frame(w, &f);
    CHECK(char_get_pressed(w) == '1' && count(&f, EVENT_CHAR) > 0);
    window_destroy(w);
}

static int g_hooked_keys, g_hook_saw_down;

static void hook(PlatformWindow *w, const Event *e, void *user)
{
    (void)user;
    if (e->type == EVENT_KEY && e->data.key.down)
    {
        g_hooked_keys++;
        g_hook_saw_down = key_down(w, e->data.key.key); /* before the state takes it, as for a real one */
    }
}

static void test_inject_through_the_hook_and_emulation(void)
{
    PlatformWindow *w = make();
    Frame f;
    window_set_input_source(w, INPUT_SOURCE_MANUAL);
    window_set_event_hook(w, hook, NULL);
    window_inject_key(w, KEY_Q, true, 0);
    frame(w, &f);
    CHECK(g_hooked_keys == 1 && !g_hook_saw_down && key_down(w, KEY_Q));
    window_set_event_hook(w, NULL, NULL);

    /* the left button as one finger: derived by the core, so it is not taken for the system's */
    touch_set_mouse_emulation(w, true);
    window_inject_mouse_move(w, 20, 30);
    window_inject_mouse_button(w, MOUSE_LEFT, true);
    frame(w, &f);
    CHECK(touch_count(w) == 1 && touch_id(w, 0) == TOUCH_ID_MOUSE && touch_x(w, 0) == 20 && touch_y(w, 0) == 30);
    CHECK(count(&f, EVENT_TOUCH) == 1);
    window_inject_mouse_button(w, MOUSE_LEFT, false);
    frame(w, &f);
    CHECK(touch_count(w) == 0 && count(&f, EVENT_TOUCH) == 1);
    window_destroy(w);
}

/* ---- the window's own events come through in both sources ---- */

static void test_window_events_pass(void)
{
    PlatformWindow *w = make();
    Frame f;
    for (int pass = 0; pass < 2; pass++)
    {
        window_set_input_source(w, pass ? INPUT_SOURCE_MANUAL : INPUT_SOURCE_SYSTEM);
        frame(w, &f);
        fake_resize(w, 400 + pass, 300 + pass);
        fake_fb_resize(w, 800 + pass, 600 + pass);
        focus(w, false);
        focus(w, true);
        Event e = {.type = EVENT_WINDOW_CLOSE};
        fake_inject_event(w, &e);
        frame(w, &f);
        CHECK(count(&f, EVENT_WINDOW_RESIZE) == 1 && count(&f, EVENT_WINDOW_FB_RESIZE) == 1);
        CHECK(count(&f, EVENT_WINDOW_FOCUS) == 2);
        CHECK(count(&f, EVENT_WINDOW_CLOSE) == 1 && window_should_close(w));
        int ww, wh;
        window_get_size(w, &ww, &wh);
        CHECK(ww == 400 + pass && wh == 300 + pass);
        window_set_should_close(w, false);
    }
    window_destroy(w);
}

/* ---- changing the source lets go of what the leaving one held ---- */

static void test_switch_releases(void)
{
    PlatformWindow *w = make();
    Frame f;

    /* the system holds a key, a modifier and a button, then the program takes over */
    fake_key(w, KEY_LEFT_SHIFT, true, false);
    fake_key(w, KEY_A, true, false);
    fake_mouse_move(w, 33, 44);
    fake_mouse_button(w, MOUSE_LEFT, true);
    fake_mouse_button(w, MOUSE_X1, true);
    fake_text_edit(w, "ab", 2);
    frame(w, &f);
    CHECK(key_down(w, KEY_A) && mouse_button_down(w, MOUSE_LEFT) && strcmp(window_text_composition(w), "ab") == 0);
    window_set_input_source(w, INPUT_SOURCE_MANUAL);
    CHECK(platform_wait_events(5.0)); /* the releases are a frame due */
    fake_key(w, KEY_B, true, false);  /* and the system still presses */
    fake_mouse_button(w, MOUSE_LEFT, true);
    frame(w, &f);
    CHECK(!key_down(w, KEY_A) && !key_down(w, KEY_LEFT_SHIFT) && !key_down(w, KEY_B));
    CHECK(key_released(w, KEY_A) && key_released(w, KEY_LEFT_SHIFT));
    CHECK(!mouse_button_down(w, MOUSE_LEFT) && !mouse_button_down(w, MOUSE_X1));
    CHECK(mouse_button_released(w, MOUSE_LEFT) && mouse_button_released(w, MOUSE_X1));
    CHECK(key_events(&f, KEY_A, false) == 1 && key_events(&f, KEY_LEFT_SHIFT, false) == 1);
    CHECK(button_events(&f, MOUSE_LEFT, false) == 1 && button_events(&f, MOUSE_X1, false) == 1);
    CHECK(f.n == 5); /* two keys, two buttons and the end of the composition; nothing of what the system did */
    int at = find(&f, EVENT_TEXT_EDIT);
    CHECK(at >= 0 && f.e[at].data.edit.text[0] == 0);
    CHECK(window_text_composition(w)[0] == 0);
    CHECK(mouse_x(w) == 33 && mouse_y(w) == 44); /* the pointer stays where it was */
    /* A goes up while Shift is still held, then Shift */
    int ia = -1, is = -1;
    for (int i = 0; i < f.n; i++)
        if (f.e[i].type == EVENT_KEY && f.e[i].data.key.key == KEY_A)
            ia = i;
        else if (f.e[i].type == EVENT_KEY)
            is = i;
    CHECK(ia >= 0 && is >= 0 && ia < is);
    CHECK(f.e[ia].data.key.mods == KEYMOD_SHIFT && f.e[is].data.key.mods == 0);
    CHECK(f.e[find(&f, EVENT_MOUSE_BUTTON)].data.mouse.x == 33);

    /* the program holds a key and a button, then gives the input back */
    window_inject_mouse_move(w, 60, 70);
    window_inject_mouse_button(w, MOUSE_RIGHT, true);
    window_inject_key(w, KEY_C, true, 0);
    frame(w, &f);
    CHECK(key_down(w, KEY_C) && mouse_button_down(w, MOUSE_RIGHT));
    window_set_input_source(w, INPUT_SOURCE_SYSTEM);
    CHECK(!window_inject_key(w, KEY_D, true, 0)); /* it is the system's now */
    fake_key(w, KEY_E, true, false);              /* and a key the user presses meanwhile is not lost */
    frame(w, &f);
    CHECK(!key_down(w, KEY_C) && key_released(w, KEY_C) && !mouse_button_down(w, MOUSE_RIGHT));
    CHECK(mouse_button_released(w, MOUSE_RIGHT));
    CHECK(key_events(&f, KEY_C, false) == 1 && button_events(&f, MOUSE_RIGHT, false) == 1);
    CHECK(key_down(w, KEY_E) && f.e[f.n - 1].type == EVENT_KEY && f.e[f.n - 1].data.key.key == KEY_E); /* after the releases */
    CHECK(mouse_x(w) == 60 && mouse_y(w) == 70);
    CHECK(!window_inject_mouse_move(w, 1, 1));

    /* what was injected and not delivered yet goes with the source that leaves, down or up */
    window_set_input_source(w, INPUT_SOURCE_MANUAL);
    frame(w, &f);
    CHECK(window_inject_key(w, KEY_F, true, 0));
    const char *paths[] = {"/tmp/never"};
    CHECK(window_inject_drop(w, paths, 1));
    CHECK(window_inject_text(w, "xyz"));
    window_set_input_source(w, INPUT_SOURCE_SYSTEM);
    frame(w, &f);
    CHECK(!key_down(w, KEY_F) && key_events(&f, KEY_F, true) == 0 && key_events(&f, KEY_F, false) == 0);
    CHECK(count(&f, EVENT_WINDOW_DROP) == 0 && count(&f, EVENT_CHAR) == 0);
    window_destroy(w);
}

static void test_switch_lets_go_of_fingers(void)
{
    PlatformWindow *w = make();
    Frame f;
    fake_real_touch(w, 7, 15, 16, TOUCH_DOWN); /* a screen: it drives the left button as well */
    frame(w, &f);
    CHECK(touch_count(w) == 1 && mouse_button_down(w, MOUSE_LEFT) && mouse_x(w) == 15);

    window_set_input_source(w, INPUT_SOURCE_MANUAL);
    fake_real_touch(w, 7, 90, 91, TOUCH_MOVE); /* the system's, dropped */
    frame(w, &f);
    CHECK(touch_count(w) == 0 && !mouse_button_down(w, MOUSE_LEFT));
    CHECK(count(&f, EVENT_TOUCH) == 1 && f.e[find(&f, EVENT_TOUCH)].data.touch.phase == TOUCH_CANCEL);
    CHECK(button_events(&f, MOUSE_LEFT, false) == 1);

    /* with the finger gone the program's pointer is not taken for its echo */
    fake_real_touch(w, 7, 90, 91, TOUCH_UP);
    CHECK(window_inject_mouse_move(w, 25, 26));
    CHECK(window_inject_mouse_button(w, MOUSE_LEFT, true));
    frame(w, &f);
    CHECK(mouse_x(w) == 25 && mouse_y(w) == 26 && mouse_button_down(w, MOUSE_LEFT));
    window_destroy(w);
}

/* ---- focus ---- */

static void test_focus_loss(void)
{
    PlatformWindow *w = make();
    Frame f;

    /* on MANUAL the program holds them: the loss is an event, and lets go of nothing */
    window_set_input_source(w, INPUT_SOURCE_MANUAL);
    window_inject_mouse_move(w, 5, 6);
    window_inject_mouse_button(w, MOUSE_LEFT, true);
    window_inject_key(w, KEY_A, true, 0);
    frame(w, &f);
    focus(w, false);
    frame(w, &f);
    CHECK(count(&f, EVENT_WINDOW_FOCUS) == 1 && f.n == 1);
    CHECK(mouse_button_down(w, MOUSE_LEFT) && key_down(w, KEY_A));
    CHECK(!mouse_button_released(w, MOUSE_LEFT) && !key_released(w, KEY_A));
    focus(w, true);
    window_inject_mouse_button(w, MOUSE_LEFT, false);
    window_inject_key(w, KEY_A, false, 0);
    frame(w, &f);
    CHECK(!mouse_button_down(w, MOUSE_LEFT) && !key_down(w, KEY_A));
    CHECK(mouse_button_released(w, MOUSE_LEFT) && key_released(w, KEY_A));

    /* held through a loss of focus, it is the switch back that lets it go */
    window_inject_mouse_button(w, MOUSE_LEFT, true);
    frame(w, &f);
    focus(w, false);
    frame(w, &f);
    CHECK(mouse_button_down(w, MOUSE_LEFT));
    window_set_input_source(w, INPUT_SOURCE_SYSTEM);
    frame(w, &f);
    CHECK(!mouse_button_down(w, MOUSE_LEFT));

    /* on SYSTEM it is as it was: the buttons go, with their events, before the loss */
    focus(w, true);
    fake_mouse_button(w, MOUSE_RIGHT, true);
    fake_key(w, KEY_B, true, false);
    frame(w, &f);
    focus(w, false);
    frame(w, &f);
    CHECK(!mouse_button_down(w, MOUSE_RIGHT) && !key_down(w, KEY_B));
    CHECK(button_events(&f, MOUSE_RIGHT, false) == 1);
    CHECK(find(&f, EVENT_MOUSE_BUTTON) < find(&f, EVENT_WINDOW_FOCUS));
    window_destroy(w);
}

/* ---- files dropped ---- */

static void test_inject_drop(void)
{
    PlatformWindow *w = make();
    Frame f;
    window_set_input_source(w, INPUT_SOURCE_MANUAL);

    char a[32], b[32];
    snprintf(a, sizeof a, "/tmp/one.png");
    snprintf(b, sizeof b, "/tmp/dir/two words.txt");
    const char *paths[] = {a, b};
    CHECK(window_inject_drop(w, paths, 2));
    memset(a, 'x', sizeof a - 1); /* the caller's strings are not kept */
    memset(b, 'y', sizeof b - 1);
    frame(w, &f);
    CHECK(f.n == 1 && f.e[0].type == EVENT_WINDOW_DROP && f.e[0].data.drop.count == 2);
    const char **got = f.e[0].data.drop.paths;
    CHECK(got && strcmp(got[0], "/tmp/one.png") == 0 && strcmp(got[1], "/tmp/dir/two words.txt") == 0);

    /* they live as a real drop's do: the next frames, and until the next drop */
    frame(w, &f);
    CHECK(strcmp(got[0], "/tmp/one.png") == 0 && strcmp(got[1], "/tmp/dir/two words.txt") == 0);
    const char *again[] = {"/tmp/three"};
    CHECK(window_inject_drop(w, again, 1));
    CHECK(window_inject_drop(w, again, 1)); /* two in one frame: both come, and the first one's paths end with the second */
    frame(w, &f);
    CHECK(count(&f, EVENT_WINDOW_DROP) == 2);
    CHECK(f.e[1].data.drop.count == 1 && strcmp(f.e[1].data.drop.paths[0], "/tmp/three") == 0);

    /* none of it leaks: queued and never delivered, delivered and kept, then the window goes */
    CHECK(window_inject_drop(w, again, 1));
    window_destroy(w);
    PlatformWindow *w2 = make();
    window_set_input_source(w2, INPUT_SOURCE_MANUAL);
    CHECK(window_inject_drop(w2, again, 1));
    CHECK(window_inject_text(w2, "queued, never delivered"));
    window_set_input_source(w2, INPUT_SOURCE_SYSTEM); /* drops what was queued */
    window_set_input_source(w2, INPUT_SOURCE_MANUAL);
    CHECK(window_inject_drop(w2, again, 1));
    frame(w2, &f);
    CHECK(window_inject_drop(w2, again, 1));
    window_destroy(w2);
}

/* ---- the loop wakes ---- */

static double now(void)
{
    return time_seconds();
}

static void test_wait_returns(void)
{
    PlatformWindow *w = make();
    Frame f;
    window_set_input_source(w, INPUT_SOURCE_MANUAL);
    frame(w, &f);
    CHECK(!platform_wait_events(0.02));

    double t0 = now();
    CHECK(window_inject_mouse_move(w, 1, 2));
    CHECK(platform_wait_events(5.0));
    CHECK(now() - t0 < 0.05);
    for (int i = 0; i < 3; i++) /* the wait does not take it */
    {
        t0 = now();
        CHECK(platform_wait_events(5.0));
        CHECK(now() - t0 < 0.05);
    }
    frame(w, &f);
    CHECK(mouse_x(w) == 1 && f.n == 1);
    CHECK(!platform_wait_events(0.02)); /* delivered: nothing to wait for */

    /* each kind of event wakes it */
    for (int k = 0; k < 7; k++)
    {
        const char *paths[] = {"/tmp/p"};
        switch (k)
        {
        case 0:
            window_inject_mouse_move(w, 3, 4);
            break;
        case 1:
            window_inject_mouse_button(w, MOUSE_LEFT, true);
            break;
        case 2:
            window_inject_wheel(w, 0, 1);
            break;
        case 3:
            window_inject_key(w, KEY_A, true, 0);
            break;
        case 4:
            window_inject_char(w, 'a');
            break;
        case 5:
            window_inject_text(w, "ab");
            break;
        default:
            window_inject_drop(w, paths, 1);
            break;
        }
        t0 = now();
        CHECK(platform_wait_events(5.0));
        CHECK(now() - t0 < 0.05);
        frame(w, &f);
        CHECK(f.n > 0);
    }
    window_destroy(w);
}

typedef struct
{
    int frames;
    double second_at;
    bool key_in_second;
} Loop;

static void loop_frame(PlatformWindow *w, void *user)
{
    Loop *l = user;
    l->frames++;
    if (l->frames == 1)
    {
        window_inject_key(w, KEY_X, true, 0);
        app_request_frame_at(time_seconds() + 3.0); /* if the injection does not wake the loop, this does, late */
        return;
    }
    l->second_at = time_seconds();
    l->key_in_second = key_pressed(w, KEY_X);
    window_set_should_close(w, true);
}

static void test_app_run_events(void)
{
    PlatformWindow *w = make();
    window_set_input_source(w, INPUT_SOURCE_MANUAL);
    Loop l = {0};
    double t0 = now();
    app_run_events(w, loop_frame, &l);
    CHECK(l.frames == 2 && l.key_in_second);
    CHECK(l.second_at - t0 < 1.0); /* the injection ran a frame at once, not the deadline in three seconds */
    window_destroy(w);
}

int main(void)
{
    if (!platform_init())
    {
        printf("platform_init failed\n");
        return 1;
    }
    test_system_default();
    test_manual_drops_the_system();
    test_inject_pointer_and_wheel();
    test_inject_keys_and_text();
    test_inject_text_edit();
    test_inject_bad_arguments();
    test_inject_through_the_hook_and_emulation();
    test_window_events_pass();
    test_switch_releases();
    test_switch_lets_go_of_fingers();
    test_focus_loss();
    test_inject_drop();
    test_wait_returns();
    test_app_run_events();
    platform_shutdown();
    printf("%d passed, %d failed\n", g_pass, g_fail);
    return g_fail != 0;
}
