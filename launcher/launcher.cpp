// The launcher: a window to look through the settings before the game starts. packaging/start.sh --launcher opens it, and
// its Play button runs start.sh again.
//
//   mnc-la-ps3recomp-launcher --start <start.sh> --config <folder> --original <launch.cfg> --data <folder> [--data-fixed]
//
//   --data-fixed            the folder was given on the command line, so the launcher doesn't offer another one
//   --library-path <path>   the LD_LIBRARY_PATH for the programs that the launcher starts: its own can be the AppImage's
//   --picture <file> <n>    only writes page n of the window to a BMP file, for the documentation
//
// It changes the same files that the game and a text editor do, as soon as something is picked: graphics.cfg for what is
// in the pause menu too, launch.cfg for the rest, and online.cfg for the server.

#include "font.h"
#include "graphics_cards.h"
#include "settings.h"
#include "settings_files.h"

#include <imgui.h>
#include <imgui_impl_sdl2.h>
#include <imgui_impl_sdlrenderer2.h>

#include <SDL.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <optional>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

namespace
{

namespace fs = std::filesystem;

const char *const WindowTitle = "Midnight Club: Los Angeles - Launcher";

// The colours of the game's icon.
constexpr ImVec4 Night{0.05f, 0.06f, 0.15f, 1.0f};
constexpr ImVec4 NightLighter{0.10f, 0.11f, 0.24f, 1.0f};
constexpr ImVec4 Violet{0.35f, 0.18f, 0.45f, 1.0f};
constexpr ImVec4 VioletLighter{0.45f, 0.25f, 0.57f, 1.0f};
constexpr ImVec4 Amber{0.95f, 0.71f, 0.20f, 1.0f};
constexpr ImVec4 AmberLighter{1.0f, 0.80f, 0.36f, 1.0f};
constexpr ImVec4 Ink{0.08f, 0.08f, 0.12f, 1.0f};
constexpr ImVec4 Quiet{0.66f, 0.68f, 0.80f, 1.0f};
constexpr ImVec4 Alarm{1.0f, 0.50f, 0.42f, 1.0f};

enum class Page : int
{
	Graphics,
	Display,
	World,
	Game,
	Online,
	Trouble,
	MoreOptions,
	Folders,
	Count,
};
constexpr std::array<const char *, static_cast<size_t>(Page::Count)> PageNames = {
	"Graphics", "Display", "World", "Game", "Online", "Troubleshooting", "More options", "Folders and reset"};

// All that the window knows: what it was started with, the files as they are now, and what is typed in.
struct Launcher
{
	// from the command line
	fs::path startScript;
	fs::path config;
	fs::path original; // the launch.cfg that comes with the game
	fs::path data;
	bool dataIsFixed = false;
	std::optional<std::string> libraryPath;

	LaunchOptions launch;
	NamedValues menu;
	NamedValues online;
	std::vector<std::string> cards;

