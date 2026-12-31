// mnc: stops the game while the player is at another window.
//
// The picture stays as it was, with no menu over it, and there is no sound. So a moment can be looked at or a
// screenshot taken at leisure. When the window has the keyboard focus again, the game goes on from the same frame.
//
// How it works. All of the game's time is handed out by its main thread, once a frame. So holding that
// thread at the start of a frame is enough: the other threads finish what they have and wait for more. The sound has
// a clock of its own and is held as well (cellAudio_host_hold). The game clock limits the step of a long frame,
// so the time that has passed is not caught up on.
//
// Not in a match with others: their game does not stand still, and a car that nobody drives would be in their way until
// they lose the connection to it.
//
// MNC_FOCUS_PAUSE=0 or 1 gives the first value, 1 when unset. Without a window, nothing ever stops.

// The lifted code's own header (guest memory access), from the build's RECOMP_DIR.
#include <ppu_recomp.h>

#include "mnc_focus_pause.h"

#include "mnc_frame_hooks.h"

#include <cellAudio.h>
#include <rsx_vulkan_backend.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>

namespace
{

// How often a held game looks whether it may go on. Short against a frame at 60 a second.
constexpr std::chrono::milliseconds LookAgainAfter(5);

// The word with the address of the game's network manager, and the word in that with the address of its voice chat, which
// it has only while it is in network mode: from the choice of a match until the way back to the game alone.
constexpr uint32_t NetworkManager = 0x00E55C6Cu;
constexpr uint32_t ManagerVoice = 0x554u;

// Runs on the game's main thread, which makes and removes both.
bool
IsInNetworkMode()
{
	const uint32_t manager = vm_read32(NetworkManager);
	return manager != 0 && vm_read32(manager + ManagerVoice) != 0;
}

// The setting, from the environment at first. Made on first use, which is after the menu's settings file was read into
// the environment.
std::atomic<uint32_t> &
Enabled()
{
	static std::atomic<uint32_t> enabled{[]() -> uint32_t
		{
			const char *const text = getenv("MNC_FOCUS_PAUSE");
			return text == nullptr || *text == '\0' || strtoul(text, nullptr, 10) != 0 ? 1 : 0;
		}()};
	return enabled;
}

bool
HasToWait()
{
	return rsx_vulkan_backend_unfocused() != 0 && Enabled().load(std::memory_order_relaxed) != 0 && !IsInNetworkMode();
}

// Runs at the start of each frame, on the game's main thread.
void
WaitForFocus(const ppu_context *)
{
	if (!HasToWait())
	{
		return;
	}
	fprintf(stderr, "[mnc] the window has lost the focus, the game waits\n");
	cellAudio_host_hold(1);
	while (HasToWait())
	{
		std::this_thread::sleep_for(LookAgainAfter);
	}
	cellAudio_host_hold(0);
	fprintf(stderr, "[mnc] the game goes on\n");
}

// Static initialisation runs before main(), so no frame is missed.
[[maybe_unused]] const bool added = AddFrameHook(WaitForFocus);

} // namespace

uint32_t
FocusPause_Get()
{
	return Enabled().load(std::memory_order_relaxed);
}

void
FocusPause_Set(const uint32_t on)
{
	Enabled().store(on != 0 ? 1 : 0, std::memory_order_relaxed);
}
