// mnc: the HUD in the corners of the picture, and in its right shape when the picture is not 16:9.
//
// The HUD and the menus are Flash movies, drawn on a stage of 1280 x 720 units that always covers the whole picture. A
// movie is a tree of clips, each with a place inside the one above it. Two things are changed while a movie is drawn,
// and only in the numbers that go down the tree, so the game's scripts never see it:
//
// - A picture that is not 16:9 (mnc_screen_shape.cpp) would pull the movies apart. The outermost clip is drawn
//   smaller by the same factor, around the middle. Things that have to cover all of the picture are left out.
// - The game keeps its HUD away from the edges, because TVs used to cut them off. With HudPlaceEdges the speedometer,
//   the map, the times and so on move outwards, each towards its own corner.
//
// Clips are found by the names that the movies' scripts use for them. A name is looked up in a table of the clip above.
//
// MNC_HUD_PLACE=<n> gives the first value (HudPlace in mnc_hud_place.h).
//
// How it gets called: the linker's --wrap option (mnc_hud_place.cmake) sends every call to the two lifted functions
// below to ours.

#include "mnc_hud_place.h"

#include "mnc_lifted_calls.h"

#include <rsx_vulkan_backend.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <string_view>

// Draws a movie. r3 = its file, r4 = its outermost clip.
void DrawMovie(ppu_context *ctx) __asm__("__wrap__Z13func_005C1000P11ppu_context");
void LiftedDrawMovie(ppu_context *ctx) __asm__("__real__Z13func_005C1000P11ppu_context");

// Draws a clip and all below it. r3 = the clip, r4 = the place of the clip above (PlaceXX and so on).
void DrawClip(ppu_context *ctx) __asm__("__wrap__Z13func_005BAE10P11ppu_context");
void LiftedDrawClip(ppu_context *ctx) __asm__("__real__Z13func_005BAE10P11ppu_context");

