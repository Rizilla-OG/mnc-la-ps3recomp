// mnc: the notice in the upper right when a trophy is unlocked.
//
// What the game does. It unlocks trophies through the console's trophy library, which also shows the notice there;
// the game itself draws nothing. The runtime's library (sceNpTrophy) keeps the trophies and reads names, grades and
// icons from the set on the disc, and calls g_trophy_unlocked_hook for each new one.
//
// What this file does. It draws the notice into a small picture: a dark panel with the trophy's icon, "Gold trophy" in
// the grade's colour, and the name. The renderer lays that over the finished frames
// (rsx_vulkan_backend_show_notice). All of it happens on a thread of its own, which starts with the first trophy, so
// that decoding the icon does not hold up the game. Notices that come together (the last trophy and the platinum)
// are shown one after the other.
//
// The pause menu has a list of the trophies (mnc_graphics_menu.cpp). The one picked there is shown in the same way,
// at once and with its description under the name; the icon of one that is still locked is pale.
//
// Other parts of the port have news too, such as a friend who is online (mnc_online_friends.cpp). Those are notices without
// an icon, and wait in the same line.
//
// The drawing itself is in mnc_picture.cpp. Without any font there is still the panel with the icon.
//
// MNC_TROPHY_SECONDS=<n> is how long a notice stays, 0 turns those of new trophies off. To look at one:
// PS3RECOMP_TROPHY_TEST=<number of the trophy>.

#include "mnc_trophy_popup.h"

#include "mnc_picture.h"

#include <rsx_vulkan_backend.h>
#include <sceNpTrophy.h>
#include <stb_image.h>
#include <trophy_pack.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <memory>
#include <mutex>
#include <numeric>
#include <string>
#include <thread>
#include <vector>

