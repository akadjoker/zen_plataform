/* path_trash on the systems of freedesktop.org, after the Trash Specification 1.0
   (specifications.freedesktop.org/trash-spec) as trash-cli (andreafrancia/trash-cli, trashcli/put) applies it: a file
   on the file system of $XDG_DATA_HOME goes to $XDG_DATA_HOME/Trash, one on another to $topdir/.Trash/$uid or
   $topdir/.Trash-$uid of the file system it is on, so it is only renamed and never copied. */
#if !defined(__APPLE__)
#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "platform.h"
#include "error_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#if defined(__ANDROID__) || defined(__EMSCRIPTEN__)

bool path_trash(const char *path)
{
    (void)path;
    return error_set("this system has no trash");
}

#else

#ifndef PATH_CAP
#define PATH_CAP 4096
#endif

/* The longest name of an info file, and what is added to a name: ".10000" and ".trashinfo". */
#define NAME_LIMIT 255
#define NAME_ROOM (NAME_LIMIT - 16)

static bool join(char *out, const char *folder, const char *name)
{
    const int n = snprintf(out, PATH_CAP, "%s%s%s", folder, strcmp(folder, "/") == 0 ? "" : "/", name);
    return (n > 0 && n < PATH_CAP) || error_set("path too long");
}

/* A directory of this user that others cannot read; a link in its place is refused. */
static bool own_folder(const char *path)
{
    struct stat st;
    if (mkdir(path, 0700) != 0 && errno != EEXIST)
        return error_set("cannot create '%s': %s", path, strerror(errno));
    if (lstat(path, &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != getuid())
        return error_set("'%s' is not a folder of this user", path);
    return true;
}

/* The value of Path=: escaped as in a URL (RFC 2396), '/' kept. */
static bool escape(char *out, size_t cap, const char *path)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t n = 0;
    for (const unsigned char *p = (const unsigned char *)path; *p; ++p)
    {
        if (n + 4 > cap)
            return error_set("path too long");
        if ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || strchr("-_.~/", *p))
            out[n++] = (char)*p;
        else
        {
            out[n++] = '%';
            out[n++] = hex[*p >> 4];
            out[n++] = hex[*p & 15];
        }
    }
    out[n] = '\0';
    return true;
}

/* Moves `full` into the trash folder `trash`; `recorded` is what the info file says it was. The info file is made
   first and alone (O_EXCL), which takes the name, as the specification asks. */
static bool into(const char *trash, const char *full, const char *recorded)
{
    char files[PATH_CAP], infos[PATH_CAP], escaped[PATH_CAP * 3], when[32], base[NAME_LIMIT + 1];
    if (!own_folder(trash) || !join(files, trash, "files") || !own_folder(files) || !join(infos, trash, "info") ||
        !own_folder(infos) || !escape(escaped, sizeof escaped, recorded))
        return false;

    const time_t now = time(NULL);
    struct tm local;
    if (!localtime_r(&now, &local) || strftime(when, sizeof when, "%Y-%m-%dT%H:%M:%S", &local) == 0)
        return error_set("cannot tell the time");

    const char *name = strrchr(full, '/') + 1;
    size_t length = strlen(name);
    if (length > NAME_ROOM)
    {
        length = NAME_ROOM;
        while (length > 0 && ((unsigned char)name[length] & 0xC0) == 0x80) /* not inside of a UTF-8 character */
            --length;
    }
    memcpy(base, name, length);
    base[length] = '\0';

    for (int number = 1; number <= 10000; ++number)
    {
        char taken[NAME_LIMIT + 1], info_name[NAME_LIMIT + 1], info[PATH_CAP], file[PATH_CAP];
        struct stat st;
        if (number == 1)
            snprintf(taken, sizeof taken, "%s", base);
        else
            snprintf(taken, sizeof taken, "%.*s.%d", (int)NAME_ROOM, base, number);
        snprintf(info_name, sizeof info_name, "%.*s.trashinfo", NAME_LIMIT - 10, taken);
        if (!join(info, infos, info_name) || !join(file, files, taken))
            return false;
        const int fd = open(info, O_WRONLY | O_CREAT | O_EXCL, 0600);
        if (fd < 0)
        {
            if (errno == EEXIST)
                continue;
            return error_set("cannot write '%s': %s", info, strerror(errno));
        }
        /* a file with no info, left by another program, keeps its name */
        if (lstat(file, &st) == 0)
        {
            close(fd);
            unlink(info);
            continue;
        }
        const bool written = dprintf(fd, "[Trash Info]\nPath=%s\nDeletionDate=%s\n", escaped, when) > 0;
        if ((close(fd) != 0) || !written)
        {
            unlink(info);
            return error_set("cannot write '%s'", info);
        }
        if (rename(full, file) != 0)
        {
            const int why = errno;
            unlink(info);
            return error_set("cannot move '%s' to the trash: %s", full, strerror(why));
        }
        return true;
    }
    return error_set("the trash has too many files named '%s'", base);
}

