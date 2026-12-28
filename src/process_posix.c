#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L

#include "platform.h"
#include "error_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#define PROCESS_CAP 128

typedef struct
{
    pid_t pid;
    bool running;
    /* The group process_spawn made (the child's pid is its id) was last seen with a member in it. While one lives the
       system does not give the number out again (POSIX, "Process ID Reuse": a process id is not reused while a process
       group with that id exists), so the number is still ours. Once the last member is gone it can be anybody's, and
       process_kill_tree must not signal it. Set at the spawn, so it is true for every child that runs (reap_children looks
       at the records that have it, and at no other); cleared by the first look that finds the group empty. */
    bool group;
    /* process_spawn_capture: the read end of the pipe the child's stdout and stderr go to (non-blocking). capture is
       true for such a child; out_fd is -1 once the pipe was read to its end (or its record was taken over). The
       descriptor stays open after the child ends, so the output it left can still be read. */
    bool capture;
    int out_fd;
    bool input; /* process_spawn_pipes: in_fd is the write end of the child's stdin (non-blocking) while true */
    int in_fd;
    int exit_code; /* -1 when the system no longer knew the child (somebody else waited for it) */
    unsigned long order; /* when the child was started: the oldest finished record is the one that makes room */
} ProcessInfo;

static ProcessInfo g_processes[PROCESS_CAP];
static unsigned long g_started;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;

static int wait_for_pid(pid_t pid, int *status, int options, pid_t *out_pid)
{
    for (;;)
    {
        pid_t r = waitpid(pid, status, options);
        if (r != -1)
        {
            if (out_pid)
                *out_pid = r;
            return 0;
        }
        if (errno == EINTR)
            continue;
        return errno;
    }
}

/* An id as a pid, or false for one that is no pid (0, negative, wider than pid_t: a number with a bit set above the
   pid's would otherwise be read as the pid that is left of it, and end a child nobody named). */
static bool id_to_pid(int64_t id, pid_t *pid)
{
    pid_t p = (pid_t)id;
    if (id <= 0 || (int64_t)p != id)
        return false;
    *pid = p;
    return true;
}

/* A process of the group is left (a zombie counts: it still has its group). EPERM is an answer too: it is there. */
static bool group_has_members(pid_t pgid)
{
    return kill(-pgid, 0) == 0 || errno == EPERM;
}

static ProcessInfo *find_process(pid_t pid)
{
    for (int i = 0; i < PROCESS_CAP; i++)
    {
        if (g_processes[i].pid == pid)
            return &g_processes[i];
    }
    return NULL;
}

/* A slot nobody used, else the finished record that is the oldest. NULL when all PROCESS_CAP children still run. */
static ProcessInfo *free_slot(void)
{
    for (int i = 0; i < PROCESS_CAP; i++)
    {
        if (g_processes[i].pid == 0)
            return &g_processes[i];
    }
    ProcessInfo *oldest = NULL;
    for (int i = 0; i < PROCESS_CAP; i++)
    {
        if (!g_processes[i].running && (!oldest || g_processes[i].order < oldest->order))
            oldest = &g_processes[i];
    }
    return oldest;
}

static int status_to_code(int status)
{
    return WIFEXITED(status) ? WEXITSTATUS(status) : status;
}

/* Looks at one child without waiting, and records its end. */
static void poll_slot(ProcessInfo *info)
{
    if (!info->running)
        return;
    int status = 0;
    pid_t done = -1;
    int result = wait_for_pid(info->pid, &status, WNOHANG, &done);
    if (result == 0 && done == 0)
        return; /* still running */
    info->running = false;
    info->exit_code = result == 0 ? status_to_code(status) : -1;
    info->group = group_has_members(info->pid);
}

/* Every child that has ended is waited for, so one nobody asks about does not stay a zombie, and its slot can be
   given to a newer child. A finished child whose group still had members when it was waited for is looked at again, so
   the record learns when the last of them is gone. Called with the lock held, on every way into the table. */
static void reap_children(void)
{
    for (int i = 0; i < PROCESS_CAP; i++)
    {
        ProcessInfo *info = &g_processes[i];
        if (!info->group)
            continue; /* a slot nobody used, or a finished child with nobody left in its group: nothing to look at */
        if (info->running)
            poll_slot(info);
        else if (!group_has_members(info->pid))
            info->group = false;
    }
}

