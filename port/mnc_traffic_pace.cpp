// mnc: gives the traffic and the people on the pavements far from the camera fewer turns to think, and
// lets them glide in between.
//
// What the game does. Its main thread goes over every car of the traffic and every pedestrian once a frame
// ("ambients", EBOOT 0x0033E9F8). Each one asks for ground probes, waits for the answers, decides where to
// go, moves, takes its new place among the solid things of the world and turns its wheels or picks its next
// pose. The console did all that 30 times a second. At 180 frames a second it is the largest single piece of
// the main thread's work, about a third, and the main thread is what limits the frame rate.
//
// What we do. An ambient that is more than FullRateMetres from the camera gets its turn in one of every two
// or four frames, with the time of all of them, but always at least as often as on the console. In the
// frames between, it goes on in a straight line with the speed it had: only what is drawn moves, not the
// game's own idea of where it is. So the movement stays as smooth as the frame rate.
//
// What is drawn. The game keeps two copies of each ambient's place and bones, one that the render thread
// draws and one that the main thread fills, and swaps them each frame. While it is paused it carries the
// last state over to the next copy with a function of its own (0x0032D1B0). A resting ambient uses the same
// one, and then moves the copy.
//
// A car is one turn late. The game works out how far a car gets in a turn, but puts it there only in the next
// one. At one turn a frame nobody sees that. At one turn in four frames the car would fall back by three frames
// when it starts to rest, and jump ahead by as much when it comes near and gets every frame again. So a far
// car is always drawn as far ahead of the game's own place as it is late, less the one frame that is normal.
//
// Whose turn it is. The game already takes turns for one part of a car's movement: far cars line up with
// the ground in every second or fourth frame, by their address and the number of the frame. Ours are the
// same turns, else a car could miss that part for good. A trailer takes the turn of the truck that pulls it.
//
// Ambients that the physics moves, a car that was hit for example, always get every frame.
//
// MNC_TRAFFIC_PACE=0 gives every ambient every frame, as the game does it.
// MNC_TRAFFIC_PACE_LOG=1 prints every few seconds how many there are and how many of them rest.
//
// How it gets called: the linker's --wrap option (mnc_traffic_pace.cmake) sends every call to the lifted
// functions below, the function table's entries included, to ours.

#include "mnc_lifted_calls.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unordered_map>

// The update of all ambients, once a frame.
void UpdateAmbients(ppu_context *ctx) __asm__("__wrap__Z13func_0033E9F8P11ppu_context");
void LiftedUpdateAmbients(ppu_context *ctx) __asm__("__real__Z13func_0033E9F8P11ppu_context");

// One ambient carries its last state over to the copy that is drawn next. For all kinds.
void CarryOver(ppu_context *ctx) __asm__("__wrap__Z13func_0032D1B0P11ppu_context");
void LiftedCarryOver(ppu_context *ctx) __asm__("__real__Z13func_0032D1B0P11ppu_context");

// The three steps of one car: ask for probes, take the answers, think and move.
void AskCarProbes(ppu_context *ctx) __asm__("__wrap__Z13func_0034EC68P11ppu_context");
void LiftedAskCarProbes(ppu_context *ctx) __asm__("__real__Z13func_0034EC68P11ppu_context");
void TakeCarProbes(ppu_context *ctx) __asm__("__wrap__Z13func_0034EC98P11ppu_context");
void LiftedTakeCarProbes(ppu_context *ctx) __asm__("__real__Z13func_0034EC98P11ppu_context");
void UpdateCar(ppu_context *ctx) __asm__("__wrap__Z13func_00365E08P11ppu_context");
void LiftedUpdateCar(ppu_context *ctx) __asm__("__real__Z13func_00365E08P11ppu_context");

