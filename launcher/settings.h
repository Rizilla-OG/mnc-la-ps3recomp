// What can be set, and the words for it. docs/OPTIONS.md says more about each one.

#pragma once

#include <array>
#include <cstddef>
#include <span>
#include <string_view>
#include <vector>

struct Choice
{
	const char *value = nullptr;
	const char *caption = nullptr;
};

struct Setting
{
	const char *caption = nullptr;
	const char *help = nullptr;
	const char *option = nullptr; // its name as a launch option
	const char *menuName = nullptr; // its name in graphics.cfg, null when the pause menu does not have it
	const char *unset = nullptr; // what the game takes when nobody has set it
	std::vector<Choice> choices;
};

// A page of the launcher: a few settings with a word about them.
struct SettingsPage
{
	const char *caption = nullptr;
	const char *about = nullptr;
	std::vector<Setting> settings;
};

const SettingsPage &GraphicsPage();
const SettingsPage &DisplayPage();
const SettingsPage &WorldPage();
const SettingsPage &GamePage();
const SettingsPage &VoicePage();
const SettingsPage &TroublePage();

// The levels of QUALITY, as in the pause menu: what each one sets.
constexpr size_t QualityLevels = 4;
struct QualityPart
{
	std::string_view menuName;
	std::array<const char *, QualityLevels> values;
};
extern const std::array<const char *, QualityLevels> QualityNames;
std::span<const QualityPart> QualityParts();