namespace
{

// --- the game's structures, offsets in bytes ---

// The view that is drawn into: a pointer to it, and its size in pixels (int32).
constexpr uint32_t CurrentView = 0x00DDE608;
constexpr uint32_t ViewWidth = 0x2B0;
constexpr uint32_t ViewHeight = 0x2B4;

// A movie's file: the size of its stage (float).
constexpr uint32_t FileStageWidth = 0x24;
constexpr uint32_t FileStageHeight = 0x2C;

// A clip. Where it sits inside the one above (float), its place on the stage, its scripts' values, the first clip
// below it, the next one beside it.
constexpr uint32_t ClipX = 0x18;
constexpr uint32_t ClipPlace = 0x08; // the next clips down get this address as the place of the clip above
constexpr uint32_t ClipMoved = 0x51; // byte: ClipX is out of date, the sum of the next two counts
constexpr uint32_t ClipSetX = 0x5C;
constexpr uint32_t ClipOffsetX = 0x74;
constexpr uint32_t ClipValues = 0xA0;
constexpr uint32_t ClipFirstBelow = 0xBC;
constexpr uint32_t ClipNext = 0xC0;

// A place: a 2 x 2 matrix and the origin, all float.
constexpr uint32_t PlaceXX = 0x18;
constexpr uint32_t PlaceXY = 0x1C;
constexpr uint32_t PlaceYX = 0x20;
constexpr uint32_t PlaceYY = 0x24;
constexpr uint32_t PlaceX = 0x28;
constexpr uint32_t PlaceY = 0x2C;

// A table of script values: the heads of its lists, and how many there are (uint16).
constexpr uint32_t TableHeads = 4;
constexpr uint32_t TableSize = 8;
constexpr uint32_t EntryName = 0; // hash
constexpr uint32_t EntryValue = 4;
constexpr uint32_t EntryKind = 0xC;
constexpr uint32_t EntryNext = 0x10;
constexpr uint32_t KindClip = 5;

// --- what goes where ---

// mnc: EBOOT 0x004C66C0, the hash that the game uses for names. Upper and lower case count as the same.
constexpr uint32_t
HashName(const std::string_view name)
{
	uint32_t hash = 0;
	for (const char character : name)
	{
		const bool isUpper = character >= 'A' && character <= 'Z';
		hash += static_cast<uint32_t>(isUpper ? character + ('a' - 'A') : character);
		hash += hash << 10;
		hash ^= hash >> 6;
	}
	hash += hash << 3;
	hash ^= hash >> 11;
	return hash + (hash << 15);
}

// A clip that moves to a corner, and how far on a 16:9 picture, in stage units. Less than 0 = left or up.
struct CornerPart
{
	uint32_t name;
	float across;
	float down;
};

// The gap that the game leaves, less a small rest so that nothing touches the edges.
constexpr float GapAcross = 82.0f;
constexpr float GapDown = 42.0f;
// The speedometer's panel ends in a straight cut on the right, made to touch the edge.
constexpr float PanelGapAcross = 98.0f;

constexpr uint32_t HudName = HashName("HUD");
constexpr std::array HudParts = {
	CornerPart{HashName("Totaltime"), -GapAcross, -GapDown},
	CornerPart{HashName("lapTime"), -GapAcross, -GapDown},
	CornerPart{HashName("lapmeter"), -GapAcross, -GapDown},
	CornerPart{HashName("flag"), -GapAcross, -GapDown},
	CornerPart{HashName("flagTime"), -GapAcross, -GapDown},
	CornerPart{HashName("flagsDelivered"), -GapAcross, -GapDown},
	CornerPart{HashName("bomb"), -GapAcross, -GapDown},
	CornerPart{HashName("chat"), -GapAcross, -GapDown},
	CornerPart{HashName("posmeter"), GapAcross, -GapDown},
	CornerPart{HashName("CTF_score"), GapAcross, -GapDown},
	CornerPart{HashName("playerlist"), GapAcross, -GapDown},
	CornerPart{HashName("Delivery"), GapAcross, -GapDown},
	CornerPart{HashName("speedometer"), PanelGapAcross, GapDown},
	CornerPart{HashName("glows"), PanelGapAcross, GapDown},
	CornerPart{HashName("Info"), PanelGapAcross, GapDown},
};

// The map is a movie of its own. The same clips show the small map and the big one, see MapIsSmall.
constexpr uint32_t MapFrameName = HashName("mapBorder");
constexpr uint32_t MapPictureName = HashName("renderMe");
constexpr std::array MapParts = {
	CornerPart{MapPictureName, -GapAcross, GapDown},
	CornerPart{HashName("miniBG"), -GapAcross, GapDown},
	CornerPart{HashName("ring"), -GapAcross, GapDown},
	CornerPart{HashName("ringNorth"), -GapAcross, GapDown},
};

// The names over the cars. The game works out their places for the whole picture, so only their shape is put right.
constexpr uint32_t CarNamesName = HashName("gamertags");

// Fades and bars that have to reach the edges, in the outermost clip or in the one named "screen".
constexpr uint32_t ScreenName = HashName("screen");
constexpr std::array CoverNames = {
	HashName("blackbg"),
	HashName("flash_anim"),
	HashName("framing"),
	HashName("MASK"),
	HashName("transition"),
};

// --- the movie being drawn ---

enum class Change : uint8_t
{
	Move, // by across and down
	Cover, // drawn as if the movie had not been made smaller
};

struct ChangedClip
{
	uint32_t clip;
	Change change;
	float across; // stage units
	float down;
};

// Only the game's drawing thread draws movies.
struct Movie
{
	uint32_t outermost; // 0 = nothing to change
	uint32_t carNames; // 0 = this movie has none
	float shrinkAcross; // factors, 1 = the picture is 16:9
	float shrinkDown;
	float middleAcross; // of the stage
	float middleDown;
	std::array<ChangedClip, 24> clips;
	size_t clipCount;
};
Movie movie;

// A float in the game's memory.
float
ReadFloat(const uint32_t address)
{
	return std::bit_cast<float>(vm_read32(address));
}

// Writes a float to the game's memory.
void
WriteFloat(const uint32_t address, const float value)
{
	vm_write32(address, std::bit_cast<uint32_t>(value));
}

// The clip that a clip's scripts know under a name, 0 = none.
uint32_t
FindClip(const uint32_t above, const uint32_t name)
{
	const uint32_t table = vm_read32(above + ClipValues);
	const uint32_t size = table != 0 ? vm_read16(table + TableSize) : 0;
	if (size == 0)
	{
		return 0;
	}
	uint32_t entry = vm_read32(vm_read32(table + TableHeads) + 4 * (name % size));
	while (entry != 0 && vm_read32(entry + EntryName) != name)
	{
		entry = vm_read32(entry + EntryNext);
	}
	return entry != 0 && vm_read32(entry + EntryKind) == KindClip ? vm_read32(entry + EntryValue) : 0;
}

// Notes a clip that is moved, if it was found and there is room.
void
AddChange(const ChangedClip &changed)
{
	if (changed.clip != 0 && movie.clipCount < movie.clips.size())
	{
		movie.clips.at(movie.clipCount) = changed;
		movie.clipCount++;
	}
}

template <size_t Count>
void
AddCornerParts(const uint32_t above, const std::array<CornerPart, Count> &parts)
{
	// What the 16:9 stage leaves free at the sides, or above and below.
	const float freeAcross = movie.middleAcross * (1.0f - movie.shrinkAcross);
	const float freeDown = movie.middleDown * (1.0f - movie.shrinkDown);
	for (const CornerPart &part : parts)
	{
		const float across = part.across * movie.shrinkAcross + std::copysign(freeAcross, part.across);
		const float down = part.down * movie.shrinkDown + std::copysign(freeDown, part.down);
		AddChange({FindClip(above, part.name), Change::Move, across, down});
	}
}

// The big map covers most of the stage and stays in the middle.
// mnc: guess, the small map is the one whose picture sits in the lower left quarter.
bool
MapIsSmall(const uint32_t map)
{
	const uint32_t picture = FindClip(map, MapPictureName);
	return picture != 0 && ReadFloat(picture + ClipX) < -0.5f * movie.middleAcross && ReadFloat(picture + ClipX + 4) > 0.0f;
}

// Whether the picture that reaches the screen is drawn into, not a texture such as the map's.
bool
DrawsToScreen()
{
	const uint32_t view = vm_read32(CurrentView);
	return view != 0 && vm_read32(view + ViewWidth) == 1280 && vm_read32(view + ViewHeight) == 720;
}

// The place the player has chosen, a HudPlace value.
std::atomic<uint32_t> &
Current()
{
	// Made on first use. That is after the menu's settings file was read into the environment.
	static std::atomic<uint32_t> place{[]() -> uint32_t
		{
			const char *const text = getenv("MNC_HUD_PLACE");
			return text != nullptr && *text == '0' ? HudPlaceCenter : HudPlaceEdges;
		}()};
	return place;
}

// Works out what to change in a movie.
void
PlanMovie(const uint32_t file, const uint32_t outermost)
{
	const float stretch = rsx_vulkan_backend_stretch();
	const bool wantsEdges = HudPlace_Get() == HudPlaceEdges;
	movie.outermost = 0;
	movie.carNames = 0;
	movie.clipCount = 0;
	if ((stretch == 1.0f && !wantsEdges) || !DrawsToScreen())
	{
		return;
	}
	movie.outermost = outermost;
	movie.shrinkAcross = std::min(1.0f, 1.0f / stretch);
	movie.shrinkDown = std::min(1.0f, stretch);
	movie.middleAcross = 0.5f * ReadFloat(file + FileStageWidth);
	movie.middleDown = 0.5f * ReadFloat(file + FileStageHeight);
	if (stretch != 1.0f)
	{
		movie.carNames = FindClip(outermost, CarNamesName);
		const uint32_t screen = FindClip(outermost, ScreenName);
		for (const uint32_t name : CoverNames)
		{
			AddChange({FindClip(outermost, name), Change::Cover, 0.0f, 0.0f});
			if (screen != 0)
			{
				AddChange({FindClip(screen, name), Change::Cover, 0.0f, 0.0f});
			}
		}
	}
	if (!wantsEdges)
	{
		return;
	}
	if (const uint32_t hud = FindClip(outermost, HudName); hud != 0)
	{
		AddCornerParts(hud, HudParts);
		return;
	}
	for (uint32_t clip = vm_read32(outermost + ClipFirstBelow); clip != 0; clip = vm_read32(clip + ClipNext))
	{
		if (FindClip(clip, MapFrameName) != 0)
		{
			if (MapIsSmall(clip))
			{
				AddCornerParts(clip, MapParts);
			}
			return;
		}
	}
}

// Draws a clip with another place for the clip above it, which is put back afterwards.
class ChangedPlace
{
  public:
	explicit ChangedPlace(const uint32_t address) : place(address)
	{
		for (size_t i = 0; i < given.size(); i++)
		{
			given.at(i) = ReadFloat(place + PlaceXX + 4 * static_cast<uint32_t>(i));
		}
	}