/* A record that is given up (taken over by a newer child, or forgotten): the pipe it still holds is closed. */
static void drop_output(ProcessInfo *info)
{
    if (info->capture && info->out_fd >= 0)
        close(info->out_fd);
    info->capture = false;
    info->out_fd = -1;
}

static void drop_input(ProcessInfo *info)
{
    if (info->input)
        close(info->in_fd);
    info->input = false;
    info->in_fd = -1;
}

/* A pipe with both ends close-on-exec and the end at 'ours' non-blocking. Called with the lock held. */
static bool make_pipe(int fd[2], int ours)
{
    if (pipe(fd) != 0)
        return false;
    int fl = fcntl(fd[ours], F_GETFL);
    if (fl >= 0 && fcntl(fd[ours], F_SETFL, fl | O_NONBLOCK) == 0 && fcntl(fd[0], F_SETFD, FD_CLOEXEC) == 0 &&
        fcntl(fd[1], F_SETFD, FD_CLOEXEC) == 0)
        return true;
    int err = errno;
    close(fd[0]);
    close(fd[1]);
    fd[0] = fd[1] = -1;
    errno = err;
    return false;
}

static void close_pipe(int fd[2])
{
    if (fd[0] >= 0)
        close(fd[0]);
    if (fd[1] >= 0)
        close(fd[1]);
}

static int64_t spawn_impl(const char *path, const char *const *args, int argc, bool capture, bool input, const char *cwd)
{
    if (!path || !path[0] || argc < 0 || (argc > 0 && !args))
    {
        error_set("invalid argument");
        return 0;
    }
    char **argv = (char **)calloc((size_t)argc + 2, sizeof *argv);
    if (!argv)
    {
        error_set("out of memory");
        return 0;
    }
    argv[0] = (char *)path;
    for (int i = 0; i < argc; i++)
        argv[i + 1] = (char *)args[i];

    pthread_mutex_lock(&g_lock);
    reap_children();
    ProcessInfo *slot = free_slot();
    if (!slot)
    {
        pthread_mutex_unlock(&g_lock);
        free(argv);
        error_set("too many child processes");
        return 0;
    }

    int pipefd[2] = {-1, -1};
    int inputfd[2] = {-1, -1};
    /* close-on-exec on both ends (pipe2 is not everywhere), so a child started later does not keep a pipe open; the lock
       is held, so no other process_spawn forks in between, and dup2 clears the flag on the copies the child uses. */
    if ((capture && !make_pipe(pipefd, 0)) || (input && !make_pipe(inputfd, 1)))
    {
        int err = errno;
        close_pipe(pipefd);
        pthread_mutex_unlock(&g_lock);
        free(argv);
        error_set("cannot make a pipe: %s", strerror(err));
        return 0;
    }

    pid_t pid = fork();
    if (pid < 0)
    {
        close_pipe(pipefd);
        close_pipe(inputfd);
        pthread_mutex_unlock(&g_lock);
        free(argv);
        error_set("cannot fork: %s", strerror(errno));
        return 0;
    }
    if (pid == 0)
    {
        setsid();
        if (capture)
        {
            if (cwd && cwd[0] && chdir(cwd) != 0)
            {
                static const char cmsg[] = "Could not enter directory: ";
                ssize_t w = write(pipefd[1], cmsg, sizeof cmsg - 1);
                w = write(pipefd[1], cwd, strlen(cwd));
                w = write(pipefd[1], "\n", 1);
                (void)w;
                _exit(127);
            }
            /* open, dup2 and close take no lock: fine in the child of a program with threads */
            int in = input ? inputfd[0] : open("/dev/null", O_RDONLY);
            if (in >= 0 && in != STDIN_FILENO)
            {
                dup2(in, STDIN_FILENO);
                close(in);
            }
            dup2(pipefd[1], STDOUT_FILENO);
            dup2(pipefd[1], STDERR_FILENO);
        }
        execvp(path, argv);
        /* The child of a program with threads has only the thread that forked, and a lock another thread held at the fork is
           held for ever: stdio must not be used here. With stderr locked by a thread of the parent (flockfile, or a printf in
           progress) fprintf never came back on macOS and the child stayed, running, until somebody killed it (glibc gives the
           child fresh stdio locks, which is why Linux did not show it). write(2) takes no lock. */
        static const char msg[] = "Could not create child process: ";
        ssize_t n = write(STDERR_FILENO, msg, sizeof msg - 1);
        n = write(STDERR_FILENO, path, strlen(path));
        n = write(STDERR_FILENO, "\n", 1);
        (void)n;
        raise(SIGKILL);
        _exit(127);
    }

    /* The system can give a pid out again once its earlier owner is gone: a record that still carries it is that
       owner's, and would hide this child (find_process takes the first match). */
    for (int i = 0; i < PROCESS_CAP; i++)
        if (&g_processes[i] != slot && g_processes[i].pid == pid)
        {
            drop_output(&g_processes[i]);
            drop_input(&g_processes[i]);
            memset(&g_processes[i], 0, sizeof g_processes[i]);
        }
    drop_output(slot);
    drop_input(slot);
    if (input)
    {
        close(inputfd[0]);
        slot->input = true;
        slot->in_fd = inputfd[1];
    }
    if (capture)
    {
        close(pipefd[1]); /* the child has its copies; the end of its output is the end of the pipe */
        slot->capture = true;
        slot->out_fd = pipefd[0];
    }
    slot->pid = pid;
    slot->running = true;
    slot->group = true;
    slot->exit_code = 0;
    slot->order = ++g_started;
    pthread_mutex_unlock(&g_lock);
    free(argv);
    return (int64_t)pid;
}

