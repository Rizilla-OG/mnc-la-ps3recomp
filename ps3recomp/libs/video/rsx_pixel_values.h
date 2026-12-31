/*
 * mnc: rsx_pixel_values.h: a fragment program given as "that program, with these constants".
 *
 * The RSX has no constants for fragment programs. They are part of the microcode, so a title that
 * wants others writes the whole program again, somewhere the GPU does not read at the moment, and
 * names the new address in SET_SHADER_PROGRAM (method 0x08E4). Midnight Club LA does that for nearly
 * every draw: 2 to 6 KB each time, into a ring of 1.9 MB. The thread that writes them stands still
 * when the ring is full, and our renderer reads all of it back only to find a program it knows.
 *
 * A title's port that replaces that code can write a block of values instead, at the same place in
 * the same ring, and name it in the same method. Nothing else about the command stream changes, and
 * the title's own programs still work next to it. rsx_draw_engine.c knows a block by its first
 * 16 bytes (rsx_pixel_program.h reads it). No other renderer of this runtime does.
 *
 * The block, big endian as all of guest memory, at a multiple of 16:
 *   +0x00  16 bytes  RSX_PIXEL_VALUES_MARK; no program begins like that
 *   +0x10  u32       guest address of the program as the title keeps it. Its microcode must stay
 *                    there unchanged until the RSX is done with the draw
 *   +0x14  u32       its size in bytes
 *   +0x18  u32       how many values follow, up to RSX_PIXEL_VALUES_MOST
 *   +0x1C  u32       0
 *   +0x20            the values, 4 floats each, not swapped the way microcode has them
 *   behind them      a u16 for each value: which 16 byte row of the program it replaces
 * A row that is given twice has the later value. Constants that are not given are the ones in the
 * title's copy.
 *
 * For C and C++.
 */
#ifndef RSX_PIXEL_VALUES_H
#define RSX_PIXEL_VALUES_H

#define RSX_PIXEL_VALUES_MARK     "mnc pixel values"   /* 16 characters; the 0 behind them is not written */
#define RSX_PIXEL_VALUES_PROGRAM  0x10u
#define RSX_PIXEL_VALUES_BYTES    0x14u
#define RSX_PIXEL_VALUES_COUNT    0x18u
#define RSX_PIXEL_VALUES_DATA     0x20u
#define RSX_PIXEL_VALUES_MOST     128u
#define RSX_PIXEL_VALUES_ROWS     512u   /* a longer program is not to be named */

/* The size of a block with `count` values. */
#define RSX_PIXEL_VALUES_SIZE(count) (RSX_PIXEL_VALUES_DATA + (count) * 18u)

#endif /* RSX_PIXEL_VALUES_H */
