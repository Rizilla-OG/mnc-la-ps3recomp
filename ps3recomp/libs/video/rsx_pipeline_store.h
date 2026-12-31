#ifndef PS3RECOMP_RSX_PIPELINE_STORE_H
#define PS3RECOMP_RSX_PIPELINE_STORE_H
/* mnc: the pipelines of earlier runs, on disk.
 *
 * A pipeline is made at the first draw that needs it: two guest programs are turned into shader text,
 * the text into modules, those into a host pipeline. With every shader in the cache on disk that is
 * still a fifth of a millisecond, and a new scene in Midnight Club LA needs eighty at once. The draw
 * engine writes down here what each one was made from, and the next run makes them all while the
 * title's logos are up.
 *
 * What is kept is the engine's own description of a pipeline, a block of bytes that means nothing
 * here, and the bytes of the two guest programs, not the text: a run with a newer decompiler makes
 * its own from them. A file with descriptions of another size or version is started over.
 *
 * The file: rsx_pstore_header, then records, each an rsx_pstore_record, the description, the vertex
 * program and the fragment program. Records are only ever added. A run that was killed can leave half
 * a record at the end; it is cut off when the file is opened again.
 *
 * Included by rsx_draw_engine.c alone, and used on one thread. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ps3emu/ps3types.h"

#define RSX_PSTORE_MAGIC   0x31535052u   /* "RPS1" */
#define RSX_PSTORE_RECORD  0x45504950u   /* "PIPE" */
#define RSX_PSTORE_PROGRAM 0x100000u     /* no guest program is longer than this, in bytes */

typedef struct {
    u32 magic, version, description_bytes, reserved;
} rsx_pstore_header;

typedef struct {
    u32 magic, vertex_bytes, fragment_bytes, reserved;
    u64 check;                           /* rsx_pstore_sum over what follows */
} rsx_pstore_record;

static struct {
    FILE* out;                           /* open for adding, NULL = the store is off */
    u8* data;                            /* the file as it was found */
    size_t size, at;                     /* its good part, and how far rsx_pstore_next is */
    u32 description_bytes;
} s_pstore;

static u64 rsx_pstore_sum(u64 sum, const void* data, size_t bytes)
{
    const u8* p = (const u8*)data;
    for (size_t i = 0; i < bytes; i++) sum = (sum ^ p[i]) * 0x100000001B3ull;
    return sum;
}

/* The whole length of the record at `at`, 0 when there is no good one. */
static size_t rsx_pstore_length(const u8* data, size_t size, size_t at, u32 description_bytes)
{
    rsx_pstore_record r;
    if (size - at < sizeof r) return 0;
    memcpy(&r, data + at, sizeof r);
    if (r.magic != RSX_PSTORE_RECORD || r.vertex_bytes > RSX_PSTORE_PROGRAM || r.fragment_bytes > RSX_PSTORE_PROGRAM) return 0;
    const size_t body = (size_t)description_bytes + r.vertex_bytes + r.fragment_bytes;
    if (size - at - sizeof r < body) return 0;
    return rsx_pstore_sum(0xCBF29CE484222325ull, data + at + sizeof r, body) == r.check ? sizeof r + body : 0;
}

static void rsx_pstore_close(void)
{
    if (s_pstore.out) fclose(s_pstore.out);
    free(s_pstore.data);
    memset(&s_pstore, 0, sizeof s_pstore);
}

/* Open or start the file. Returns how many pipelines it holds, -1 when it cannot be used. */
static int rsx_pstore_open(const char* path, u32 version, u32 description_bytes)
{
    rsx_pstore_close();
    const rsx_pstore_header wanted = { RSX_PSTORE_MAGIC, version, description_bytes, 0 };
    size_t found = 0;
    int records = 0;
    FILE* in = fopen(path, "rb");
    if (in) {
        long length = 0;
        if (fseek(in, 0, SEEK_END) == 0 && (length = ftell(in)) > 0 && fseek(in, 0, SEEK_SET) == 0) {
            s_pstore.data = (u8*)malloc((size_t)length);
            if (s_pstore.data) found = fread(s_pstore.data, 1, (size_t)length, in);
        }
        fclose(in);
    }
    if (found >= sizeof wanted && memcmp(s_pstore.data, &wanted, sizeof wanted) == 0) {
        s_pstore.size = s_pstore.at = sizeof wanted;
        for (size_t length; (length = rsx_pstore_length(s_pstore.data, found, s_pstore.size, description_bytes)) != 0; records++)
            s_pstore.size += length;
    }
    if (s_pstore.size && s_pstore.size == found) {
        s_pstore.out = fopen(path, "ab");
    } else {
        /* new, of another kind, or with a broken end: write what is good */
        s_pstore.out = fopen(path, "wb");
        if (s_pstore.out) {
            if (s_pstore.size) fwrite(s_pstore.data, 1, s_pstore.size, s_pstore.out);
            else fwrite(&wanted, 1, sizeof wanted, s_pstore.out);
            fflush(s_pstore.out);
        }
    }
    s_pstore.description_bytes = description_bytes;
    if (!s_pstore.out) { rsx_pstore_close(); return -1; }
    return records;
}

/* The next pipeline of the file as it was found: 0 when there are no more. The programs stay valid
 * until the call that returns 0. */
static int rsx_pstore_next(void* description, const u8** vertex, u32* vertex_bytes, const u8** fragment, u32* fragment_bytes)
{
    if (s_pstore.at >= s_pstore.size) {
        free(s_pstore.data);
        s_pstore.data = NULL;
        s_pstore.size = s_pstore.at = 0;
        return 0;
    }
    rsx_pstore_record r;
    memcpy(&r, s_pstore.data + s_pstore.at, sizeof r);
    const u8* body = s_pstore.data + s_pstore.at + sizeof r;
    memcpy(description, body, s_pstore.description_bytes);
    *vertex = body + s_pstore.description_bytes;
    *vertex_bytes = r.vertex_bytes;
    *fragment = *vertex + r.vertex_bytes;
    *fragment_bytes = r.fragment_bytes;
    s_pstore.at += sizeof r + s_pstore.description_bytes + r.vertex_bytes + r.fragment_bytes;
    return 1;
}

/* Add one. Padding inside the description has to be cleared by the caller, or the same pipeline would
 * not have the same bytes in two runs. */
static void rsx_pstore_add(const void* description, const u8* vertex, u32 vertex_bytes, const u8* fragment, u32 fragment_bytes)
{
    if (!s_pstore.out || vertex_bytes > RSX_PSTORE_PROGRAM || fragment_bytes > RSX_PSTORE_PROGRAM) return;
    rsx_pstore_record r = { RSX_PSTORE_RECORD, vertex_bytes, fragment_bytes, 0, 0xCBF29CE484222325ull };
    r.check = rsx_pstore_sum(r.check, description, s_pstore.description_bytes);
    r.check = rsx_pstore_sum(r.check, vertex, vertex_bytes);
    r.check = rsx_pstore_sum(r.check, fragment, fragment_bytes);
    fwrite(&r, 1, sizeof r, s_pstore.out);
    fwrite(description, 1, s_pstore.description_bytes, s_pstore.out);
    if (vertex_bytes) fwrite(vertex, 1, vertex_bytes, s_pstore.out);
    if (fragment_bytes) fwrite(fragment, 1, fragment_bytes, s_pstore.out);
    fflush(s_pstore.out);   /* the title may be killed at any time */
}

#endif
