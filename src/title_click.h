#pragma once
/* The double press on a title bar of the application's own (window_set_hit_test, HIT_DRAG). The first press starts a drag,
   which the window manager runs, so its release is never seen: only the presses are counted. */
#include <stdbool.h>
#include <stdint.h>

#define TITLE_CLICK_MS 400u
#define TITLE_CLICK_SLOP 5 /* window units between the two presses */

typedef struct
{
    bool armed;
    uint32_t time; /* ms, of the event; it wraps */
    int x, y;
} TitleClick;

/* A press on the title bar; true when it is the second of a double press. The third starts a new pair. */
static inline bool title_click_press(TitleClick *c, uint32_t time, int x, int y)
{
    int dx = x - c->x, dy = y - c->y;
    if (c->armed && time - c->time < TITLE_CLICK_MS && dx >= -TITLE_CLICK_SLOP && dx <= TITLE_CLICK_SLOP &&
        dy >= -TITLE_CLICK_SLOP && dy <= TITLE_CLICK_SLOP)
    {
        c->armed = false;
        return true;
    }
    c->armed = true;
    c->time = time;
    c->x = x;
    c->y = y;
    return false;
}

static inline void title_click_cancel(TitleClick *c)
{
    c->armed = false;
}
