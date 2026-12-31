// mnc: how the game clock (mnc_game_clock.cpp) tells the thread dumper (mnc_thread_dump.cpp) that a
// new frame has begun. Either one works in a build without the other.

#pragma once

#include <atomic>

// Called by the game's main thread at the start of each frame. Null when nobody listens. The dumper
// sets it while the program starts, when MNC_THREAD_DUMP names its command file.
inline std::atomic<void (*)()> mncFrameStarted{nullptr};