	Page page = Page::Graphics;
	bool playAsked = false;
	std::string trouble; // what went wrong last, shown at the bottom
	std::array<char, 1024> folderText{};
	std::array<char, 256> optionText{};
	std::array<char, 64> serverText{};
	std::array<char, 8> portText{};
	std::array<char, 72> keyText{};
	std::array<char, 20> nameText{};
};

// Puts a text into the buffer of a text field, and cuts it off when it is too long.
template <size_t Size>
void
CopyText(std::array<char, Size> &target, const std::string &text)
{
	const size_t length = std::min(text.size(), Size - 1);
	std::copy_n(text.begin(), length, target.begin());
	target.at(length) = '\0';
}

// ---- the files ----

// Brings a text field up to date with its file, but not when something else was typed in and isn't saved yet.
template <size_t Size>
void
RefreshText(std::array<char, Size> &field, const std::string &before, const std::string &now)
{
	if (field.front() == '\0' || before == field.data())
	{
		CopyText(field, now);
	}
}

// What the text fields for the server and the name show, as the files have it.
struct SavedTexts
{
	std::string server;
	std::string port;
	std::string key;
	std::string name;
};

// What the files have for the text fields now.
SavedTexts
TextsOf(const Launcher &launcher)
{
	return {launcher.online.Get("server").value_or(""), launcher.online.Get("port").value_or("36200"), launcher.online.Get("key").value_or(""),
		launcher.launch.Get("PS3_NP_ONLINE_ID").value_or("")};
}

// Reads all three files again. What is typed in and not saved yet stays.
void
LoadFiles(Launcher &launcher)
{
	const SavedTexts before = TextsOf(launcher);
	launcher.launch.Load(launcher.config / "launch.cfg", launcher.original);
	launcher.menu.Load(launcher.config / "graphics.cfg");
	launcher.online.Load(launcher.config / "online.cfg");
	const SavedTexts now = TextsOf(launcher);
	RefreshText(launcher.serverText, before.server, now.server);
	RefreshText(launcher.portText, before.port, now.port);
	RefreshText(launcher.keyText, before.key, now.key);
	RefreshText(launcher.nameText, before.name, now.name);
}

// Writes one of the files, and says at the bottom of the window when that does not work.
template <typename File>
void
SaveFile(Launcher &launcher, const File &file, const char *const name)
{
	launcher.trouble = file.Save() ? "" : "I can't write to " + (launcher.config / name).string() + ".";
}

// What a setting is at. launch.cfg wins over the pause menu's file, as it does for the game.
std::string
ValueOf(const Launcher &launcher, const Setting &setting)
{
	if (const auto value = launcher.launch.Get(setting.option))
	{
		return *value;
	}
	if (setting.menuName == nullptr)
	{
		return setting.unset;
	}
	if (const auto value = launcher.menu.Get(setting.menuName))
	{
		return *value;
	}
	// The game does the same with a file from before there was this setting (port/mnc_graphics_menu.cpp).
	const auto shadows = launcher.menu.Get("shadows");
	if (std::strcmp(setting.menuName, "distance") == 0 && shadows && shadows == launcher.menu.Get("reflections"))
	{
		return *shadows;
	}
	return setting.unset;
}

// Writes a setting that was just picked into the file it belongs to.
void
ChangeValue(Launcher &launcher, const Setting &setting, const std::string &value)
{
	if (setting.menuName == nullptr)
	{
		if (value == setting.unset)
		{
			launcher.launch.Remove(setting.option);
		}
		else
		{
			launcher.launch.Set(setting.option, value);
		}
		SaveFile(launcher, launcher.launch, "launch.cfg");
		return;
	}
	launcher.menu.Set(setting.menuName, value);
	SaveFile(launcher, launcher.menu, "graphics.cfg");
	if (launcher.trouble.empty() && launcher.launch.Get(setting.option))
	{
		// It would win over what was just picked.
		launcher.launch.Remove(setting.option);
		SaveFile(launcher, launcher.launch, "launch.cfg");
	}
}

// What is missing for the game to start. Empty when all is there. start.sh tests the same.
std::string
MissingFile(const fs::path &data)
{
	std::error_code failed;
	if (!fs::is_directory(data / "game/PS3_GAME/USRDIR", failed))
	{
		return "The game's files are missing. The folder PS3_GAME of your own copy belongs into " + (data / "game").string() + ".";
	}
	if (!fs::is_regular_file(data / "EBOOT.elf", failed))
	{
		return (data / "EBOOT.elf").string() + " is missing. That is the game's decrypted EBOOT.BIN, see the README.";
	}
	if (!fs::is_regular_file(data / "dev_flash/sys/external/flashMP3.pic", failed))
	{
		return "The sound files of the PS3's firmware are missing in " + (data / "dev_flash").string() + ", see the README.";
	}
	return "";
}

// Puts all settings back. The old files stay next to the new ones, and so does where the game is.
void
ResetSettings(Launcher &launcher)
{
	const auto folder = launcher.launch.Get("DATA");
	for (const char *const name : {"launch.cfg", "graphics.cfg"})
	{
		const fs::path file = launcher.config / name;
		std::error_code failed;
		if (fs::exists(file, failed))
		{
			fs::rename(file, file.string() + ".old", failed);
			if (failed)
			{
				launcher.trouble = "I can't rename " + file.string() + ": " + failed.message();
				return;
			}
		}
	}
	LoadFiles(launcher);
	if (folder)
	{
		launcher.launch.Set("DATA", *folder);
	}
	SaveFile(launcher, launcher.launch, "launch.cfg");
}

// The game's translated shaders. Empty when there is no home folder to look in.
fs::path
ShaderFolder()
{
	const char *const cache = getenv("XDG_CACHE_HOME");
	if (cache != nullptr && *cache == '/')
	{
		return fs::path(cache) / "mnc-la-ps3recomp";
	}
	const char *const home = getenv("HOME");
	return home != nullptr && *home == '/' ? fs::path(home) / ".cache/mnc-la-ps3recomp" : fs::path();
}

// The log of the last start. Empty when there is none.
fs::path
NewestLog(const fs::path &data)
{
	fs::path newest;
	std::error_code failed;
	for (const fs::directory_entry &entry : fs::directory_iterator(data / "logs", failed))
	{
		// Their names are dates, so the last one by name is the newest.
		if (entry.path().extension() == ".log" && entry.path().filename() > newest.filename())
		{
			newest = entry.path();
		}
	}
	return newest;
}

// Before another program is started: it gets its own libraries, and not the ones that came with the launcher.
void
RestoreLibraryPath(const Launcher &launcher)
{
	if (launcher.libraryPath && !launcher.libraryPath->empty())
	{
		setenv("LD_LIBRARY_PATH", launcher.libraryPath->c_str(), 1);
	}
	else if (launcher.libraryPath)
	{
		unsetenv("LD_LIBRARY_PATH");
	}
}

// Shows a folder or a file with the program that the desktop has for it.
void
OpenOnDesktop(Launcher &launcher, const fs::path &path)
{
	std::error_code failed;
	if (!fs::exists(path, failed))
	{
		launcher.trouble = path.string() + " isn't there yet. The game makes it on its first start.";
		return;
	}
	launcher.trouble.clear();
	const std::string text = path.string();
	const pid_t child = fork();
	if (child == 0)
	{
		RestoreLibraryPath(launcher);
		execlp("xdg-open", "xdg-open", text.c_str(), static_cast<char *>(nullptr));
		_exit(127);
	}
}

// ---- parts of the pages ----

// Text that explains something, in a quieter colour.
void
QuietText(const char *const text)
{
	ImGui::PushStyleColor(ImGuiCol_Text, Quiet);
	ImGui::TextWrapped("%s", text);
	ImGui::PopStyleColor();
}

// The title of a page, with a few words about it.
void
Heading(const char *const caption, const char *const about)
{
	ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 1.5f);
	ImGui::TextUnformatted(caption);
	ImGui::PopFont();
	if (*about != '\0')
	{
		QuietText(about);
	}
	ImGui::Dummy(ImVec2(0.0f, ImGui::GetFontSize() * 0.4f));
}

