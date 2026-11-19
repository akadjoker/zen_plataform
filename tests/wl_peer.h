/*
 * wl_peer.h - "another program" for the clipboard tests of the Wayland backend: a second client of the test compositor
 * (tests/test_input_wayland.c), with a connection and a thread of its own, that sets the selection and reads it through the
 * wl_data_device protocol the way a toolkit does. The owner can be hostile (it writes a byte every 200 ms, closes the pipe
 * half way, never closes it, dies in the middle) and the reader can be (it never reads, or closes at once). Included by the
 * tests after the compositor; it uses libwayland-client only, never the library under test.
 *
 * Everything the test thread calls is synchronous or polls a snapshot taken under a lock; the peer's thread does the protocol.
 */
#ifndef WL_PEER_H
#define WL_PEER_H

#include <wayland-client.h>

#include <poll.h>
#include <signal.h>
#include <time.h>

typedef enum
{
    PEER_SERVE_NORMAL,      /* writes it all, as fast as the reader reads */
    PEER_SERVE_DRIP,        /* one byte every 200 ms */
    PEER_SERVE_EARLY_CLOSE, /* half of it, then closes the pipe */
    PEER_SERVE_HOLD,        /* takes the pipe and never writes or closes it (until peer_release) */
    PEER_SERVE_DIE          /* half of it, then the whole program dies: the pipe and the connection close */
} PeerServe;

typedef enum
{
    PEER_READ_NORMAL, /* reads to the end */
    PEER_READ_NEVER,  /* keeps the pipe and never reads it; notes when the writer closes its end (the hang up) */
    PEER_READ_CLOSE   /* closes the pipe at once */
} PeerRead;

typedef struct
{
    const char *mime;
    const void *data;
    size_t size;
} PeerItem;

#define PEER_ITEMS 8
#define PEER_XFERS 8

typedef struct
{
    int fd;
    int mode;
    uint8_t *data; /* the transfer's own copy: the owner may replace the content while a reader is still being served */
    size_t len, off;
    double next_ms;
} PeerXfer;

enum
{
    PJ_NONE,
    PJ_SET,
    PJ_CLEAR,
    PJ_READ,
    PJ_RELEASE,
    PJ_DIE,
    PJ_QUIT
};

static struct
{
    pthread_t thread;
    bool running;
    struct wl_display *dpy;
    struct wl_registry *registry;
    struct wl_data_device_manager *manager;
    struct wl_seat *seat;
    struct wl_data_device *device;
    int cmd[2];
    pthread_mutex_t m;
    pthread_cond_t cv;

    /* test -> peer (guarded by m) */
    int job;
    struct
    {
        char *mime;
        uint8_t *data;
        size_t size;
    } job_items[PEER_ITEMS];
    int job_nitems, job_serve, job_read;
    char job_mime[128];
    uint32_t job_serial;
    bool ack;

    /* peer -> test (guarded by m): the selection as the peer sees it, and what its last read brought */
    int gen; /* every selection event */
    bool has_offer;
    char types[32][128];
    int ntypes;
    bool read_done, read_hup;
    uint8_t *read_buf;
    size_t read_len;
    double read_start_ms, read_hup_ms;
    int cancelled; /* sources of the peer the compositor cancelled */
    bool dead;     /* the connection is gone (PJ_DIE) */

    /* the peer's thread only */
    struct wl_data_offer *offer, *pending;
    char ptypes[32][128];
    int pntypes;
    struct wl_data_source *src;
    struct
    {
        char *mime;
        uint8_t *data;
        size_t size;
    } items[PEER_ITEMS];
    int nitems, serve;
    PeerXfer xf[PEER_XFERS];
    int nxf;
    int rfd, rmode;
    size_t rcap;
} P;

static double peer_now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1000.0 + (double)t.tv_nsec / 1e6;
}

/* ---- the protocol, on the peer's thread ---- */

static void peer_offer_offer(void *data, struct wl_data_offer *offer, const char *mime)
{
    (void)data, (void)offer;
    if (P.pntypes < 32)
        snprintf(P.ptypes[P.pntypes++], 128, "%s", mime);
}

