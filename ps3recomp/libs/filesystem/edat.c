/* edat.c -- encrypted PSN files (EDAT, SDAT): recognised and refused.
 *
 * ps3recomp's own version of this file decrypts them, and carries the console's keys for that. Midnight Club: Los Angeles
 * has no such files on its disc, so this port neither needs the keys nor ships them. The functions are here because the
 * rest of the runtime calls them. See edat.h for what each one promises.
 */
#include "edat.h"

#include <stdio.h>
#include <string.h>

int edat_is_npd(const char* host_path)
{
    FILE* file = host_path ? fopen(host_path, "rb") : NULL;
    if (!file) return 0;
    char magic[4];
    const int is_npd = fread(magic, 1, sizeof magic, file) == sizeof magic && memcmp(magic, "NPD\0", 4) == 0;
    fclose(file);
    return is_npd;
}

int edat_decrypt_file(const char* in_path, const char* out_path)
{
    (void)out_path;
    fprintf(stderr, "[edat] %s is encrypted. This port has no keys and leaves it as it is.\n", in_path ? in_path : "?");
    return -1;
}

const char* edat_resolve(const char* host_path, char* buf, size_t cap)
{
    (void)buf;
    (void)cap;
    return host_path;
}

void edat_add_klicensee(const uint8_t klic[16])
{
    (void)klic;
}

int edat_selftest(void)
{
    return 0;
}