// The two columns of all pages: what it is, and what it is at.
bool
BeginColumns(const char *const name)
{
	if (!ImGui::BeginTable(name, 2, ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_PadOuterX))
	{
		return false;
	}
	ImGui::TableSetupColumn("what", ImGuiTableColumnFlags_WidthStretch, 1.5f);
	ImGui::TableSetupColumn("value", ImGuiTableColumnFlags_WidthStretch, 1.0f);
	return true;
}

// Starts a row with its name and a word about it. What comes next goes into the second column.
void
Row(const char *const caption, const char *const help)
{
	ImGui::TableNextRow();
	ImGui::TableNextColumn();
	ImGui::AlignTextToFramePadding();
	ImGui::TextUnformatted(caption);
	if (*help != '\0')
	{
		ImGui::SetCursorPosY(ImGui::GetCursorPosY() - ImGui::GetStyle().ItemSpacing.y - ImGui::GetStyle().FramePadding.y * 0.5f);
		QuietText(help);
	}
	ImGui::TableNextColumn();
	ImGui::SetNextItemWidth(-FLT_MIN);
}

// A setting with the menu of its values.
void
SettingRow(Launcher &launcher, const Setting &setting)
{
	const std::string value = ValueOf(launcher, setting);
	const auto isCurrent = [&value](const Choice &choice)
	{
		return value == choice.value;
	};
	const auto current = std::find_if(setting.choices.begin(), setting.choices.end(), isCurrent);
	Row(setting.caption, setting.help);
	ImGui::PushID(setting.option);
	// A value that is none of ours was written by hand, and stays until another one is picked.
	if (ImGui::BeginCombo("##value", current != setting.choices.end() ? current->caption : value.c_str()))
	{
		for (const Choice &choice : setting.choices)
		{
			if (ImGui::Selectable(choice.caption, isCurrent(choice)))
			{
				ChangeValue(launcher, setting, choice.value);
			}
			if (isCurrent(choice))
			{
				ImGui::SetItemDefaultFocus();
			}
		}
		ImGui::EndCombo();
	}
	ImGui::PopID();
}

// All settings of a page, one below the other.
void
SettingRows(Launcher &launcher, const SettingsPage &page)
{
	if (BeginColumns(page.caption))
	{
		for (const Setting &setting : page.settings)
		{
			SettingRow(launcher, setting);
		}
		ImGui::EndTable();
	}
}

void
ShowSettingsPage(Launcher &launcher, const SettingsPage &page)
{
	Heading(page.caption, page.about);
	SettingRows(launcher, page);
}

// ---- the pages ----

// A setting of the graphics page by its name in graphics.cfg. It has to be there.
const Setting &
MenuSetting(const std::string_view menuName)
{
	const std::vector<Setting> &settings = GraphicsPage().settings;
	return *std::find_if(settings.begin(), settings.end(), [menuName](const Setting &setting)
		{ return setting.menuName == menuName; });
}

// A button for each quality level. The one that fits all settings is lit, and none when they are mixed.
void
QualityButtons(Launcher &launcher)
{
	const float width = (ImGui::GetContentRegionAvail().x - 3.0f * ImGui::GetStyle().ItemSpacing.x) / static_cast<float>(QualityLevels);
	for (size_t level = 0; level < QualityLevels; level++)
	{
		const auto parts = QualityParts();
		const bool isCurrent = std::all_of(parts.begin(), parts.end(), [&launcher, level](const QualityPart &part)
			{ return ValueOf(launcher, MenuSetting(part.menuName)) == part.values.at(level); });
		if (level != 0)
		{
			ImGui::SameLine();
		}
		ImGui::PushStyleColor(ImGuiCol_Button, isCurrent ? Amber : NightLighter);
		ImGui::PushStyleColor(ImGuiCol_ButtonHovered, isCurrent ? AmberLighter : VioletLighter);
		ImGui::PushStyleColor(ImGuiCol_Text, isCurrent ? Ink : ImGui::GetStyle().Colors[ImGuiCol_Text]);
		if (ImGui::Button(QualityNames.at(level), ImVec2(width, ImGui::GetFrameHeight() * 1.3f)))
		{
			for (const QualityPart &part : parts)
			{
				ChangeValue(launcher, MenuSetting(part.menuName), part.values.at(level));
			}
		}
		ImGui::PopStyleColor(3);
	}
	ImGui::Dummy(ImVec2(0.0f, ImGui::GetFontSize() * 0.4f));
}

// The card is a number in launch.cfg. Without one, the game takes the fastest kind it finds.
void
GraphicsCardRow(Launcher &launcher)
{
	constexpr const char *Option = "PS3RECOMP_VK_DEVICE";
	const auto chosen = launcher.launch.Get(Option);
	std::string shown = "Auto";
	if (chosen)
	{
		shown = "Number " + *chosen;
		for (size_t number = 0; number < launcher.cards.size(); number++)
		{
			if (*chosen == std::to_string(number))
			{
				shown = launcher.cards.at(number);
			}
		}
	}
	Row("Graphics card", launcher.cards.empty() ? "I can't find one with Vulkan. Is your graphics driver installed?" : "Auto takes the fastest kind there is.");
	if (ImGui::BeginCombo("##card", shown.c_str()))
	{
		if (ImGui::Selectable("Auto", !chosen))
		{
			launcher.launch.Remove(Option);
			SaveFile(launcher, launcher.launch, "launch.cfg");
		}
		for (size_t number = 0; number < launcher.cards.size(); number++)
		{
			ImGui::PushID(static_cast<int>(number));
			if (ImGui::Selectable(launcher.cards.at(number).c_str(), chosen == std::to_string(number)))
			{
				launcher.launch.Set(Option, std::to_string(number));
				SaveFile(launcher, launcher.launch, "launch.cfg");
			}
			ImGui::PopID();
		}
		ImGui::EndCombo();
	}
}

