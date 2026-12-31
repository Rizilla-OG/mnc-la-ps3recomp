/*
 * ps3recomp - the trophy set on a title's disc (TROPDIR/<id>/TROPHY.TRP).
 *
 * mnc: new. The pack holds the set's XML (names, grades, what the platinum asks for) and an icon for each trophy.
 * Host code only: nothing here touches guest memory.
 */

#ifndef PS3RECOMP_TROPHY_PACK_H
#define PS3RECOMP_TROPHY_PACK_H

#include "ps3emu/ps3types.h"
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define TROPHY_PACK_MOST 128u

typedef struct {
    u8   known;            /* the set has a trophy with this number */
    u8   hidden;           /* not to be shown before it is unlocked */
    u8   grade;            /* SCE_NP_TROPHY_GRADE_* */
    s16  platinum;         /* the platinum trophy that needs this one, -1 = none */
    char name[128];        /* UTF-8, as the disc has it */
    char detail[256];
} trophy_pack_entry;

typedef struct {
    u32               count;   /* one more than the highest number */
    char              title[128];
    char              detail[1024];
    trophy_pack_entry trophy[TROPHY_PACK_MOST];
} trophy_pack;

/* Reads the set in the pack at a host path. 0 = read, -1 = no such file or not a pack. */
int trophy_pack_load(const char* path, trophy_pack* out);

/* The set's XML by itself, a string. 0 = read. For trophy_pack_load and its test. */
int trophy_pack_parse(const char* xml, trophy_pack* out);

/* Reads one file out of a pack ("TROP001.PNG"). The caller frees it. NULL = not there. */
u8* trophy_pack_file(const char* path, const char* name, size_t* size);

#ifdef __cplusplus
}
#endif

#endif /* PS3RECOMP_TROPHY_PACK_H */
