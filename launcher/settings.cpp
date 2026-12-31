#include "settings.h"

namespace
{

const std::vector<Choice> OffOn = {{"0", "Off"}, {"1", "On"}};
const std::vector<Choice> Levels = {{"1", "PS3"}, {"2", "PS4"}, {"3", "PS5"}, {"4", "PCMR"}};

// For the page that turns our fast paths off.
Setting
FastPath(const char *const caption, const char *const help, const char *const option, const char *const offValue = "0")
{
	return {caption, help, option, nullptr, "", {{"", "Normal"}, {offValue, "Turned off"}}};
}

} // namespace

const std::array<const char *, QualityLevels> QualityNames = {"PS3", "PS4", "PS5", "PCMR"};

// The same values as qualityParts in port/mnc_graphics_menu.cpp.
std::span<const QualityPart>
QualityParts()
{
	static constexpr std::array<QualityPart, 6> Parts = {{
		{"resolution", {"100", "200", "300", "300"}},
		{"shadows", {"1", "2", "3", "4"}},
		{"reflections", {"1", "2", "3", "4"}},
		{"distance", {"1", "2", "3", "4"}},
		{"antialiasing", {"0", "1", "2", "2"}},
		{"texture_filter", {"1", "4", "8", "16"}},
	}};
	return Parts;
}

const SettingsPage &
GraphicsPage()
{
	static const SettingsPage Page = {
		"Graphics",
		"PS3 looks like the console, PCMR has everything at its highest. All of this is also in the pause menu.",
		{
			{"Resolution", "The size the game is drawn at. Costs graphics card time, and hardly any CPU.", "PS3RECOMP_RES_SCALE", "resolution", "100",
				{{"100", "720p"}, {"150", "1080p"}, {"200", "1440p"}, {"300", "2160p (4K)"}}},
			{"Shadows", "How fine shadows are.", "PS3RECOMP_SHADOW_SCALE", "shadows", "1", Levels},
			{"Reflections", "How fine reflections are.", "PS3RECOMP_REFLECTION_SCALE", "reflections", "1", Levels},
			{"Distance", "How sharp the far city is. The PS3 blurred it. PCMR takes the blur away while you drive.", "MNC_DISTANCE", "distance", "1", Levels},
			{"Anti-aliasing", "Smooths edges. Does nothing while FSR 3 is on, which does this itself.", "PS3RECOMP_ANTIALIAS", "antialiasing", "0",
				{{"0", "Off"}, {"1", "FXAA (cheaper)"}, {"2", "SMAA (better)"}}},
			{"Upscaling", "Draws the game smaller and scales it up. For slower graphics cards.", "PS3RECOMP_UPSCALING", "upscaling", "0",
				{{"0", "Off"}, {"1", "FSR 3 Native (only smooths)"}, {"2", "FSR 3 Quality"}, {"3", "FSR 3 Performance"}, {"4", "Fast (for very slow cards)"}}},
			{"Texture filter", "Keeps roads and walls sharp at a flat angle.", "PS3RECOMP_ANISOTROPY", "texture_filter", "1",
				{{"1", "Normal"}, {"4", "4x"}, {"8", "8x"}, {"16", "16x"}}},
		},
	};
	return Page;
}

const SettingsPage &
DisplayPage()
{
	static const SettingsPage Page = {
		"Display",
		"The window, and how fast and in which shape the game shows its picture.",
		{
			{"Fullscreen", "F11 and Alt+Enter switch while you play.", "PS3RECOMP_FULLSCREEN", "fullscreen", "0", OffOn},
			{"Shape of the picture", "Auto follows your window or screen.", "MNC_ASPECT", "aspect", "1",
				{{"0", "Auto"}, {"1", "16:9"}, {"2", "16:10"}, {"3", "21:9"}, {"4", "32:9"}, {"5", "4:3"}}},
			{"HUD", "Where the map and the speedometer are.", "MNC_HUD_PLACE", "hud_place", "1", {{"0", "Where the PS3 had them"}, {"1", "In the corners"}}},
			{"HUD rate", "How often the HUD moves. Every frame is smoothest, but costs some speed.", "MNC_HUD_HZ", "hud_rate", "30",
				{{"30", "30 a second, like the PS3"}, {"60", "60 a second"}, {"0", "Every frame"}}},
			{"VSync", "Stops tearing.", "PS3RECOMP_VSYNC", "vsync", "1", OffOn},
			{"Frame rate limit", "Keeps the machine cooler and quieter.", "PS3RECOMP_FPS_LIMIT", "fps_limit", "0",
				{{"0", "None"}, {"30", "30"}, {"60", "60"}, {"72", "72"}, {"120", "120"}, {"144", "144"}, {"240", "240"}}},
			{"Pause in the background", "Pauses when you switch to another window.", "MNC_FOCUS_PAUSE", "focus_pause", "1", OffOn},
		},
	};
	return Page;
}

