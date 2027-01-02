/*
 * ps3recomp - host path of a file under /dev_flash (see ps3_dev_flash.h)
 */
#include "ps3_dev_flash.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

void ps3_dev_flash_path(char* out, size_t cap, const char* roots, const char* rel)
{
#ifdef _WIN32
    const char sep = ';';
#else
    const char sep = ':';
#endif
    const char* first = roots;     /* the first non-empty entry */
    size_t first_n = 0;
    for (const char* r = roots; r; ) {
        const char* e = strchr(r, sep);
        const size_t n = e ? (size_t)(e - r) : strlen(r);
        const char* entry = r;
        r = e ? e + 1 : NULL;
        if (!n) continue;                       /* an empty entry is not the file system's root */
        if (!first_n) { first = entry; first_n = n; }
        snprintf(out, cap, "%.*s/%s", (int)n, entry, rel);
        struct stat st;
        if (stat(out, &st) == 0) return;
    }
    snprintf(out, cap, "%.*s/%s", (int)first_n, first, rel);
}

void ps3_dev_flash_host_path(char* out, size_t cap, const char* vfs_root, const char* rel)
{
    /* PS3_DEV_FLASH=<dir>: the dev_flash folder of an installed firmware, for
     * titles that load files from it (FMOD's MP3 decoder, fonts). Several
     * folders may be given. Default: <vfs root>/dev_flash. */
    const char* roots = getenv("PS3_DEV_FLASH");
    if (roots && *roots) ps3_dev_flash_path(out, cap, roots, rel);
    else snprintf(out, cap, "%s/dev_flash/%s", vfs_root, rel);

    static int told = 0;
    struct stat st;
    if (told < 4 && stat(out, &st) != 0) {
        told++;
        fprintf(stderr, "[fs] firmware file '/dev_flash/%s' is not at '%s'. Copy it there from a console's "
                        "dev_flash, or set PS3_DEV_FLASH to an installed firmware's dev_flash folder.\n",
                rel, out);
    }
}