	~ChangedPlace()
	{
		for (size_t i = 0; i < given.size(); i++)
		{
			WriteFloat(place + PlaceXX + 4 * static_cast<uint32_t>(i), given.at(i));
		}
	}

	ChangedPlace(const ChangedPlace &) = delete;
	ChangedPlace &operator=(const ChangedPlace &) = delete;

	// Makes everything below smaller or bigger around the middle of the stage.
	void
	Scale(const float across, const float down) const
	{
		WriteFloat(place + PlaceXX, ReadFloat(place + PlaceXX) * across);
		WriteFloat(place + PlaceYX, ReadFloat(place + PlaceYX) * across);
		WriteFloat(place + PlaceXY, ReadFloat(place + PlaceXY) * down);
		WriteFloat(place + PlaceYY, ReadFloat(place + PlaceYY) * down);
		WriteFloat(place + PlaceX, movie.middleAcross + (ReadFloat(place + PlaceX) - movie.middleAcross) * across);
		WriteFloat(place + PlaceY, movie.middleDown + (ReadFloat(place + PlaceY) - movie.middleDown) * down);
	}

	void
	Move(const float across, const float down) const
	{
		WriteFloat(place + PlaceX, ReadFloat(place + PlaceX) + across);
		WriteFloat(place + PlaceY, ReadFloat(place + PlaceY) + down);
	}