static void peer_offer_unused(void) {}

static const struct wl_data_offer_listener peer_offer_listener = {
    .offer = peer_offer_offer,
    .source_actions = (void *)peer_offer_unused,
    .action = (void *)peer_offer_unused,
};

static void peer_device_data_offer(void *data, struct wl_data_device *dev, struct wl_data_offer *offer)
{
    (void)data, (void)dev;
    if (P.pending)
        wl_data_offer_destroy(P.pending);
    P.pending = offer;
    P.pntypes = 0;
    wl_data_offer_add_listener(offer, &peer_offer_listener, NULL);
}

static void peer_device_selection(void *data, struct wl_data_device *dev, struct wl_data_offer *offer)
{
    (void)data, (void)dev;
    if (P.offer && P.offer != offer)
        wl_data_offer_destroy(P.offer);
    P.offer = offer;
    if (offer == P.pending)
        P.pending = NULL;
    pthread_mutex_lock(&P.m);
    P.gen++;
    P.has_offer = offer != NULL;
    P.ntypes = offer ? P.pntypes : 0;
    for (int i = 0; i < P.ntypes; i++)
        memcpy(P.types[i], P.ptypes[i], 128);
    pthread_mutex_unlock(&P.m);
}

static const struct wl_data_device_listener peer_device_listener = {
    .data_offer = peer_device_data_offer,
    .enter = (void *)peer_offer_unused,
    .leave = (void *)peer_offer_unused,
    .motion = (void *)peer_offer_unused,
    .drop = (void *)peer_offer_unused,
    .selection = peer_device_selection,
};

static void peer_source_send(void *data, struct wl_data_source *src, const char *mime, int32_t fd)
{
    (void)data, (void)src;
    for (int i = 0; i < P.nitems; i++)
        if (strcmp(P.items[i].mime, mime) == 0 && P.nxf < PEER_XFERS)
        {
            fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
            uint8_t *copy = malloc(P.items[i].size + 1);
            memcpy(copy, P.items[i].data, P.items[i].size);
            P.xf[P.nxf++] = (PeerXfer){fd, P.serve, copy, P.items[i].size, 0, peer_now_ms()};
            return;
        }
    close(fd);
}

static void peer_source_cancelled(void *data, struct wl_data_source *src)
{
    (void)data, (void)src;
    pthread_mutex_lock(&P.m);
    P.cancelled++;
    pthread_mutex_unlock(&P.m);
    /* a hostile owner goes on with the transfers it has: each has its own copy of the data */
}

static const struct wl_data_source_listener peer_source_listener = {
    .target = (void *)peer_offer_unused,
    .send = peer_source_send,
    .cancelled = peer_source_cancelled,
    .dnd_drop_performed = (void *)peer_offer_unused,
    .dnd_finished = (void *)peer_offer_unused,
    .action = (void *)peer_offer_unused,
};

static void peer_registry_global(void *data, struct wl_registry *reg, uint32_t name, const char *iface, uint32_t version)
{
    (void)data;
    if (strcmp(iface, wl_data_device_manager_interface.name) == 0)
        P.manager = wl_registry_bind(reg, name, &wl_data_device_manager_interface, version < 3 ? version : 3);
    else if (strcmp(iface, wl_seat_interface.name) == 0 && !P.seat)
        P.seat = wl_registry_bind(reg, name, &wl_seat_interface, 1);
}

static void peer_registry_remove(void *data, struct wl_registry *reg, uint32_t name)
{
    (void)data, (void)reg, (void)name;
}

static const struct wl_registry_listener peer_registry_listener = {peer_registry_global, peer_registry_remove};

/* ---- jobs ---- */

static void peer_free_items(void)
{
    for (int i = 0; i < P.nitems; i++)
    {
        free(P.items[i].mime);
        free(P.items[i].data);
    }
    P.nitems = 0;
}