void
ShowGraphics(Launcher &launcher)
{
	Heading(GraphicsPage().caption, GraphicsPage().about);
	QualityButtons(launcher);
	SettingRows(launcher, GraphicsPage());
	if (BeginColumns("card"))
	{
		GraphicsCardRow(launcher);
		ImGui::EndTable();
	}
}

// What is wrong with the server that was typed in. Empty when nothing is.
std::string
ServerProblem(const Launcher &launcher)
{
	std::array<int, 4> numbers{};
	char rest = '\0';
	const int found = sscanf(launcher.serverText.data(), "%3d.%3d.%3d.%3d%c", &numbers.at(0), &numbers.at(1), &numbers.at(2), &numbers.at(3), &rest);
	if (found != 4 || std::any_of(numbers.begin(), numbers.end(), [](const int number)
						  { return number < 0 || number > 255; }))
	{
		return "The address has to be four numbers, like 203.0.113.10.";
	}
	const long port = strtol(launcher.portText.data(), nullptr, 10);
	if (port < 1 || port > 65535)
	{
		return "The port has to be a number from 1 to 65535.";
	}
	const std::string_view key = launcher.keyText.data();
	if (key.size() != 64 || key.find_first_not_of("0123456789abcdefABCDEF") != std::string_view::npos)
	{
		return "The key has to be 64 characters, 0 to 9 and a to f.";
	}
	return "";
}

// Writes the server that was typed in, or that there is none.
void
SaveServer(Launcher &launcher, const bool hasServer)
{
	const std::array<std::pair<const char *, const char *>, 3> texts = {{{"server", launcher.serverText.data()}, {"port", launcher.portText.data()}, {"key", launcher.keyText.data()}}};
	for (const auto &[name, text] : texts)
	{
		if (hasServer)
		{
			launcher.online.Set(name, text);
		}
		else
		{
			launcher.online.Remove(name);
		}
	}
	SaveFile(launcher, launcher.online, "online.cfg");
}

// LAN play, the server and voice chat.
void
ShowOnline(Launcher &launcher)
{
	Heading("Online", "Without these, the game doesn't use the network.");

	ImGui::SeparatorText("Over the local network");
	QuietText("No server needed. Turn it on for each machine, give everybody a different name, then look for LAN PLAY in the pause menu under MODES. "
			  "If the machines don't find each other, let UDP port 11111 through your firewall.");
	if (BeginColumns("lan"))
	{
		Row("LAN play", "");
		bool isOn = launcher.launch.Get("PS3_NET_ONLINE") == "1";
		if (ImGui::Checkbox("On", &isOn))
		{
			if (isOn)
			{
				launcher.launch.Set("PS3_NET_ONLINE", "1");
			}
			else
			{
				launcher.launch.Remove("PS3_NET_ONLINE");
			}
			SaveFile(launcher, launcher.launch, "launch.cfg");
		}
		Row("Your name in the game", "Up to 16 letters and digits.");
		const auto isAllowed = [](ImGuiInputTextCallbackData *const typed)
		{
			const auto letter = typed->EventChar;
			return (letter >= '0' && letter <= '9') || (letter >= 'A' && letter <= 'Z') || (letter >= 'a' && letter <= 'z') ? 0 : 1;
		};
		ImGui::InputText("##name", launcher.nameText.data(), 17, ImGuiInputTextFlags_CallbackCharFilter, isAllowed);
		if (ImGui::IsItemDeactivatedAfterEdit())
		{
			if (launcher.nameText.front() != '\0')
			{
				launcher.launch.Set("PS3_NP_ONLINE_ID", launcher.nameText.data());
			}
			else
			{
				launcher.launch.Remove("PS3_NP_ONLINE_ID");
			}
			SaveFile(launcher, launcher.launch, "launch.cfg");
		}
		ImGui::EndTable();
	}

	ImGui::Dummy(ImVec2(0.0f, ImGui::GetFontSize() * 0.6f));
	ImGui::SeparatorText("Over the internet");
	QuietText("There is no public server yet. Whoever runs one will tell you these three. You make your account in the game's pause menu. "
			  "Leave the address empty to play without a server.");
	bool isEntered = false;
	if (BeginColumns("server"))
	{
		Row("Address", "");
		ImGui::InputText("##address", launcher.serverText.data(), launcher.serverText.size(), ImGuiInputTextFlags_CharsNoBlank);
		isEntered |= ImGui::IsItemDeactivatedAfterEdit();
		Row("Port", "");
		ImGui::InputText("##port", launcher.portText.data(), 6, ImGuiInputTextFlags_CharsDecimal);
		isEntered |= ImGui::IsItemDeactivatedAfterEdit();
		Row("Key", "Makes sure that you're talking to the real server.");
		ImGui::InputText("##key", launcher.keyText.data(), 65, ImGuiInputTextFlags_CharsNoBlank);
		isEntered |= ImGui::IsItemDeactivatedAfterEdit();
		ImGui::EndTable();
	}
	const bool hasServer = launcher.serverText.front() != '\0';
	const std::string problem = hasServer ? ServerProblem(launcher) : "";
	if (!problem.empty())
	{
		ImGui::TextColored(Alarm, "%s Not saved yet.", problem.c_str());
	}
	else if (isEntered)
	{
		SaveServer(launcher, hasServer);
	}

	ImGui::Dummy(ImVec2(0.0f, ImGui::GetFontSize() * 0.6f));
	ImGui::SeparatorText(VoicePage().caption);
	SettingRows(launcher, VoicePage());
}