  private:
	uint32_t place;
	std::array<float, 6> given{};
};

// Where a clip sits inside the one above it, also when the game has just moved it.
float
PlaceAcross(const uint32_t clip)
{
	const bool wasMoved = vm_read8(clip + ClipMoved) != 0;
	return wasMoved ? ReadFloat(clip + ClipSetX) + ReadFloat(clip + ClipOffsetX) : ReadFloat(clip + ClipX);
}

} // namespace

// mnc: EBOOT 0x005C1000, once for each movie and frame.
void
DrawMovie(ppu_context *ctx)
{
	PlanMovie(static_cast<uint32_t>(ctx->gpr[3]), static_cast<uint32_t>(ctx->gpr[4]));
	LiftedDrawMovie(ctx);
	RunQueuedTailCalls(ctx);
	movie.outermost = 0;
}

// mnc: EBOOT 0x005BAE10, for every clip, from the outermost down.
void
DrawClip(ppu_context *ctx)
{
	if (movie.outermost == 0)
	{
		LiftedDrawClip(ctx);
		return;
	}
	const uint32_t clip = static_cast<uint32_t>(ctx->gpr[3]);
	const uint32_t above = static_cast<uint32_t>(ctx->gpr[4]);
	const bool isShrunk = movie.shrinkAcross != 1.0f || movie.shrinkDown != 1.0f;
	if (clip == movie.outermost)
	{
		const ChangedPlace place(above);
		place.Scale(movie.shrinkAcross, movie.shrinkDown);
		LiftedDrawClip(ctx);
		RunQueuedTailCalls(ctx);
		return;
	}
	if (movie.carNames != 0 && above == movie.carNames + ClipPlace && isShrunk)
	{
		const ChangedPlace place(above);
		const float shrunk = ReadFloat(above + PlaceX) + PlaceAcross(clip) * ReadFloat(above + PlaceXX);
		const float across = movie.middleAcross + (shrunk - movie.middleAcross) / movie.shrinkAcross;
		place.Move(across - shrunk, 0.0f);
		LiftedDrawClip(ctx);
		RunQueuedTailCalls(ctx);
		return;
	}
	const auto end = movie.clips.begin() + static_cast<std::ptrdiff_t>(movie.clipCount);
	const auto changed = std::find_if(movie.clips.begin(), end, [clip](const ChangedClip &candidate)
		{ return candidate.clip == clip; });
	if (changed == end)
	{
		LiftedDrawClip(ctx);
		return;
	}
	const ChangedPlace place(above);
	if (changed->change == Change::Move)
	{
		place.Move(changed->across, changed->down);
	}
	else
	{
		place.Scale(1.0f / movie.shrinkAcross, 1.0f / movie.shrinkDown);
	}
	LiftedDrawClip(ctx);
	RunQueuedTailCalls(ctx);
}

uint32_t
HudPlace_Get()
{
	return Current().load(std::memory_order_relaxed);
}

void
HudPlace_Set(const uint32_t place)
{
	Current().store(place == HudPlaceCenter ? HudPlaceCenter : HudPlaceEdges, std::memory_order_relaxed);
}
