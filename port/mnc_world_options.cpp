// mnc: weather and time of day of the player's choice, and more traffic.
//
// Weather. The game has four kinds: clear, cloudy, stormy and foggy, by its own names Nice, Cloudy, Stormy
// and Foggy, numbered 0 to 3. A small structure holds the kind there is and the seconds until the game picks
// another one by chance. A function that runs each frame blends the sky, the light and the rain toward
// that kind. While the player has chosen one, we write it and keep the seconds from running out, before each
// frame. Whatever a race or a script asks for lasts less than a frame then. Back on AUTO we stop
// writing, and the game changes the weather again when its time is up.
//
// Time of day. One object of the game has the hour, 0 to 24, and moves it on each frame; the sky, the light, the
// shadows and the lamps all go by it. While the player has chosen an hour, we write it before each frame. The game can
// also ask for a jump to another hour, for a race, a script or a loaded game. Then we take that wish
// away and keep its hour as the game's own, to hand it back on AUTO.
//
// Traffic. Each road knows how many cars it wants: a virtual function gives the number, from the length of the
// road, the kind of road, and the time of day. We multiply its result. The function is only ever called through
// the table of its class, so ours takes its place in the runtime's list of functions, and no --wrap
// is needed. How many cars there can be at all is up to the game's own limits.
//
// MNC_WEATHER=0..4 (WorldWeather), MNC_TIME_OF_DAY=<minutes since midnight, 0 = the game's> and MNC_TRAFFIC=<percent>
// give the first values.

#include "mnc_world_options.h"

#include "mnc_frame_hooks.h"
#include "mnc_lifted_calls.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdlib>

// The runtime's list of the lifted functions, which it finds the target of an indirect call with. A later entry for
// an address replaces the one before it.
extern "C" void ppu_register_function(uint64_t address, void (*function)(ppu_context *));