// The same three of one pedestrian.
void AskPedProbes(ppu_context *ctx) __asm__("__wrap__Z13func_00345A78P11ppu_context");
void LiftedAskPedProbes(ppu_context *ctx) __asm__("__real__Z13func_00345A78P11ppu_context");
void TakePedProbes(ppu_context *ctx) __asm__("__wrap__Z13func_00345A48P11ppu_context");
void LiftedTakePedProbes(ppu_context *ctx) __asm__("__real__Z13func_00345A48P11ppu_context");
void UpdatePed(ppu_context *ctx) __asm__("__wrap__Z13func_00348458P11ppu_context");
void LiftedUpdatePed(ppu_context *ctx) __asm__("__real__Z13func_00348458P11ppu_context");

// Finds the truck that pulls a trailer: r3 = the trailer, gives the truck or 0.
void LiftedTruckOf(ppu_context *ctx) __asm__("_Z13func_003686E8P11ppu_context");

// ps3recomp's in-run comparison (libs/spurs/cellSpurs.c, SPURS_AB=crowd) flips this while a run is
// measured: nonzero = every ambient gets every frame.
extern "C" volatile int g_ppu_crowd_pace_off;

namespace
{

// Closer to the camera than this, every frame counts: these are the cars one can run into next.
constexpr float FullRateMetres = 40.0f;

// Most frames between two turns, a power of two. The game's own turns go up to four as well.
constexpr uint32_t MostTurns = 4;

// An ambient gets its turn at least this often, as on the console.
constexpr float SlowestTurnSeconds = 1.0f / 30.0f;

// A glide that ended this far from where the ambient really went was a bad guess, for example in a curve or while
// braking. It gets every frame then, for this many frames.
constexpr float BadGlideMetres = 0.08f;
constexpr uint32_t FramesAfterBadGlide = 60;

// An ambient is where its last turn left it, unless something else moved it by more than this.
constexpr float MovedByOthersMetres = 0.05f;

// Faster than any car: whoever moved like that was put somewhere else and does not glide. A car also does not
// when it moved much faster than the game drives it.
constexpr float FastestGlide = 100.0f;

// The game's clock object, rage::sysTimeManager.
constexpr uint32_t Clock = 0x00D07C58u;
constexpr uint32_t ClockSeconds = 0x04u; // float, the length of this frame
constexpr uint32_t ClockFrame = 0x2Cu; // number of the frame

// Which of the two copies the main thread fills in this frame, 0 or 1.
constexpr uint32_t CopyIndex = 0x00C753A4u;

// Pointer to the cameras: a matrix of 0x40 bytes for each copy, the place in its last row.
constexpr uint32_t CamerasPointer = 0x00C84A84u;
constexpr uint32_t CameraPlace = 0xF0u;
constexpr uint32_t CameraBytes = 0x40u;

// Pointer to the physics level, rage::phLevelNew. Eight bytes for each thing in it at +0x50; the low two
// bits of the second word are 0 while the physics moves it.
constexpr uint32_t PhysicsLevelPointer = 0x00DE6528u;
constexpr uint32_t LevelStates = 0x50u;
constexpr uint32_t LevelStateBytes = 8u;

// An ambient, offsets in bytes.
constexpr uint32_t AmbientLevelIndex = 0x78u; // halfword, its number in the physics level, 0xFFFF = none
constexpr uint32_t AmbientPlace = 0xB0u; // three floats, metres; the last row of its matrix
constexpr uint32_t AmbientPlaceBefore = 0xC0u; // the place one turn earlier, only to work out its speed
constexpr uint32_t AmbientTimer = 0xF4u; // float, seconds: a countdown that runs on the clock's frames
constexpr uint32_t AmbientTimerFlags = 0xFCu; // word, bit 30: the countdown runs
constexpr uint32_t AmbientCopies = 0x100u; // two matrices of 0x40 bytes, one for each copy
constexpr uint32_t AmbientKind = 0x1C0u; // pointer to what all of its kind share
constexpr uint32_t AmbientOwnSpeed = 0x19Cu; // float, metres a second, never negative: what the game drives it with
constexpr uint32_t AmbientDrawn = 0x1C8u; // pointer to what draws it, may be 0
constexpr uint32_t AmbientLastTurn = 0x1CCu; // float, seconds its last turn was given
constexpr uint32_t AmbientFlags = 0x1F4u; // word, bit 29: a car in pieces that the physics moves
constexpr uint32_t KindIsTrailer = 0x70u; // byte, nonzero = pulled by a truck

constexpr uint32_t MatrixBytes = 0x40u;
constexpr uint32_t MatrixPlace = 0x30u; // three floats, the last row

// What draws an ambient. Both kinds have the first two, a car also the third.
constexpr uint32_t DrawnSkeleton = 0x18u; // pointer
constexpr uint32_t DrawnFade = 0x2Cu; // two floats, one for each copy: 1 = fully there
constexpr uint32_t DrawnLights = 0x22Du; // two bytes, one for each copy: brake lights, indicators and so on

// A skeleton: two pointers to sets of bones, one for each copy. The bones of a set are kept relative to one
// place.
constexpr uint32_t SkeletonBones = 0x08u;
constexpr uint32_t BonesHavePlace = 0x0Cu; // word, 0 = the place is not used
constexpr uint32_t BonesPlace = 0x10u; // three floats

// The record that every update of an ambient gets.
constexpr uint32_t TurnSeconds = 0x28u; // float, the time to move on by

struct Place
{
	float x = 0.0f;
	float y = 0.0f;
	float z = 0.0f;
};

// What we keep about one ambient.
struct Pace
{
	uint32_t lastFrame = 0; // our number of the frame it was last seen in
	bool rests = false; // not its turn in this frame
	uint32_t steadyFrom = 0; // our number of the frame from which it may rest again
	float owed = 0.0f; // seconds since its last turn
	float late = 0.0f; // seconds by which the game's place is behind the time of its last turn; 0 for a pedestrian
	float wayTook = 0.0f; // seconds that the way it made in its last turn stands for, 0 = not known
	bool drawnApart = false; // the last copy shows it somewhere else than the game has it
	Place speed; // metres a second, how it moved in its last turn
	Place place; // where the game has it since its last turn
	Place shown; // where the last copy shows it
	Place bonesAt; // where the game had it when it last worked out the bones
	Place bonesShown; // the place of the last copy's bones
};

using LiftedStep = void (*)(ppu_context *ctx);

// All of it belongs to the main thread.
std::unordered_map<uint32_t, Pace> paces; // by the ambient's address
uint32_t frame; // counts the updates of all ambients
uint32_t turns = 1; // frames between two turns of a far ambient, a power of two
float frameSeconds; // smoothed length of a frame
Place camera;
uint32_t clockFrame; // the game's number of this frame

// For the log.
bool logsPace;
uint32_t countedFrames;
uint32_t countedAmbients;
uint32_t countedRests;
uint32_t countedGlides; // turns after a glide
float glideErrors; // metres between where a glide showed an ambient and where its turn put it, added up
float worstGlideError;

float
ReadFloat(const uint32_t address)
{
	return std::bit_cast<float>(vm_read32(address));
}

void
WriteFloat(const uint32_t address, const float value)
{
	vm_write32(address, std::bit_cast<uint32_t>(value));
}

Place
ReadPlace(const uint32_t address)
{
	return {ReadFloat(address), ReadFloat(address + 4), ReadFloat(address + 8)};
}

void
WritePlace(const uint32_t address, const Place &place)
{
	WriteFloat(address, place.x);
	WriteFloat(address + 4, place.y);
	WriteFloat(address + 8, place.z);
}

// from + direction * times
Place
Along(const Place &from, const Place &direction, const float times)
{
	return {from.x + direction.x * times, from.y + direction.y * times, from.z + direction.z * times};
}

Place
Between(const Place &from, const Place &to)
{
	return {to.x - from.x, to.y - from.y, to.z - from.z};
}

float
SquaredLength(const Place &place)
{
	return place.x * place.x + place.y * place.y + place.z * place.z;
}

bool
PaceWanted()
{
	const char *const setting = std::getenv("MNC_TRAFFIC_PACE");
	return setting == nullptr || std::strcmp(setting, "0") != 0;
}

// Picks how many frames lie between two turns of a far ambient. A change takes a clear margin, so that a
// frame rate near a limit does not switch back and forth.
void
ChooseTurns(const float seconds)
{
	if (g_ppu_crowd_pace_off != 0 || seconds <= 0.0f)
	{
		turns = 1;
		return;
	}
	frameSeconds += (seconds - frameSeconds) * (frameSeconds > 0.0f ? 0.05f : 1.0f);
	if (turns > 1 && frameSeconds * static_cast<float>(turns) > SlowestTurnSeconds)
	{
		turns /= 2;
	}
	else if (turns < MostTurns && frameSeconds * static_cast<float>(turns * 2) < SlowestTurnSeconds * 0.9f)
	{
		turns *= 2;
	}
}

// Does the physics move this ambient?
bool
PhysicsMoves(const uint32_t ambient)
{
	if ((vm_read32(ambient + AmbientFlags) >> 29 & 1) != 0)
	{
		return true;
	}
	const uint32_t index = vm_read16(ambient + AmbientLevelIndex);
	if (index == 0xFFFFu)
	{
		return false;
	}
	const uint32_t states = vm_read32(vm_read32(PhysicsLevelPointer) + LevelStates);
	return (vm_read32(states + index * LevelStateBytes + 4) & 3) == 0;
}

// Is this a frame in which the ambient rests? Depends on nothing that changes during the frame's update.
bool
RestsNow(const uint32_t ambient)
{
	return turns > 1 && ((ambient >> 5 ^ clockFrame) & (turns - 1)) != 0 && !PhysicsMoves(ambient) &&
		   SquaredLength(Between(camera, ReadPlace(ambient + AmbientPlace))) > FullRateMetres * FullRateMetres;
}

// The truck of a trailer, the ambient itself for all others.
uint32_t
WhoseTurn(ppu_context *ctx, const uint32_t ambient)
{
	const uint32_t kind = vm_read32(ambient + AmbientKind);
	if (kind == 0 || vm_read8(kind + KindIsTrailer) == 0)
	{
		return ambient;
	}
	const uint64_t linkRegister = ctx->lr;
	ctx->gpr[3] = ambient;
	LiftedTruckOf(ctx);
	RunQueuedTailCalls(ctx);
	const uint32_t truck = static_cast<uint32_t>(ctx->gpr[3]);
	ctx->gpr[3] = ambient;
	ctx->lr = linkRegister;
	return truck != 0 ? truck : ambient;
}

// The set of bones that belongs to a copy, 0 when there is none or its place is not used.
uint32_t
BonesOf(const uint32_t ambient, const uint32_t copy)
{
	const uint32_t drawn = vm_read32(ambient + AmbientDrawn);
	const uint32_t skeleton = drawn != 0 ? vm_read32(drawn + DrawnSkeleton) : 0;
	const uint32_t bones = skeleton != 0 ? vm_read32(skeleton + SkeletonBones + copy * 4) : 0;
	return bones != 0 && vm_read32(bones + BonesHavePlace) != 0 ? bones : 0;
}

// The first step of an ambient in a frame: decides whether it rests.
void
AskProbes(ppu_context *ctx, const LiftedStep liftedAsk, const bool isCar)
{
	const uint32_t ambient = static_cast<uint32_t>(ctx->gpr[3]);
	Pace &pace = paces[ambient];
	const Place place = ReadPlace(ambient + AmbientPlace);

	// Somewhere else than its last turn put it: the physics moved it, or this is another ambient that got the
	// address of one that was just taken away.
	const bool wasMoved = SquaredLength(Between(pace.place, place)) > MovedByOthersMetres * MovedByOthersMetres;
	const bool isNew = pace.lastFrame + 1 != frame || wasMoved;
	pace.lastFrame = frame;
	if (isNew)
	{
		pace.rests = false;
		pace.steadyFrom = 0;
		pace.owed = 0.0f;
		pace.late = 0.0f;
		pace.wayTook = 0.0f;
		pace.drawnApart = false;
		pace.speed = {};
		pace.place = pace.shown = pace.bonesAt = place;
	}
	else
	{
		const uint32_t whoseTurn = isCar ? WhoseTurn(ctx, ambient) : ambient;
		const auto leader = paces.find(whoseTurn);
		const uint32_t steadyFrom = leader != paces.end() ? std::max(leader->second.steadyFrom, pace.steadyFrom) : pace.steadyFrom;
		pace.rests = frame >= steadyFrom && !PhysicsMoves(ambient) && RestsNow(whoseTurn);
	}
	++countedAmbients;
	if (pace.rests)
	{
		++countedRests;
		return;
	}
	liftedAsk(ctx);
}

// The second step.
void
TakeProbes(ppu_context *ctx, const LiftedStep liftedTake)
{
	const auto found = paces.find(static_cast<uint32_t>(ctx->gpr[3]));
	if (found == paces.end() || found->second.lastFrame != frame || !found->second.rests)
	{
		liftedTake(ctx);
	}
}

// Moves the bones of the copy to where they belong. They are worked out before the ambient moves, so they
// always show the place of the frame before, on the console too.
void
PlaceBones(const uint32_t ambient, const uint32_t copy, Pace &pace, const Place &shownBefore)
{
	const uint32_t bones = BonesOf(ambient, copy);
	if (bones == 0)
	{
		return;
	}
	const Place offset = Between(pace.bonesAt, shownBefore);
	pace.bonesShown = Along(ReadPlace(bones + BonesPlace), offset, 1.0f);
	if (SquaredLength(offset) > 0.0f)
	{
		WritePlace(bones + BonesPlace, pace.bonesShown);
	}
}

// How far ahead of the game's own place it is drawn, in seconds. "seconds" is the length of this frame: a car
// is late by that much on the console as well.
float
SecondsAhead(const Pace &pace, const float seconds, const bool isCar)
{
	return isCar ? std::max(pace.late + pace.owed - seconds, 0.0f) : pace.owed;
}

// A frame in which the ambient rests: the copy gets its last state, moved on in a straight line.
void
Glide(ppu_context *ctx, const uint32_t ambient, Pace &pace, const float seconds, const bool isCar)
{
	const uint32_t copy = vm_read32(CopyIndex);
	const Place shownBefore = pace.shown;
	pace.owed += seconds;

	LiftedCarryOver(ctx);
	RunQueuedTailCalls(ctx);

	pace.shown = Along(pace.place, pace.speed, SecondsAhead(pace, seconds, isCar));
	pace.drawnApart = true;
	WritePlace(ambient + AmbientCopies + copy * MatrixBytes + MatrixPlace, pace.shown);
	PlaceBones(ambient, copy, pace, shownBefore);

	// The game's own function leaves these two out: while it is paused both copies are the same.
	const uint32_t drawn = vm_read32(ambient + AmbientDrawn);
	if (drawn != 0)
	{
		const uint32_t other = copy ^ 1u;
		vm_write32(drawn + DrawnFade + copy * 4, vm_read32(drawn + DrawnFade + other * 4));
		if (isCar)
		{
			vm_write8(drawn + DrawnLights + copy, vm_read8(drawn + DrawnLights + other));
		}
	}
}

// The game works out an ambient's speed from the way it made in its last turn and the length of this one.
// That is right only while all turns are equally long: stretches the way when they are not. wayTook = the
// seconds that the way stands for.
void
KeepSpeedRight(const uint32_t ambient, const float seconds, const float wayTook)
{
	if (wayTook <= 0.0f || seconds <= 0.0f || std::fabs(seconds - wayTook) < wayTook * 0.25f)
	{
		return;
	}
	const Place place = ReadPlace(ambient + AmbientPlace);
	const Place wayBack = Between(place, ReadPlace(ambient + AmbientPlaceBefore));
	WritePlace(ambient + AmbientPlaceBefore, Along(place, wayBack, seconds / wayTook));
}

// A frame in which it is the ambient's turn: the game's own update, with the time since the last one.
void
TakeTurn(ppu_context *ctx, const uint32_t ambient, Pace &pace, const LiftedStep liftedUpdate, const bool isCar)
{
	const uint32_t record = static_cast<uint32_t>(ctx->gpr[4]);
	const float seconds = ReadFloat(record + TurnSeconds);
	const float wholeTurn = pace.owed + seconds;
	const uint32_t copy = vm_read32(CopyIndex);
	const Place shownBefore = pace.shown;
	const Place placeBefore = ReadPlace(ambient + AmbientPlace);
	const float lastTurn = ReadFloat(ambient + AmbientLastTurn);
	const bool wasApart = pace.drawnApart;

	// Where one more frame of gliding would have shown it.
	const Place guess = Along(pace.place, pace.speed, isCar ? pace.late + pace.owed : wholeTurn);

	if (pace.owed > 0.0f)
	{
		WriteFloat(record + TurnSeconds, wholeTurn);
		if ((vm_read32(ambient + AmbientTimerFlags) >> 30 & 1) != 0)
		{
			WriteFloat(ambient + AmbientTimer, ReadFloat(ambient + AmbientTimer) - pace.owed);
		}
	}
	KeepSpeedRight(ambient, wholeTurn, pace.wayTook);

	liftedUpdate(ctx);
	RunQueuedTailCalls(ctx);

	WriteFloat(record + TurnSeconds, seconds);
	pace.place = pace.shown = ReadPlace(ambient + AmbientPlace);
	pace.wayTook = isCar ? lastTurn : wholeTurn;
	pace.late = isCar ? wholeTurn : 0.0f;
	pace.speed = pace.wayTook > 0.0f ? Along({}, Between(placeBefore, pace.place), 1.0f / pace.wayTook) : Place{};
	const float fastest = isCar ? std::min(ReadFloat(ambient + AmbientOwnSpeed) * 1.5f + 2.0f, FastestGlide) : FastestGlide;
	if (SquaredLength(pace.speed) > fastest * fastest)
	{
		pace.speed = {};
	}
	pace.drawnApart = isCar && pace.owed > 0.0f && !PhysicsMoves(ambient);
	if (pace.drawnApart)
	{
		pace.shown = Along(pace.place, pace.speed, wholeTurn - seconds);
		WritePlace(ambient + AmbientCopies + copy * MatrixBytes + MatrixPlace, pace.shown);
	}

	if (pace.owed > 0.0f)
	{
		const float error = std::sqrt(SquaredLength(Between(guess, pace.shown)));
		if (error > BadGlideMetres)
		{
			pace.steadyFrom = frame + FramesAfterBadGlide;
		}
		++countedGlides;
		glideErrors += error;
		worstGlideError = std::max(worstGlideError, error);
	}

	// A car's bones were worked out just now, before it moved. A pedestrian's are those of its last turn; the
	// next ones, which the animation jobs work out at the end of this frame, are for its new place.
	pace.bonesAt = placeBefore;
	if (wasApart)
	{
		PlaceBones(ambient, copy, pace, shownBefore);
	}
	else if (const uint32_t bones = BonesOf(ambient, copy); bones != 0)
	{
		pace.bonesShown = ReadPlace(bones + BonesPlace);
	}
	if (!isCar)
	{
		pace.bonesAt = pace.place;
	}
	pace.owed = 0.0f;
}

// The third step.
void
Update(ppu_context *ctx, const LiftedStep liftedUpdate, const bool isCar)
{
	const uint32_t ambient = static_cast<uint32_t>(ctx->gpr[3]);
	const auto found = paces.find(ambient);
	if (found == paces.end() || found->second.lastFrame != frame)
	{
		liftedUpdate(ctx);
	}
	else if (found->second.rests)
	{
		Glide(ctx, ambient, found->second, ReadFloat(static_cast<uint32_t>(ctx->gpr[4]) + TurnSeconds), isCar);
	}
	else
	{
		TakeTurn(ctx, ambient, found->second, liftedUpdate, isCar);
	}
}

// Prints and starts over.
void
LogPace()
{
	constexpr uint32_t FramesInLog = 600;
	if (++countedFrames < FramesInLog)
	{
		return;
	}
	std::fprintf(stderr, "[traffic-pace] frame=%.1f ms turns=%u ambients=%.1f resting=%.1f glide error=%.1f cm, worst %.1f cm\n",
		static_cast<double>(frameSeconds) * 1e3, turns,
		static_cast<double>(countedAmbients) / countedFrames, static_cast<double>(countedRests) / countedFrames,
		static_cast<double>(glideErrors) * 100.0 / std::max(countedGlides, 1u), static_cast<double>(worstGlideError) * 100.0);
	countedFrames = countedAmbients = countedRests = countedGlides = 0;
	glideErrors = worstGlideError = 0.0f;
}

} // namespace

