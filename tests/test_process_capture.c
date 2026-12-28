/*
 * test_process_capture.c - process_spawn_capture and process_read: stdout and stderr of a child come through one
 * pipe without blocking, the output left after the child ended can still be read, and process_kill_tree ends a child
 * together with a grandchild that holds the pipe.
 */
#define _POSIX_C_SOURCE 200809L

#include "platform.h"

#include <stdio.h>
#include <string.h>

#if defined(_WIN32)
#include <windows.h>
#define SHELL "cmd.exe"
#define SHELL_FLAG "/c"
#define SLEEP_MS(ms) Sleep(ms)
#else
#include <time.h>
#define SHELL "/bin/sh"
#define SHELL_FLAG "-c"
static void sleep_ms(int ms)
{
    struct timespec ts = {ms / 1000, (long)(ms % 1000) * 1000000L};
    nanosleep(&ts, NULL);
}
#define SLEEP_MS(ms) sleep_ms(ms)
#endif

static int g_pass, g_fail;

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

/* Reads until the end (-1) or the time is up; returns the bytes read, 'ended' says whether the end came. */
static int read_all(int64_t id, char *out, int cap, int max_ms, bool *ended)
{
    int total = 0;
    *ended = false;
    for (int waited = 0; waited < max_ms; waited += 5)
    {
        char buf[512];
        for (;;)
        {
            int n = process_read(id, buf, sizeof buf);
            if (n > 0)
            {
                if (total + n < cap)
                    memcpy(out + total, buf, (size_t)n);
                total += n;
                continue;
            }
            if (n < 0)
                *ended = true;
            break;
        }
        if (*ended)
            break;
        SLEEP_MS(5);
    }
    if (total < cap)
        out[total] = 0;
    return total;
}

static bool wait_finished(int64_t id)
{
    for (int i = 0; i < 500; i++)
    {
        if (!process_is_running(id))
            return true;
        SLEEP_MS(10);
    }
    return false;
}

static void test_both_streams(void)
{
#if defined(_WIN32)
    const char *a[] = {SHELL_FLAG, "echo to_out& echo to_err 1>&2& exit /b 5"};
#else
    const char *a[] = {SHELL_FLAG, "echo to_out; echo to_err 1>&2; exit 5"};
#endif
    int64_t id = process_spawn_capture(SHELL, a, 2, NULL);
    CHECK(id > 0);
    char out[256];
    bool ended;
    read_all(id, out, sizeof out, 5000, &ended);
    CHECK(ended);
    CHECK(strstr(out, "to_out") != NULL);
    CHECK(strstr(out, "to_err") != NULL);
    CHECK(wait_finished(id));
    CHECK(process_exit_code(id) == 5);
    CHECK(process_read(id, out, sizeof out) == -1);
    CHECK(process_read(id, out, sizeof out) == -1);
}

static void test_nothing_yet(void)
{
#if !defined(_WIN32)
    const char *a[] = {SHELL_FLAG, "sleep 1; echo late"};
    int64_t id = process_spawn_capture(SHELL, a, 2, NULL);
    CHECK(id > 0);
    char buf[64];
    CHECK(process_read(id, buf, sizeof buf) == 0); /* the child is silent for now, and the call did not wait */
    char out[64];
    bool ended;
    read_all(id, out, sizeof out, 5000, &ended);
    CHECK(ended);
    CHECK(strncmp(out, "late", 4) == 0);
    CHECK(wait_finished(id));
    CHECK(process_exit_code(id) == 0);
#endif
}

static void test_output_after_exit(void)
{
#if !defined(_WIN32)
    const char *a[] = {SHELL_FLAG, "echo last; exit 0"};
    int64_t id = process_spawn_capture(SHELL, a, 2, NULL);
    CHECK(id > 0);
    CHECK(wait_finished(id)); /* ended before anybody read */
    char out[64];
    bool ended;
    read_all(id, out, sizeof out, 2000, &ended);
    CHECK(ended);
    CHECK(strncmp(out, "last", 4) == 0);
#endif
}

static void test_large_output(void)
{
#if !defined(_WIN32)
    /* more than a pipe holds (64 KiB): the child waits while nobody reads, and goes on when we do */
    const char *a[] = {SHELL_FLAG, "i=0; while [ $i -lt 20000 ]; do echo 0123456789abcdef0123456789abcdef; i=$((i+1)); done"};
    int64_t id = process_spawn_capture(SHELL, a, 2, NULL);
    CHECK(id > 0);
    static char out[1];
    bool ended;
    int total = read_all(id, out, 0, 20000, &ended);
    CHECK(ended);
    CHECK(total == 20000 * 33);
    CHECK(wait_finished(id));
    CHECK(process_exit_code(id) == 0);
#endif
}

static void test_kill_tree_with_grandchild(void)
{
#if !defined(_WIN32)
    /* the grandchild keeps the pipe open: the output does not end until the whole tree is killed */
    const char *a[] = {SHELL_FLAG, "sleep 60 & echo started; wait"};
    int64_t id = process_spawn_capture(SHELL, a, 2, NULL);
    CHECK(id > 0);
    char out[64];
    int total = 0;
    for (int i = 0; i < 500 && total < 8; i++)
    {
        int n = process_read(id, out + total, (int)sizeof out - total - 1);
        if (n > 0)
            total += n;
        else
            SLEEP_MS(10);
    }
    out[total] = 0;
    CHECK(strncmp(out, "started", 7) == 0);
    CHECK(process_is_running(id));
    bool ended;
    char more[16];
    read_all(id, more, sizeof more, 200, &ended);
    CHECK(!ended); /* still open */
    CHECK(process_kill_tree(id));
    read_all(id, more, sizeof more, 5000, &ended);
    CHECK(ended); /* the grandchild went with it, so the pipe closed */
    CHECK(!process_is_running(id));
#endif
}

