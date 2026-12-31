// mnc: draws the far shadow maps less often than every frame.
//
// What the game does. The sun's shadows come from four square maps that lie side by side in one depth image, the
// atlas. Each covers one slice of what the camera sees, the first the nearest one. Every frame the game clears
// the atlas, fits a box seen from the sun around each slice, and draws everything in that box into the slice's tile.
// The pass that turns the maps into shadows on the screen then gets the matrices of all four boxes. At 30 frames a
// second that is right. At 200 it draws the last three maps, a quarter of all the meshes of a frame, far more often than
// anybody can see them change.
//
// What we do. A far map is drawn again when it is older than a time limit. Until then it rests: its tile in the atlas,
// its matrix and its planes stay as they are, and since the last pass uses just those, its shadows stay where
// they belong in the city. Only what moves in the distance has a shadow that is a few milliseconds old. The first map,
// with the player's car in it, is drawn every frame. Of the maps that are due soon one is taken each frame, so
// that the work spreads evenly.
//
// What a slice covers moves with the camera, though, and the box fits tightly. So a box gets a small margin when it is
// going to rest, and before a map rests the corners of its slice, as the camera sees it now, are looked up in the box
// it was drawn with. If one is outside (a sharp turn, a look over the shoulder, another camera) the map is drawn now.
//
// The axes the boxes are fitted along turn with the camera, too: the game takes them anew each frame, so that the boxes fit
// tightly. The pass that uses the maps knows only one set of axes, those of the first map, and finds out along them in
// which of the four boxes a place lies. With a map that rests since the camera pointed elsewhere it looked beside that
// map's box, far beside, since it measures from the middle of the city. On the road that was a dark line across all
// lanes some way ahead of the car, thicker the faster the car turned. So as long as a map rests, the others are
// fitted along the axes it was drawn with. When the camera has turned some degrees away from these, or the sun has
// moved, all four are drawn in one frame, along the game's axes of that frame.
//
// When a frame takes longer than the limits, every map is drawn every frame and without a margin, as the game does it.
//
// The atlas has to keep its tiles from frame to frame. In the console's memory it could not: the game draws the depth of
// its HUD in the same place. The renderer gives the two an image each (rsx_draw_engine_depth_apart).
//
// MNC_SHADOW_PACE=0 draws every map every frame, MNC_SHADOW_PACE=<ms>,<ms>,<ms> sets the limits of the second, third and
// fourth map. MNC_SHADOW_PACE_LOG=1 prints every two seconds how often each was drawn and why.
//
// How it gets called: the linker's --wrap option (mnc_shadow_pace.cmake) sends every call to the lifted functions
// below to ours.

#include "mnc_lifted_calls.h"

#include <rsx_draw_engine.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

// The begin and the end of a render pass for the shadow maps' class (its virtual functions 2 and 3).
void BeginShadowPass(ppu_context *ctx) __asm__("__wrap__Z13func_000F2368P11ppu_context");
void LiftedBeginShadowPass(ppu_context *ctx) __asm__("__real__Z13func_000F2368P11ppu_context");
void EndShadowPass(ppu_context *ctx) __asm__("__wrap__Z13func_000F3868P11ppu_context");
void LiftedEndShadowPass(ppu_context *ctx) __asm__("__real__Z13func_000F3868P11ppu_context");
// Sets the render states for a pass. The loop over the passes calls it right before the pass begins.
void SetPassStates(ppu_context *ctx) __asm__("__wrap__Z13func_00135270P11ppu_context");
void LiftedSetPassStates(ppu_context *ctx) __asm__("__real__Z13func_00135270P11ppu_context");
// Fits the box of one map.
void FitMap(ppu_context *ctx) __asm__("__wrap__Z13func_005B40E0P11ppu_context");
void LiftedFitMap(ppu_context *ctx) __asm__("__real__Z13func_005B40E0P11ppu_context");
// Finds the corners of one slice.
void FindSliceCorners(ppu_context *ctx) __asm__("__wrap__Z13func_005B23F0P11ppu_context");
void LiftedFindSliceCorners(ppu_context *ctx) __asm__("__real__Z13func_005B23F0P11ppu_context");
// Clears the whole atlas.
void ClearAtlas(ppu_context *ctx) __asm__("__wrap__Z13func_005B33E0P11ppu_context");
void LiftedClearAtlas(ppu_context *ctx) __asm__("__real__Z13func_005B33E0P11ppu_context");
// Makes a tile of the atlas the render target, and gives the target back.
void OpenTile(ppu_context *ctx) __asm__("__wrap__Z13func_005B4170P11ppu_context");
void LiftedOpenTile(ppu_context *ctx) __asm__("__real__Z13func_005B4170P11ppu_context");
void CloseTile(ppu_context *ctx) __asm__("__wrap__Z13func_005B3C00P11ppu_context");
void LiftedCloseTile(ppu_context *ctx) __asm__("__real__Z13func_005B3C00P11ppu_context");
// The game's clear of the current render target.
void func_0051CCC0(ppu_context *ctx);

