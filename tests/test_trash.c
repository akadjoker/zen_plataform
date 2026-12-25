/* path_trash on the systems of freedesktop.org. Everything it touches is in a folder of this test under the temporary
   one, with XDG_DATA_HOME in it: never the trash of whoever runs it. With "disk" it mounts a file system of its own,
   in a user namespace, to have a file on another device; where that is not allowed it says so and returns 77. */
#define _GNU_SOURCE

#include "platform.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#if defined(__linux__)
#include <sched.h>
#include <sys/mount.h>
#endif

static int failures;

#define CHECK(condition)                                                                                               \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(condition))                                                                                              \
        {                                                                                                              \
            fprintf(stderr, "%s:%d: %s (%s)\n", __FILE__, __LINE__, #condition, platform_get_error());                 \
            ++failures;                                                                                                \
        }                                                                                                              \
    } while (0)

static char root[1024];

static const char *at(const char *name)
{
    static char paths[8][2048];
    static int next;
    char *out = paths[next++ % 8];
    snprintf(out, 2048, "%s/%s", root, name);
    return out;
}

static bool there(const char *path)
{
    struct stat st;
    return lstat(path, &st) == 0;
}

static bool write_text(const char *path, const char *text)
{
    FILE *file = fopen(path, "wb");
    if (!file)
        return false;
    fputs(text, file);
    return fclose(file) == 0;
}

static bool has_text(const char *path, const char *part)
{
    char text[4096];
    FILE *file = fopen(path, "rb");
    if (!file)
        return false;
    const size_t n = fread(text, 1, sizeof text - 1, file);
    fclose(file);
    text[n] = '\0';
    return strstr(text, part) != NULL;
}

static void home_trash(void)
{
    CHECK(fs_create_directory(at("project/folder")));
    CHECK(write_text(at("project/a file.txt"), "one"));
    CHECK(path_trash(at("project/a file.txt")));
    CHECK(!there(at("project/a file.txt")));
    CHECK(has_text(at("data/Trash/files/a file.txt"), "one"));
    CHECK(has_text(at("data/Trash/info/a file.txt.trashinfo"), "[Trash Info]\nPath="));
    CHECK(has_text(at("data/Trash/info/a file.txt.trashinfo"), "/project/a%20file.txt\nDeletionDate="));

    /* the same name again gets a number */
    CHECK(write_text(at("project/a file.txt"), "two"));
    CHECK(path_trash(at("project/a file.txt")));
    CHECK(has_text(at("data/Trash/files/a file.txt.2"), "two"));
    CHECK(there(at("data/Trash/info/a file.txt.2.trashinfo")));

    /* a folder goes with what is in it; a link goes and its target stays */
    CHECK(write_text(at("project/folder/inside"), "in"));
    CHECK(path_trash(at("project/folder/")));
    CHECK(has_text(at("data/Trash/files/folder/inside"), "in"));
    CHECK(write_text(at("project/target"), "kept"));
    CHECK(symlink(at("project/target"), at("project/link")) == 0);
    CHECK(path_trash(at("project/link")));
    CHECK(!there(at("project/link")) && there(at("project/target")) && there(at("data/Trash/files/link")));

    CHECK(!path_trash(at("project/missing")));
    CHECK(!there(at("data/Trash/info/missing.trashinfo")));
    CHECK(!path_trash("") && !path_trash("/") && !path_trash(at("project/..")));
}

#if defined(__linux__)
static bool own_disk(void)
{
    const unsigned uid = getuid(), gid = getgid();
    char map[64];
    if (unshare(CLONE_NEWUSER | CLONE_NEWNS) != 0)
        return false;
    write_text("/proc/self/setgroups", "deny");
    snprintf(map, sizeof map, "%u %u 1", uid, uid);
    if (!write_text("/proc/self/uid_map", map))
        return false;
    snprintf(map, sizeof map, "%u %u 1", gid, gid);
    if (!write_text("/proc/self/gid_map", map))
        return false;
    return fs_create_directory(at("disk")) && mount("tmpfs", at("disk"), "tmpfs", 0, NULL) == 0;
}

static void other_disk(void)
{
    char files[128], info[128];
    snprintf(files, sizeof files, "disk/.Trash-%u/files/far.txt", (unsigned)getuid());
    snprintf(info, sizeof info, "disk/.Trash-%u/info/far.txt.trashinfo", (unsigned)getuid());
    CHECK(fs_create_directory(at("disk/project")));
    CHECK(write_text(at("disk/project/far.txt"), "far"));
    CHECK(path_trash(at("disk/project/far.txt")));
    CHECK(!there(at("disk/project/far.txt")));
    CHECK(has_text(at(files), "far"));
    /* relative to the top of its file system */
    CHECK(has_text(at(info), "\nPath=project/far.txt\n"));
    CHECK(!there(at("data/Trash/files/far.txt")));
}
#endif

static bool remove_tree(const char *path)
{
    char command[2200];
    snprintf(command, sizeof command, "rm -rf -- '%s'", path);
    return system(command) == 0;
}

int main(int argc, char **argv)
{
    const bool disk = argc > 1 && strcmp(argv[1], "disk") == 0;
    const char *tmp = getenv("TMPDIR");
    snprintf(root, sizeof root, "%s/test_trash_XXXXXX", tmp && tmp[0] == '/' ? tmp : "/tmp");
    if (!mkdtemp(root))
        return 1;
    setenv("XDG_DATA_HOME", at("data"), 1);
    if (!disk)
        home_trash();
#if defined(__linux__)
    else if (own_disk())
    {
        other_disk();
        umount(at("disk"));
    }
#endif
    else
    {
        printf("no file system of its own here: a file on another disk is not checked\n");
        remove_tree(root);
        return 77;
    }
    remove_tree(root);
    printf(failures ? "%d failures\n" : "ok\n", failures);
    return failures ? 1 : 0;
}