// mnc: EBOOT 0x0033E9F8, once a frame on the main thread: the update of all ambients. While the game is
// paused it only carries them over.
void
UpdateAmbients(ppu_context *ctx)
{
	static const bool wanted = PaceWanted();
	if (frame == 0)
	{
		logsPace = std::getenv("MNC_TRAFFIC_PACE_LOG") != nullptr;
	}
	++frame;
	clockFrame = vm_read32(Clock + ClockFrame);
	if (wanted)
	{
		ChooseTurns(ReadFloat(Clock + ClockSeconds));
	}
	if (const uint32_t cameras = vm_read32(CamerasPointer); cameras != 0)
	{
		camera = ReadPlace(cameras + CameraPlace + vm_read32(CopyIndex) * CameraBytes);
	}
	LiftedUpdateAmbients(ctx);

	// Forgets the ones that are gone.
	constexpr uint32_t FramesToForget = 256;
	if (frame % FramesToForget == 0)
	{
		std::erase_if(paces, [](const auto &entry)
			{ return frame - entry.second.lastFrame > FramesToForget; });
	}
	if (logsPace)
	{
		LogPace();
	}
}

// mnc: EBOOT 0x0032D1B0, a virtual function (slot 10) of every ambient. The game calls it while it is
// paused. An ambient that was gliding stays where it was last seen.
void
CarryOver(ppu_context *ctx)
{
	const uint32_t ambient = static_cast<uint32_t>(ctx->gpr[3]);
	LiftedCarryOver(ctx);
	RunQueuedTailCalls(ctx);
	const auto found = paces.find(ambient);
	if (found == paces.end() || frame - found->second.lastFrame > 1)
	{
		return;
	}
	Pace &pace = found->second;
	pace.lastFrame = frame;
	if (pace.drawnApart)
	{
		const uint32_t copy = vm_read32(CopyIndex);
		WritePlace(ambient + AmbientCopies + copy * MatrixBytes + MatrixPlace, pace.shown);
		if (const uint32_t bones = BonesOf(ambient, copy); bones != 0)
		{
			WritePlace(bones + BonesPlace, pace.bonesShown);
		}
	}
}

