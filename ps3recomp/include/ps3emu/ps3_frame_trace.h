/*
 * mnc: a port's record of what its threads do in a frame.
 *
 * While ps3_frame_trace is set, the runtime calls it at the end of each SPU job ('j', the program's
 * address, the job chain) and SPURS task ('k', the image, 0) with the time it began, and at each
 * flip ('f', 0, 0) with the time of the flip (CLOCK_MONOTONIC, nanoseconds).
 * Every file that includes this defines it, and the linker keeps one: a program with only some of
 * the runtime in it (a test) needs nothing more.
 */
#ifndef PS3EMU_PS3_FRAME_TRACE_H
#define PS3EMU_PS3_FRAME_TRACE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifdef _MSC_VER
__declspec(selectany)
#else
__attribute__((weak))
#endif
void (*ps3_frame_trace)(char what, uint32_t a, uint32_t b, long long from_ns) = 0;

#ifdef __cplusplus
}
#endif

#endif