bool path_trash(const char *path)
{
    char given[PATH_CAP], folder[PATH_MAX], full[PATH_CAP], data[PATH_CAP], trash[PATH_CAP];
    struct stat st, parent, home_st;
    if (!path || !path[0] || strlen(path) >= sizeof given)
        return error_set("invalid path");
    strcpy(given, path);
    size_t length = strlen(given);
    while (length > 1 && given[length - 1] == '/')
        given[--length] = '\0';

    /* The folder with its links followed, the last name as it is: a link goes to the trash, not what it points to. */
    char *slash = strrchr(given, '/');
    const char *name = slash ? slash + 1 : given;
    if (!name[0] || strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
        return error_set("'%s' cannot go to the trash", path);
    const char *in = ".";
    if (slash == given)
        in = "/";
    else if (slash)
    {
        *slash = '\0';
        in = given;
    }
    if (!realpath(in, folder) || !join(full, folder, name) || lstat(full, &st) != 0 || stat(folder, &parent) != 0)
        return error_set("cannot find '%s': %s", path, strerror(errno));

    const char *xdg = getenv("XDG_DATA_HOME");
    const char *home = getenv("HOME");
    if (xdg && xdg[0] == '/')
    {
        if (strlen(xdg) >= sizeof data)
            return error_set("path too long");
        strcpy(data, xdg);
    }
    else if (!home || home[0] != '/' || !join(data, home, ".local/share"))
        return error_set("HOME is not set to an absolute path");
    if (fs_create_directory(data) && stat(data, &home_st) == 0 && home_st.st_dev == parent.st_dev &&
        join(trash, data, "Trash"))
        return into(trash, full, full);

    /* Another file system: the top folder is the last one up with the same device. */
    char top[PATH_MAX];
    strcpy(top, folder);
    while (strcmp(top, "/") != 0)
    {
        char up[PATH_MAX];
        struct stat above;
        strcpy(up, top);
        char *cut = strrchr(up, '/');
        cut[cut == up ? 1 : 0] = '\0';
        if (stat(up, &above) != 0 || above.st_dev != parent.st_dev)
            break;
        strcpy(top, up);
    }
    const char *relative = full + strlen(top) + (strcmp(top, "/") == 0 ? 0 : 1);

    char shared[PATH_CAP], uid[32], mine[64];
    struct stat shared_st;
    snprintf(uid, sizeof uid, "%lu", (unsigned long)getuid());
    /* $topdir/.Trash counts only when an administrator made it: a real folder with the sticky bit. */
    if (join(shared, top, ".Trash") && lstat(shared, &shared_st) == 0 && S_ISDIR(shared_st.st_mode) &&
        (shared_st.st_mode & S_ISVTX) && join(trash, shared, uid) && into(trash, full, relative))
        return true;
    snprintf(mine, sizeof mine, ".Trash-%s", uid);
    return join(trash, top, mine) && into(trash, full, relative);
}

#endif
