// mnc: a short, exact record of who works and who waits (mnc_frame_trace.cpp).

#pragma once

#include <cstdint>
#include <cstdio>

// Records for that many milliseconds, then writes the record to out. Runs on the caller's thread.
void FrameTrace_Record(FILE *out, int milliseconds);

// Records from now on and keeps the last few seconds. FrameTrace_Record does nothing then.
void FrameTrace_KeepOn();

// Writes what was recorded between two times of the monotonic clock, in nanoseconds. Only after FrameTrace_KeepOn.
void FrameTrace_WriteSpan(FILE *out, int64_t fromNs, int64_t toNs);

// The game's main thread starts a frame.
void FrameTrace_FrameStart();