namespace
{

// Sizes in pixels of a frame that is 1440 high; the renderer scales the picture for others.
constexpr int PanelHeight = 128;
constexpr int PanelRadius = 20; // of its two left corners; the right side is the edge of the frame
constexpr int IconSize = 96;
constexpr int IconGap = (PanelHeight - IconSize) / 2; // around the icon
constexpr int TextLeft = IconGap + IconSize + 22;
constexpr int TextLeftAlone = 32; // the same without an icon
constexpr int TextGap = 40; // right of the text
constexpr int PanelLeast = 460; // width
constexpr float GradeSize = 30.0f; // height of the upper line's letters, from the lowest to the highest
constexpr float NameSize = 40.0f; // the same for the name
constexpr float GradeBaseline = 50.0f; // from the panel's upper edge
constexpr float NameBaseline = 95.0f;
constexpr float DetailSize = 30.0f; // height of the description's letters
constexpr float DetailBaseline = 142.0f; // of its first line
constexpr int DetailLine = 36; // from one line to the next; the panel is higher by that for each
constexpr float DetailWidth = 720.0f; // where a line of it has to end
constexpr size_t DetailLinesMost = 3;

constexpr int DefaultSeconds = 5;

constexpr Color PanelColor = {0.05f, 0.06f, 0.08f, 0.84f};
constexpr Color HeadingColor = {0.98f, 0.80f, 0.30f, 1.0f}; // of a notice that is not about a trophy
constexpr Color NameColor = {1.0f, 1.0f, 1.0f, 1.0f};
constexpr Color DetailColor = {0.80f, 0.82f, 0.86f, 1.0f};
constexpr float LockedIcon = 0.35f; // how much of the icon is left when the trophy is locked

// What a trophy's grade is called, and its colour.
struct Grade
{
	const char *line;
	Color color;
};

// In the order of SCE_NP_TROPHY_GRADE_*; 0 is a trophy that the set does not describe.
constexpr std::array<Grade, 5> Grades = {{
	{"Trophy", {0.80f, 0.80f, 0.80f, 1.0f}},
	{"Platinum trophy", {0.72f, 0.86f, 0.98f, 1.0f}},
	{"Gold trophy", {0.98f, 0.80f, 0.30f, 1.0f}},
	{"Silver trophy", {0.82f, 0.84f, 0.88f, 1.0f}},
	{"Bronze trophy", {0.87f, 0.58f, 0.36f, 1.0f}},
}};

// A trophy, or something else, that has not been shown yet.
struct Notice
{
	std::string pack; // host path of the trophy set, empty = none
	int number = 0;
	unsigned grade = 0; // SCE_NP_TROPHY_GRADE_*
	std::string name; // UTF-8
	std::string detail; // the same; empty = not shown
	bool locked = false;
	std::string heading; // takes the place of the grade when this is not about a trophy; empty = it is
};

// The panel: a rectangle whose left corners are round.
void
DrawPanel(Picture *picture)
{
	const float radius = PanelRadius;
	for (int y = 0; y < picture->Height(); y++)
		for (int x = 0; x < picture->Width(); x++)
		{
			// how far the pixel's middle is inside the corner's square, from the middle of its circle
			const float across = radius - (static_cast<float>(x) + 0.5f);
			const float down = std::max(radius - (static_cast<float>(y) + 0.5f),
				static_cast<float>(y) + 0.5f - (static_cast<float>(picture->Height()) - radius));
			const float outside = across > 0.0f && down > 0.0f ? std::hypot(across, down) - radius : -1.0f;
			picture->Blend(x, y, PanelColor, std::clamp(0.5f - outside, 0.0f, 1.0f));
		}
}

// Cuts a text into lines at its spaces, none wider than DetailWidth unless it is a single word.
std::vector<std::string>
CutIntoLines(const Font &font, const std::string &text)
{
	std::vector<std::string> lines;
	for (size_t start = 0; start < text.size() && lines.size() < DetailLinesMost;)
	{
		size_t end = std::min(text.find(' ', start), text.size());
		while (end < text.size())
		{
			const size_t next = std::min(text.find(' ', end + 1), text.size());
			if (font.DrawLine(nullptr, text.substr(start, next - start), 0.0f, 0.0f, DetailSize, DetailColor) > DetailWidth)
				break;
			end = next;
		}
		lines.push_back(text.substr(start, end - start));
		start = end + 1;
	}
	return lines;
}

// The trophy's icon out of the set on the disc, each pixel the mean of the icon's pixels under it.
void
DrawIcon(Picture *picture, const Notice &notice)
{
	std::array<char, 32> name;
	std::snprintf(name.data(), name.size(), "TROP%03d.PNG", notice.number);
	size_t size = 0;
	const std::unique_ptr<uint8_t, void (*)(void *)> file(trophy_pack_file(notice.pack.c_str(), name.data(), &size), std::free);
	if (!file)
		return;
	int width = 0, height = 0, channels = 0;
	const std::unique_ptr<uint8_t, void (*)(void *)> icon(
		stbi_load_from_memory(file.get(), static_cast<int>(size), &width, &height, &channels, 4), stbi_image_free);
	if (!icon)
		return;
	for (int y = 0; y < IconSize; y++)
		for (int x = 0; x < IconSize; x++)
		{
			const int left = x * width / IconSize, right = std::max((x + 1) * width / IconSize, left + 1);
			const int top = y * height / IconSize, bottom = std::max((y + 1) * height / IconSize, top + 1);
			std::array<float, 4> sum = {}; // colours multiplied by their alpha, and the alpha
			for (int row = top; row < bottom; row++)
				for (int column = left; column < right; column++)
				{
					const uint8_t *const pixel = &icon.get()[(static_cast<size_t>(row) * width + column) * 4];
					const float alpha = static_cast<float>(pixel[3]) / 255.0f;
					for (size_t channel = 0; channel < 3; channel++)
						sum[channel] += static_cast<float>(pixel[channel]) / 255.0f * alpha;
					sum[3] += alpha;
				}
			if (sum[3] <= 0.0f)
				continue;
			const auto count = static_cast<float>((right - left) * (bottom - top));
			picture->Blend(IconGap + x, IconGap + y, {sum[0] / sum[3], sum[1] / sum[3], sum[2] / sum[3], sum[3] / count},
				notice.locked ? LockedIcon : 1.0f);
		}
}

// The whole notice.
Picture
DrawNotice(const Font &font, const Notice &notice)
{
	const Grade &grade = Grades[notice.grade < Grades.size() ? notice.grade : 0];
	const bool isTrophy = notice.heading.empty();
	const std::string upperLine = isTrophy ? std::string(grade.line) + (notice.locked ? ", locked" : "") : notice.heading;
	const Color &upperColor = isTrophy ? grade.color : HeadingColor;
	const int textLeft = isTrophy ? TextLeft : TextLeftAlone;
	const std::vector<std::string> detail = CutIntoLines(font, notice.detail);
	const float upperWidth = std::max(font.DrawLine(nullptr, upperLine, 0.0f, 0.0f, GradeSize, upperColor),
		font.DrawLine(nullptr, notice.name, 0.0f, 0.0f, NameSize, NameColor));
	const float textWidth = std::accumulate(detail.begin(), detail.end(), upperWidth, [&font](const float widest, const std::string &line)
		{ return std::max(widest, font.DrawLine(nullptr, line, 0.0f, 0.0f, DetailSize, DetailColor)); });
	const int width = std::clamp(textLeft + static_cast<int>(std::ceil(textWidth)) + TextGap, PanelLeast,
		static_cast<int>(RSX_VULKAN_NOTICE_WIDTH));
	Picture picture(width, PanelHeight + DetailLine * static_cast<int>(detail.size()));
	DrawPanel(&picture);
	if (isTrophy)
		DrawIcon(&picture, notice);
	const auto left = static_cast<float>(textLeft);
	font.DrawLine(&picture, upperLine, left, GradeBaseline, GradeSize, upperColor);
	font.DrawLine(&picture, notice.name, left, NameBaseline, NameSize, NameColor);
	for (size_t i = 0; i < detail.size(); i++)
		font.DrawLine(&picture, detail[i], left, DetailBaseline + static_cast<float>(DetailLine) * static_cast<float>(i), DetailSize, DetailColor);
	return picture;
}

// Reads MNC_TROPHY_SECONDS: how long a notice stays. 0 = none for a trophy that is unlocked.
int
SecondsOnShow()
{
	static const char *const setting = std::getenv("MNC_TROPHY_SECONDS");
	static const int seconds = setting && *setting ? std::max(0, std::atoi(setting)) : DefaultSeconds;
	return seconds;
}

// The notices that wait, and the thread that shows them.
class NoticeQueue
{
  public:
	// Shows a notice after those that wait already, or at once and instead of them.
	void Add(Notice notice, bool atOnce);

