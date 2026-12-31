// mnc: graphics and world settings and an exit entry in the game's own pause menu.
//
// The SETTINGS tab of the pause menu gets five more entries, GRAPHICS, WORLD, TROPHIES, ONLINE ACCOUNT and EXIT GAME.
// The first four show a page of their own in the same tab. GRAPHICS and WORLD have one line for each setting and BACK;
// GRAPHICS has one more page, DISPLAY. Accept steps a setting to its next value, which shows at once. TROPHIES lists the
// trophies of the set on the disc, a few at a time; accept shows one with its description (mnc_trophy_popup). ONLINE
// ACCOUNT shows who is signed in at the player's server (mnc_online_server.h) and opens the window for signing in
// (mnc_sign_in_form). It has two more pages, FRIENDS (mnc_online_friends.h), with a page for each of them, and VOICE CHAT
// (mnc_voice_chat.h). EXIT GAME asks for a second press, then ends the game the way closing its window does.
//
// How the entries get there. The game fills a tab from the child objects of a UI object, SettingsMenu,
// and shows those with their "visible" flag set. The released game has eight children more than it ever
// shows, left over from its development ("Quit (Dev Only)" and the like). Five of them become our entries.
// While a page of ours is shown, its lines borrow the first children there are, the game's own entries too: each gets a caption of ours, and its own back when the page is left.
//
// Two functions of the game are wrapped for that (the linker's --wrap option, mnc_graphics_menu.cmake):
// the one that builds the lists, before which the flags have to be right, and the one that handles the
// buttons, which has to leave our entries to us.
//
// The settings are kept in $XDG_CONFIG_HOME/mnc-la-ps3recomp/graphics.cfg (~/.config without that variable), one
// "name value" pair on a line. They are read when the program loads and handed to the runtime through its
// environment variables, so a variable set by the user counts more than the file.
//
// MNC_GRAPHICS_MENU=0 leaves the menu as the game made it.

// The lifted code's own header (ppu_context and guest memory access), from the build's RECOMP_DIR.
#include <ppu_recomp.h>

#include "mnc_distance.h"
#include "mnc_focus_pause.h"
#include "mnc_frame_hooks.h"
#include "mnc_hud_place.h"
#include "mnc_hud_rate.h"
#include "mnc_lifted_calls.h"
#include "mnc_online_account.h"
#include "mnc_online_friends.h"
#include "mnc_screen_shape.h"
#include "mnc_sign_in_form.h"
#include "mnc_traffic_limit.h"
#include "mnc_trophy_popup.h"
#include "mnc_voice_chat.h"
#include "mnc_world_options.h"

#include <rsx_vulkan_backend.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <optional>
#include <string>
#include <system_error>
#include <vector>

// The names the linker's --wrap option gives the two sides: calls to the lifted function land in ours,
// and the second name is the lifted function itself.
void BuildPauseLists(ppu_context *ctx) __asm__("__wrap__Z13func_00458E98P11ppu_context");
void LiftedBuildPauseLists(ppu_context *ctx) __asm__("__real__Z13func_00458E98P11ppu_context");
void PausePanelEvent(ppu_context *ctx) __asm__("__wrap__Z13func_00460188P11ppu_context");
void LiftedPausePanelEvent(ppu_context *ctx) __asm__("__real__Z13func_00460188P11ppu_context");

