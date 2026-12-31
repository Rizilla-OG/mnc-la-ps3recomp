/*
 * ps3recomp - the trophy set on a title's disc. mnc: new, see trophy_pack.h.
 *
 * The pack, big endian: a header of 64 bytes (magic, version, size of the pack, number of files, size of a table
 * entry), the table (a name of 32 bytes, then where the file starts and its size, 64 bits each), the files.
 * TROP.SFM is the set's XML in the disc's main language, TROPCONF.SFM the same without names.
 */

#include "trophy_pack.h"
#include "sceNpTrophy.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PACK_MAGIC       0xDCA24D00u
#define PACK_HEADER      64u
#define PACK_ENTRY_LEAST 48u
#define PACK_ENTRY_MOST  256u
#define PACK_FILES_MOST  1024u
#define PACK_FILE_MOST   (16u * 1024u * 1024u)

static u32 read_be32(const u8* at)
{
    return ((u32)at[0] << 24) | ((u32)at[1] << 16) | ((u32)at[2] << 8) | (u32)at[3];
}

static u64 read_be64(const u8* at)
{
    return ((u64)read_be32(at) << 32) | read_be32(at + 4);
}

u8* trophy_pack_file(const char* path, const char* name, size_t* size)
{
    u8 header[PACK_HEADER], entry[PACK_ENTRY_MOST];
    u8* data = NULL;
    FILE* const pack = fopen(path, "rb");
    if (!pack) return NULL;
    if (fread(header, 1, sizeof header, pack) == sizeof header && read_be32(header) == PACK_MAGIC) {
        const u32 files = read_be32(header + 16), entry_size = read_be32(header + 20);
        const int sane = files <= PACK_FILES_MOST && entry_size >= PACK_ENTRY_LEAST && entry_size <= PACK_ENTRY_MOST;
        for (u32 i = 0; sane && i < files && fread(entry, 1, entry_size, pack) == entry_size; i++) {
            if (strncmp((const char*)entry, name, 32) != 0) continue;
            const u64 start = read_be64(entry + 32), length = read_be64(entry + 40);
            if (length == 0 || length > PACK_FILE_MOST || start > 0x7FFFFFFFu) break;
            data = (u8*)malloc((size_t)length + 1u);
            if (!data) break;
            if (fseek(pack, (long)start, SEEK_SET) != 0 || fread(data, 1, (size_t)length, pack) != (size_t)length) {
                free(data);
                data = NULL;
                break;
            }
            data[length] = 0;   /* so that XML is a string */
            if (size) *size = (size_t)length;
            break;
        }
    }
    fclose(pack);
    return data;
}

/* Copies the text from `from` to `end` and puts the five characters that XML writes as names back in. Cuts at a
 * whole UTF-8 character. */
static void copy_text(char* out, size_t room, const char* from, const char* end)
{
    static const struct { const char* name; char character; } entities[] = {
        { "&amp;", '&' }, { "&lt;", '<' }, { "&gt;", '>' }, { "&quot;", '"' }, { "&apos;", '\'' } };
    size_t length = 0;
    while (from < end && length + 1u < room) {
        char character = *from;
        size_t taken = 1;
        for (size_t i = 0; character == '&' && i < sizeof entities / sizeof entities[0]; i++)
            if ((size_t)(end - from) >= strlen(entities[i].name) && strncmp(from, entities[i].name, strlen(entities[i].name)) == 0) {
                character = entities[i].character;
                taken = strlen(entities[i].name);
                break;
            }
        out[length++] = character;
        from += taken;
    }
    /* the bytes that follow the first of a character are 10xxxxxx */
    if (from < end && ((u8)*from & 0xC0u) == 0x80u)
        while (length > 0 && ((u8)out[--length] & 0xC0u) == 0x80u) { }
    out[length] = 0;
}

/* The text of <tag>...</tag> between `from` and `end`. */
static void element_text(char* out, size_t room, const char* from, const char* end, const char* tag)
{
    char open[32], close[32];
    snprintf(open, sizeof open, "<%s>", tag);
    snprintf(close, sizeof close, "</%s>", tag);
    const char* const start = strstr(from, open);
    if (!start || start >= end) return;
    const char* const text = start + strlen(open);
    const char* const stop = strstr(text, close);
    if (stop && stop <= end) copy_text(out, room, text, stop);
}

/* The value of name="..." between `from` and `end`, NULL = not there. */
static const char* attribute(const char* from, const char* end, const char* name)
{
    char key[32];
    snprintf(key, sizeof key, " %s=\"", name);
    const char* const at = strstr(from, key);
    return at && at < end ? at + strlen(key) : NULL;
}

static u8 grade_of(const char* type)
{
    switch (type ? *type : 0) {
    case 'P': return SCE_NP_TROPHY_GRADE_PLATINUM;
    case 'G': return SCE_NP_TROPHY_GRADE_GOLD;
    case 'S': return SCE_NP_TROPHY_GRADE_SILVER;
    case 'B': return SCE_NP_TROPHY_GRADE_BRONZE;
    default:  return SCE_NP_TROPHY_GRADE_UNKNOWN;
    }
}

int trophy_pack_parse(const char* xml, trophy_pack* out)
{
    memset(out, 0, sizeof *out);
    const char* const body = strstr(xml, "<trophyconf");
    if (!body) return -1;
    const char* const all = body + strlen(body);
    element_text(out->title, sizeof out->title, body, all, "title-name");
    element_text(out->detail, sizeof out->detail, body, all, "title-detail");
    for (const char* at = strstr(body, "<trophy "); at; at = strstr(at + 1, "<trophy ")) {
        const char* const tag_end = strchr(at, '>');
        if (!tag_end) break;
        const char* const id = attribute(at, tag_end, "id");
        const unsigned long number = id ? strtoul(id, NULL, 10) : TROPHY_PACK_MOST;
        if (number >= TROPHY_PACK_MOST) continue;
        trophy_pack_entry* const trophy = &out->trophy[number];
        const char* const hidden = attribute(at, tag_end, "hidden");
        const char* const platinum = attribute(at, tag_end, "pid");
        trophy->known = 1;
        trophy->hidden = hidden && *hidden == 'y';
        trophy->grade = grade_of(attribute(at, tag_end, "ttype"));
        trophy->platinum = platinum ? (s16)strtol(platinum, NULL, 10) : -1;
        if (number + 1u > out->count) out->count = (u32)number + 1u;
        if (tag_end[-1] == '/') continue;   /* no names in here */
        const char* const end = strstr(tag_end, "</trophy>");
        if (!end) break;
        element_text(trophy->name, sizeof trophy->name, tag_end, end, "name");
        element_text(trophy->detail, sizeof trophy->detail, tag_end, end, "detail");
    }
    return out->count ? 0 : -1;
}

int trophy_pack_load(const char* path, trophy_pack* out)
{
    u8* xml = trophy_pack_file(path, "TROP.SFM", NULL);
    if (!xml) xml = trophy_pack_file(path, "TROPCONF.SFM", NULL);
    if (!xml) return -1;
    const int failed = trophy_pack_parse((const char*)xml, out);
    free(xml);
    return failed;
}