// Whether one of the other pages has a launch option.
bool
IsOnAPage(const std::string &option)
{
	constexpr std::array<std::string_view, 4> Others = {"DATA", "PS3RECOMP_VK_DEVICE", "PS3_NET_ONLINE", "PS3_NP_ONLINE_ID"};
	if (std::find(Others.begin(), Others.end(), option) != Others.end())
	{
		return true;
	}
	const std::array<const SettingsPage *, 6> pages = {&GraphicsPage(), &DisplayPage(), &WorldPage(), &GamePage(), &VoicePage(), &TroublePage()};
	return std::any_of(pages.begin(), pages.end(), [&option](const SettingsPage *const page)
		{ return std::any_of(page->settings.begin(), page->settings.end(), [&option](const Setting &setting)
			  { return option == setting.option; }); });
}

// The options of launch.cfg that no other page has, and a field for a new one.
void
ShowMoreOptions(Launcher &launcher)
{
	Heading("More options", "For everything that has no page here. docs/OPTIONS.md has the list. An option is a NAME=value, and counts from the next start on.");
	std::string removed;
	for (const auto &[name, value] : launcher.launch.All())
	{
		if (IsOnAPage(name))
		{
			continue;
		}
		ImGui::PushID(name.c_str());
		if (ImGui::Button("Remove"))
		{
			removed = name;
		}
		ImGui::SameLine();
		ImGui::AlignTextToFramePadding();
		ImGui::Text("%s=%s", name.c_str(), value.c_str());
		ImGui::PopID();
	}
	if (!removed.empty())
	{
		launcher.launch.Remove(removed);
		SaveFile(launcher, launcher.launch, "launch.cfg");
	}
	const float buttonWidth = ImGui::CalcTextSize("Add").x + 6.0f * ImGui::GetStyle().FramePadding.x;
	ImGui::SetNextItemWidth(-buttonWidth - ImGui::GetStyle().ItemSpacing.x);
	const bool isEntered = ImGui::InputTextWithHint("##option", "NAME=value", launcher.optionText.data(), launcher.optionText.size(), ImGuiInputTextFlags_EnterReturnsTrue);
	const std::string text = launcher.optionText.data();
	const size_t equals = text.find('=');
	const bool isOption = equals != std::string::npos && IsOptionName(text.substr(0, equals));
	ImGui::SameLine();
	ImGui::BeginDisabled(!isOption);
	const bool isAdded = ImGui::Button("Add", ImVec2(buttonWidth, 0.0f));
	ImGui::EndDisabled();
	if (isOption && (isAdded || isEntered))
	{
		launcher.launch.Set(text.substr(0, equals), text.substr(equals + 1));
		SaveFile(launcher, launcher.launch, "launch.cfg");
		launcher.optionText.front() = '\0';
	}
	else if (equals != std::string::npos && !isOption)
	{
		ImGui::TextColored(Alarm, "That isn't the name of one of the game's options.");
	}
}

// A button that asks once more before it does something.
bool
ConfirmedButton(const char *const caption, const char *const question)
{
	bool isConfirmed = false;
	if (ImGui::Button(caption))
	{
		ImGui::OpenPopup(caption);
	}
	ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
	ImGui::SetNextWindowSize(ImVec2(ImGui::GetFontSize() * 26.0f, 0.0f));
	if (ImGui::BeginPopupModal(caption, nullptr, ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings))
	{
		ImGui::TextWrapped("%s", question);
		ImGui::Dummy(ImVec2(0.0f, ImGui::GetFontSize() * 0.5f));
		if (ImGui::Button("Yes"))
		{
			isConfirmed = true;
			ImGui::CloseCurrentPopup();
		}
		ImGui::SameLine();
		if (ImGui::Button("No"))
		{
			ImGui::CloseCurrentPopup();
		}
		ImGui::SetItemDefaultFocus();
		ImGui::EndPopup();
	}
	return isConfirmed;
}