static void peer_close_xfers(void)
{
    for (int i = 0; i < P.nxf; i++)
    {
        close(P.xf[i].fd);
        free(P.xf[i].data);
    }
    P.nxf = 0;
}

static void peer_do_set(void)
{
    peer_free_items(); /* transfers under way go on: they have their own copy */
    if (P.src)
    {
        wl_data_source_destroy(P.src);
        P.src = NULL;
    }
    pthread_mutex_lock(&P.m);
    P.serve = P.job_serve;
    for (int i = 0; i < P.job_nitems; i++)
    {
        P.items[i].mime = P.job_items[i].mime;
        P.items[i].data = P.job_items[i].data;
        P.items[i].size = P.job_items[i].size;
        P.job_items[i].mime = NULL;
        P.job_items[i].data = NULL;
    }
    P.nitems = P.job_nitems;
    uint32_t serial = P.job_serial;
    pthread_mutex_unlock(&P.m);
    P.src = wl_data_device_manager_create_data_source(P.manager);
    wl_data_source_add_listener(P.src, &peer_source_listener, NULL);
    for (int i = 0; i < P.nitems; i++)
        wl_data_source_offer(P.src, P.items[i].mime);
    wl_data_device_set_selection(P.device, P.src, serial);
    wl_display_flush(P.dpy);
}

static void peer_do_clear(void)
{
    peer_free_items();
    if (P.src)
    {
        wl_data_device_set_selection(P.device, NULL, 1);
        wl_data_source_destroy(P.src);
        P.src = NULL;
    }
    else
        wl_data_device_set_selection(P.device, NULL, 1);
    wl_display_flush(P.dpy);
}

static void peer_do_read(void)
{
    if (P.rfd >= 0)
    {
        close(P.rfd);
        P.rfd = -1;
    }
    pthread_mutex_lock(&P.m);
    free(P.read_buf);
    P.read_buf = NULL;
    P.read_len = 0;
    P.rcap = 0;
    P.read_done = P.read_hup = false;
    P.read_start_ms = peer_now_ms();
    char mime[128];
    snprintf(mime, sizeof mime, "%s", P.job_mime);
    P.rmode = P.job_read;
    pthread_mutex_unlock(&P.m);
    int fds[2];
    if (!P.offer || pipe2(fds, O_CLOEXEC | O_NONBLOCK) != 0)
    {
        pthread_mutex_lock(&P.m);
        P.read_done = true;
        pthread_mutex_unlock(&P.m);
        return;
    }
    wl_data_offer_receive(P.offer, mime, fds[1]);
    wl_display_flush(P.dpy);
    close(fds[1]);
    if (P.rmode == PEER_READ_CLOSE)
    {
        close(fds[0]);
        pthread_mutex_lock(&P.m);
        P.read_done = true;
        pthread_mutex_unlock(&P.m);
        return;
    }
    P.rfd = fds[0];
    P.rcap = 0;
}

/* The program dies: what it has open closes, nothing is said to the compositor (no destroy request is sent: the proxies
   are only freed here, locally), and the connection goes. */
static void peer_die_now(void)
{
    peer_close_xfers();
    peer_free_items();
    if (P.rfd >= 0)
        close(P.rfd);
    P.rfd = -1;
    struct wl_proxy *all[] = {(struct wl_proxy *)P.src, (struct wl_proxy *)P.offer,
                              P.pending && P.pending != P.offer ? (struct wl_proxy *)P.pending : NULL,
                              (struct wl_proxy *)P.device, (struct wl_proxy *)P.manager, (struct wl_proxy *)P.seat,
                              (struct wl_proxy *)P.registry};
    for (unsigned i = 0; i < sizeof all / sizeof all[0]; i++)
        if (all[i])
            wl_proxy_destroy(all[i]);
    wl_display_disconnect(P.dpy);
    P.dpy = NULL;
    pthread_mutex_lock(&P.m);
    P.dead = true;
    pthread_mutex_unlock(&P.m);
}

