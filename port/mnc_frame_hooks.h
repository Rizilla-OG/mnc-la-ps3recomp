// mnc: functions of ours that run once a frame, for the parts of the port that need no hook of their own.
//
// The game clock (mnc_game_clock.cpp) calls them on the game's main thread, at the start of each frame.
// Any of the parts works in a build without the others.

#pragma once

#include <array>
#include <atomic>

struct ppu_context;

// Gets the registers of the main thread, to call lifted functions with (on a copy).
using FrameHook = void (*)(const ppu_context *ctx);

// The functions added so far, from the front. Null: free.
inline std::array<std::atomic<FrameHook>, 12> mncFrameHooks{};

// Adds a function. Any thread, at any time. False when there is no room for another one.
inline bool
AddFrameHook(const FrameHook hook)
{
	for (std::atomic<FrameHook> &place : mncFrameHooks)
	{
		FrameHook free = nullptr;
		if (place.compare_exchange_strong(free, hook, std::memory_order_acq_rel))
		{
			return true;
		}
	}
	return false;
}

// Calls them all.
inline void
CallFrameHooks(const ppu_context *ctx)
{
	for (const std::atomic<FrameHook> &place : mncFrameHooks)
	{
		if (const FrameHook hook = place.load(std::memory_order_acquire))
		{
			hook(ctx);
		}
	}
}