// Where the game is, what can be opened, and the two buttons that start over.
void
ShowFolders(Launcher &launcher)
{
	Heading("Folders and reset", "");
	ImGui::SeparatorText("The game's folder");
	if (launcher.dataIsFixed)
	{
		ImGui::TextWrapped("%s", launcher.data.c_str());
		QuietText("It was given on the command line.");
	}
	else
	{
		QuietText("It has the game's files in it, your saves and the logs. If you move it, tell me here where it is now.");
		const float buttonWidth = ImGui::CalcTextSize("Use this folder").x + 4.0f * ImGui::GetStyle().FramePadding.x;
		ImGui::SetNextItemWidth(-buttonWidth - ImGui::GetStyle().ItemSpacing.x);
		ImGui::InputText("##folder", launcher.folderText.data(), launcher.folderText.size());
		const fs::path folder = launcher.folderText.data();
		const bool isOther = folder != launcher.data;
		const std::string missing = !isOther ? "" : folder.is_absolute() ? MissingFile(folder)
																		 : "Please give the whole path, from / on.";
		ImGui::SameLine();
		ImGui::BeginDisabled(!isOther || !missing.empty());
		if (ImGui::Button("Use this folder", ImVec2(buttonWidth, 0.0f)))
		{
			launcher.launch.Set("DATA", folder.string());
			SaveFile(launcher, launcher.launch, "launch.cfg");
			launcher.data = folder;
		}
		ImGui::EndDisabled();
		if (!missing.empty())
		{
			ImGui::PushStyleColor(ImGuiCol_Text, Alarm);
			ImGui::TextWrapped("%s", missing.c_str());
			ImGui::PopStyleColor();
		}
	}
	ImGui::Dummy(ImVec2(0.0f, ImGui::GetFontSize() * 0.6f));

	ImGui::SeparatorText("Open");
	if (ImGui::Button("Saves"))
	{
		OpenOnDesktop(launcher, launcher.data / "saves");
	}
	ImGui::SameLine();
	if (ImGui::Button("Settings"))
	{
		OpenOnDesktop(launcher, launcher.config);
	}
	ImGui::SameLine();
	if (ImGui::Button("Logs"))
	{
		OpenOnDesktop(launcher, launcher.data / "logs");
	}
	ImGui::SameLine();
	if (ImGui::Button("Newest log"))
	{
		const fs::path log = NewestLog(launcher.data);
		OpenOnDesktop(launcher, log.empty() ? launcher.data / "logs/<date>.log" : log);
	}
	QuietText("A bug report is worth much more with the log of that start.");
	ImGui::Dummy(ImVec2(0.0f, ImGui::GetFontSize() * 0.6f));

	ImGui::SeparatorText("Start over");
	if (ConfirmedButton("Reset all settings", "Put all settings back to how they were at first? Your saves, your server and the game's folder stay. "
											  "The old settings stay next to the new ones, as launch.cfg.old and graphics.cfg.old."))
	{
		ResetSettings(launcher);
	}
	ImGui::SameLine();
	if (ConfirmedButton("Delete the shader cache", "Delete the translated shaders? The game makes them again, so the next start takes a little longer. "
												   "This can help after a new graphics driver."))
	{
		std::error_code failed;
		const fs::path folder = ShaderFolder();
		if (!folder.empty())
		{
			fs::remove_all(folder, failed);
		}
		launcher.trouble = failed ? "I can't delete " + folder.string() + ": " + failed.message() : "";
	}
}

// ---- the window ----

void
ShowPage(Launcher &launcher)
{
	switch (launcher.page)
	{
		case Page::Graphics:
			ShowGraphics(launcher);
			break;
		case Page::Display:
			ShowSettingsPage(launcher, DisplayPage());
			break;
		case Page::World:
			ShowSettingsPage(launcher, WorldPage());
			break;
		case Page::Game:
			ShowSettingsPage(launcher, GamePage());
			break;
		case Page::Online:
			ShowOnline(launcher);
			break;
		case Page::Trouble:
			ShowSettingsPage(launcher, TroublePage());
			break;
		case Page::MoreOptions:
			ShowMoreOptions(launcher);
			break;
		case Page::Folders:
			ShowFolders(launcher);
			break;
		case Page::Count:
			break;
	}
}

// The left side: the Play button and the list of pages.
void
ShowSidebar(Launcher &launcher)
{
	ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 1.35f);
	ImGui::TextUnformatted("Midnight Club");
	ImGui::PopFont();
	ImGui::TextColored(Amber, "Los Angeles");
	ImGui::Dummy(ImVec2(0.0f, ImGui::GetFontSize() * 0.8f));
	const ImVec2 buttonSize(-FLT_MIN, ImGui::GetFrameHeight() * 1.9f);
	ImGui::PushStyleColor(ImGuiCol_Button, Amber);
	ImGui::PushStyleColor(ImGuiCol_ButtonHovered, AmberLighter);
	ImGui::PushStyleColor(ImGuiCol_ButtonActive, AmberLighter);
	ImGui::PushStyleColor(ImGuiCol_Text, Ink);
	ImGui::BeginDisabled(!MissingFile(launcher.data).empty());
	ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 1.35f);
	if (ImGui::Button("Play", buttonSize))
	{
		launcher.playAsked = true;
	}
	ImGui::SetItemDefaultFocus();
	ImGui::PopFont();
	ImGui::EndDisabled();
	ImGui::PopStyleColor(4);
	ImGui::Dummy(ImVec2(0.0f, ImGui::GetFontSize() * 0.6f));
	for (size_t number = 0; number < PageNames.size(); number++)
	{
		if (ImGui::Selectable(PageNames.at(number), launcher.page == static_cast<Page>(number), 0, ImVec2(0.0f, ImGui::GetFrameHeight())))
		{
			launcher.page = static_cast<Page>(number);
		}
	}
}

// One picture of the whole window.
void
ShowWindow(Launcher &launcher)
{
	const ImGuiViewport *const viewport = ImGui::GetMainViewport();
	ImGui::SetNextWindowPos(viewport->WorkPos);
	ImGui::SetNextWindowSize(viewport->WorkSize);
	ImGui::Begin("launcher", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBringToFrontOnFocus);
	const std::string missing = MissingFile(launcher.data);
	const std::string &notice = launcher.trouble.empty() ? missing : launcher.trouble;
	const float noticeHeight = notice.empty() ? 0.0f : ImGui::CalcTextSize(notice.c_str(), nullptr, false, ImGui::GetContentRegionAvail().x).y + ImGui::GetStyle().ItemSpacing.y;

	ImGui::BeginChild("sidebar", ImVec2(ImGui::GetFontSize() * 12.0f, -noticeHeight), ImGuiChildFlags_AlwaysUseWindowPadding | ImGuiChildFlags_NavFlattened);
	ShowSidebar(launcher);
	ImGui::EndChild();
	ImGui::SameLine();
	// A new page starts at its top.
	ImGui::PushID(static_cast<int>(launcher.page));
	ImGui::BeginChild("page", ImVec2(0.0f, -noticeHeight), ImGuiChildFlags_AlwaysUseWindowPadding | ImGuiChildFlags_NavFlattened);
	ShowPage(launcher);
	ImGui::EndChild();
	ImGui::PopID();
	if (!notice.empty())
	{
		ImGui::PushStyleColor(ImGuiCol_Text, Alarm);
		ImGui::TextWrapped("%s", notice.c_str());
		ImGui::PopStyleColor();
	}
	ImGui::End();
}