/* one pass over the reader's pipe and the transfers: returns the ms until the next time something is due, or -1 */
static int peer_service(void)
{
    double next = -1;
    const double now = peer_now_ms();
    if (P.rfd >= 0)
    {
        if (P.rmode == PEER_READ_NEVER)
        {
            struct pollfd pfd = {.fd = P.rfd, .events = 0};
            poll(&pfd, 1, 0);
            if (pfd.revents & POLLHUP)
            {
                pthread_mutex_lock(&P.m);
                P.read_hup = true;
                P.read_hup_ms = now;
                P.read_done = true;
                pthread_mutex_unlock(&P.m);
                close(P.rfd);
                P.rfd = -1;
            }
            else
                next = 20;
        }
        else
        {
            char buf[65536];
            for (;;)
            {
                ssize_t n = read(P.rfd, buf, sizeof buf);
                if (n > 0)
                {
                    pthread_mutex_lock(&P.m);
                    if (P.read_len + (size_t)n + 1 > P.rcap)
                    {
                        P.rcap = (P.read_len + (size_t)n + 1) * 2;
                        P.read_buf = realloc(P.read_buf, P.rcap);
                    }
                    memcpy(P.read_buf + P.read_len, buf, (size_t)n);
                    P.read_len += (size_t)n;
                    P.read_buf[P.read_len] = 0;
                    pthread_mutex_unlock(&P.m);
                    continue;
                }
                if (n == 0 || (errno != EAGAIN && errno != EINTR))
                {
                    pthread_mutex_lock(&P.m);
                    P.read_done = true;
                    pthread_mutex_unlock(&P.m);
                    close(P.rfd);
                    P.rfd = -1;
                }
                else
                    next = 2;
                break;
            }
        }
    }
    for (int i = 0; i < P.nxf;)
    {
        PeerXfer *t = &P.xf[i];
        bool done = false;
        size_t limit = t->mode == PEER_SERVE_EARLY_CLOSE || t->mode == PEER_SERVE_DIE ? t->len / 2 : t->len;
        if (t->mode == PEER_SERVE_HOLD)
        {
            i++;
            continue;
        }
        if (t->mode == PEER_SERVE_DRIP)
        {
            if (now >= t->next_ms && t->off < t->len)
            {
                ssize_t w = write(t->fd, t->data + t->off, 1);
                if (w > 0)
                    t->off++;
                else if (w < 0 && errno != EAGAIN && errno != EINTR)
                    done = true;
                t->next_ms = now + 200;
            }
            double left = t->next_ms - now;
            if (next < 0 || left < next)
                next = left > 0 ? left : 0;
        }
        else
        {
            while (t->off < limit)
            {
                ssize_t w = write(t->fd, t->data + t->off, limit - t->off);
                if (w > 0)
                    t->off += (size_t)w;
                else if (w < 0 && errno == EINTR)
                    continue;
                else
                {
                    if (w < 0 && errno != EAGAIN)
                        done = true;
                    break;
                }
            }
            if (t->off >= limit)
                done = true;
            else if (!done && (next < 0 || next > 2))
                next = 2;
        }
        if (t->off >= t->len)
            done = true;
        if (done)
        {
            const bool die = t->mode == PEER_SERVE_DIE;
            close(t->fd);
            free(t->data);
            P.xf[i] = P.xf[--P.nxf];
            if (die)
            {
                peer_die_now();
                return -2;
            }
        }
        else
            i++;
    }
    return next < 0 ? -1 : (int)next + 1;
}