const SettingsPage &
WorldPage()
{
	static const SettingsPage Page = {
		"World",
		"The city itself. Auto leaves it to the game.",
		{
			{"Weather", "", "MNC_WEATHER", "weather", "0", {{"0", "Auto"}, {"1", "Clear"}, {"2", "Cloudy"}, {"3", "Stormy"}, {"4", "Foggy"}}},
			{"Time of day", "Stops the clock at a time.", "MNC_TIME_OF_DAY", "time_of_day", "0",
				{{"0", "Auto"}, {"345", "5:45"}, {"480", "8:00"}, {"720", "12:00"}, {"900", "15:00"}, {"1050", "17:30"}, {"1110", "18:30"}, {"1320", "22:00"}}},
			{"Traffic", "How many cars and people there are. More of them cost CPU time.", "MNC_TRAFFIC", "traffic", "100",
				{{"0", "None"}, {"50", "Half"}, {"100", "Normal"}, {"150", "1.5 times"}, {"200", "Twice"}, {"300", "3 times"}}},
		},
	};
	return Page;
}

const SettingsPage &
GamePage()
{
	static const SettingsPage Page = {
		"Game",
		"These count from the next start on. The pause menu doesn't have them.",
		{
			{"Language", "What you get depends on the languages that your copy has.", "PS3_LANG", nullptr, "",
				{{"", "As on this computer"}, {"en", "English (US)"}, {"en-gb", "English (UK)"}, {"fr", "French"}, {"de", "German"}, {"it", "Italian"}, {"es", "Spanish"}}},
			{"Repair", "The original game's quick repair leaves the scratches on the car.", "MNC_FULL_REPAIR", nullptr, "",
				{{"", "Repairs everything"}, {"0", "As in the original game"}}},
			{"Trophy notices", "How long the notice of a new trophy stays.", "MNC_TROPHY_SECONDS", nullptr, "",
				{{"", "5 seconds"}, {"10", "10 seconds"}, {"0", "No notices"}}},
			{"Keyboard", "Good for the menus only so far. Turn it off if it gets in the way.", "PAD_NO_KEYBOARD", nullptr, "", {{"", "On"}, {"1", "Off"}}},
			{"Sound", "", "PS3_MUTE", nullptr, "", {{"", "On"}, {"1", "Off"}}},
			{"Window system", "If the window gives you trouble, try the other one.", "SDL_VIDEODRIVER", nullptr, "",
				{{"", "Auto"}, {"wayland", "Wayland"}, {"x11", "X11"}}},
			{"Sound system", "If there is no sound, try another one.", "SDL_AUDIODRIVER", nullptr, "",
				{{"", "Auto"}, {"pipewire", "PipeWire"}, {"pulseaudio", "PulseAudio"}, {"alsa", "ALSA"}}},
			{"Frame rate in the log", "", "PS3RECOMP_VK_FPS", nullptr, "", {{"", "Once a second"}, {"0", "No"}}},
		},
	};
	return Page;
}

const SettingsPage &
VoicePage()
{
	static const SettingsPage Page = {
		"Voice chat",
		"",
		{
			{"Voice chat", "Lets you talk, and hear the others.", "MNC_VOICE_CHAT", "voice_chat", "1", OffOn},
			{"Push to talk", "When it's off, you're heard whenever you speak.", "MNC_PUSH_TO_TALK", "push_to_talk", "1", OffOn},
			{"Talk button", "The V key always works too.", "MNC_TALK_BUTTON", "talk_button", "0",
				{{"0", "D-pad down"}, {"1", "L3"}, {"2", "R3"}, {"3", "L1"}, {"4", "R1"}, {"5", "Select"}, {"6", "Only the key"}}},
			{"Volume of the others", "", "MNC_VOICE_VOLUME", "voice_volume", "100",
				{{"25", "25%"}, {"50", "50%"}, {"75", "75%"}, {"100", "100%"}, {"125", "125%"}, {"150", "150%"}, {"200", "200%"}}},
		},
	};
	return Page;
}

const SettingsPage &
TroublePage()
{
	static const SettingsPage Page = {
		"Troubleshooting",
		"Does something look wrong? Turn these off one at a time: each gives a job back to the original code of the game. They make the game "
		"slower, so put them back afterwards. If one of them helps, please tell us which one in your bug report.",
		{
			FastPath("Geometry", "Missing or broken cars, people and buildings. Try this one first.", "MNC_GEOMETRY_SUBMIT"),
			FastPath("Hidden triangles", "Holes in things.", "MNC_EDGE_CULL"),
			FastPath("Drawing: materials", "Wrong colours and textures.", "MNC_RENDER_LOADERS"),
			FastPath("Drawing: commands", "Wrong colours and textures.", "MNC_RENDER_COMMANDS"),
			FastPath("What is in the picture", "Things that pop in and out.", "MNC_OBJECT_VIEWS"),
			FastPath("Far shadows", "Shadows that jump.", "MNC_SHADOW_PACE"),
			FastPath("Shadow offset", "Dots or stripes in shadows.", "MNC_SHADOW_BIAS"),
			FastPath("Far traffic", "Traffic that moves oddly.", "MNC_TRAFFIC_PACE"),
			FastPath("Collisions", "Cars that fall through the ground or get stuck.", "MNC_COLLISION_MESH"),
			FastPath("Unpacking", "Things that never load.", "MNC_INFLATE"),
			FastPath("Muffled sounds", "Sounds that are muffled when they shouldn't be.", "MNC_SOUND_OCCLUSION_HZ"),
			FastPath("Sound timing", "Crackling.", "MNC_AUDIO_PACE", "console"),
		},
	};
	return Page;
}