static void test_working_directory(void)
{
#if !defined(_WIN32)
    const char *a[] = {SHELL_FLAG, "pwd"};
    int64_t id = process_spawn_capture(SHELL, a, 2, "/usr");
    CHECK(id > 0);
    char out[64];
    bool ended;
    read_all(id, out, sizeof out, 5000, &ended);
    CHECK(ended);
    CHECK(strncmp(out, "/usr\n", 5) == 0);
    CHECK(wait_finished(id));
    CHECK(process_exit_code(id) == 0);

    id = process_spawn_capture(SHELL, a, 2, "/nonexistent/directory");
    CHECK(id > 0);
    read_all(id, out, sizeof out, 5000, &ended);
    CHECK(ended);
    CHECK(strstr(out, "/nonexistent/directory") != NULL);
    CHECK(wait_finished(id));
    CHECK(process_exit_code(id) == 127);
#else
    const char *a[] = {SHELL_FLAG, "cd"};
    int64_t id = process_spawn_capture(SHELL, a, 2, "C:\\Windows");
    CHECK(id > 0);
    char out[64];
    bool ended;
    read_all(id, out, sizeof out, 5000, &ended);
    CHECK(ended);
    CHECK(strncmp(out, "C:\\Windows", 10) == 0);
    CHECK(process_spawn_capture(SHELL, a, 2, "C:\\nonexistent\\directory") == 0);
#endif
}

static void test_input(void)
{
#if !defined(_WIN32)
    const char *a[] = {SHELL_FLAG, "while read x; do echo got $x; done; echo over"};
    int64_t id = process_spawn_pipes(SHELL, a, 2, NULL);
    CHECK(id > 0);
    CHECK(process_write(id, "one\n", 4) == 4);
    char out[256];
    bool ended;
    read_all(id, out, sizeof out, 200, &ended);
    CHECK(!ended);
    CHECK(strcmp(out, "got one\n") == 0);
    CHECK(process_write(id, "two\n", 4) == 4);
    CHECK(process_close_input(id));
    CHECK(!process_close_input(id));
    CHECK(process_write(id, "x\n", 2) == -1);
    read_all(id, out, sizeof out, 5000, &ended);
    CHECK(ended);
    CHECK(strcmp(out, "got two\nover\n") == 0);
    CHECK(wait_finished(id));

    /* a child that does not read: the pipe fills up, and the call never waits */
    const char *b[] = {SHELL_FLAG, "sleep 60"};
    id = process_spawn_pipes(SHELL, b, 2, NULL);
    CHECK(id > 0);
    static char block[65536];
    int sent = 0, n;
    while ((n = process_write(id, block, sizeof block)) > 0)
        sent += n;
    CHECK(n == 0);
    CHECK(sent > 0);
    CHECK(process_kill_tree(id));
    CHECK(process_write(id, "x", 1) == -1);

    /* a child that closed its stdin: -1, and no SIGPIPE ends this program */
    const char *c[] = {SHELL_FLAG, "exec 0<&-; echo closed; sleep 60"};
    id = process_spawn_pipes(SHELL, c, 2, NULL);
    CHECK(id > 0);
    read_all(id, out, sizeof out, 300, &ended);
    CHECK(strcmp(out, "closed\n") == 0);
    CHECK(process_write(id, "x", 1) == -1);
    CHECK(process_kill_tree(id));

    /* no input asked for */
    const char *d[] = {SHELL_FLAG, "cat; echo end"};
    id = process_spawn_capture(SHELL, d, 2, NULL);
    CHECK(process_write(id, "x", 1) == -1);
    read_all(id, out, sizeof out, 5000, &ended);
    CHECK(strcmp(out, "end\n") == 0);
#endif
}

static void test_refusals(void)
{
    char buf[16];
    CHECK(process_read(0, buf, sizeof buf) == -1);
    CHECK(process_read(-5, buf, sizeof buf) == -1);
    CHECK(process_read(99999999, buf, sizeof buf) == -1);
    CHECK(process_spawn_capture(NULL, NULL, 0, NULL) == 0);
    CHECK(process_spawn_capture("", NULL, 0, NULL) == 0);

    /* a child of plain process_spawn has no captured output */
#if defined(_WIN32)
    const char *a[] = {SHELL_FLAG, "exit /b 0"};
#else
    const char *a[] = {SHELL_FLAG, "exit 0"};
#endif
    int64_t id = process_spawn(SHELL, a, 2, false);
    CHECK(id > 0);
    CHECK(process_read(id, buf, sizeof buf) == -1);
    CHECK(wait_finished(id));
}

int main(void)
{
    test_both_streams();
    test_nothing_yet();
    test_output_after_exit();
    test_large_output();
    test_kill_tree_with_grandchild();
    test_working_directory();
    test_input();
    test_refusals();
    printf("test_process_capture: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