// Colours and sizes. The scale is the screen's.
void
SetLook(const float scale)
{
	ImGuiStyle &style = ImGui::GetStyle();
	ImGui::StyleColorsDark();
	style.WindowPadding = ImVec2(14.0f, 14.0f);
	style.FramePadding = ImVec2(10.0f, 6.0f);
	style.ItemSpacing = ImVec2(8.0f, 8.0f);
	style.CellPadding = ImVec2(6.0f, 6.0f);
	style.FrameRounding = 5.0f;
	style.PopupRounding = 5.0f;
	style.GrabRounding = 5.0f;
	style.WindowBorderSize = 0.0f;
	style.Colors[ImGuiCol_WindowBg] = Night;
	style.Colors[ImGuiCol_PopupBg] = NightLighter;
	style.Colors[ImGuiCol_TitleBgActive] = Violet;
	style.Colors[ImGuiCol_FrameBg] = NightLighter;
	style.Colors[ImGuiCol_FrameBgHovered] = Violet;
	style.Colors[ImGuiCol_FrameBgActive] = Violet;
	style.Colors[ImGuiCol_Button] = Violet;
	style.Colors[ImGuiCol_ButtonHovered] = VioletLighter;
	style.Colors[ImGuiCol_ButtonActive] = VioletLighter;
	style.Colors[ImGuiCol_Header] = Violet;
	style.Colors[ImGuiCol_HeaderHovered] = VioletLighter;
	style.Colors[ImGuiCol_HeaderActive] = VioletLighter;
	style.Colors[ImGuiCol_CheckMark] = Amber;
	style.Colors[ImGuiCol_NavCursor] = Amber;
	style.SelectableTextAlign = ImVec2(0.0f, 0.5f);
	style.FontSizeBase = 19.0f;
	style.ScaleAllSizes(scale);
	style.FontScaleDpi = scale;
}

// Runs the game in the launcher's place. Only comes back when that does not work.
int
StartGame(const Launcher &launcher)
{
	std::vector<std::string> words = {launcher.startScript.string()};
	if (launcher.dataIsFixed)
	{
		words.insert(words.end(), {"--data", launcher.data.string()});
	}
	std::vector<char *> arguments;
	arguments.reserve(words.size() + 1);
	for (size_t number = 0; number < words.size(); number++)
	{
		arguments.push_back(words.at(number).data());
	}
	arguments.push_back(nullptr);
	RestoreLibraryPath(launcher);
	execv(arguments.front(), arguments.data());
	fprintf(stderr, "%s: %s\n", words.front().c_str(), strerror(errno));
	return 1;
}

// Writes what the renderer shows to a file.
bool
WritePicture(SDL_Renderer *const renderer, const char *const path)
{
	int width = 0;
	int height = 0;
	SDL_GetRendererOutputSize(renderer, &width, &height);
	SDL_Surface *const picture = SDL_CreateRGBSurfaceWithFormat(0, width, height, 32, SDL_PIXELFORMAT_ARGB8888);
	const bool isWritten = picture != nullptr && SDL_RenderReadPixels(renderer, nullptr, SDL_PIXELFORMAT_ARGB8888, picture->pixels, picture->pitch) == 0 &&
						   SDL_SaveBMP(picture, path) == 0;
	SDL_FreeSurface(picture);
	return isWritten;
}

// Shows the window until the player starts the game or closes it. Returns whether the game shall start.
bool
RunWindow(Launcher &launcher, SDL_Renderer *const renderer, const char *const picture)
{
	constexpr int FramesForPicture = 5;
	// Nothing moves by itself here, so the launcher mostly sleeps. Right after an input it is quick: a button that is held
	// down repeats, and a menu needs a few frames to open.
	constexpr Uint32 AwakeFor = 3000;
	constexpr int QuickMilliseconds = 10;
	constexpr int SlowMilliseconds = 250;
	Uint32 lastInput = SDL_GetTicks();
	for (int frame = 0; !launcher.playAsked; frame++)
	{
		SDL_Event event;
		bool hasEvent = SDL_WaitEventTimeout(&event, SDL_GetTicks() - lastInput < AwakeFor ? QuickMilliseconds : SlowMilliseconds) != 0;
		lastInput = hasEvent ? SDL_GetTicks() : lastInput;
		for (; hasEvent; hasEvent = SDL_PollEvent(&event) != 0)
		{
			ImGui_ImplSDL2_ProcessEvent(&event);
			if (event.type == SDL_QUIT)
			{
				return false;
			}
			if (event.type == SDL_WINDOWEVENT && event.window.event == SDL_WINDOWEVENT_FOCUS_GAINED && !ImGui::GetIO().WantTextInput)
			{
				LoadFiles(launcher); // somebody may have been at them with an editor
			}
		}
		while (waitpid(-1, nullptr, WNOHANG) > 0)
		{
			// what OpenOnDesktop started has ended
		}
		ImGui_ImplSDLRenderer2_NewFrame();
		ImGui_ImplSDL2_NewFrame();
		ImGui::NewFrame();
		ShowWindow(launcher);
		ImGui::Render();
		const ImGuiIO &io = ImGui::GetIO();
		SDL_RenderSetScale(renderer, io.DisplayFramebufferScale.x, io.DisplayFramebufferScale.y);
		SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
		SDL_RenderClear(renderer);
		ImGui_ImplSDLRenderer2_RenderDrawData(ImGui::GetDrawData(), renderer);
		if (picture != nullptr && frame == FramesForPicture)
		{
			if (!WritePicture(renderer, picture))
			{
				fprintf(stderr, "%s: %s\n", picture, SDL_GetError());
			}
			return false;
		}
		SDL_RenderPresent(renderer);
	}
	return true;
}