int64_t process_spawn(const char *path, const char *const *args, int argc, bool open_console)
{
    (void)open_console;
    return spawn_impl(path, args, argc, false, false, NULL);
}

int64_t process_spawn_capture(const char *path, const char *const *args, int argc, const char *cwd)
{
    return spawn_impl(path, args, argc, true, false, cwd);
}

int64_t process_spawn_pipes(const char *path, const char *const *args, int argc, const char *cwd)
{
    return spawn_impl(path, args, argc, true, true, cwd);
}

/* write() that raises no SIGPIPE in this program when the reader is gone: the signal is blocked in this thread and, when
   this write made one, taken back. */
static ssize_t write_quietly(int fd, const void *data, size_t size)
{
    sigset_t pipe_set, old, pending;
    sigemptyset(&pipe_set);
    sigaddset(&pipe_set, SIGPIPE);
    sigemptyset(&pending);
    sigpending(&pending);
    bool was_pending = sigismember(&pending, SIGPIPE) == 1;
    pthread_sigmask(SIG_BLOCK, &pipe_set, &old);
    ssize_t n;
    do
        n = write(fd, data, size);
    while (n < 0 && errno == EINTR);
    int err = errno;
    if (n < 0 && err == EPIPE && !was_pending)
    {
        sigemptyset(&pending);
        sigpending(&pending);
        int sig = 0;
        if (sigismember(&pending, SIGPIPE) == 1) /* not when the program ignores SIGPIPE */
            sigwait(&pipe_set, &sig);
    }
    pthread_sigmask(SIG_SETMASK, &old, NULL);
    errno = err;
    return n;
}

int process_write(int64_t id, const void *data, int size)
{
    pid_t pid;
    if (!id_to_pid(id, &pid) || (size > 0 && !data))
        return -1;
    pthread_mutex_lock(&g_lock);
    reap_children();
    ProcessInfo *info = find_process(pid);
    int result = -1;
    if (info && info->input)
    {
        if (!info->running)
        {
            drop_input(info);
        }
        else if (size <= 0)
        {
            result = 0;
        }
        else
        {
            ssize_t n = write_quietly(info->in_fd, data, (size_t)size);
            if (n >= 0)
                result = (int)n;
            else if (errno == EAGAIN || errno == EWOULDBLOCK)
                result = 0;
            else
                drop_input(info);
        }
    }
    pthread_mutex_unlock(&g_lock);
    return result;
}

bool process_close_input(int64_t id)
{
    pid_t pid;
    if (!id_to_pid(id, &pid))
        return false;
    pthread_mutex_lock(&g_lock);
    ProcessInfo *info = find_process(pid);
    bool open = info && info->input;
    if (open)
        drop_input(info);
    pthread_mutex_unlock(&g_lock);
    return open;
}

