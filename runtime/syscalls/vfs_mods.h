/*
 * ps3recomp - replacement game files from a mods folder
 *
 * PS3_MODS_ROOT names a folder with one folder per mod, laid out like the
 * title's USRDIR, or holding a USRDIR folder somewhere inside:
 *
 *   mods/red-car/data/car.tex
 *   mods/red-car/PS3_GAME/USRDIR/data/car.tex      the same
 *
 * A read-only open or a stat of a file under USRDIR is answered from a mod that
 * has that file. The title's own files are never written or replaced. Mods load
 * in name order and a later one wins; a name that starts with "_" or "." is
 * off. Case does not matter. The folder is read once, at the first file call.
 *
 * Files that exist only in a mod can be opened, but directory listings are the
 * title's own. POSIX hosts only for now: elsewhere the variable does nothing.
 *
 * Header-only, with one weak definition shared by the two file systems that use
 * it (ppu_fs.cpp, sys_fs.c), so a fixture that links one of them alone needs no
 * other source.
 */
#ifndef PS3_VFS_MODS_H
#define PS3_VFS_MODS_H
#include <stddef.h>

#ifdef _WIN32
static inline int ps3_vfs_mod_path(char* host_path, size_t cap) { (void)host_path; (void)cap; return 0; }
#else
#include <ctype.h>
#include <dirent.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

typedef struct { char* key; char* path; } vfs_mod_file;
static vfs_mod_file*  s_vfs_mod_files;
static size_t         s_vfs_mod_count, s_vfs_mod_cap;
static pthread_once_t s_vfs_mod_once = PTHREAD_ONCE_INIT;

/* The part of a path after its last USRDIR folder, or NULL. */
static const char* vfs_mod_after_usrdir(const char* path)
{
    const char* found = NULL;
    for (const char* p = path; (p = strstr(p, "USRDIR/")) != NULL; p += 7)
        if (p == path || p[-1] == '/') found = p + 7;
    return found;
}

/* Lower case, "a//b" and "/a" as "a/b" and "a". 0 if it does not fit. */
static int vfs_mod_key(const char* rel, char* out, size_t cap)
{
    size_t n = 0;
    for (; *rel; rel++) {
        if (*rel == '/' && (!n || out[n - 1] == '/')) continue;
        if (n + 1 >= cap) return 0;
        out[n++] = (char)tolower((unsigned char)*rel);
    }
    out[n] = 0;
    return n != 0;
}

static vfs_mod_file* vfs_mod_find(const char* key)
{
    for (size_t i = 0; i < s_vfs_mod_count; i++)
        if (!strcmp(s_vfs_mod_files[i].key, key)) return &s_vfs_mod_files[i];
    return NULL;
}

static unsigned vfs_mod_add(const char* path, const char* rel)
{
    char key[1024];
    const char* in = vfs_mod_after_usrdir(rel);
    if (!vfs_mod_key(in ? in : rel, key, sizeof key)) return 0;
    vfs_mod_file* old = vfs_mod_find(key);
    char* copy = strdup(path);
    if (!copy) return 0;
    if (old) {
        fprintf(stderr, "[mods] %s replaces %s\n", path, old->path);
        free(old->path);
        old->path = copy;
        return 1;
    }
    if (s_vfs_mod_count == s_vfs_mod_cap) {
        const size_t cap = s_vfs_mod_cap ? s_vfs_mod_cap * 2 : 64;
        vfs_mod_file* grown = (vfs_mod_file*)realloc(s_vfs_mod_files, cap * sizeof *grown);
        if (!grown) { free(copy); return 0; }
        s_vfs_mod_files = grown; s_vfs_mod_cap = cap;
    }
    char* k = strdup(key);
    if (!k) { free(copy); return 0; }
    s_vfs_mod_files[s_vfs_mod_count].key = k;
    s_vfs_mod_files[s_vfs_mod_count++].path = copy;
    return 1;
}

static unsigned vfs_mod_add_folder(const char* dir, const char* base, int depth)
{
    unsigned added = 0;
    struct dirent** list = NULL;
    const int n = scandir(dir, &list, NULL, alphasort);
    for (int i = 0; i < n; i++) {
        const char* name = list[i]->d_name;
        char path[1024];
        struct stat st;
        if (name[0] != '.' && snprintf(path, sizeof path, "%s/%s", dir, name) < (int)sizeof path &&
            stat(path, &st) == 0) {
            if (S_ISDIR(st.st_mode))      { if (depth < 16) added += vfs_mod_add_folder(path, base, depth + 1); }
            else if (S_ISREG(st.st_mode)) added += vfs_mod_add(path, path + strlen(base) + 1);
        }
        free(list[i]);
    }
    free(list);
    return added;
}

static void vfs_mod_load(void)
{
    const char* root = getenv("PS3_MODS_ROOT");
    if (!root || !*root) return;
    struct dirent** list = NULL;
    const int n = scandir(root, &list, NULL, alphasort);
    if (n < 0) fprintf(stderr, "[mods] cannot read PS3_MODS_ROOT '%s'\n", root);
    for (int i = 0; i < n; i++) {
        const char* name = list[i]->d_name;
        char path[1024];
        struct stat st;
        if (name[0] != '.' && name[0] != '_' &&
            snprintf(path, sizeof path, "%s/%s", root, name) < (int)sizeof path &&
            stat(path, &st) == 0 && S_ISDIR(st.st_mode))
            fprintf(stderr, "[mods] %s: %u files\n", name, vfs_mod_add_folder(path, path, 0));
        free(list[i]);
    }
    free(list);
}

#ifdef __cplusplus
extern "C" {
#endif
/* If a mod has this host path's file, put the mod's path in its place and
 * return 1. For reads only: opens for writing and deletes keep their path. */
int ps3_vfs_mod_path(char* host_path, size_t cap) __attribute__((weak));
int ps3_vfs_mod_path(char* host_path, size_t cap)
{
    pthread_once(&s_vfs_mod_once, vfs_mod_load);
    if (!s_vfs_mod_count) return 0;
    char key[1024];
    const char* rel = vfs_mod_after_usrdir(host_path);
    if (!rel || !vfs_mod_key(rel, key, sizeof key)) return 0;
    const vfs_mod_file* f = vfs_mod_find(key);
    if (!f || strlen(f->path) >= cap) return 0;
    strcpy(host_path, f->path);
    return 1;
}
#ifdef __cplusplus
}
#endif
#endif
#endif