  private:
	[[noreturn]] void Run();

	std::mutex lock;
	std::condition_variable added;
	std::deque<Notice> waiting;
	bool hurry = false; // the first of them does not wait for the one on show
	bool running = false;
};

void
NoticeQueue::Add(Notice notice, const bool atOnce)
{
	const std::lock_guard<std::mutex> hold(lock);
	if (atOnce)
		waiting.clear();
	hurry = hurry || atOnce;
	waiting.push_back(std::move(notice));
	if (!running)
		std::thread(&NoticeQueue::Run, this).detach();
	running = true;
	added.notify_one();
}

void
NoticeQueue::Run()
{
	const Font font;
	for (;;)
	{
		std::unique_lock<std::mutex> hold(lock);
		added.wait(hold, [this]
			{ return !waiting.empty(); });
		const Notice notice = std::move(waiting.front());
		waiting.pop_front();
		hurry = false;
		hold.unlock();

		const Picture picture = DrawNotice(font, notice);
		// With 0 seconds only the pause menu asks for a notice, and gets it for the usual time.
		const auto milliseconds = static_cast<uint32_t>(SecondsOnShow() > 0 ? SecondsOnShow() : DefaultSeconds) * 1000u;
		rsx_vulkan_backend_show_notice(picture.Bytes(), static_cast<uint32_t>(picture.Width()),
			static_cast<uint32_t>(picture.Height()), milliseconds);
		hold.lock();
		added.wait_for(hold, std::chrono::milliseconds(milliseconds + 200u), [this] // and a moment without one
			{ return hurry; });
	}
}

// The one queue. Never freed: its thread uses it until the process ends.
NoticeQueue &
Notices()
{
	static NoticeQueue *const queue = new NoticeQueue;
	return *queue;
}

// The library's hook, on the game's thread.
void
TrophyUnlocked(const SceNpTrophyNotice *unlocked)
{
	if (SecondsOnShow() > 0)
		Notices().Add({unlocked->pack, unlocked->id, unlocked->grade, unlocked->name, "", false, ""}, false);
}

// Before main: the library calls us from the first trophy on.
[[maybe_unused]] const bool Registered = []
{
	g_trophy_unlocked_hook = TrophyUnlocked;
	return true;
}();

} // namespace

uint32_t
Trophies_Count()
{
	return sceNpTrophyHostCount();
}

std::string
Trophies_Line(const uint32_t number)
{
	SceNpTrophyNotice trophy = {};
	const int unlocked = sceNpTrophyHostGet(number, &trophy);
	if (unlocked < 0)
		return {};
	std::string line;
	const std::string name = trophy.name;
	for (size_t at = 0; at < name.size();)
	{
		const int character = NextCharacter(name, &at);
		if (character < 0x80)
			line += static_cast<char>(std::toupper(character));
		else if (character == 0x2019) // the set writes this apostrophe
			line += '\'';
	}
	return line + (unlocked != 0 ? ": UNLOCKED" : ": LOCKED");
}

void
Trophies_Show(const uint32_t number)
{
	SceNpTrophyNotice trophy = {};
	const int unlocked = sceNpTrophyHostGet(number, &trophy);
	if (unlocked >= 0)
		Notices().Add({trophy.pack, trophy.id, trophy.grade, trophy.name, trophy.detail, unlocked == 0, ""}, true);
}

void
Notice_Show(const std::string &heading, const std::string &line, const std::string &detail)
{
	Notices().Add({"", 0, 0, line, detail, false, heading}, false);
}