namespace
{

// The fields of the game's UIObject that we use, as offsets in bytes. All are 32 bits, big endian.
constexpr uint32_t ObjectFlags = 0x10;
constexpr uint32_t ObjectName = 0x14; // guest address of a C string
constexpr uint32_t ObjectParent = 0x20;
constexpr uint32_t ObjectNextSibling = 0x24;
constexpr uint32_t ObjectFirstChild = 0x2C;
constexpr uint32_t ObjectCaption = 0x30; // guest address of a C string, shown as it is

constexpr uint32_t FlagVisible = 0x2;
constexpr uint32_t FlagGreyed = 0x10;
constexpr uint32_t FlagOpen = 0x20; // only seen on the form of the pause menu: set as long as the menu is on the screen

// Where the panel with the tabs is in that form, which is a UIObject too.
constexpr uint32_t PanelInForm = 0x1E0;

// The list of the SETTINGS tab in the panel, and the line selected in a list.
constexpr uint32_t PanelSettingsList = 0x680;
constexpr uint32_t ListSelectedLine = 0xB8;
constexpr uint32_t NoLine = 0xFFFFFFFF; // -1, no line selected

// Button events of the panel.
constexpr uint32_t EventAccept = 0x37;
constexpr uint32_t EventBack = 0x38; // mnc: guess, the option screens close on it

// The pages of the SETTINGS tab.
enum class Page
{
	Main,
	Graphics,
	Display, // opened from Graphics
	World,
	Trophies,
	Online,
	Voice, // opened from Online
	Friends, // the same
	Friend, // one of them, opened from Friends
};

// What accept does on an entry of ours.
enum class Action : uint32_t
{
	OpenGraphics,
	OpenDisplay,
	OpenWorld,
	OpenTrophies,
	OpenOnline,
	Quality,
	Resolution,
	Shadows,
	Reflections,
	Distance,
	AntiAliasing,
	Upscaling,
	TextureFilter,
	VSync,
	FpsLimit,
	Fullscreen,
	Aspect,
	HudPlace,
	HudRate,
	FocusPause,
	Weather,
	TimeOfDay,
	Traffic,
	MaxCars,
	Trophy, // the first trophy of the page ...
	TrophyLast = Trophy + 7, // ... and the last; one action for each, since each has a caption
	MoreTrophies,
	AccountName, // only shows who is signed in
	SignIn,
	SignUp,
	ChangePassword,
	SignOut,
	OpenVoice,
	VoiceChat,
	PushToTalk,
	TalkButton,
	VoiceVolume,
	Microphone, // only shows whether there is one
	OpenFriends,
	NoFriendsYet, // only shows that the server does not answer
	AddFriend,
	Person, // the first friend of the page, as Trophy ...
	PersonLast = Person + 6, // ... and the last
	MoreFriends,
	PersonName, // only shows whose page it is
	AcceptRequest,
	RefuseRequest,
	CancelRequest,
	RemoveFriend,
	Back,
	Exit,
	Count,
};

// The lines of our pages, from the top. The game has 11 objects for them.
const std::vector<Action> graphicsLines = {Action::Quality, Action::Resolution, Action::Shadows, Action::Reflections, Action::Distance,
	Action::AntiAliasing, Action::Upscaling, Action::TextureFilter, Action::OpenDisplay, Action::Back};
const std::vector<Action> displayLines = {Action::Fullscreen, Action::Aspect, Action::HudPlace, Action::VSync, Action::FpsLimit, Action::HudRate, Action::FocusPause, Action::Back};
const std::vector<Action> worldLines = {Action::Weather, Action::TimeOfDay, Action::Traffic, Action::Back}; // Action::MaxCars: see mnc_traffic_limit.cpp
const std::vector<Action> voiceLines = {Action::VoiceChat, Action::PushToTalk, Action::TalkButton, Action::VoiceVolume, Action::Microphone, Action::Back};

// The most trophies on one page of their list.
constexpr uint32_t TrophiesOnPage = static_cast<uint32_t>(Action::TrophyLast) - static_cast<uint32_t>(Action::Trophy) + 1;

// The same for friends.
constexpr uint32_t FriendsOnPage = static_cast<uint32_t>(Action::PersonLast) - static_cast<uint32_t>(Action::Person) + 1;

constexpr uint32_t CaptionBytes = 48;

// EBOOT addresses of the names of the objects that become our entries of the main page.
constexpr uint32_t NameForGraphics = 0x00A0DDA8; // PM_ChooseTOD
constexpr uint32_t NameForWorld = 0x00A0DD90; // PM_ChooseVehicle
constexpr uint32_t NameForTrophies = 0x00A0DD68; // PM_SpecialAbility
constexpr uint32_t NameForOnline = 0x00A0DD80; // PM_TestMovie
constexpr uint32_t NameForExit = 0x00A0DDB8; // PM_Quit

// The game's objects that we use, as guest addresses. Looked up when the menu first opens.
struct MenuObjects
{
	uint32_t tab = 0; // SettingsMenu
	uint32_t openGraphics = 0;
	uint32_t openWorld = 0;
	uint32_t openTrophies = 0;
	uint32_t openOnline = 0;
	uint32_t exit = 0;
	std::vector<uint32_t> lines; // all children of the tab that can be a line, in their order on screen
	uint32_t captions = 0; // our texts, CaptionBytes for each action; 0 until all of this has been found
};
MenuObjects objects;

// What an object of the tab was like before a page of ours borrowed or hid it.
struct SavedObject
{
	uint32_t object;
	uint32_t flags;
	uint32_t caption;
	uint32_t flagsOnPage; // what we set its flags to
};

using Clock = std::chrono::steady_clock;

// How long the list stays at its top after a page of ours: more than two steps of the menu's movie (30 a second).
constexpr std::chrono::milliseconds TimeAtTop(100);

// A line to select a moment later.
struct LaterSelection
{
	Page page = Page::Main; // the page it is on
	uint32_t entry = 0; // the object whose line it is, 0 = nothing to do
	uint32_t panel = 0;
	Clock::time_point when;
};

// The menu's state. Only the game's main thread runs the menu.
struct MenuState
{
	Page page = Page::Main;
	bool exitAsked = false; // EXIT GAME was pressed once
	uint32_t firstTrophy = 0; // the first one on the page of the list
	std::vector<Action> trophyLines; // that page's lines
	std::vector<Action> onlineLines; // the lines of ONLINE ACCOUNT, which depend on who is signed in
	std::vector<OnlineFriend> friends; // as they were when FRIENDS was last filled
	uint32_t firstFriend = 0; // the first one on its page
	std::vector<Action> friendsLines; // that page's lines
	OnlineFriend person; // whose page Friend is
	std::vector<Action> friendLines; // and its lines
	bool removeAsked = false; // REMOVE FRIEND was pressed once
	uint32_t accountChanges = 0; // the state of the account that ONLINE ACCOUNT and the pages behind it show ...
	uint32_t friendChanges = 0; // ... and that of the friends
	uint32_t panel = 0; // the panel, once the menu has been open
	std::vector<SavedObject> saved; // all of the tab, while a page of ours is shown
	LaterSelection later;
};
MenuState menu;

// One setting: its name in the file, the runtime's variable for its first value, and the values that
// accept steps through.
struct Setting
{
	const char *name = nullptr;
	const char *variable = nullptr;
	std::vector<uint32_t> steps;
	uint32_t (*get)() = nullptr;
	void (*set)(uint32_t) = nullptr;
};

const Setting resolution = {"resolution", "PS3RECOMP_RES_SCALE", {100, 150, 200, 300}, rsx_vulkan_backend_render_scale, rsx_vulkan_backend_set_render_scale};
const Setting shadows = {"shadows", "PS3RECOMP_SHADOW_SCALE", {1, 2, 3, 4}, rsx_vulkan_backend_shadow_scale, rsx_vulkan_backend_set_shadow_scale};
const Setting reflections = {"reflections", "PS3RECOMP_REFLECTION_SCALE", {1, 2, 3, 4}, rsx_vulkan_backend_reflection_scale, rsx_vulkan_backend_set_reflection_scale};
const Setting distance = {"distance", "MNC_DISTANCE", {DistanceAsOnPs3, 2, 3, DistanceSharp}, Distance_Get, Distance_Set};
const Setting antiAliasing = {"antialiasing", "PS3RECOMP_ANTIALIAS", {RSX_VULKAN_ANTIALIAS_OFF, RSX_VULKAN_ANTIALIAS_FXAA, RSX_VULKAN_ANTIALIAS_SMAA},
	rsx_vulkan_backend_antialias, rsx_vulkan_backend_set_antialias};
const Setting upscaling = {"upscaling", "PS3RECOMP_UPSCALING", {RSX_VULKAN_UPSCALING_OFF, RSX_VULKAN_UPSCALING_NATIVE, RSX_VULKAN_UPSCALING_QUALITY, RSX_VULKAN_UPSCALING_PERFORMANCE, RSX_VULKAN_UPSCALING_FAST},
	rsx_vulkan_backend_upscaling, rsx_vulkan_backend_set_upscaling};
const Setting textureFilter = {"texture_filter", "PS3RECOMP_ANISOTROPY", {1, 4, 8, 16}, rsx_vulkan_backend_anisotropy, rsx_vulkan_backend_set_anisotropy};
const Setting vsync = {"vsync", "PS3RECOMP_VSYNC", {0, 1},
	[]() -> uint32_t
	{ return rsx_vulkan_backend_vsync() != 0 ? 1 : 0; },
	[](const uint32_t on)
	{ rsx_vulkan_backend_set_vsync(on != 0 ? 1 : 0); }};
const Setting fpsLimit = {"fps_limit", "PS3RECOMP_FPS_LIMIT", {0, 30, 60, 72, 120, 144, 240}, rsx_vulkan_backend_fps_limit, rsx_vulkan_backend_set_fps_limit};
const Setting fullscreen = {"fullscreen", "PS3RECOMP_FULLSCREEN", {0, 1},
	[]() -> uint32_t
	{ return rsx_vulkan_backend_fullscreen() != 0 ? 1 : 0; },
	[](const uint32_t on)
	{ rsx_vulkan_backend_set_fullscreen(on != 0 ? 1 : 0); }};
const Setting aspect = {"aspect", "MNC_ASPECT", {ScreenShapeAuto, ScreenShape16To9, ScreenShape16To10, ScreenShape21To9, ScreenShape32To9, ScreenShape4To3},
	ScreenShape_Get, ScreenShape_Set};
const Setting hudPlace = {"hud_place", "MNC_HUD_PLACE", {HudPlaceCenter, HudPlaceEdges}, HudPlace_Get, HudPlace_Set};
const Setting hudRate = {"hud_rate", "MNC_HUD_HZ", {HudRateEveryFrame, HudRateOriginal, 60}, HudRate_Get, HudRate_Set};
const Setting focusPause = {"focus_pause", "MNC_FOCUS_PAUSE", {0, 1}, FocusPause_Get, FocusPause_Set};
const Setting weather = {"weather", "MNC_WEATHER", {WorldWeatherAuto, WorldWeatherClear, WorldWeatherCloudy, WorldWeatherStormy, WorldWeatherFoggy},
	WorldOptions_Weather, WorldOptions_SetWeather};
// 5:45, 8:00, 12:00, 15:00, 17:30, 18:30 and 22:00
const Setting timeOfDay = {"time_of_day", "MNC_TIME_OF_DAY", {WorldTimeAuto, 345, 480, 720, 900, 1050, 1110, 1320}, WorldOptions_TimeOfDay, WorldOptions_SetTimeOfDay};
const Setting traffic = {"traffic", "MNC_TRAFFIC", {0, 50, 100, 150, 200, 300}, WorldOptions_Traffic, WorldOptions_SetTraffic};
const Setting maxCars = {"max_cars", "MNC_MAX_CARS", {TrafficLimitOriginal, 130, 160, TrafficLimitMost}, TrafficLimit_Get, TrafficLimit_Set};
const Setting voiceChat = {"voice_chat", "MNC_VOICE_CHAT", {0, 1}, VoiceChat_Get, VoiceChat_Set};
const Setting pushToTalk = {"push_to_talk", "MNC_PUSH_TO_TALK", {0, 1}, PushToTalk_Get, PushToTalk_Set};
const Setting talkButton = {"talk_button", "MNC_TALK_BUTTON", {TalkButtonDown, TalkButtonL3, TalkButtonR3, TalkButtonL1, TalkButtonR1, TalkButtonSelect, TalkButtonNone},
	TalkButton_Get, TalkButton_Set};
const Setting voiceVolume = {"voice_volume", "MNC_VOICE_VOLUME", {25, 50, 75, 100, 125, 150, 200}, VoiceVolume_Get, VoiceVolume_Set};
const Setting *const settings[] = {&resolution, &shadows, &reflections, &distance, &antiAliasing, &upscaling, &textureFilter, &vsync, &fpsLimit, &fullscreen, &aspect, &hudPlace, &hudRate, &focusPause, &weather, &timeOfDay, &traffic, &maxCars,
	&voiceChat, &pushToTalk, &talkButton, &voiceVolume};

// The levels of quality, from the game as it was to all there is. SHADOWS, REFLECTIONS and DISTANCE have a step for each.
const std::vector<const char *> levelNames = {"PS3", "PS4", "PS5", "PCMR"};

// What QUALITY sets: a setting and its value at each level.
struct QualityPart
{
	const Setting *setting;
	std::array<uint32_t, 4> values;
};
const QualityPart qualityParts[] = {
	{&resolution, {100, 200, 300, 300}},
	{&shadows, {1, 2, 3, 4}},
	{&reflections, {1, 2, 3, 4}},
	{&distance, {DistanceAsOnPs3, 2, 3, DistanceSharp}},
	{&antiAliasing, {RSX_VULKAN_ANTIALIAS_OFF, RSX_VULKAN_ANTIALIAS_FXAA, RSX_VULKAN_ANTIALIAS_SMAA, RSX_VULKAN_ANTIALIAS_SMAA}},
	{&textureFilter, {1, 4, 8, 16}},
};

// The height of the picture at the game's own resolution. The setting is a percentage of it.
constexpr uint32_t PictureHeight = 720;

// ---- the settings file ----

// Where the settings are kept. Empty when neither variable is set.
std::string
SettingsFile()
{
	const char *configHome = getenv("XDG_CONFIG_HOME");
	if (configHome != nullptr && *configHome != '\0')
	{
		return std::string(configHome) + "/mnc-la-ps3recomp/graphics.cfg";
	}
	const char *home = getenv("HOME");
	return home != nullptr && *home != '\0' ? std::string(home) + "/.config/mnc-la-ps3recomp/graphics.cfg" : std::string();
}

// The level for DISTANCE in a file that was written before there was such a line: the one that SHADOWS and
// REFLECTIONS are both at, so that a QUALITY chosen back then is still one of ours. None when they differ.
std::optional<uint32_t>
DistanceForOlderFile(const std::map<std::string, uint32_t> &values)
{
	const auto ours = values.find(distance.name);
	const auto shadowLevel = values.find(shadows.name);
	const auto reflectionLevel = values.find(reflections.name);
	const bool isOlder = ours == values.end() && shadowLevel != values.end() && reflectionLevel != values.end();
	if (!isOlder || shadowLevel->second != reflectionLevel->second)
	{
		return std::nullopt;
	}
	return shadowLevel->second;
}

// Hands the values in the file to the runtime, which reads its variables when it starts the renderer.
// Names we do not know are skipped. Returns how many were set.
int
LoadSettings()
{
	std::ifstream file(SettingsFile());
	int count = 0;
	std::map<std::string, uint32_t> values;
	std::string name;
	uint32_t value = 0;
	while (file >> name >> value)
	{
		values[name] = value;
		const auto *const known = std::find_if(std::begin(settings), std::end(settings), [&name](const Setting *setting)
			{ return name == setting->name; });
		if (known != std::end(settings) && setenv((*known)->variable, std::to_string(value).c_str(), 0) == 0)
		{
			count++;
		}
	}
	if (const std::optional<uint32_t> level = DistanceForOlderFile(values))
	{
		setenv(distance.variable, std::to_string(*level).c_str(), 0);
	}
	return count;
}

// Writes all settings as they are now. A file that cannot be written only costs the memory of them.
void
SaveSettings()
{
	const std::string path = SettingsFile();
	if (path.empty())
	{
		return;
	}
	std::error_code failed;
	std::filesystem::create_directories(std::filesystem::path(path).parent_path(), failed);
	std::ofstream file(path);
	for (const Setting *const setting : settings)
	{
		file << setting->name << ' ' << setting->get() << '\n';
	}
	if (!file)
	{
		fprintf(stderr, "[mnc] the settings could not be written to %s\n", path.c_str());
	}
}

// Steps a setting to its next value, the first one after the last, and keeps it.
void
StepSetting(const Setting &setting)
{
	const auto next = std::upper_bound(setting.steps.begin(), setting.steps.end(), setting.get());
	setting.set(next != setting.steps.end() ? *next : setting.steps.front());
	SaveSettings();
}

// The level that all parts of the quality are at. None when they were set one by one and do not match.
std::optional<size_t>
QualityLevel()
{
	for (size_t level = 0; level < levelNames.size(); level++)
	{
		if (std::all_of(std::begin(qualityParts), std::end(qualityParts), [level](const QualityPart &part)
				{ return part.setting->get() == part.values[level]; }))
		{
			return level;
		}
	}
	return std::nullopt;
}

// Goes to the next level of quality, the first one after the last or when there was none, and keeps it.
void
StepQuality()
{
	const std::optional<size_t> before = QualityLevel();
	const size_t level = before ? (*before + 1) % levelNames.size() : 0;
	for (const QualityPart &part : qualityParts)
	{
		part.setting->set(part.values[level]);
	}
	SaveSettings();
}

// ---- calls into the game ----

// Calls a lifted function with two arguments, from inside a wrapped one, and returns its result. It gets
// a copy of the registers, so the wrapped function still finds its own.
uint32_t
CallGame(void (*function)(ppu_context *), const ppu_context *caller, const uint32_t first, const uint32_t second = 0)
{
	ppu_context registers = *caller;
	registers.gpr[3] = first;
	registers.gpr[4] = second;
	function(&registers);
	RunQueuedTailCalls(&registers);
	return static_cast<uint32_t>(registers.gpr[3]);
}

// mnc: EBOOT 0x002B3740, finds a UI object by its name (a guest address). 0 when there is none.
uint32_t
FindObject(const ppu_context *ctx, const uint32_t name)
{
	return CallGame(func_002B3740, ctx, name);
}

// Fills the list of the SETTINGS tab again and selects a line in it.
// mnc: EBOOT 0x00415CB0, sets the selected line of a list (r3 = list, r4 = line). It draws the list again
// only when the line is another one than before. A new caption has to show at once, so no line is
// selected when we call it.
void
RebuildList(const ppu_context *ctx, const uint32_t panel, const uint32_t line)
{
	CallGame(LiftedBuildPauseLists, ctx, panel);
	vm_write32(panel + PanelSettingsList + ListSelectedLine, NoLine);
	CallGame(func_00415CB0, ctx, panel + PanelSettingsList, line);
}

// ---- the entries ----

// Calls visit with each child object of the SETTINGS tab, in their order on screen.
template <typename Visit>
void
ForEachChild(const uint32_t tab, const Visit &visit)
{
	for (uint32_t object = vm_read32(tab + ObjectFirstChild); object != 0; object = vm_read32(object + ObjectNextSibling))
	{
		visit(object);
	}
}

// Whether an object is one of the lines drawn between entries (PM_Separator2), which cannot be selected.
bool
IsSeparator(const uint32_t object)
{
	const uint32_t name = vm_read32(object + ObjectName);
	return name != 0 && strstr(reinterpret_cast<const char *>(vm_base + name), "Separator") != nullptr;
}

// Looks up the game's objects for our entries and gets guest memory for their captions, the first time.
// False when one is missing, which leaves the menu as it is.
// mnc: EBOOT 0x000106C0, the game's operator new: r3 = bytes, returns the address.
bool
FindEntries(const ppu_context *ctx)
{
	if (objects.captions != 0)
	{
		return true;
	}
	objects.openGraphics = FindObject(ctx, NameForGraphics);
	objects.openWorld = FindObject(ctx, NameForWorld);
	objects.openTrophies = FindObject(ctx, NameForTrophies);
	objects.openOnline = FindObject(ctx, NameForOnline);
	objects.exit = FindObject(ctx, NameForExit);
	if (objects.openGraphics == 0 || objects.openWorld == 0 || objects.openTrophies == 0 || objects.openOnline == 0 || objects.exit == 0)
	{
		return false;
	}
	objects.tab = vm_read32(objects.openGraphics + ObjectParent);
	objects.lines.clear();
	ForEachChild(objects.tab, [](const uint32_t object)
		{
			if (!IsSeparator(object))
			{
				objects.lines.push_back(object);
			} });
	constexpr size_t TrophyPageLines = TrophiesOnPage + 2; // MORE and BACK
	constexpr size_t FriendsPageLines = FriendsOnPage + 3; // ADD FRIEND too
	if (objects.lines.size() < std::max({graphicsLines.size(), displayLines.size(), worldLines.size(), voiceLines.size(), TrophyPageLines, FriendsPageLines}))
	{
		fprintf(stderr, "[mnc] pause menu: only %zu lines, our pages need more and stay off\n", objects.lines.size());
		return false;
	}
	objects.captions = CallGame(func_000106C0, ctx, CaptionBytes * static_cast<uint32_t>(Action::Count));
	return objects.captions != 0;
}

// The name of a setting's value: the one at the same place in names as the value in the setting's steps.
// A value set by hand, between two steps, goes by the lower one.
std::string
NameOfValue(const Setting &setting, const std::vector<const char *> &names)
{
	const auto above = std::upper_bound(setting.steps.begin(), setting.steps.end(), setting.get());
	const auto step = static_cast<size_t>(std::distance(setting.steps.begin(), above));
	return names[std::min(step > 0 ? step - 1 : 0, names.size() - 1)];
}

// The number of the trophy that a line of the list stands for. Nothing for other entries.
std::optional<uint32_t>
TrophyOf(const Action action)
{
	if (action < Action::Trophy || action > Action::TrophyLast)
	{
		return std::nullopt;
	}
	return menu.firstTrophy + static_cast<uint32_t>(action) - static_cast<uint32_t>(Action::Trophy);
}

// A player's name in capitals, like the rest of the menu.
std::string
InCapitals(std::string text)
{
	std::transform(text.begin(), text.end(), text.begin(), [](const char letter)
		{ return letter >= 'a' && letter <= 'z' ? static_cast<char>(letter - 'a' + 'A') : letter; });
	return text;
}

// The friend that a line of FRIENDS stands for, as a place in menu.friends. Nothing for other entries.
std::optional<size_t>
FriendOf(const Action action)
{
	if (action < Action::Person || action > Action::PersonLast)
	{
		return std::nullopt;
	}
	const size_t place = menu.firstFriend + static_cast<size_t>(action) - static_cast<size_t>(Action::Person);
	return place < menu.friends.size() ? std::optional(place) : std::nullopt;
}

// The line for a friend: the name and how things are.
std::string
FriendLine(const OnlineFriend &person)
{
	const std::string name = InCapitals(person.name);
	switch (person.state)
	{
		case FriendState::AsksMe:
			return name + ": WANTS TO BE FRIENDS";
		case FriendState::Online:
			return name + ": ONLINE";
		case FriendState::Asked:
			return name + ": REQUEST SENT";
		default:
			return name + ": OFFLINE";
	}
}

// The line that opens FRIENDS. Requests that wait for an answer are more important than who is online.
std::string
FriendsLine()
{
	const std::vector<OnlineFriend> friends = OnlineFriends_List();
	const auto countOf = [&friends](const FriendState state)
	{
		return std::count_if(friends.begin(), friends.end(), [state](const OnlineFriend &person)
			{ return person.state == state; });
	};
	const auto requests = countOf(FriendState::AsksMe);
	if (requests > 0)
	{
		return "FRIENDS: " + std::to_string(requests) + (requests == 1 ? " REQUEST" : " REQUESTS");
	}
	const auto online = countOf(FriendState::Online);
	return online > 0 ? "FRIENDS: " + std::to_string(online) + " ONLINE" : "FRIENDS";
}

// The line that says who is signed in.
std::string
AccountLine()
{
	const OnlineStatus status = OnlineAccount_Status();
	if (status.state == OnlineState::Off)
	{
		return "NO SERVER SET";
	}
	if (status.state == OnlineState::Trying)
	{
		return "SERVER DOES NOT ANSWER YET";
	}
	if (status.state != OnlineState::SignedIn)
	{
		return "NOT SIGNED IN";
	}
	return "SIGNED IN: " + InCapitals(status.name);
}

// The text of an entry, with the value it stands at.
std::string
CaptionOf(const Action action)
{
	switch (action)
	{
		case Action::OpenGraphics:
			return "GRAPHICS";
		case Action::OpenDisplay:
			return "DISPLAY";
		case Action::OpenWorld:
			return "WORLD";
		case Action::OpenTrophies:
			return "TROPHIES";
		case Action::OpenOnline:
			return "ONLINE ACCOUNT";
		case Action::AccountName:
			return AccountLine();
		case Action::SignIn:
			return "SIGN IN";
		case Action::SignUp:
			return "CREATE ACCOUNT";
		case Action::ChangePassword:
			return "CHANGE PASSWORD";
		case Action::SignOut:
			return "SIGN OUT";
		case Action::OpenVoice:
			return "VOICE CHAT";
		case Action::VoiceChat:
			return voiceChat.get() != 0 ? "VOICE CHAT: ON" : "VOICE CHAT: OFF";
		case Action::PushToTalk:
			return pushToTalk.get() != 0 ? "PUSH TO TALK: ON" : "PUSH TO TALK: OFF";
		case Action::TalkButton:
			return talkButton.get() == TalkButtonNone ? "TALK: KEY V" : "TALK: " + NameOfValue(talkButton, {"D-PAD DOWN", "L3", "R3", "L1", "R1", "SELECT", ""}) + ", KEY V";
		case Action::VoiceVolume:
			return "VOICE VOLUME: " + std::to_string(voiceVolume.get()) + "%";
		case Action::Microphone:
			return Microphone_IsThere() ? "MICROPHONE: READY" : "MICROPHONE: NONE";
		case Action::OpenFriends:
			return FriendsLine();
		case Action::NoFriendsYet:
			return "SERVER DOES NOT ANSWER YET";
		case Action::AddFriend:
			return "ADD FRIEND";
		case Action::PersonName:
			return FriendLine(menu.person);
		case Action::AcceptRequest:
			return "ACCEPT REQUEST";
		case Action::RefuseRequest:
			return "REFUSE REQUEST";
		case Action::CancelRequest:
			return "CANCEL REQUEST";
		case Action::RemoveFriend:
			return menu.removeAsked ? "PRESS AGAIN TO REMOVE" : "REMOVE FRIEND";
		case Action::Quality:
		{
			const std::optional<size_t> level = QualityLevel();
			return std::string("QUALITY: ") + (level ? levelNames[*level] : "CUSTOM");
		}
		case Action::Resolution:
			return "RESOLUTION: " + std::to_string(PictureHeight * resolution.get() / 100) + "P";
		case Action::Shadows:
			return "SHADOWS: " + NameOfValue(shadows, levelNames);
		case Action::Reflections:
			return "REFLECTIONS: " + NameOfValue(reflections, levelNames);
		case Action::Distance:
			return "DISTANCE: " + NameOfValue(distance, levelNames);
		case Action::AntiAliasing:
			return "ANTI-ALIASING: " + NameOfValue(antiAliasing, {"OFF", "FXAA", "SMAA"});
		case Action::Upscaling:
			return "UPSCALING: " + NameOfValue(upscaling, {"OFF", "FSR 3 NATIVE", "FSR 3 QUALITY", "FSR 3 PERFORMANCE", "FAST"});
		case Action::TextureFilter:
			return textureFilter.get() > 1 ? "TEXTURE FILTER: " + std::to_string(textureFilter.get()) + "X" : "TEXTURE FILTER: NORMAL";
		case Action::VSync:
			return vsync.get() != 0 ? "VSYNC: ON" : "VSYNC: OFF";
		case Action::FpsLimit:
			return fpsLimit.get() != 0 ? "FPS LIMIT: " + std::to_string(fpsLimit.get()) : "FPS LIMIT: OFF";
		case Action::Fullscreen:
			return fullscreen.get() != 0 ? "FULLSCREEN: ON" : "FULLSCREEN: OFF";
		case Action::Aspect:
			return "ASPECT: " + NameOfValue(aspect, {"AUTO", "16:9", "16:10", "21:9", "32:9", "4:3"});
		case Action::HudPlace:
			return "HUD: " + NameOfValue(hudPlace, {"CENTER", "EDGES"});
		case Action::HudRate:
			return hudRate.get() == HudRateEveryFrame ? "HUD RATE: EVERY FRAME" : "HUD RATE: " + std::to_string(hudRate.get());
		case Action::FocusPause:
			return focusPause.get() != 0 ? "PAUSE ON FOCUS LOSS: ON" : "PAUSE ON FOCUS LOSS: OFF";
		case Action::Weather:
			return "WEATHER: " + NameOfValue(weather, {"AUTO", "CLEAR", "CLOUDY", "STORMY", "FOGGY"});
		case Action::TimeOfDay:
			return "TIME: " + NameOfValue(timeOfDay, {"AUTO", "DAWN", "MORNING", "NOON", "AFTERNOON", "SUNSET", "DUSK", "NIGHT"});
		case Action::Traffic:
			return "TRAFFIC: " + NameOfValue(traffic, {"OFF", "LOW", "NORMAL", "HIGH", "VERY HIGH", "EXTREME"});
		case Action::MaxCars:
			return maxCars.get() == TrafficLimitOriginal ? "MAX CARS: PS3" : "MAX CARS: " + std::to_string(maxCars.get());
		case Action::MoreTrophies:
		case Action::MoreFriends:
			return "MORE";
		case Action::Back:
			return "BACK";
		case Action::Exit:
			return menu.exitAsked ? "PRESS AGAIN TO EXIT" : "EXIT GAME";
		default:
			break;
	}
	if (const std::optional<size_t> place = FriendOf(action))
	{
		return FriendLine(menu.friends[*place]);
	}
	const std::optional<uint32_t> trophy = TrophyOf(action);
	return trophy ? Trophies_Line(*trophy) : std::string();
}

// Makes an object of the game show as the entry for an action.
void
ShowEntry(const uint32_t object, const Action action)
{
	const uint32_t caption = objects.captions + CaptionBytes * static_cast<uint32_t>(action);
	char text[CaptionBytes] = {};
	snprintf(text, sizeof(text), "%s", CaptionOf(action).c_str());
	memcpy(vm_base + caption, text, sizeof(text));
	vm_write32(object + ObjectCaption, caption);
	vm_write32(object + ObjectFlags, (vm_read32(object + ObjectFlags) & ~FlagGreyed) | FlagVisible);
}

// The lines of a page of ours.
const std::vector<Action> &
LinesOf(const Page page)
{
	switch (page)
	{
		case Page::World:
			return worldLines;
		case Page::Display:
			return displayLines;
		case Page::Trophies:
			return menu.trophyLines;
		case Page::Online:
			return menu.onlineLines;
		case Page::Voice:
			return voiceLines;
		case Page::Friends:
			return menu.friendsLines;
		case Page::Friend:
			return menu.friendLines;
		default:
			return graphicsLines;
	}
}

// Writes the captions, and shows our entries of the current page.
void
RefreshEntries()
{
	if (menu.page == Page::Main)
	{
		ShowEntry(objects.openGraphics, Action::OpenGraphics);
		ShowEntry(objects.openWorld, Action::OpenWorld);
		if (Trophies_Count() != 0)
		{
			ShowEntry(objects.openTrophies, Action::OpenTrophies);
		}
		if (OnlineAccount_Status().state != OnlineState::Off || VoiceChat_IsThere()) // the game's LAN play needs no server
		{
			ShowEntry(objects.openOnline, Action::OpenOnline);
		}
		ShowEntry(objects.exit, Action::Exit);
		return;
	}
	const std::vector<Action> &lines = LinesOf(menu.page);
	for (size_t i = 0; i < lines.size(); i++)
	{
		ShowEntry(objects.lines[i], lines[i]);
	}
	for (SavedObject &saved : menu.saved)
	{
		saved.flagsOnPage = vm_read32(saved.object + ObjectFlags);
	}
}

// Hides everything in the tab.
void
HideEntries()
{
	ForEachChild(objects.tab, [](const uint32_t object)
		{ vm_write32(object + ObjectFlags, vm_read32(object + ObjectFlags) & ~FlagVisible); });
}

// Goes to the page of the list that starts with a trophy, or to the first one past the last trophy. RefreshEntries has
// to follow.
void
ShowTrophiesFrom(const uint32_t first)
{
	const uint32_t count = Trophies_Count();
	menu.firstTrophy = first < count ? first : 0;
	menu.trophyLines.clear();
	for (uint32_t i = 0; i < std::min(TrophiesOnPage, count - menu.firstTrophy); i++)
	{
		menu.trophyLines.push_back(static_cast<Action>(static_cast<uint32_t>(Action::Trophy) + i));
	}
	if (count > TrophiesOnPage)
	{
		menu.trophyLines.push_back(Action::MoreTrophies);
	}
	menu.trophyLines.push_back(Action::Back);
	HideEntries(); // the page before may have had more lines
}

// What the page shows is as new as this. To be called before the page asks for it: a change in between is shown again then,
// not missed.
void
RememberChanges()
{
	menu.accountChanges = OnlineAccount_Status().changes;
	menu.friendChanges = OnlineFriends_Changes();
}

// Sets up the lines of ONLINE ACCOUNT for the account as it is now. RefreshEntries has to follow.
void
ShowAccount()
{
	RememberChanges();
	const OnlineStatus status = OnlineAccount_Status();
	menu.onlineLines = {Action::AccountName};
	if (status.state == OnlineState::SignedIn)
	{
		menu.onlineLines.insert(menu.onlineLines.end(), {Action::OpenFriends, Action::ChangePassword, Action::SignOut});
	}
	else if (status.state != OnlineState::Off)
	{
		menu.onlineLines.insert(menu.onlineLines.end(), {Action::SignIn, Action::SignUp});
	}
	if (VoiceChat_IsThere())
	{
		menu.onlineLines.push_back(Action::OpenVoice);
	}
	menu.onlineLines.push_back(Action::Back);
	HideEntries(); // the page before may have had more lines
}

// The same for FRIENDS, from one of them on, or from the first one when there are not that many.
void
ShowFriendsFrom(const uint32_t first)
{
	RememberChanges();
	menu.friends = OnlineFriends_List();
	const auto count = static_cast<uint32_t>(menu.friends.size());
	menu.firstFriend = first < count ? first : 0;
	menu.friendsLines.clear();
	if (!OnlineFriends_AreKnown())
	{
		menu.friendsLines.push_back(Action::NoFriendsYet);
	}
	menu.friendsLines.push_back(Action::AddFriend);
	for (uint32_t i = 0; i < std::min(FriendsOnPage, count - menu.firstFriend); i++)
	{
		menu.friendsLines.push_back(static_cast<Action>(static_cast<uint32_t>(Action::Person) + i));
	}
	if (count > FriendsOnPage)
	{
		menu.friendsLines.push_back(Action::MoreFriends);
	}
	menu.friendsLines.push_back(Action::Back);
	HideEntries(); // the page before may have had more lines
}

// The same for the page of one of them.
void
ShowFriend(const OnlineFriend &person)
{
	menu.person = person;
	menu.removeAsked = false;
	menu.friendLines = {Action::PersonName};
	switch (person.state)
	{
		case FriendState::AsksMe:
			menu.friendLines.insert(menu.friendLines.end(), {Action::AcceptRequest, Action::RefuseRequest});
			break;
		case FriendState::Asked:
			menu.friendLines.push_back(Action::CancelRequest);
			break;
		default:
			menu.friendLines.push_back(Action::RemoveFriend);
			break;
	}
	menu.friendLines.push_back(Action::Back);
	HideEntries(); // the friend may have had more lines before
}

// Switches the page. RefreshEntries has to follow. For a page of ours everything in the tab is hidden,
// and afterwards put back as it was. The game sets the flags of its entries when the menu opens, which it
// may do again before we are back on the main page: what it has changed since then stays.
void
ShowPage(const Page page)
{
	if (page == menu.page)
	{
		return;
	}
	const bool fromMain = menu.page == Page::Main;
	menu.page = page;
	if (page == Page::Main)
	{
		for (const SavedObject &saved : menu.saved)
		{
			const uint32_t flags = vm_read32(saved.object + ObjectFlags);
			const uint32_t changed = flags ^ saved.flagsOnPage;
			vm_write32(saved.object + ObjectFlags, (saved.flags & ~changed) | (flags & changed));
			vm_write32(saved.object + ObjectCaption, saved.caption);
		}
		menu.saved.clear();
		return;
	}
	if (fromMain)
	{
		ForEachChild(objects.tab, [](const uint32_t object)
			{
				const uint32_t flags = vm_read32(object + ObjectFlags);
				menu.saved.push_back({object, flags, vm_read32(object + ObjectCaption), flags & ~FlagVisible}); });
	}
	HideEntries();
}

// What accept does on an object of the tab, on the page being shown. Nothing when the entry is the game's.
std::optional<Action>
ActionOf(const uint32_t object)
{
	if (menu.page == Page::Main)
	{
		if (object == objects.openGraphics)
		{
			return Action::OpenGraphics;
		}
		if (object == objects.openWorld)
		{
			return Action::OpenWorld;
		}
		if (object == objects.openTrophies)
		{
			return Action::OpenTrophies;
		}
		if (object == objects.openOnline)
		{
			return Action::OpenOnline;
		}
		return object == objects.exit ? std::optional(Action::Exit) : std::nullopt;
	}
	const std::vector<Action> &lines = LinesOf(menu.page);
	const auto line = std::find(objects.lines.begin(), objects.lines.end(), object);
	const auto at = static_cast<size_t>(std::distance(objects.lines.begin(), line));
	return at < lines.size() ? std::optional(lines[at]) : std::nullopt;
}

// The line that an entry is on: after all those before it that the page shows.
uint32_t
LineOf(const uint32_t entry)
{
	uint32_t line = 0;
	bool found = false;
	ForEachChild(objects.tab, [entry, &line, &found](const uint32_t object)
		{
			found = found || object == entry;
			if (!found && (vm_read32(object + ObjectFlags) & FlagVisible) != 0)
			{
				line++;
			} });
	return line;
}

// The object whose line on a page of ours opens another one.
uint32_t
EntryOn(const Page page, const Action action)
{
	const std::vector<Action> &lines = LinesOf(page);
	const auto line = std::find(lines.begin(), lines.end(), action);
	return objects.lines[static_cast<size_t>(std::distance(lines.begin(), line))];
}

// The object whose line opens the page that is shown.
uint32_t
EntryOfPage()
{
	switch (menu.page)
	{
		case Page::Display:
			return EntryOn(Page::Graphics, Action::OpenDisplay);
		case Page::World:
			return objects.openWorld;
		case Page::Trophies:
			return objects.openTrophies;
		case Page::Online:
			return objects.openOnline;
		case Page::Voice:
			return EntryOn(Page::Online, Action::OpenVoice);
		case Page::Friends:
			return EntryOn(Page::Online, Action::OpenFriends);
		case Page::Friend:
			return EntryOn(Page::Friends, Action::AddFriend); // the friend may be on another line now, or gone
		default:
			return objects.openGraphics;
	}
}

// The page that the one shown was opened from.
Page
PageBefore()
{
	switch (menu.page)
	{
		case Page::Display:
			return Page::Graphics;
		case Page::Voice:
		case Page::Friends:
			return Page::Online;
		case Page::Friend:
			return Page::Friends;
		default:
			return Page::Main;
	}
}

// Goes from a page of ours back to the one before, to the entry that opened it.
//
// The list is a Flash movie. It scrolls no further than the selected line needs, and lines that a shorter page no
// longer has keep their text. The page before may be the shorter one, so the list has to go to its top first. The movie
// only knows the line that is selected when it takes a step, so SelectLater has to wait for that.
void
LeavePage(const ppu_context *ctx, const uint32_t panel)
{
	const Page before = PageBefore();
	menu.later = {before, EntryOfPage(), panel, Clock::now() + TimeAtTop};
	ShowPage(before);
	if (before == Page::Friends)
	{
		ShowFriendsFrom(menu.firstFriend);
	}
	RefreshEntries();
	RebuildList(ctx, panel, 0);
}

// Selects the entry that LeavePage was asked for, when the list has had its time at the top. Not when the player
// has moved on since. Runs at the start of each frame, on the game's main thread.
void
SelectLater(const ppu_context *ctx)
{
	if (menu.later.entry == 0 || Clock::now() < menu.later.when)
	{
		return;
	}
	const uint32_t list = menu.later.panel + PanelSettingsList;
	if (menu.page == menu.later.page && vm_read32(list + ListSelectedLine) == 0)
	{
		CallGame(func_00415CB0, ctx, list, LineOf(menu.later.entry));
	}
	menu.later = {};
}

// Static initialisation runs before main(), so the hook is there when the menu first opens.
[[maybe_unused]] const bool selectLaterAdded = AddFrameHook(SelectLater);

// Whether the pause menu is on the screen. The game does not tell us when it closes.
bool
IsMenuOpen()
{
	return menu.panel != 0 && (vm_read32(menu.panel - PanelInForm + ObjectFlags) & FlagOpen) != 0;
}

// Fills the page that is shown again, by show, and keeps what is selected: the same line, or the same friend.
template <typename Show>
void
ShowAgain(const ppu_context *ctx, const Show &show)
{
	const std::vector<Action> before = LinesOf(menu.page);
	const uint32_t line = vm_read32(menu.panel + PanelSettingsList + ListSelectedLine);
	const Action selected = line < before.size() ? before[line] : before.front();
	const std::optional<size_t> place = FriendOf(selected);
	const uint32_t account = place ? menu.friends[*place].account : 0;
	show();
	const std::vector<Action> &lines = LinesOf(menu.page);
	const auto isSelected = [selected, place, account](const Action action)
	{
		const std::optional<size_t> now = FriendOf(action);
		return place ? now && menu.friends[*now].account == account : action == selected;
	};
	const auto found = std::find_if(lines.begin(), lines.end(), isSelected);
	const size_t next = found != lines.end() ? static_cast<size_t>(std::distance(lines.begin(), found)) : 0;
	RefreshEntries();
	if (lines.size() >= before.size())
	{
		RebuildList(ctx, menu.panel, static_cast<uint32_t>(next));
		return;
	}
	menu.later = {menu.page, objects.lines[next], menu.panel, Clock::now() + TimeAtTop}; // as in LeavePage
	RebuildList(ctx, menu.panel, 0);
}

// Keeps ONLINE ACCOUNT, FRIENDS and the page of a friend as things are: the server's answers come in while they are
// shown, and friends come and go. Runs at the start of each frame, on the game's main thread.
void
RefreshOnlinePages(const ppu_context *ctx)
{
	const bool isAccount = menu.page == Page::Online;
	const bool isFriend = menu.page == Page::Friend;
	if ((!isAccount && !isFriend && menu.page != Page::Friends) || !IsMenuOpen())
	{
		return;
	}
	const OnlineStatus status = OnlineAccount_Status();
	if (status.changes == menu.accountChanges && OnlineFriends_Changes() == menu.friendChanges)
	{
		return;
	}
	if (isAccount || status.state != OnlineState::SignedIn)
	{
		ShowAgain(ctx, []
			{
				ShowPage(Page::Online); // without a sign-in there are no friends
				ShowAccount(); });
		return;
	}
	if (!isFriend)
	{
		ShowAgain(ctx, []
			{ ShowFriendsFrom(menu.firstFriend); });
		return;
	}
	RememberChanges();
	const std::vector<OnlineFriend> friends = OnlineFriends_List();
	const auto now = std::find_if(friends.begin(), friends.end(), [](const OnlineFriend &person)
		{ return person.account == menu.person.account; });
	if (now == friends.end())
	{
		LeavePage(ctx, menu.panel);
	}
	else if (now->state != menu.person.state)
	{
		ShowAgain(ctx, [&now]
			{ ShowFriend(*now); });
	}
}

[[maybe_unused]] const bool refreshOnlineAdded = AddFrameHook(RefreshOnlinePages);

// Accept on an entry of ours.
void
Accept(const ppu_context *ctx, const uint32_t panel, const Action action)
{
	const bool exitWasAsked = menu.exitAsked;
	menu.exitAsked = false;
	uint32_t line = vm_read32(panel + PanelSettingsList + ListSelectedLine);
	switch (action)
	{
		case Action::OpenGraphics:
			ShowPage(Page::Graphics);
			line = 0;
			break;
		case Action::OpenDisplay:
			ShowPage(Page::Display);
			line = 0;
			break;
		case Action::OpenWorld:
			ShowPage(Page::World);
			line = 0;
			break;
		case Action::OpenTrophies:
			ShowPage(Page::Trophies);
			ShowTrophiesFrom(0);
			line = 0;
			break;
		case Action::OpenOnline:
			ShowPage(Page::Online);
			ShowAccount();
			line = 0;
			break;
		case Action::AccountName:
			ShowAccount(); // it may have changed since
			break;
		case Action::OpenVoice:
			ShowPage(Page::Voice);
			line = 0;
			break;
		case Action::VoiceChat:
			StepSetting(voiceChat);
			break;
		case Action::PushToTalk:
			StepSetting(pushToTalk);
			break;
		case Action::TalkButton:
			StepSetting(talkButton);
			break;
		case Action::VoiceVolume:
			StepSetting(voiceVolume);
			break;
		case Action::Microphone:
			break; // one may have been plugged in since
		case Action::OpenFriends:
			ShowPage(Page::Friends);
			ShowFriendsFrom(0);
			line = 0;
			break;
		case Action::AddFriend:
			SignInForm_Open(SignInFormKind::AddFriend);
			return;
		case Action::MoreFriends:
			ShowFriendsFrom(menu.firstFriend + FriendsOnPage);
			line = 0;
			break;
		case Action::NoFriendsYet:
		case Action::PersonName:
			break;
		case Action::AcceptRequest:
		case Action::RefuseRequest:
			OnlineFriends_Answer(menu.person.account, action == Action::AcceptRequest);
			LeavePage(ctx, panel);
			return;
		case Action::RemoveFriend:
			if (!menu.removeAsked)
			{
				menu.removeAsked = true;
				break;
			}
			[[fallthrough]];
		case Action::CancelRequest:
			OnlineFriends_Remove(menu.person.account);
			LeavePage(ctx, panel);
			return;
		case Action::SignIn:
		case Action::SignUp:
		case Action::ChangePassword:
			SignInForm_Open(action == Action::SignIn ? SignInFormKind::SignIn : action == Action::SignUp ? SignInFormKind::SignUp
																										 : SignInFormKind::ChangePassword);
			return;
		case Action::SignOut:
			OnlineAccount_SignOut();
			return;
		case Action::MoreTrophies:
			ShowTrophiesFrom(menu.firstTrophy + TrophiesOnPage);
			line = 0;
			break;
		case Action::Quality:
			StepQuality();
			break;
		case Action::Resolution:
			StepSetting(resolution);
			break;
		case Action::Shadows:
			StepSetting(shadows);
			break;
		case Action::Reflections:
			StepSetting(reflections);
			break;
		case Action::Distance:
			StepSetting(distance);
			break;
		case Action::AntiAliasing:
			StepSetting(antiAliasing);
			break;
		case Action::Upscaling:
			StepSetting(upscaling);
			break;
		case Action::TextureFilter:
			StepSetting(textureFilter);
			break;
		case Action::VSync:
			StepSetting(vsync);
			break;
		case Action::FpsLimit:
			StepSetting(fpsLimit);
			break;
		case Action::Fullscreen:
			StepSetting(fullscreen);
			break;
		case Action::Aspect:
			StepSetting(aspect);
			break;
		case Action::HudPlace:
			StepSetting(hudPlace);
			break;
		case Action::HudRate:
			StepSetting(hudRate);
			break;
		case Action::FocusPause:
			StepSetting(focusPause);
			break;
		case Action::Weather:
			StepSetting(weather);
			break;
		case Action::TimeOfDay:
			StepSetting(timeOfDay);
			break;
		case Action::Traffic:
			StepSetting(traffic);
			break;
		case Action::MaxCars:
			StepSetting(maxCars);
			break;
		case Action::Back:
			LeavePage(ctx, panel);
			return;
		case Action::Exit:
			menu.exitAsked = true;
			if (exitWasAsked)
			{
				rsx_vulkan_backend_request_quit();
			}
			break;
		default:
			if (const std::optional<size_t> place = FriendOf(action))
			{
				ShowPage(Page::Friend);
				ShowFriend(menu.friends[*place]);
				line = 0;
				break;
			}
			if (const std::optional<uint32_t> trophy = TrophyOf(action))
			{
				Trophies_Show(*trophy);
			}
			return; // nothing in the list has changed
	}
	RefreshEntries();
	RebuildList(ctx, panel, line);
}

// True unless MNC_GRAPHICS_MENU=0.
bool
IsOn()
{
	const char *setting = getenv("MNC_GRAPHICS_MENU");
	return setting == nullptr || strcmp(setting, "0") != 0;
}

// Static initialisation runs before main(), so the renderer finds the values when it starts.
const int loadedSettings = LoadSettings();

} // namespace

