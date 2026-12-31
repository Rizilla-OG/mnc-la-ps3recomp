// mnc: draws the pictures of distant trees when they would look different, not in every frame.
//
// What the game does. A tree in the distance is a flat picture of its kind, and there is one picture for each kind
// (about 30 in a district). The game draws it anew from the direction in which the camera looks, each in a render pass
// of its own with two targets and a depth buffer to clear. So as not to do that for all kinds in every frame, a kind has bits that say in which of four frames it is drawn, two of them as a
// rule. At the console's 30 frames a second a picture is 66 ms old at most. At 200 frames a second all of that happens 200 times a second:
// about ten passes in every frame, a tenth of what the graphics card does at a small resolution, that nobody can tell from the ones before.
//
// What we do. We keep the ages and not the frames: a kind with two bits is drawn 15 times a second at most. And it is drawn that often only
// while the camera turns, because the direction is all that the picture depends on, other than the wind, which moves the
// leaves slowly: with the camera's direction as it was, five times a second do. Each kind has its own moment within that
// time, so that the passes spread over the frames. When the frames take longer than that, everything is as the game does it.
//
// MNC_TREE_PICTURES=<times a second> sets the most for a kind with all four bits, 0 leaves everything to the game. MNC_TREE_TURN=<degrees>
// sets how far the camera has to turn, 0 = no matter how little. SPURS_AB=trees switches between ours and the game's way
// within one run (ps3recomp's libs/spurs/cellSpurs.c).
//
// How it gets called: the linker's --wrap option (mnc_tree_pictures.cmake) sends every call to the lifted function below to ours.

#include "mnc_lifted_calls.h"

#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <numbers>

// Draws the picture of one kind, if this is one of its frames.
void DrawTreePicture(ppu_context *ctx) __asm__("__wrap__Z13func_00100E40P11ppu_context");
void LiftedDrawTreePicture(ppu_context *ctx) __asm__("__real__Z13func_00100E40P11ppu_context");

// Nonzero while a comparison run wants the game's own way.
extern "C" volatile int g_ppu_tree_pace_off;

namespace
{

// The game's record of a kind of tree, offsets in bytes.
constexpr uint32_t KindBytes = 0xE0;
constexpr uint32_t KindFrames = 0x98; // word: bit n = drawn in the frames with number % 4 == n
constexpr uint32_t KindSharedWith = 0xD4; // address of the kind whose picture it uses, 0 = it has its own
constexpr uint32_t KindHasPicture = 0xD8; // byte

constexpr uint32_t FrameNumber = 0x00B9A520; // word
constexpr uint32_t RendererAddress = 0x00C84A84; // address of a block with the byte below
constexpr uint32_t RendererFourFrames = 0x1B7; // byte, 0: bits 0 and 2 count for even frames, 1 and 3 for odd ones
constexpr uint32_t FramesInTurn = 4;

constexpr uint32_t ViewportAddress = 0x00DDE608; // address of the viewport in use
constexpr uint32_t ViewportDirection = 0x60; // three floats, length 1: where its camera looks, or the opposite

constexpr double DefaultRate = 30.0; // times a second, the console's frames
constexpr double DefaultTurn = 1.5; // degrees; at the edge of a picture of 128 pixels that is less than two pixels
constexpr double StillSeconds = 0.2; // the most between two pictures while the camera keeps its direction

struct Direction
{
	float x;
	float y;
	float z;
};

// When a kind was drawn last, and from where.
struct Drawn
{
	uint32_t kind; // address of its record, 0 = none
	int64_t turn; // see TurnOf
	double seconds;
	Direction direction;
};
std::array<Drawn, 512> drawnKinds = {}; // only the game's render thread uses it

// A number from the environment, or the usual one.
double
ReadNumber(const char *name, const double usual)
{
	const char *const setting = getenv(name);
	return setting != nullptr ? atof(setting) : usual;
}

const double picturesPerSecond = ReadNumber("MNC_TREE_PICTURES", DefaultRate);
const double sameDirectionCosine = std::cos(ReadNumber("MNC_TREE_TURN", DefaultTurn) * std::numbers::pi / 180.0);

// Seconds of the steady clock.
double
SecondsNow()
{
	return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// Where the camera looks, a vector of length one.
Direction
CameraDirection()
{
	const uint32_t vector = vm_read32(ViewportAddress) + ViewportDirection;
	return {std::bit_cast<float>(vm_read32(vector)), std::bit_cast<float>(vm_read32(vector + 4)),
		std::bit_cast<float>(vm_read32(vector + 8))};
}

// True when two directions are less than MNC_TREE_TURN apart.
bool
IsSameDirection(const Direction &one, const Direction &other)
{
	return one.x * other.x + one.y * other.y + one.z * other.z > sameDirectionCosine;
}

// Whether the game draws a kind in the frame with this number.
bool
IsItsFrame(const uint32_t frames, const uint32_t number, const bool fourFrames)
{
	const uint32_t bits = fourFrames ? 1U << (number % FramesInTurn) : 5U << (number % 2);
	return (frames & bits) != 0;
}

// Time counted in turns of a kind: a new number means that its picture may be drawn again. Every kind starts its turns at
// a moment of its own.
int64_t
TurnOf(const uint32_t kind, const uint32_t framesOfFour, const double seconds)
{
	constexpr double GoldenRatio = 0.6180339887498949; // spreads the starts evenly, however many kinds there are
	const uint32_t kindNumber = kind / KindBytes; // any number that differs from kind to kind
	const double start = std::fmod(kindNumber * GoldenRatio, 1.0);
	return static_cast<int64_t>(seconds * picturesPerSecond * framesOfFour / FramesInTurn + start);
}

// Whether the picture of a kind can stay as it is, though the game would draw it now.
bool
CanStay(const uint32_t kind)
{
	const uint32_t frames = vm_read32(kind + KindFrames);
	const uint32_t number = vm_read32(FrameNumber);
	const bool fourFrames = vm_read8(vm_read32(RendererAddress) + RendererFourFrames) != 0;
	if (!IsItsFrame(frames, number, fourFrames))
	{
		return false; // the game does not draw it either, unless the light has changed
	}
	uint32_t framesOfFour = 0;
	for (uint32_t frame = 0; frame < FramesInTurn; frame++)
	{
		framesOfFour += IsItsFrame(frames, frame, fourFrames) ? 1 : 0;
	}
	const uint32_t sharedWith = vm_read32(kind + KindSharedWith);
	const bool hasPicture = vm_read8((sharedWith != 0 ? sharedWith : kind) + KindHasPicture) != 0;
	const double seconds = SecondsNow();
	const int64_t turn = TurnOf(kind, framesOfFour, seconds);
	const Direction direction = CameraDirection();
	Drawn &drawn = drawnKinds[kind / KindBytes % drawnKinds.size()];
	if (hasPicture && drawn.kind == kind)
	{
		if (drawn.turn == turn || (seconds - drawn.seconds < StillSeconds && IsSameDirection(drawn.direction, direction)))
		{
			return true;
		}
	}
	drawn = {kind, turn, seconds, direction};
	return false;
}

} // namespace

// mnc: EBOOT 0x00100E40. Register 3 is the record of the kind, 4 a flag that is handed back when nothing is drawn.
void
DrawTreePicture(ppu_context *ctx)
{
	const auto kind = static_cast<uint32_t>(ctx->gpr[3]);
	if (picturesPerSecond > 0.0 && g_ppu_tree_pace_off == 0 && CanStay(kind))
	{
		ctx->gpr[3] = ctx->gpr[4] & 0xFF;
		return;
	}
	LiftedDrawTreePicture(ctx);
}