static void *peer_main(void *arg)
{
    (void)arg;
    sigset_t block;
    sigemptyset(&block);
    sigaddset(&block, SIGPIPE);
    pthread_sigmask(SIG_BLOCK, &block, NULL);
    for (;;)
    {
        int wait_ms = peer_service();
        if (wait_ms == -2)
            break; /* died */
        if (wait_ms < 0 || wait_ms > 1000)
            wait_ms = 1000;
        while (wl_display_prepare_read(P.dpy) != 0)
            wl_display_dispatch_pending(P.dpy);
        wl_display_flush(P.dpy);
        struct pollfd fds[2] = {{.fd = wl_display_get_fd(P.dpy), .events = POLLIN}, {.fd = P.cmd[0], .events = POLLIN}};
        int r = poll(fds, 2, wait_ms);
        if (r > 0 && (fds[0].revents & POLLIN))
            wl_display_read_events(P.dpy);
        else
            wl_display_cancel_read(P.dpy);
        wl_display_dispatch_pending(P.dpy);
        if (r > 0 && (fds[1].revents & POLLIN))
        {
            char c;
            while (read(P.cmd[0], &c, 1) == 1)
            {
            }
            pthread_mutex_lock(&P.m);
            int job = P.job;
            P.job = PJ_NONE;
            pthread_mutex_unlock(&P.m);
            switch (job)
            {
            case PJ_SET: peer_do_set(); break;
            case PJ_CLEAR: peer_do_clear(); break;
            case PJ_READ: peer_do_read(); break;
            case PJ_RELEASE:
                peer_close_xfers();
                break;
            case PJ_DIE:
                peer_die_now();
                pthread_mutex_lock(&P.m);
                P.ack = true;
                pthread_cond_broadcast(&P.cv);
                pthread_mutex_unlock(&P.m);
                return NULL;
            case PJ_QUIT: goto out;
            default: break;
            }
            pthread_mutex_lock(&P.m);
            P.ack = true;
            pthread_cond_broadcast(&P.cv);
            pthread_mutex_unlock(&P.m);
        }
    }
    {
        /* died from a transfer: the test thread may be waiting for an acknowledgement that will not come */
        pthread_mutex_lock(&P.m);
        P.ack = true;
        pthread_cond_broadcast(&P.cv);
        pthread_mutex_unlock(&P.m);
        return NULL;
    }
out:
    peer_close_xfers();
    peer_free_items();
    if (P.rfd >= 0)
        close(P.rfd);
    P.rfd = -1;
    if (P.src)
        wl_data_source_destroy(P.src);
    if (P.offer)
        wl_data_offer_destroy(P.offer);
    if (P.pending && P.pending != P.offer)
        wl_data_offer_destroy(P.pending);
    if (P.device)
        wl_data_device_release(P.device);
    if (P.manager)
        wl_data_device_manager_destroy(P.manager);
    if (P.seat)
        wl_seat_destroy(P.seat);
    wl_registry_destroy(P.registry);
    wl_display_flush(P.dpy);
    wl_display_disconnect(P.dpy);
    P.dpy = NULL;
    return NULL;
}

/* ---- the test thread's side ---- */

/* post a job and wait for the peer to have done it */
static bool peer_job(int job)
{
    pthread_mutex_lock(&P.m);
    P.job = job;
    P.ack = false;
    pthread_mutex_unlock(&P.m);
    char c = 1;
    if (write(P.cmd[1], &c, 1) != 1)
        return false;
    pthread_mutex_lock(&P.m);
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_sec += 10;
    while (!P.ack)
        if (pthread_cond_timedwait(&P.cv, &P.m, &until) != 0)
            break;
    bool ok = P.ack;
    pthread_mutex_unlock(&P.m);
    return ok;
}

static bool peer_start(void)
{
    memset(&P, 0, sizeof P);
    P.rfd = -1;
    pthread_mutex_init(&P.m, NULL);
    pthread_cond_init(&P.cv, NULL);
    if (pipe2(P.cmd, O_CLOEXEC | O_NONBLOCK) != 0)
        return false;
    P.dpy = wl_display_connect(NULL);
    if (!P.dpy)
        return false;
    P.registry = wl_display_get_registry(P.dpy);
    wl_registry_add_listener(P.registry, &peer_registry_listener, NULL);
    wl_display_roundtrip(P.dpy);
    if (!P.manager || !P.seat)
        return false;
    P.device = wl_data_device_manager_get_data_device(P.manager, P.seat);
    wl_data_device_add_listener(P.device, &peer_device_listener, NULL);
    wl_display_roundtrip(P.dpy);
    P.running = pthread_create(&P.thread, NULL, peer_main, NULL) == 0;
    return P.running;
}