namespace
{

// The game's weather: guest addresses.
constexpr uint32_t WeatherKind = 0x00C849A8; // int32, 0 to 3
constexpr uint32_t WeatherSecondsLeft = 0x00C849B4; // float, until the next change by chance

constexpr uint32_t SecondsBetweenChanges = 0x43960000; // 300.0f, what the game starts over from

// The game's clock.
constexpr uint32_t ClockPointer = 0x00C84514; // guest address of the pointer to it, 0 while no level is there
constexpr uint32_t ClockHour = 0x38CC; // float, 0 to 24
constexpr uint32_t ClockJumpWanted = 0x38D8; // byte
constexpr uint32_t ClockJumpHour = 0x38DC; // float

constexpr uint32_t MinutesInDay = 24 * 60;

// In one frame the clock moves by far less than this. A bigger step is the game setting the hour.
constexpr float HourSetByGame = 0.05f;

constexpr uint32_t CarsForRoadAddress = 0x00242810;

constexpr uint32_t MostTraffic = 1000; // percent, against a slip in the settings file

// The value of an environment variable, or fallback when it is not set.
uint32_t
FromEnvironment(const char *name, const uint32_t fallback)
{
	const char *const text = getenv(name);
	return text != nullptr && *text != '\0' ? static_cast<uint32_t>(strtoul(text, nullptr, 10)) : fallback;
}

struct WorldSettings
{
	std::atomic<uint32_t> weather{std::min<uint32_t>(FromEnvironment("MNC_WEATHER", WorldWeatherAuto), WorldWeatherCount - 1)};
	std::atomic<uint32_t> minutes{std::min(FromEnvironment("MNC_TIME_OF_DAY", WorldTimeAuto), MinutesInDay)};
	std::atomic<uint32_t> trafficPercent{std::min(FromEnvironment("MNC_TRAFFIC", 100), MostTraffic)};
};

// Made on first use. That is after main() has started, and so after the menu's settings file was read into the
// environment, which happens while the program loads.
WorldSettings &
Settings()
{
	static WorldSettings settings;
	return settings;
}

// mnc: EBOOT 0x00242810, virtual function 12 of mcRnRoadAmbient: how many cars a road wants (f1 = a scale, r4 = the
// road, r5 = the numbers for each kind of road; the result is in f1).
void
CarsForRoad(ppu_context *ctx)
{
	func_00242810(ctx);
	RunQueuedTailCalls(ctx);
	ctx->fpr[1] *= static_cast<double>(Settings().trafficPercent.load(std::memory_order_relaxed)) / 100.0;
}

// Keeps the game's clock at the hour the player has chosen.
// mnc: EBOOT 0x0010A440 moves the clock, later in the same frame.
void
ApplyTimeOfDay()
{
	static bool holding = false; // these three are only for the game's main thread
	static float gameHour = 0.0f; // where the game's own clock would be
	static float writtenHour = 0.0f; // what we wrote before the last frame
	const uint32_t clock = vm_read32(ClockPointer);
	if (clock == 0)
	{
		holding = false; // a new level has a new clock
		return;
	}
	const uint32_t minutes = Settings().minutes.load(std::memory_order_relaxed);
	if (minutes == WorldTimeAuto)
	{
		if (holding)
		{
			vm_write32(clock + ClockHour, std::bit_cast<uint32_t>(gameHour));
			holding = false;
		}
		return;
	}
	const float chosenHour = static_cast<float>(minutes % MinutesInDay) / 60.0f;
	const float hour = std::bit_cast<float>(vm_read32(clock + ClockHour));
	if (!holding || std::fabs(hour - writtenHour) > HourSetByGame)
	{
		gameHour = hour;
	}
	if (vm_read8(clock + ClockJumpWanted) != 0)
	{
		gameHour = std::bit_cast<float>(vm_read32(clock + ClockJumpHour));
		vm_write8(clock + ClockJumpWanted, 0);
	}
	vm_write32(clock + ClockHour, std::bit_cast<uint32_t>(chosenHour));
	writtenHour = chosenHour;
	holding = true;
}

// Runs at the start of each frame, on the game's main thread.
// mnc: EBOOT 0x00131568 makes the sky as the kind of weather wants it at once, without blending.
void
ApplyWorldOptions(const ppu_context *ctx)
{
	static bool replaced = false; // these two are only for this thread
	static uint32_t applied = WorldWeatherAuto;
	if (!replaced)
	{
		ppu_register_function(CarsForRoadAddress, CarsForRoad);
		replaced = true;
	}
	ApplyTimeOfDay();
	const uint32_t wanted = Settings().weather.load(std::memory_order_relaxed);
	if (wanted == WorldWeatherAuto && applied == WorldWeatherAuto)
	{
		return;
	}
	if (wanted != WorldWeatherAuto)
	{
		vm_write32(WeatherKind, wanted - WorldWeatherClear);
		vm_write32(WeatherSecondsLeft, SecondsBetweenChanges);
		if (wanted != applied)
		{
			ppu_context registers = *ctx;
			func_00131568(&registers);
			RunQueuedTailCalls(&registers);
		}
	}
	applied = wanted;
}

// Static initialisation runs before main(), so no frame is missed.
[[maybe_unused]] const bool added = AddFrameHook(ApplyWorldOptions);

} // namespace

uint32_t
WorldOptions_Weather()
{
	return Settings().weather.load(std::memory_order_relaxed);
}

void
WorldOptions_SetWeather(const uint32_t weather)
{
	Settings().weather.store(std::min<uint32_t>(weather, WorldWeatherCount - 1), std::memory_order_relaxed);
}

uint32_t
WorldOptions_TimeOfDay()
{
	return Settings().minutes.load(std::memory_order_relaxed);
}

void
WorldOptions_SetTimeOfDay(const uint32_t minutes)
{
	Settings().minutes.store(std::min(minutes, MinutesInDay), std::memory_order_relaxed);
}

uint32_t
WorldOptions_Traffic()
{
	return Settings().trafficPercent.load(std::memory_order_relaxed);
}

void
WorldOptions_SetTraffic(const uint32_t percent)
{
	Settings().trafficPercent.store(std::min(percent, MostTraffic), std::memory_order_relaxed);
}
