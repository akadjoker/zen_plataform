/*
 * test_clipboard_wayland.c - the CLIPBOARD of the Wayland backend (wl_data_device), against the test compositor of
 * test_input_wayland.c (included below, its main renamed), which relays the selection between its clients, and a second
 * client, tests/wl_peer.h, that plays "another program": it reads what the library sets and sets what the library reads,
 * and can be hostile (a byte every 200 ms, the pipe closed half way, the pipe never closed, dead in the middle; a reader
 * that never reads). The selection events (EVENT_SELECTION_LOST, clipboard_owns) for CLIPBOARD and PRIMARY are here too.
 * Run with an argument it does one section on its own: "nodata" is a compositor with no data device manager.
 * Skips (77) when a piece is missing. Best under ASan (tools/check.sh wayland).
 */
#define main wayland_input_main
#include "test_input_wayland.c"
#undef main

#include "wl_peer.h"

#include <dirent.h>

static int open_fds(void)
{
    int n = 0;
    DIR *d = opendir("/proc/self/fd");
    if (!d)
        return -1;
    while (readdir(d))
        n++;
    closedir(d);
    return n;
}

static double now_sec(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

/* clipboard_set has no result: this one says whether the text was taken (NULL gives the clipboard up) */
static bool set_text(const char *t)
{
    return t ? clipboard_set_data(CLIPBOARD_TEXT, t, strlen(t)) : clipboard_set_items(NULL, 0);
}

static void section(const char *name)
{
    printf("== %s\n", name);
    fflush(stdout);
}

static char *text_of(size_t n)
{
    char *p = malloc(n + 1);
    for (size_t i = 0; i < n; i++)
        p[i] = (char)('a' + (i * 7 + i / 26) % 26);
    p[n] = '\0';
    return p;
}

/* A frame, after sleeping until the compositor, the peer's pipes or a deadline have something: what a program with an event
   loop does, and what serves the readers of what we offer. */
static void spin(PlatformWindow *w)
{
    platform_wait_events(0.002);
    frame(w);
}

/* the longest a frame took while waiting, in ms (for the tests that say a stuck reader must not stop the loop) */
static double g_worst_frame_ms;

static bool wait_peer_gen(PlatformWindow *w, int gen0, int ms)
{
    const double end = now_sec() + ms / 1000.0;
    while (now_sec() < end)
    {
        spin(w);
        if (peer_gen() != gen0)
            return true;
    }
    return false;
}

static bool wait_read(PlatformWindow *w, int ms)
{
    const double end = now_sec() + ms / 1000.0;
    g_worst_frame_ms = 0;
    while (now_sec() < end)
    {
        double t0 = now_sec();
        spin(w);
        double took = (now_sec() - t0) * 1000.0;
        if (took > g_worst_frame_ms)
            g_worst_frame_ms = took;
        if (peer_read_done())
            return true;
    }
    return false;
}

/* the peer reads a type of what we offer: the bytes it got, in a malloc'd buffer */
static uint8_t *peer_fetch(PlatformWindow *w, const char *mime, size_t *len, int ms)
{
    *len = 0;
    if (!peer_read_begin(mime, PEER_READ_NORMAL) || !wait_read(w, ms))
        return NULL;
    return peer_take_result(len);
}

/* the peer has the selection and we wait until it shows up on this side: the compositor sends it when the focus is there */
static bool wait_has(PlatformWindow *w, const char *mime, int ms)
{
    const double end = now_sec() + ms / 1000.0;
    while (now_sec() < end)
    {
        spin(w);
        if (clipboard_has_data(mime))
            return true;
    }
    return false;
}

static void focus(PlatformWindow *w)
{
    cmd(CMD_KB_ENTER, 0, 0, 0, 0);
    tap(EV_A); /* a key press: the serial a selection is taken on */
    CHECK(settle(w));
}

static void test_we_set(PlatformWindow *w)
{
    section("we set text: the other program reads each type");
    focus(w);
    int g0 = peer_gen();
    set_text("ol\xC3\xA1 zen \xE2\x82\xAC");
    CHECK(wait_peer_gen(w, g0, 3000));
    static const char *const names[] = {"text/plain;charset=utf-8", "text/plain", "UTF8_STRING", "TEXT", "STRING"};
    for (int i = 0; i < 5; i++)
        CHECK(peer_sees(names[i]));
    CHECK(!peer_sees("image/png"));
    CHECK(S.d_sets >= 1 && S.d_serial != 0);

    for (int i = 0; i < 4; i++)
    {
        size_t n;
        uint8_t *got = peer_fetch(w, names[i], &n, 3000);
        CHECK(got && n == strlen("ol\xC3\xA1 zen \xE2\x82\xAC") && memcmp(got, "ol\xC3\xA1 zen \xE2\x82\xAC", n) == 0);
        free(got);
    }
    size_t n;
    uint8_t *got = peer_fetch(w, "STRING", &n, 3000); /* Latin-1: the euro sign does not fit */
    CHECK(got && n == 9 && memcmp(got, "ol\xE1 zen ?", 9) == 0);
    free(got);
    got = peer_fetch(w, "image/png", &n, 3000); /* not offered: the pipe is closed at once */
    CHECK(got && n == 0);
    free(got);
    CHECK(strcmp(clipboard_get(), "ol\xC3\xA1 zen \xE2\x82\xAC") == 0); /* ours: no round trip */
    CHECK(clipboard_has_data(CLIPBOARD_TEXT));
    CHECK(!clipboard_has_data(CLIPBOARD_PNG));
}

static void test_we_set_items(PlatformWindow *w)
{
    section("we set an image, a URI list, a custom type: the other program reads each");
    focus(w);
    Framebuffer fb;
    CHECK(framebuffer_alloc(&fb, 8, 6));
    for (int y = 0; y < 6; y++)
        for (int x = 0; x < 8; x++)
            fb.pixels[y * fb.stride + x] = 0xFF000000u | (uint32_t)(x * 30) << 16 | (uint32_t)(y * 40) << 8 | (uint32_t)(x + y);
    int g0 = peer_gen();
    CHECK(clipboard_set_image(&fb));
    CHECK(wait_peer_gen(w, g0, 3000));
    CHECK(peer_sees("image/png") && !peer_sees("UTF8_STRING"));
    size_t png_n;
    uint8_t *png = peer_fetch(w, "image/png", &png_n, 3000);
    CHECK(png && png_n > 8 && memcmp(png, "\x89PNG\r\n\x1a\n", 8) == 0);
    Framebuffer back;
    CHECK(clipboard_get_image(&back) && back.width == 8 && back.height == 6);
    CHECK(back.pixels && back.pixels[3 * back.stride + 4] == fb.pixels[3 * fb.stride + 4]);
    framebuffer_free(&back);

    /* several representations of one content, with bytes that are not text */
    uint8_t blob[300];
    for (int i = 0; i < 300; i++)
        blob[i] = (uint8_t)(i * 13);
    const char *uris = "file:///tmp/a%20b.txt\r\nfile:///tmp/c.txt\r\n";
    ClipboardItem items[] = {{CLIPBOARD_TEXT, "two files", 9},
                             {CLIPBOARD_URIS, uris, strlen(uris)},
                             {"application/x-zen-test", blob, sizeof blob},
                             {CLIPBOARD_PNG, png, png_n}};
    g0 = peer_gen();
    CHECK(clipboard_set_items(items, 4));
    CHECK(wait_peer_gen(w, g0, 3000));
    CHECK(peer_sees("text/uri-list") && peer_sees("application/x-zen-test") && peer_sees("image/png") && peer_sees("UTF8_STRING"));
    size_t n;
    uint8_t *got = peer_fetch(w, "text/uri-list", &n, 3000);
    CHECK(got && n == strlen(uris) && memcmp(got, uris, n) == 0);
    free(got);
    got = peer_fetch(w, "application/x-zen-test", &n, 3000);
    CHECK(got && n == sizeof blob && memcmp(got, blob, n) == 0);
    free(got);
    got = peer_fetch(w, "image/png", &n, 3000);
    CHECK(got && n == png_n && memcmp(got, png, n) == 0);
    free(got);
    CHECK(clipboard_has_data(CLIPBOARD_URIS) && clipboard_has_data("application/x-zen-test") && clipboard_has_data(CLIPBOARD_PNG));
    size_t own_n;
    void *own = clipboard_get_data("application/x-zen-test", &own_n);
    CHECK(own && own_n == sizeof blob && memcmp(own, blob, own_n) == 0);
    fs_free(own);
    free(png);
    framebuffer_free(&fb);

    /* the extremes of the API: nothing, empty data, too many items, a type name too long, a bad item */
    CHECK(clipboard_set_items(NULL, 0)); /* a clear */
    CHECK(clipboard_set_data("application/x-empty", "", 0));
    CHECK(clipboard_has_data("application/x-empty"));
    char longname[400];
    memset(longname, 'x', sizeof longname - 1);
    longname[sizeof longname - 1] = 0;
    platform_clear_error();
    CHECK(!clipboard_set_data(longname, "x", 1));
    CHECK(platform_get_error()[0] != '\0');
    ClipboardItem many[12];
    for (int i = 0; i < 12; i++)
        many[i] = (ClipboardItem){"application/x-many", "m", 1};
    CHECK(clipboard_set_items(many, 12)); /* the first eight are carried, as on X11 */
    CHECK(clipboard_set_items(NULL, 0));
}

static uint8_t *make_png(PlatformWindow *w, size_t *n, Framebuffer *keep)
{
    /* PNG bytes by way of our own encoder: set the image, read it back through the peer */
    CHECK(framebuffer_alloc(keep, 5, 4));
    for (int i = 0; i < 20; i++)
        keep->pixels[(i / 5) * keep->stride + i % 5] = 0xFF102030u + (uint32_t)i * 0x010101u;
    int g0 = peer_gen();
    CHECK(clipboard_set_image(keep));
    CHECK(wait_peer_gen(w, g0, 3000));
    return peer_fetch(w, "image/png", n, 3000);
}

static void test_peer_sets(PlatformWindow *w)
{
    section("the other program sets: we read each type");
    focus(w);
    size_t png_n;
    Framebuffer fb;
    uint8_t *png = make_png(w, &png_n, &fb);
    CHECK(png && png_n > 8);

    uint8_t blob[200];
    for (int i = 0; i < 200; i++)
        blob[i] = (uint8_t)(255 - i);
    const char *uris = "file:///home/x/a.txt\r\n";
    PeerItem items[] = {{"text/plain;charset=utf-8", "pass\xC3\xA9 \xE2\x82\xAC", 10},
                        {"image/png", png, png_n},
                        {"text/uri-list", uris, strlen(uris)},
                        {"application/x-zen-test", blob, sizeof blob}};
    CHECK(peer_set(items, 4, PEER_SERVE_NORMAL));
    CHECK(wait_has(w, "application/x-zen-test", 3000));
    CHECK(clipboard_has_data(CLIPBOARD_TEXT) && clipboard_has_data(CLIPBOARD_PNG) && clipboard_has_data(CLIPBOARD_URIS));
    CHECK(!clipboard_has_data("application/x-absent"));
    CHECK(strcmp(clipboard_get(), "pass\xC3\xA9 \xE2\x82\xAC") == 0);
    size_t n;
    void *got = clipboard_get_data(CLIPBOARD_URIS, &n);
    CHECK(got && n == strlen(uris) && memcmp(got, uris, n) == 0);
    fs_free(got);
    got = clipboard_get_data("application/x-zen-test", &n);
    CHECK(got && n == sizeof blob && memcmp(got, blob, n) == 0);
    fs_free(got);
    CHECK(clipboard_get_data("application/x-absent", &n) == NULL && n == 0);
    Framebuffer back;
    CHECK(clipboard_get_image(&back) && back.width == 5 && back.height == 4 && back.pixels[2 * back.stride + 3] == fb.pixels[2 * fb.stride + 3]);
    framebuffer_free(&back);
    CHECK(!clipboard_owns(SELECTION_CLIPBOARD)); /* it is theirs */

    /* the text types an owner may list: the best of them is read, STRING is Latin-1, a charset we do not read is not text */
    CHECK(peer_set_text("STRING", "caf\xE9", 4, PEER_SERVE_NORMAL));
    CHECK(wait_has(w, CLIPBOARD_TEXT, 3000));
    CHECK(strcmp(clipboard_get(), "caf\xC3\xA9") == 0);
    CHECK(peer_set_text("text/plain", "plain", 5, PEER_SERVE_NORMAL));
    spin(w);
    CHECK(wait_has(w, CLIPBOARD_TEXT, 3000) && strcmp(clipboard_get(), "plain") == 0);
    CHECK(peer_set_text("UTF8_STRING", "u8", 2, PEER_SERVE_NORMAL));
    CHECK(wait_has(w, CLIPBOARD_TEXT, 3000) && strcmp(clipboard_get(), "u8") == 0);
    CHECK(peer_set_text("text/plain;charset=iso-8859-1", "latin", 5, PEER_SERVE_NORMAL));
    for (int i = 0; i < 100; i++)
        spin(w);
    CHECK(!clipboard_has_data(CLIPBOARD_TEXT) && strcmp(clipboard_get(), "") == 0);
    free(png);
    framebuffer_free(&fb);
    CHECK(peer_clear());
    for (int i = 0; i < 50; i++)
        spin(w);
    CHECK(strcmp(clipboard_get(), "") == 0 && !clipboard_has_data(CLIPBOARD_TEXT));
}

static void test_big(PlatformWindow *w)
{
    section("8 MB of text both ways");
    focus(w);
    const size_t N = 8u << 20;
    char *big = text_of(N);
    int g0 = peer_gen();
    double t0 = now_sec();
    set_text(big);
    CHECK(wait_peer_gen(w, g0, 3000));
    size_t n;
    uint8_t *got = peer_fetch(w, "text/plain;charset=utf-8", &n, 20000);
    printf("  the other program read 8 MB from us in %.2f s\n", now_sec() - t0);
    CHECK(got && n == N && memcmp(got, big, N) == 0);
    free(got);

    CHECK(peer_set_text("text/plain;charset=utf-8", big, N, PEER_SERVE_NORMAL));
    CHECK(wait_has(w, CLIPBOARD_TEXT, 3000));
    t0 = now_sec();
    const char *ours = clipboard_get();
    printf("  we read 8 MB from the other program in %.2f s\n", now_sec() - t0);
    CHECK(strlen(ours) == N && memcmp(ours, big, N) == 0);
    free(big);
    CHECK(peer_clear());
}

static void test_reader_never_reads(PlatformWindow *w)
{
    section("a reader that never reads (the loop is not held up, the transfer is given up at its deadline)");
    focus(w);
    const size_t N = 100000; /* more than a pipe holds (64 KB): the rest waits for a reader that does not come */
    char *text = text_of(N);
    int g0 = peer_gen();
    set_text(text);
    CHECK(wait_peer_gen(w, g0, 3000));
    const int fds0 = open_fds();
    CHECK(peer_read_begin("UTF8_STRING", PEER_READ_NEVER));
    double worst = 0;
    int frames = 0;
    const double t0 = now_sec();
    double hang_up = 0;
    /* the deadline is 10 s and 4 ms per KB: 10.4 s here */
    while (now_sec() - t0 < 13.0)
    {
        double f0 = now_sec();
        spin(w);
        frames++;
        double took = (now_sec() - f0) * 1000.0;
        if (took > worst)
            worst = took;
        pthread_mutex_lock(&P.m);
        if (P.read_hup && hang_up == 0)
            hang_up = now_sec() - t0;
        pthread_mutex_unlock(&P.m);
    }
    printf("  %d frames while a reader held its pipe; the slowest %.1f ms; our side closed after %.2f s\n", frames, worst, hang_up);
    CHECK(worst < 100.0);
    CHECK(hang_up > 9.0 && hang_up < 12.5);
    CHECK(open_fds() <= fds0); /* the transfer's pipe is closed */
    /* the content is still on offer and the next reader gets all of it */
    size_t n;
    uint8_t *got = peer_fetch(w, "UTF8_STRING", &n, 5000);
    CHECK(got && n == N && memcmp(got, text, N) == 0);
    free(got);

    /* a reader that closes its end at once: the write fails with EPIPE, and no SIGPIPE reaches the program */
    CHECK(peer_read_begin("UTF8_STRING", PEER_READ_CLOSE));
    for (int i = 0; i < 50; i++)
        spin(w);
    got = peer_fetch(w, "UTF8_STRING", &n, 5000);
    CHECK(got && n == N);
    free(got);
    free(text);
    CHECK(open_fds() <= fds0);
}

static void test_owner_hostile(PlatformWindow *w)
{
    section("an owner that drips a byte every 200 ms, closes early, holds the pipe, dies");
    focus(w);
    /* slow but alive: ten bytes in two seconds */
    CHECK(peer_set_text("text/plain;charset=utf-8", "0123456789", 10, PEER_SERVE_DRIP));
    CHECK(wait_has(w, CLIPBOARD_TEXT, 3000));
    double t0 = now_sec();
    CHECK(strcmp(clipboard_get(), "0123456789") == 0);
    double took = now_sec() - t0;
    printf("  ten bytes at 200 ms each: %.2f s\n", took);
    CHECK(took > 1.5 && took < 4.0);
    CHECK(peer_release());

    /* too slow: 60 bytes would take 12 s, the transfer has 10 s; it gives up, and does not ask again at once */
    char sixty[61];
    memset(sixty, 'z', 60);
    sixty[60] = 0;
    CHECK(peer_set_text("text/plain;charset=utf-8", sixty, 60, PEER_SERVE_DRIP));
    CHECK(wait_has(w, CLIPBOARD_TEXT, 3000));
    t0 = now_sec();
    CHECK(strcmp(clipboard_get(), "") == 0);
    took = now_sec() - t0;
    double t1 = now_sec();
    CHECK(strcmp(clipboard_get(), "") == 0);
    CHECK(!clipboard_has_data("image/png"));
    double again = now_sec() - t1;
    printf("  an owner that drips 60 bytes: gave up after %.2f s, asked again: %.3f s\n", took, again);
    CHECK(took > 9.0 && took < 13.0);
    CHECK(again < 0.2);
    CHECK(peer_release());

    /* an owner that never writes and never closes: one second per step, then it is left alone for a while */
    CHECK(peer_set_text("text/plain;charset=utf-8", "never", 5, PEER_SERVE_HOLD));
    CHECK(wait_has(w, CLIPBOARD_TEXT, 3000));
    t0 = now_sec();
    CHECK(strcmp(clipboard_get(), "") == 0);
    took = now_sec() - t0;
    t1 = now_sec();
    CHECK(strcmp(clipboard_get(), "") == 0);
    CHECK(now_sec() - t1 < 0.2);
    CHECK(took > 0.5 && took < 4.0);
    CHECK(peer_release());

    /* an owner that closes the pipe half way: what arrived is what we get (the protocol cannot say it was cut) */
    char *half = text_of(2000);
    CHECK(peer_set_text("text/plain;charset=utf-8", half, 2000, PEER_SERVE_EARLY_CLOSE));
    CHECK(wait_has(w, CLIPBOARD_TEXT, 3000));
    const char *got = clipboard_get();
    CHECK(strlen(got) == 1000 && memcmp(got, half, 1000) == 0);
    free(half);

    /* a PNG that was cut fails to decode, with an error and no crash */
    size_t png_n;
    Framebuffer fb;
    uint8_t *png = make_png(w, &png_n, &fb);
    CHECK(png && peer_set_text("image/png", png, png_n, PEER_SERVE_EARLY_CLOSE));
    CHECK(wait_has(w, CLIPBOARD_PNG, 3000));
    Framebuffer back;
    platform_clear_error();
    CHECK(!clipboard_get_image(&back));
    CHECK(platform_get_error()[0] != '\0');
    free(png);
    framebuffer_free(&fb);

    /* an owner that dies in the middle: its pipe and its connection close, the selection goes, and we neither hang nor crash */
    char *quarter = text_of(1u << 20);
    CHECK(peer_set_text("text/plain;charset=utf-8", quarter, 1u << 20, PEER_SERVE_DIE));
    CHECK(wait_has(w, CLIPBOARD_TEXT, 3000));
    t0 = now_sec();
    got = clipboard_get();
    printf("  an owner that died after %zu of %u bytes: read returned in %.2f s\n", strlen(got), 1u << 20, now_sec() - t0);
    CHECK(now_sec() - t0 < 5.0 && strlen(got) <= (1u << 20));
    free(quarter);
    for (int i = 0; i < 100; i++)
        spin(w);
    CHECK(strcmp(clipboard_get(), "") == 0 && !clipboard_has_data(CLIPBOARD_TEXT)); /* the compositor dropped the selection */
    peer_stop();
    CHECK(peer_start());
}

typedef struct
{
    int ms;
    char text[16];
} Later;

static void *peer_set_later(void *arg)
{
    Later *l = arg;
    usleep((useconds_t)l->ms * 1000);
    peer_set_text("text/plain;charset=utf-8", l->text, strlen(l->text), PEER_SERVE_NORMAL);
    return NULL;
}

static void test_replaced_in_flight(PlatformWindow *w)
{
    section("the selection is replaced while a read is in flight");
    focus(w);
    CHECK(peer_set_text("text/plain;charset=utf-8", "abcdefghijklmnopqrst", 20, PEER_SERVE_DRIP));
    CHECK(wait_has(w, CLIPBOARD_TEXT, 3000));
    Later later = {600, "replaced"};
    pthread_t t;
    CHECK(pthread_create(&t, NULL, peer_set_later, &later) == 0);
    const double t0 = now_sec();
    const char *got = clipboard_get(); /* four seconds of drip; the other owner takes over after 0.6 s */
    printf("  read in flight while the owner was replaced: %zu bytes after %.2f s\n", strlen(got), now_sec() - t0);
    CHECK(strcmp(got, "abcdefghijklmnopqrst") == 0 || strcmp(got, "") == 0); /* the whole old one or nothing, never a mix */
    pthread_join(t, NULL);
    CHECK(peer_release());
    CHECK(wait_has(w, CLIPBOARD_TEXT, 3000));
    for (int i = 0; i < 20; i++)
        spin(w);
    CHECK(strcmp(clipboard_get(), "replaced") == 0);
    CHECK(peer_clear());
}

static void test_no_focus(PlatformWindow *w)
{
    section("a set without the keyboard focus");
    CHECK(peer_clear());
    cmd(CMD_KB_LEAVE, 0, 0, 0, 0);
    CHECK(settle(w));
    int ignored = S.d_ignored, sets = S.d_sets;
    CHECK(set_text("no focus, ignored")); /* the call cannot know: the protocol has no answer */
    CHECK(settle(w));
    CHECK(S.d_ignored == ignored + 1 && S.d_sets == sets);
    CHECK(strcmp(clipboard_get(), "no focus, ignored") == 0); /* the platform keeps its own copy */
    CHECK(peer_type_count() <= 0);                              /* the other program sees nothing */

    /* the compositor that cancels the source instead: the loss is told, and the content is gone */
    S.d_reject = 2;
    reset();
    CHECK(set_text("no focus, cancelled"));
    CHECK(settle(w));
    CHECK(count(EVENT_SELECTION_LOST) == 1 && nth(EVENT_SELECTION_LOST, 0)->w == SELECTION_CLIPBOARD);
    CHECK(!clipboard_owns(SELECTION_CLIPBOARD));
    CHECK(strcmp(clipboard_get(), "") == 0);
    S.d_reject = 1;

    /* with the focus and a key press it is taken */
    focus(w);
    int g0 = peer_gen();
    CHECK(set_text("with focus"));
    CHECK(wait_peer_gen(w, g0, 3000));
    CHECK(peer_sees("UTF8_STRING") && clipboard_owns(SELECTION_CLIPBOARD));
    CHECK(set_text(NULL));
    CHECK(settle(w));
}

static void test_events(PlatformWindow *w)
{
    section("EVENT_SELECTION_LOST and clipboard_owns: CLIPBOARD and PRIMARY apart");
    focus(w);
    CHECK(!clipboard_owns(SELECTION_CLIPBOARD) && !clipboard_owns(SELECTION_PRIMARY));
    reset();
    set_text("ours");
    CHECK(clipboard_set_primary("selected"));
    CHECK(settle(w));
    CHECK(clipboard_owns(SELECTION_CLIPBOARD) && clipboard_owns(SELECTION_PRIMARY));
    CHECK(count(EVENT_SELECTION_LOST) == 0);

    /* we replace our own content, give it up ourselves: not a loss */
    set_text("ours again");
    CHECK(clipboard_set_primary("selected again"));
    CHECK(settle(w));
    CHECK(clipboard_set_primary(NULL));
    CHECK(settle(w));
    CHECK(count(EVENT_SELECTION_LOST) == 0);
    CHECK(clipboard_owns(SELECTION_CLIPBOARD) && !clipboard_owns(SELECTION_PRIMARY));
    CHECK(clipboard_set_primary("selected a third time"));
    CHECK(settle(w));

    /* the other program takes the clipboard: one event for the clipboard, the primary selection is still ours */
    int g0 = peer_gen();
    (void)g0;
    CHECK(peer_set_text("text/plain;charset=utf-8", "theirs", 6, PEER_SERVE_NORMAL));
    for (int i = 0; i < 100; i++)
        spin(w);
    CHECK(count(EVENT_SELECTION_LOST) == 1 && nth(EVENT_SELECTION_LOST, 0)->w == SELECTION_CLIPBOARD);
    CHECK(!clipboard_owns(SELECTION_CLIPBOARD) && clipboard_owns(SELECTION_PRIMARY));
    CHECK(strcmp(clipboard_get(), "theirs") == 0);
    CHECK(strcmp(clipboard_get_primary(), "selected a third time") == 0);

    /* the primary selection is taken (the compositor plays the other program for it) */
    reset();
    set_foreign_text("their selection");
    cmd(CMD_PRIMARY_OFFER, 0, 0, 0, 0);
    for (int i = 0; i < 100; i++)
        spin(w);
    CHECK(count(EVENT_SELECTION_LOST) == 1 && nth(EVENT_SELECTION_LOST, 0)->w == SELECTION_PRIMARY);
    CHECK(!clipboard_owns(SELECTION_PRIMARY));
    CHECK(strcmp(clipboard_get(), "theirs") == 0); /* untouched */
    CHECK(strcmp(clipboard_get_primary(), "their selection") == 0);

    /* a second window hears of a loss that happens after it exists, not of one before; both windows hear each loss once */
    set_text("again ours");
    CHECK(settle(w));
    WindowConfig cfg = {.title = "second", .width = 100, .height = 80};
    PlatformWindow *w2 = window_create(&cfg);
    CHECK(w2 != NULL);
    int seen2 = 0;
    for (int i = 0; i < 20; i++)
    {
        window_begin_frame(w2);
        Event e;
        while (poll_event(w2, &e))
            seen2 += e.type == EVENT_SELECTION_LOST;
        spin(w);
    }
    CHECK(seen2 == 0);
    reset();
    CHECK(peer_set_text("text/plain;charset=utf-8", "taken", 5, PEER_SERVE_NORMAL));
    for (int i = 0; i < 100; i++)
    {
        window_begin_frame(w2);
        Event e;
        while (poll_event(w2, &e))
            seen2 += e.type == EVENT_SELECTION_LOST;
        spin(w);
    }
    CHECK(seen2 == 1 && count(EVENT_SELECTION_LOST) == 1);
    window_destroy(w2);
    CHECK(peer_clear());
    cmd(CMD_PRIMARY_DROP, 0, 0, 0, 0);
    CHECK(settle(w));
}

static void test_independent(PlatformWindow *w)
{
    section("CLIPBOARD and PRIMARY are independent");
    focus(w);
    CHECK(set_text("clip A"));
    CHECK(clipboard_set_primary("primary B"));
    CHECK(settle(w));
    CHECK(strcmp(clipboard_get(), "clip A") == 0 && strcmp(clipboard_get_primary(), "primary B") == 0);
    CHECK(S.p_sets >= 1);
    int g0 = peer_gen();
    CHECK(peer_set_text("text/plain;charset=utf-8", "clip C", 6, PEER_SERVE_NORMAL));
    CHECK(wait_peer_gen(w, g0, 3000));
    for (int i = 0; i < 50; i++)
        spin(w);
    CHECK(strcmp(clipboard_get(), "clip C") == 0 && strcmp(clipboard_get_primary(), "primary B") == 0);
    CHECK(clipboard_set_primary(NULL));
    CHECK(settle(w));
    CHECK(strcmp(clipboard_get(), "clip C") == 0 && strcmp(clipboard_get_primary(), "") == 0);
    CHECK(peer_clear());
}

static void test_cycles(PlatformWindow *w)
{
    section("a thousand set and get cycles");
    focus(w);
    int fds0 = -1;
    for (int i = 0; i < 1000; i++)
    {
        char text[64];
        snprintf(text, sizeof text, "cycle %d \xC3\xA9", i);
        if (!set_text(text) || strcmp(clipboard_get(), text) != 0)
        {
            CHECK(false);
            break;
        }
        if (i % 10 == 0)
        {
            /* the other program reads it, and sets one of its own that we read */
            int g0 = peer_gen();
            (void)g0;
            for (int k = 0; k < 20; k++)
                spin(w);
            size_t n;
            uint8_t *got = peer_fetch(w, "UTF8_STRING", &n, 3000);
            CHECK(got && n == strlen(text) && memcmp(got, text, n) == 0);
            free(got);
            CHECK(peer_set_text("text/plain;charset=utf-8", text, strlen(text), PEER_SERVE_NORMAL));
            CHECK(wait_has(w, CLIPBOARD_TEXT, 3000));
            for (int k = 0; k < 10; k++)
                spin(w);
            CHECK(strcmp(clipboard_get(), text) == 0);
            focus(w); /* a key press: the serial to take the selection back on */
        }
        if (i == 99)
            fds0 = open_fds();
    }
    int fds1 = open_fds();
    printf("  descriptors after 100 cycles %d, after 1000 %d\n", fds0, fds1);
    CHECK(fds1 <= fds0);
    CHECK(set_text(NULL));
    CHECK(settle(w));
    CHECK(peer_clear());
}

static void test_window_destroyed(PlatformWindow **pw)
{
    section("the window that took part is destroyed: the content is still served (to a program that waits for events)");
    PlatformWindow *w = *pw;
    focus(w);
    int g0 = peer_gen();
    set_text("outlives the window");
    CHECK(wait_peer_gen(w, g0, 3000));
    window_destroy(w);
    *pw = NULL;
    CHECK(peer_read_begin("UTF8_STRING", PEER_READ_NORMAL));
    const double end = now_sec() + 3.0;
    while (now_sec() < end && !peer_read_done())
        platform_wait_events(0.01); /* no window: only the wait runs the connection */
    CHECK(peer_read_done());
    size_t n;
    uint8_t *got = peer_take_result(&n);
    CHECK(got && n == strlen("outlives the window") && memcmp(got, "outlives the window", n) == 0);
    free(got);
    CHECK(clipboard_owns(SELECTION_CLIPBOARD));
    WindowConfig cfg = {.title = "again", .width = 320, .height = 240, .resizable = true};
    *pw = window_create(&cfg);
    CHECK(*pw != NULL);
    for (int i = 0; i < 20; i++)
        spin(*pw);
}

/* No data device manager in the compositor: the calls fail with an error or answer empty, and PRIMARY is independent. */
static void test_nodata(void)
{
    section("a compositor with no data device manager");
    platform_clear_error();
    CHECK(!set_text("x"));
    CHECK(platform_get_error()[0] != '\0');
    CHECK(!clipboard_set_data(CLIPBOARD_PNG, "x", 1));
    CHECK(!clipboard_has_data(CLIPBOARD_TEXT));
    CHECK(strcmp(clipboard_get(), "") == 0);
    CHECK(clipboard_get_data(CLIPBOARD_PNG, NULL) == NULL);
    CHECK(!clipboard_owns(SELECTION_CLIPBOARD));
    CHECK(clipboard_set_items(NULL, 0) || platform_get_error()[0] != '\0'); /* a clear of nothing is fine or says why not */
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    const bool nodata = argc > 1 && strcmp(argv[1], "nodata") == 0;
    S.d_advertise = !nodata;
    S.d_reject = 1;
#ifdef ZEN_WL_PRIMARY
    S.p_advertise = true;
#endif
    if (!start_compositor())
    {
        printf("SKIP the test compositor did not start\n");
        return 77;
    }
    if (!platform_init())
    {
        printf("SKIP %s\n", platform_get_error());
        return 77;
    }
    WindowConfig cfg = {.title = "test_clipboard_wayland", .width = 320, .height = 240, .resizable = true};
    PlatformWindow *w = window_create(&cfg);
    if (!w)
    {
        printf("FAIL window_create: %s\n", platform_get_error());
        return 1;
    }
    for (int i = 0; i < 20; i++)
        spin(w);

    if (nodata)
        test_nodata();
    else
    {
        if (!peer_start())
        {
            printf("SKIP the second client did not start\n");
            return 77;
        }
        /* a section name as the argument runs that one only (the ones before it that it needs are not run: it focuses itself) */
#define RUN(name, call)                                  \
    if (!argv[1] || strcmp(argv[1], name) == 0)         \
        call
        argv[1] = argc > 1 ? argv[1] : NULL;
        RUN("we_set", test_we_set(w));
        RUN("we_set_items", test_we_set_items(w));
        RUN("peer_sets", test_peer_sets(w));
        RUN("big", test_big(w));
        RUN("independent", test_independent(w));
        RUN("events", test_events(w));
        RUN("no_focus", test_no_focus(w));
        RUN("never_reads", test_reader_never_reads(w));
        RUN("replaced", test_replaced_in_flight(w));
        RUN("hostile", test_owner_hostile(w));
        RUN("cycles", test_cycles(w));
        RUN("destroyed", test_window_destroyed(&w));
        peer_stop();
    }

    if (w)
        window_destroy(w);
    platform_shutdown();
    cmd(CMD_QUIT, 0, 0, 0, 0);
    pthread_join(S.thread, NULL);
    wl_event_source_remove(S.cmd_source);
    wl_display_destroy(S.display);
    close(S.cmd[0]);
    close(S.cmd[1]);
    xkb_state_unref(S.state);
    xkb_keymap_unref(S.keymap);
    xkb_context_unref(S.xkb);
    printf("%d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