static void peer_stop(void)
{
    if (!P.running)
        return;
    if (!P.dead)
        peer_job(PJ_QUIT);
    pthread_join(P.thread, NULL);
    P.running = false;
    close(P.cmd[0]);
    close(P.cmd[1]);
    for (int i = 0; i < PEER_ITEMS; i++)
    {
        free(P.job_items[i].mime);
        free(P.job_items[i].data);
    }
    free(P.read_buf);
    P.read_buf = NULL;
}

/* the peer takes the selection with these representations, and serves them as `serve` says */
static bool peer_set(const PeerItem *items, int n, PeerServe serve)
{
    pthread_mutex_lock(&P.m);
    for (int i = 0; i < PEER_ITEMS; i++)
    {
        free(P.job_items[i].mime);
        free(P.job_items[i].data);
        P.job_items[i].mime = NULL;
        P.job_items[i].data = NULL;
    }
    for (int i = 0; i < n && i < PEER_ITEMS; i++)
    {
        P.job_items[i].mime = strdup(items[i].mime);
        P.job_items[i].data = malloc(items[i].size + 1);
        if (items[i].size)
            memcpy(P.job_items[i].data, items[i].data, items[i].size);
        P.job_items[i].size = items[i].size;
    }
    P.job_nitems = n;
    P.job_serve = serve;
    P.job_serial = 1;
    pthread_mutex_unlock(&P.m);
    return peer_job(PJ_SET);
}

static bool peer_set_text(const char *mime, const void *data, size_t size, PeerServe serve)
{
    PeerItem it = {mime, data, size};
    return peer_set(&it, 1, serve);
}

static bool peer_clear(void)
{
    return peer_job(PJ_CLEAR);
}

static bool peer_release(void)
{
    return peer_job(PJ_RELEASE);
}

/* start reading a type of the selection the peer sees; the result is polled with peer_read_state */
static bool peer_read_begin(const char *mime, PeerRead mode)
{
    pthread_mutex_lock(&P.m);
    snprintf(P.job_mime, sizeof P.job_mime, "%s", mime);
    P.job_read = mode;
    pthread_mutex_unlock(&P.m);
    return peer_job(PJ_READ);
}

static bool peer_read_done(void)
{
    pthread_mutex_lock(&P.m);
    bool d = P.read_done;
    pthread_mutex_unlock(&P.m);
    return d;
}

/* a copy of what the read brought (NUL-terminated); size in *len */
static uint8_t *peer_take_result(size_t *len)
{
    pthread_mutex_lock(&P.m);
    uint8_t *copy = malloc(P.read_len + 1);
    if (P.read_len)
        memcpy(copy, P.read_buf, P.read_len);
    copy[P.read_len] = 0;
    *len = P.read_len;
    pthread_mutex_unlock(&P.m);
    return copy;
}

static int peer_gen(void)
{
    pthread_mutex_lock(&P.m);
    int g = P.gen;
    pthread_mutex_unlock(&P.m);
    return g;
}

/* whether the selection the peer sees lists this type */
static bool peer_sees(const char *mime)
{
    pthread_mutex_lock(&P.m);
    bool found = false;
    for (int i = 0; i < P.ntypes; i++)
        found |= strcmp(P.types[i], mime) == 0;
    pthread_mutex_unlock(&P.m);
    return found;
}

static int peer_type_count(void)
{
    pthread_mutex_lock(&P.m);
    int n = P.has_offer ? P.ntypes : -1;
    pthread_mutex_unlock(&P.m);
    return n;
}

static int peer_cancelled(void)
{
    pthread_mutex_lock(&P.m);
    int n = P.cancelled;
    pthread_mutex_unlock(&P.m);
    return n;
}

/* the peer dies: its pipes and its connection close, nothing else is said */
static void peer_die(void)
{
    peer_job(PJ_DIE);
}

#endif /* WL_PEER_H */
