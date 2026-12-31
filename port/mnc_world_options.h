// mnc: the weather, the time of day and the amount of traffic, as the player wants them. Set by the pause menu
// (mnc_graphics_menu.cpp), carried out in mnc_world_options.cpp. All of it is safe on any thread.

#pragma once

#include <cstdint>

// WorldWeather: 0 = the game decides. Otherwise one more than the game's own number for a kind of weather.
enum WorldWeather : uint32_t
{
	WorldWeatherAuto,
	WorldWeatherClear,
	WorldWeatherCloudy,
	WorldWeatherStormy,
	WorldWeatherFoggy,
	WorldWeatherCount,
};

uint32_t WorldOptions_Weather();
void WorldOptions_SetWeather(uint32_t weather);

// The time of day in minutes since midnight. 0 = the game decides, so midnight itself is 1440.
constexpr uint32_t WorldTimeAuto = 0;

uint32_t WorldOptions_TimeOfDay();
void WorldOptions_SetTimeOfDay(uint32_t minutes);

// Cars on the roads, in percent of what the game wants there.
uint32_t WorldOptions_Traffic();
void WorldOptions_SetTraffic(uint32_t percent);