// Opens the window, and starts the game when Play was pressed. Returns the exit code.
int
Run(Launcher &launcher, const char *const picture)
{
	SDL_SetHint(SDL_HINT_APP_NAME, "mnc-la-ps3recomp");
	// The desktop finds the icon by this name. Older and newer versions of SDL take it from different places.
	SDL_SetHint("SDL_APP_ID", "mnc-la-ps3recomp");
	setenv("SDL_VIDEO_X11_WMCLASS", "mnc-la-ps3recomp", 0);
	setenv("SDL_VIDEO_WAYLAND_WMCLASS", "mnc-la-ps3recomp", 0);
	if (SDL_Init(SDL_INIT_VIDEO) != 0)
	{
		fprintf(stderr, "SDL: %s\n", SDL_GetError());
		return 1;
	}
	SDL_InitSubSystem(SDL_INIT_GAMECONTROLLER); // it also works without one

	const float scale = std::clamp(ImGui_ImplSDL2_GetContentScaleForDisplay(0), 1.0f, 3.0f);
	int width = static_cast<int>(1040.0f * scale);
	int height = static_cast<int>(720.0f * scale);
	SDL_Rect screen{};
	if (SDL_GetDisplayUsableBounds(0, &screen) == 0 && screen.w > 0 && screen.h > 0)
	{
		width = std::min(width, screen.w);
		height = std::min(height, screen.h);
	}
	SDL_Window *const window = SDL_CreateWindow(WindowTitle, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, width, height, SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI);
	SDL_Renderer *renderer = window != nullptr ? SDL_CreateRenderer(window, -1, SDL_RENDERER_PRESENTVSYNC) : nullptr;
	if (window != nullptr && renderer == nullptr)
	{
		renderer = SDL_CreateRenderer(window, -1, SDL_RENDERER_SOFTWARE);
	}
	if (renderer == nullptr)
	{
		fprintf(stderr, "SDL: %s\n", SDL_GetError());
		SDL_Quit();
		return 1;
	}
	SDL_SetWindowMinimumSize(window, 640, 400);

	IMGUI_CHECKVERSION();
	ImGui::CreateContext();
	ImGuiIO &io = ImGui::GetIO();
	io.IniFilename = nullptr;
	io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
	ImFontConfig font;
	font.FontDataOwnedByAtlas = false;
	io.Fonts->AddFontFromMemoryTTF(const_cast<unsigned char *>(FontBytes), sizeof(FontBytes), 0.0f, &font); // it is only read
	SetLook(scale);
	ImGui_ImplSDL2_InitForSDLRenderer(window, renderer);
	ImGui_ImplSDLRenderer2_Init(renderer);
	const bool isStarting = RunWindow(launcher, renderer, picture);
	ImGui_ImplSDLRenderer2_Shutdown();
	ImGui_ImplSDL2_Shutdown();
	ImGui::DestroyContext();
	SDL_DestroyRenderer(renderer);
	SDL_DestroyWindow(window);
	SDL_Quit();
	return isStarting ? StartGame(launcher) : 0;
}

} // namespace

int
main(const int count, char *arguments[]) // cppcheck-suppress constParameter ; the language wants it this way
{
	Launcher launcher;
	const char *picture = nullptr;
	for (int i = 1; i < count; i++)
	{
		const std::string_view word = arguments[i];
		const bool hasValue = i + 1 < count;
		if (word == "--start" && hasValue)
		{
			launcher.startScript = arguments[++i];
		}
		else if (word == "--config" && hasValue)
		{
			launcher.config = arguments[++i];
		}
		else if (word == "--original" && hasValue)
		{
			launcher.original = arguments[++i];
		}
		else if (word == "--data" && hasValue)
		{
			launcher.data = arguments[++i];
		}
		else if (word == "--library-path" && hasValue)
		{
			launcher.libraryPath = arguments[++i];
		}
		else if (word == "--data-fixed")
		{
			launcher.dataIsFixed = true;
		}
		else if (word == "--picture" && i + 2 < count)
		{
			picture = arguments[++i];
			launcher.page = static_cast<Page>(std::clamp(atoi(arguments[++i]), 0, static_cast<int>(Page::Count) - 1));
		}
		else
		{
			fprintf(stderr, "I don't know '%s'. This program is for start.sh --launcher.\n", arguments[i]);
			return 2;
		}
	}
	if (launcher.startScript.empty() || launcher.config.empty() || launcher.data.empty())
	{
		fprintf(stderr, "This program is for start.sh --launcher.\n");
		return 2;
	}
	LoadFiles(launcher);
	CopyText(launcher.folderText, launcher.data.string());
	launcher.cards = GraphicsCards();
	return Run(launcher, picture);
}