// mnc: EBOOT 0x00458E98, fills the lists of the pause menu's tabs from their visible entries, each time
// the menu opens: r3 is the guest address of the panel.
void
BuildPauseLists(ppu_context *ctx)
{
	static const bool isOn = IsOn();
	if (isOn && FindEntries(ctx))
	{
		ShowPage(Page::Main); // the menu may have been closed on the other page
		menu.panel = static_cast<uint32_t>(ctx->gpr[3]);
		menu.exitAsked = false;
		RefreshEntries();
	}
	LiftedBuildPauseLists(ctx);
}

// mnc: EBOOT 0x00460188, a button event for the pause menu's panel: r3 is the guest address of the panel,
// r4 the event, r5 its data. Returns 1 in r3 when the event has been dealt with.
// mnc: EBOOT 0x0045F6E8 returns the object of the line selected in the tab shown (r3 = panel), and
// EBOOT 0x00459878 makes the sound of accept (r3 = object).
void
PausePanelEvent(ppu_context *ctx)
{
	const uint32_t panel = static_cast<uint32_t>(ctx->gpr[3]);
	const uint32_t event = static_cast<uint32_t>(ctx->gpr[4]);
	if (objects.captions != 0 && (event == EventAccept || event == EventBack))
	{
		const uint32_t selected = CallGame(func_0045F6E8, ctx, panel);
		const std::optional<Action> action = ActionOf(selected);
		if (action && event == EventAccept)
		{
			CallGame(func_00459878, ctx, selected);
			Accept(ctx, panel, *action);
			ctx->gpr[3] = 1;
			return;
		}
		if (action && menu.page != Page::Main)
		{
			LeavePage(ctx, panel);
			ctx->gpr[3] = 1;
			return;
		}
	}
	LiftedPausePanelEvent(ctx);
}