int process_read(int64_t id, void *buffer, int capacity)
{
    pid_t pid;
    if (!id_to_pid(id, &pid) || (capacity > 0 && !buffer))
        return -1;
    if (capacity <= 0)
        return 0;
    pthread_mutex_lock(&g_lock);
    ProcessInfo *info = find_process(pid);
    int result = -1;
    if (info && info->capture && info->out_fd >= 0)
    {
        ssize_t n;
        do
            n = read(info->out_fd, buffer, (size_t)capacity);
        while (n < 0 && errno == EINTR);
        if (n > 0)
            result = (int)n;
        else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            result = 0;
        else
            drop_output(info); /* end of the output (every writer has closed the pipe), or a pipe that failed */
    }
    pthread_mutex_unlock(&g_lock);
    return result;
}

bool process_is_running(int64_t id)
{
    pid_t pid;
    if (!id_to_pid(id, &pid))
        return false;
    pthread_mutex_lock(&g_lock);
    reap_children();
    const ProcessInfo *info = find_process(pid);
    bool running = info && info->running;
    pthread_mutex_unlock(&g_lock);
    return running;
}

int process_exit_code(int64_t id)
{
    pid_t pid;
    if (!id_to_pid(id, &pid))
        return -1;
    pthread_mutex_lock(&g_lock);
    reap_children();
    const ProcessInfo *info = find_process(pid);
    int result = (!info || info->running) ? -1 : info->exit_code;
    pthread_mutex_unlock(&g_lock);
    return result;
}

bool process_kill(int64_t id)
{
    pid_t pid;
    if (!id_to_pid(id, &pid))
        return error_set("invalid process id");
    pthread_mutex_lock(&g_lock);
    reap_children();
    ProcessInfo *info = find_process(pid);
    if (!info)
    {
        /* Not a child process_spawn started (or one so old its record is gone, and the number may belong to
           somebody else now): killing it would be killing a stranger. */
        pthread_mutex_unlock(&g_lock);
        return error_set("process %lld was not started by process_spawn", (long long)id);
    }
    if (!info->running)
    {
        pthread_mutex_unlock(&g_lock);
        return true;
    }
    int r = kill(pid, SIGKILL);
    if (r == 0)
    {
        int status = 0;
        wait_for_pid(pid, &status, 0, NULL);
        info->running = false;
        info->exit_code = status_to_code(status);
        info->group = group_has_members(pid);
    }
    pthread_mutex_unlock(&g_lock);
    if (r != 0)
        return error_set("cannot kill process %lld: %s", (long long)id, strerror(errno));
    return true;
}

bool process_kill_tree(int64_t id)
{
    pid_t pid;
    if (!id_to_pid(id, &pid))
        return error_set("invalid process id");
    pthread_mutex_lock(&g_lock);
    reap_children();
    ProcessInfo *info = find_process(pid);
    if (!info)
    {
        pthread_mutex_unlock(&g_lock);
        return error_set("process %lld was not started by process_spawn", (long long)id);
    }
    int r = 0, err = 0;
    if (info->running)
    {
        /* The child is ours and not waited for yet (a zombie keeps its pid): the number is not a stranger's. The group
           is signalled first; it does not exist before the child's setsid has run (ESRCH), and then the child, which
           has started nothing yet, is the whole tree. */
        r = kill(-pid, SIGKILL);
        if (r != 0)
            r = kill(pid, SIGKILL);
        err = errno;
        if (r == 0)
        {
            int status = 0;
            wait_for_pid(pid, &status, 0, NULL);
            info->running = false;
            info->exit_code = status_to_code(status);
            info->group = group_has_members(pid); /* the members just signalled may take a moment to go */
        }
    }
    else if (info->group)
    {
        /* The leader is gone and waited for; members were left in the group when it was looked at last, so the number
           was still the group's then. Only an empty group (ESRCH) is not an error: it has just emptied. */
        r = kill(-pid, SIGKILL);
        err = errno;
        if (r != 0 && err == ESRCH)
        {
            r = 0;
            info->group = false;
        }
    }
    /* else: the group is empty and the number may be anybody's by now: there is nothing of ours to end, and what
       carries the number is not ours to signal. */
    pthread_mutex_unlock(&g_lock);
    if (r != 0)
        return error_set("cannot kill process %lld: %s", (long long)id, strerror(err));
    return true;
}