// mnc: EBOOT 0x0034EC68, mcAmbientVehicle's slot 8: asks for the probes of a car.
void
AskCarProbes(ppu_context *ctx)
{
	AskProbes(ctx, LiftedAskCarProbes, true);
}

// mnc: EBOOT 0x0034EC98, mcAmbientVehicle's slot 9: takes the answers.
void
TakeCarProbes(ppu_context *ctx)
{
	TakeProbes(ctx, LiftedTakeCarProbes);
}

// mnc: EBOOT 0x00365E08, mcAmbientCar's slot 7: thinks and moves.
void
UpdateCar(ppu_context *ctx)
{
	Update(ctx, LiftedUpdateCar, true);
}

// mnc: EBOOT 0x00345A78, mcAmbientPed's slot 8.
void
AskPedProbes(ppu_context *ctx)
{
	AskProbes(ctx, LiftedAskPedProbes, false);
}

// mnc: EBOOT 0x00345A48, mcAmbientPed's slot 9.
void
TakePedProbes(ppu_context *ctx)
{
	TakeProbes(ctx, LiftedTakePedProbes);
}

// mnc: EBOOT 0x00348458, mcAmbientPed's slot 7. Also hands the next step of its animation to the scheduler.
void
UpdatePed(ppu_context *ctx)
{
	Update(ctx, LiftedUpdatePed, false);
}