// For SPURS_AB=shadows, a comparison in one run: nonzero = every map every frame. In the runtime (cellSpurs.c).
extern "C" volatile int g_ppu_shadow_pace_off;

namespace
{

constexpr uint32_t MapCount = 4;
constexpr uint32_t FirstMapPass = 0x20; // the pass that draws the first map; the others are the next three bits

// The object that keeps the four maps.
constexpr uint32_t MapsViews = 0x18; // address of a list of the addresses of the maps' view objects
constexpr uint32_t MapsAtlas = 0x25C; // address of the render target object of the atlas
constexpr uint32_t ViewSlice = 0x368; // in a view object: a float, the first argument of the search for the corners

// A render target object has the description of its image as a texture at 0x40, and in that where the image lies.
constexpr uint32_t TargetLocation = 0x4E; // a byte: 0 = the graphics card's memory, 1 = the main one
constexpr uint32_t TargetOffset = 0x54; // from the start of that memory

// The three axes of the sun's view lie in the first three rows, 16 bytes each, of the matrix the game fits boxes with.
constexpr uint32_t RowBytes = 16;
constexpr uint32_t CornerCount = 8;

// Where the loop over the passes (EBOOT 0x00135730) goes on after it set the states of a pass, and after it called the
// begin of one.
constexpr uint64_t AfterPassStates = 0x00135934;
constexpr uint64_t AfterBeginOfPass = 0x00135970;

// The render manager, whose passes that loop goes over, has a list of what is drawn in them: the addresses of 13 objects,
// one for each kind of thing (the city, the cars and so on). The loop skips an entry that is 0.
constexpr uint32_t ManagerDrawnKinds = 0x80;
constexpr uint32_t DrawnKindCount = 13;

// How much larger a box is made on each side, as a part of its size, when its map is going to rest. A turn of
// 90 degrees a second moves the far corners by about 2% of the box in 20 ms.
constexpr float Margin = 0.04f;

// The third axis of the sun's view points along the light, the other two turn around it with the camera.
constexpr uint32_t LightAxis = 2;
// How far, in radians, the first two may be from the game's while maps rest (3 degrees, the box then gets up to about
// 5% larger than it had to be), and how far the light's (0.03 degrees, 5 mm on the shadow of a house of 10 m).
constexpr float MostTurn = 0.05f;
constexpr float MostSunMove = 0.0005f;

// From this part of its time limit on a map may be drawn when no other is.
constexpr double DueSoon = 0.5;

struct Vector
{
	float x, y, z;
};

// The length of one vector along another of length one.
float
Dot(const Vector &a, const Vector &b)
{
	return a.x * b.x + a.y * b.y + a.z * b.z;
}

// The axes of the sun's view.
using LightAxes = std::array<Vector, 3>;

// A box along the axes of the sun's view.
struct LightBox
{
	LightAxes axes;
	float low[3];
	float high[3];
};

// One of the maps.
struct ShadowMap
{
	LightBox box; // what its tile covers
	double drawnAt; // ms, when it was drawn last
	bool isKept; // its tile holds a picture
	bool isResting; // not drawn in this frame
	uint32_t drawn; // for the log: how often it was drawn
	uint32_t outside; // for the log: how often because its slice had left the box
};

struct Settings
{
	bool isOn;
	bool isLogging;
	double limits[MapCount]; // ms; the first map has none
};

// All of it belongs to the game's render thread, the only one that draws the passes.
ShadowMap maps[MapCount];
uint32_t mapsObject; // the object the maps above belong to
uint32_t fittedMap = MapCount; // the map whose box is being fitted, MapCount for none
bool clearsWholeAtlas = true; // in this frame
LightAxes sharedAxes; // what the boxes of all maps are fitted along, from the last frame that drew all four
uint32_t turned; // for the log: how often all maps were drawn because the camera or the sun had turned
double frameStart; // ms
double frameTime; // ms, an average over the last frames
uint32_t renderManager; // address of the render manager, from the last pass the loop has set states for
uint32_t hiddenKinds[DrawnKindCount]; // the manager's list of what is drawn, while a resting map's pass runs
bool areKindsHidden; // the list above is in use, and the manager's own is all 0

// Milliseconds of the steady clock.
double
Now()
{
	using Milliseconds = std::chrono::duration<double, std::milli>;
	return Milliseconds(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// Reads MNC_SHADOW_PACE and MNC_SHADOW_PACE_LOG (see the top of this file).
Settings
ReadSettings()
{
	Settings settings = {true, false, {0.0, 10.0, 20.0, 20.0}};
	const char *const pace = getenv("MNC_SHADOW_PACE");
	if (pace != nullptr)
	{
		settings.isOn = strcmp(pace, "0") != 0;
		sscanf(pace, "%lf,%lf,%lf", &settings.limits[1], &settings.limits[2], &settings.limits[3]);
	}
	const char *const logging = getenv("MNC_SHADOW_PACE_LOG");
	settings.isLogging = logging != nullptr && strcmp(logging, "0") != 0;
	return settings;
}

// The settings, read at the first call.
const Settings &
GetSettings()
{
	static const Settings settings = ReadSettings();
	return settings;
}

// A float in the game's memory.
float
ReadFloat(const uint32_t address)
{
	const uint32_t bits = vm_read32(address);
	float value;
	memcpy(&value, &bits, sizeof(value));
	return value;
}

// Writes a float to the game's memory.
void
WriteFloat(const uint32_t address, const float value)
{
	uint32_t bits;
	memcpy(&bits, &value, sizeof(bits));
	vm_write32(address, bits);
}

// Three floats in the game's memory.
Vector
ReadVector(const uint32_t address)
{
	return {ReadFloat(address), ReadFloat(address + 4), ReadFloat(address + 8)};
}

// The first three rows of the light matrix, which lies in the game's memory.
LightAxes
ReadAxes(const uint32_t light)
{
	return {ReadVector(light), ReadVector(light + RowBytes), ReadVector(light + 2 * RowBytes)};
}

// Puts the axes in the light matrix. The fourth number of each row stays as it is.
void
WriteAxes(const LightAxes &axes, const uint32_t light)
{
	for (uint32_t axis = 0; axis < 3; axis++)
	{
		const uint32_t row = light + axis * RowBytes;
		WriteFloat(row, axes[axis].x);
		WriteFloat(row + 4, axes[axis].y);
		WriteFloat(row + 8, axes[axis].z);
	}
}

// Whether the game's axes have turned too far from those that the resting maps were drawn with.
bool
HaveAxesTurned(const LightAxes &now)
{
	for (uint32_t axis = 0; axis < 3; axis++)
	{
		const Vector &kept = sharedAxes[axis];
		const Vector apart = {now[axis].x - kept.x, now[axis].y - kept.y, now[axis].z - kept.z};
		const float limit = axis == LightAxis ? MostSunMove : MostTurn;
		if (Dot(apart, apart) > limit * limit)
		{
			return true;
		}
	}
	return false;
}

// The box around the corners, which lie in the game's memory, along the axes of the light matrix.
LightBox
BoxAround(const uint32_t corners, const uint32_t light)
{
	LightBox box;
	box.axes = ReadAxes(light);
	for (uint32_t axis = 0; axis < 3; axis++)
	{
		for (uint32_t corner = 0; corner < CornerCount; corner++)
		{
			const float at = Dot(ReadVector(corners + corner * RowBytes), box.axes[axis]);
			box.low[axis] = corner == 0 ? at : std::min(box.low[axis], at);
			box.high[axis] = corner == 0 ? at : std::max(box.high[axis], at);
		}
	}
	return box;
}

// Puts the corners of the box where the game has those of a slice. It uses nothing of them but the box around them.
void
WriteCorners(const LightBox &box, const uint32_t corners)
{
	for (uint32_t corner = 0; corner < CornerCount; corner++)
	{
		Vector at = {0.0f, 0.0f, 0.0f};
		for (uint32_t axis = 0; axis < 3; axis++)
		{
			const float along = (corner >> axis & 1) != 0 ? box.high[axis] : box.low[axis];
			at.x += along * box.axes[axis].x;
			at.y += along * box.axes[axis].y;
			at.z += along * box.axes[axis].z;
		}
		const uint32_t place = corners + corner * RowBytes;
		WriteFloat(place, at.x);
		WriteFloat(place + 4, at.y);
		WriteFloat(place + 8, at.z);
	}
}

// True when all eight corners of a slice of the view lie in a box. corners: guest address of the corners, one row of four floats each.
bool
IsInside(const LightBox &box, const uint32_t corners)
{
	for (uint32_t corner = 0; corner < CornerCount; corner++)
	{
		const Vector at = ReadVector(corners + corner * RowBytes);
		for (uint32_t axis = 0; axis < 3; axis++)
		{
			const float along = Dot(at, box.axes[axis]);
			if (along < box.low[axis] || along > box.high[axis])
			{
				return false;
			}
		}
	}
	return true;
}

// Whether the map's box still holds all of its slice, as the camera has it now. ctx is that of a call of FitMap, whose
// arguments are the object that keeps the maps, the number of a map, the camera's matrix and the sun's. They are
// the same for all four maps of a frame but for the number.
bool
IsSliceInBox(ppu_context *ctx, const uint32_t number)
{
	// A piece of the game's stack below the caller's for the call and its results.
	constexpr uint32_t FrameBytes = 0x400;
	constexpr uint32_t SecondResult = 0xE0;
	constexpr uint32_t FirstResult = 0xF0;
	constexpr uint32_t Corners = 0x140;

	uint64_t arguments[4];
	std::copy_n(&ctx->gpr[3], 4, arguments);
	const uint64_t stack = ctx->gpr[1];
	const uint64_t returnAddress = ctx->lr;

	const uint32_t views = vm_read32(static_cast<uint32_t>(arguments[0]) + MapsViews);
	const uint32_t view = vm_read32(views + number * 4);
	const uint32_t frame = (static_cast<uint32_t>(stack) - FrameBytes) & ~0xFu;
	ctx->gpr[1] = frame;
	ctx->gpr[4] = view;
	ctx->gpr[5] = arguments[2];
	ctx->gpr[6] = frame + Corners;
	ctx->gpr[7] = arguments[3];
	ctx->gpr[8] = frame + FirstResult;
	ctx->gpr[9] = frame + SecondResult;
	ctx->fpr[1] = ReadFloat(view + ViewSlice);
	LiftedFindSliceCorners(ctx);
	RunQueuedTailCalls(ctx);
	const bool isInside = IsInside(maps[number].box, frame + Corners);

	std::copy_n(arguments, 4, &ctx->gpr[3]);
	ctx->gpr[1] = stack;
	ctx->lr = returnAddress;
	return isInside;
}

void
LogFrame(const double now)
{
	static double since = now;
	static uint32_t frames;
	frames++;
	if (now - since < 2000.0)
	{
		return;
	}
	fprintf(stderr, "[shadow pace] %u frames of %.2f ms; drawn", frames, frameTime);
	for (ShadowMap &map : maps)
	{
		fprintf(stderr, " %u (%u outside, %.0f x %.0f x %.0f m)", map.drawn, map.outside, map.box.high[0] - map.box.low[0], map.box.high[1] - map.box.low[1], map.box.high[2] - map.box.low[2]);
		map.drawn = map.outside = 0;
	}
	fprintf(stderr, "; all because of a turn %u\n", turned);
	since = now;
	frames = 0;
	turned = 0;
}

// Decides which maps are drawn in this frame. ctx is that of the call of FitMap for the first map.
void
PlanFrame(ppu_context *ctx)
{
	constexpr double LongFrame = 100.0; // ms; a pause between two frames, not a frame

	const Settings &settings = GetSettings();
	const double now = Now();
	const double sinceLast = now - frameStart;
	frameStart = now;
	frameTime = sinceLast > LongFrame ? sinceLast : frameTime + (sinceLast - frameTime) * 0.1;

	const uint32_t object = static_cast<uint32_t>(ctx->gpr[3]);
	if (object != mapsObject)
	{
		mapsObject = object;
		for (ShadowMap &map : maps)
		{
			map.isKept = false;
		}
		// From now on the renderer keeps the atlas apart from what else is drawn at its address.
		const uint32_t atlas = vm_read32(object + MapsAtlas);
		rsx_draw_engine_depth_apart(vm_read8(atlas + TargetLocation), vm_read32(atlas + TargetOffset));
	}

	const LightAxes gameAxes = ReadAxes(static_cast<uint32_t>(ctx->gpr[6]));
	const bool haveTurned = HaveAxesTurned(gameAxes);
	const bool isPaced = settings.isOn && g_ppu_shadow_pace_off == 0 && !haveTurned;
	turned += haveTurned ? 1 : 0;
	uint32_t resting = 0;
	uint32_t mostUrgent = 0;
	double highestUrgency = DueSoon;
	for (uint32_t number = 1; number < MapCount; number++)
	{
		ShadowMap &map = maps[number];
		map.isResting = false;
		if (!isPaced || !map.isKept)
		{
			continue;
		}
		const double urgency = (now - map.drawnAt) / settings.limits[number];
		if (urgency >= 1.0)
		{
			continue;
		}
		if (!IsSliceInBox(ctx, number))
		{
			map.outside++;
			continue;
		}
		map.isResting = true;
		resting++;
		if (urgency >= highestUrgency)
		{
			highestUrgency = urgency;
			mostUrgent = number;
		}
	}
	if (resting == MapCount - 1 && mostUrgent != 0)
	{
		maps[mostUrgent].isResting = false;
		resting--;
	}
	clearsWholeAtlas = resting == 0;
	if (resting == 0)
	{
		sharedAxes = gameAxes;
	}
	if (settings.isLogging)
	{
		LogFrame(now);
	}
}

// The number of the map that a pass draws, MapCount for any other pass.
uint32_t
MapOfPass(const uint64_t pass)
{
	for (uint32_t number = 0; number < MapCount; number++)
	{
		if (static_cast<uint32_t>(pass) == FirstMapPass << number)
		{
			return number;
		}
	}
	return MapCount;
}

// True when the map of this number is not drawn in this frame.
bool
IsResting(const uint64_t number)
{
	return number < MapCount && maps[number].isResting;
}

// Clears the tile that is the render target now, to the far plane, with the game's own function.
void
ClearTile(ppu_context *ctx)
{
	ctx->fpr[1] = 1.0; // depth
	ctx->gpr[3] = 0; // no colour
	ctx->gpr[4] = ~static_cast<uint64_t>(0);
	ctx->gpr[5] = 1; // depth
	ctx->gpr[7] = 1; // stencil
	ctx->gpr[8] = 0; // to 0
	func_0051CCC0(ctx);
	RunQueuedTailCalls(ctx);
}

// Empties the manager's list of what is drawn, so that the pass that has just begun draws nothing.
// mnc: guess, only the loop over the passes reads the list, so nobody misses it during the pass.
void
HideDrawnKinds()
{
	for (uint32_t kind = 0; kind < DrawnKindCount; kind++)
	{
		const uint32_t entry = renderManager + ManagerDrawnKinds + kind * 4;
		hiddenKinds[kind] = vm_read32(entry);
		vm_write32(entry, 0);
	}
	areKindsHidden = true;
}

// Puts back what HideDrawnKinds took away.
void
ShowDrawnKinds()
{
	for (uint32_t kind = 0; kind < DrawnKindCount; kind++)
	{
		vm_write32(renderManager + ManagerDrawnKinds + kind * 4, hiddenKinds[kind]);
	}
	areKindsHidden = false;
}

} // namespace

// mnc: EBOOT 0x00135270, sets the render states for a pass. r3 = the render manager, r4 = the pass, a bit.
void
SetPassStates(ppu_context *ctx)
{
	if (ctx->lr == AfterPassStates)
	{
		renderManager = static_cast<uint32_t>(ctx->gpr[3]);
	}
	LiftedSetPassStates(ctx);
}

// mnc: EBOOT 0x000F2368, the begin of a pass. r3 = the shadow maps' pass object, r4 = the pass, a bit.
void
BeginShadowPass(ppu_context *ctx)
{
	const uint64_t pass = ctx->gpr[4];
	const bool isPassLoop = ctx->lr == AfterBeginOfPass;
	LiftedBeginShadowPass(ctx);
	if (isPassLoop && IsResting(MapOfPass(pass)))
	{
		RunQueuedTailCalls(ctx);
		HideDrawnKinds();
	}
}

// mnc: EBOOT 0x000F3868, the end of a pass. r3 = the shadow maps' pass object, r4 = the pass, a bit.
void
EndShadowPass(ppu_context *ctx)
{
	if (areKindsHidden)
	{
		ShowDrawnKinds();
	}
	LiftedEndShadowPass(ctx);
}

// mnc: EBOOT 0x005B40E0, fits the box of a map around its slice and makes its matrices. r3 = the object that keeps the
// maps, r4 = the map's number, r5 = the camera's matrix, r6 = the sun's.
void
FitMap(ppu_context *ctx)
{
	const uint64_t number = ctx->gpr[4];
	if (number == 0)
	{
		PlanFrame(ctx);
	}
	if (IsResting(number))
	{
		return;
	}
	fittedMap = static_cast<uint32_t>(std::min<uint64_t>(number, MapCount));
	if (!clearsWholeAtlas)
	{
		// The matrix lies on the stack of the caller, which makes a new one for each map and reads it nowhere else.
		WriteAxes(sharedAxes, static_cast<uint32_t>(ctx->gpr[6]));
	}
	LiftedFitMap(ctx);
	RunQueuedTailCalls(ctx);
	fittedMap = MapCount;
}

// mnc: EBOOT 0x005B23F0, finds the corners of a slice. f1 = the slice, r3 = the object that keeps the maps, r4 = the map's
// view object, r5 = the camera's matrix, r6 = where the eight corners go, r7 = the sun's matrix, r8 and r9 = where two more
// results go.
void
FindSliceCorners(ppu_context *ctx)
{
	const uint32_t corners = static_cast<uint32_t>(ctx->gpr[6]);
	const uint32_t light = static_cast<uint32_t>(ctx->gpr[7]);
	LiftedFindSliceCorners(ctx);
	if (fittedMap >= MapCount)
	{
		return;
	}
	RunQueuedTailCalls(ctx);

	const Settings &settings = GetSettings();
	ShadowMap &map = maps[fittedMap];
	map.box = BoxAround(corners, light);
	map.drawnAt = frameStart;
	map.isKept = true;
	map.drawn++;
	if (fittedMap != 0 && settings.isOn && g_ppu_shadow_pace_off == 0 && frameTime < settings.limits[fittedMap])
	{
		for (uint32_t axis = 0; axis < 3; axis++)
		{
			const float margin = (map.box.high[axis] - map.box.low[axis]) * Margin;
			map.box.low[axis] -= margin;
			map.box.high[axis] += margin;
		}
		WriteCorners(map.box, corners);
	}
}

// mnc: EBOOT 0x005B33E0, clears the atlas before the first map is drawn. r3 = the object that keeps the maps.
void
ClearAtlas(ppu_context *ctx)
{
	if (clearsWholeAtlas)
	{
		LiftedClearAtlas(ctx);
	}
}

// mnc: EBOOT 0x005B4170, makes a map's tile the render target and its box the view. r3 = the object that keeps the maps,
// r4 = the map's number.
void
OpenTile(ppu_context *ctx)
{
	if (IsResting(ctx->gpr[4]))
	{
		return;
	}
	LiftedOpenTile(ctx);
	if (!clearsWholeAtlas)
	{
		RunQueuedTailCalls(ctx);
		ClearTile(ctx);
	}
}

// mnc: EBOOT 0x005B3C00, gives the render target and the view back that OpenTile replaced. r3 = the object that keeps the
// maps, r4 = the map's number.
void
CloseTile(ppu_context *ctx)
{
	if (IsResting(ctx->gpr[4]))
	{
		return;
	}
	LiftedCloseTile(ctx);
}
