// mnc: traffic and people that would be thrown out again at once are not made in the first place.
//
// What the game does. A manager keeps the streets around the player filled (EBOOT 0x0035EC90). In every
// second frame it picks places for a new car, a new pedestrian, and a car at one of the spots marked on
// the map, like the head of the queue at a traffic light. Each goes into a queue of requests; a few frames
// later the new one is made, set on the ground with probes, and put among the solid things of the world.
//
// Why that is a problem here. Two of the rules do not fit together.
//
// - A car at a marked spot looks for room only when it is there. If another one still stands on the spot,
//   the new one is thrown out in the same frame. The manager then finds the spot empty and asks again.
// - A pedestrian's place is only checked to be close enough to the player's line of driving. The rule that
//   throws out people who are too far off also looks at how far ahead or behind they are, and takes half
//   the distance behind the player. So people are made behind the player and thrown out a frame later.
//
// The manager goes by frames. The console tried 15 times a second and nobody noticed. At 180 frames a second
// it tries 90 times, and making and removing cars in vain took up to 15% of the main thread's time.
//
// What we do. The manager gets its turn as often as on the console, 30 times a second, and more often when the
// player asks for more traffic (mnc_world_options.h). A request for a marked spot where a car was thrown out for lack of room is turned down for the
// next half second. A request for a pedestrian is turned down when the rule for throwing out says so already.
// Whoever asks handles that: it is the same answer as when the queue is full.
//
// MNC_TRAFFIC_PLACING=0 lets every request through, as the game does it.
// MNC_TRAFFIC_HZ=<n> sets the manager's turns a second at normal traffic, 0 = one in every frame.
// MNC_TRAFFIC_PLACING_LOG=1 prints every few seconds how many were let through and turned down.
//
// How it gets called: the linker's --wrap option (mnc_traffic_placing.cmake) sends every call to the lifted
// functions below to ours.

#include "mnc_lifted_calls.h"
#include "mnc_world_options.h"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unordered_map>

// Puts a request for a new car or pedestrian in the queue: r3 = the traffic, r4 = the request. Gives its place in
// the queue, or -1.
void AskForAmbient(ppu_context *ctx) __asm__("__wrap__Z13func_00339700P11ppu_context");
void LiftedAskForAmbient(ppu_context *ctx) __asm__("__real__Z13func_00339700P11ppu_context");

// Asks for a car or a pedestrian to be taken away: r4 = which, r5 = the reason.
void ThrowOutAmbient(ppu_context *ctx) __asm__("__wrap__Z13func_0033C9E8P11ppu_context");
void LiftedThrowOutAmbient(ppu_context *ctx) __asm__("__real__Z13func_0033C9E8P11ppu_context");

// The part of the manager that picks places for new pedestrians: r3 = the manager.
void PlacePeds(ppu_context *ctx) __asm__("__wrap__Z13func_0035DBC8P11ppu_context");
void LiftedPlacePeds(ppu_context *ctx) __asm__("__real__Z13func_0035DBC8P11ppu_context");

// The manager of the traffic around one racer: f1 = seconds since its last turn, r3 = the manager, r4 = the
// traffic.
void ManageTraffic(ppu_context *ctx) __asm__("__wrap__Z13func_0035EC90P11ppu_context");
void LiftedManageTraffic(ppu_context *ctx) __asm__("__real__Z13func_0035EC90P11ppu_context");

// ps3recomp's in-run comparison (libs/spurs/cellSpurs.c, SPURS_AB=crowd) flips this while a run is measured:
// nonzero = every request goes through.
extern "C" volatile int g_ppu_crowd_pace_off;

namespace
{

using SteadyClock = std::chrono::steady_clock;

// A marked spot without room is left alone for this long.
constexpr std::chrono::milliseconds SpotRest{500};

// A request, offsets in bytes.
constexpr uint32_t RequestPlace = 0x30u; // three floats, metres; not used for traffic on a lane
constexpr uint32_t RequestSpot = 0xE4u; // pointer to the marked spot, 0 = none
constexpr uint32_t RequestFlags = 0xF0u; // word, bit 11: a pedestrian

// An ambient: a car of the traffic or a pedestrian.
constexpr uint32_t AmbientSpot = 0x24u; // pointer to the marked spot it was made for, 0 = none
constexpr uint32_t AmbientPlace = 0xB0u; // three floats, metres

// The reason a car gives when it finds no room for itself.
constexpr uint32_t NoRoom = 17u;

// The manager, offsets in bytes.
constexpr uint32_t PedDistance = 0x54u; // float, metres: people farther ahead are thrown out
constexpr uint32_t PedWidth = 0x58u; // float, metres: the whole width of the strip around the line of driving
constexpr uint32_t ManagerPlace = 0xC0u; // three floats, where the player is
constexpr uint32_t ManagerForward = 0xE0u; // three floats, the player's direction, length 1
constexpr float BehindPart = 0.5f; // of the distance, for people behind the player
constexpr uint32_t ManagerFrameOffset = 0x3CCu; // word, added to the traffic's frame counter

// The traffic, offset in bytes.
constexpr uint32_t TrafficFrameCounter = 0x6423Cu; // word

constexpr double ConsoleTurnsPerSecond = 30.0;

// For the log: what counts as in view, nearer than this and less than 45 degrees off the player's direction.
constexpr float SeenMetres = 150.0f;
constexpr float SeenCosine = 0.7071f;

// A turn is due from here on, so that frames of just a thirtieth of a second each bring one.
constexpr double AlmostOne = 0.99;

// The most turns that are made good: a long hitch does not have to be.
constexpr double MostTurnsOwed = 1.0;

// What we keep about a manager. There is one for each racer who needs traffic: one alone, more in online races.
struct ManagerTurns
{
	double seconds = 0.0; // since its last turn
	double due = 0.0; // turns it should have had by now and has not
	uint32_t half = 0; // which half of its work it did then: the lowest bit of its frame number
};

struct Counts
{
	uint32_t asked = 0;
	uint32_t blockedSpots = 0;
	uint32_t farPeds = 0;
	uint32_t turns = 0; // of the managers
	uint32_t carsOut = 0; // cars and people thrown out, but for those that found no room
	uint32_t seenOut = 0; // of those, how many the player could see
	float nearestSeenOut = 0.0f; // metres, the nearest of them; 0 = none
};

// All of it belongs to the main thread.
std::unordered_map<uint32_t, SteadyClock::time_point> spotRests; // by the spot's address, until when
std::unordered_map<uint32_t, ManagerTurns> managers; // by the manager's address
uint32_t pedManager; // the manager that is placing pedestrians right now, 0 = none
Counts counts;

float
ReadFloat(const uint32_t address)
{
	return std::bit_cast<float>(vm_read32(address));
}

bool
IsSetTo(const char *const name, const char *const value)
{
	const char *const setting = std::getenv(name);
	return setting != nullptr && std::strcmp(setting, value) == 0;
}

// A number from an environment variable, or fallback when it is not set.
double
NumberFrom(const char *const name, const double fallback)
{
	const char *const setting = std::getenv(name);
	return setting != nullptr && *setting != '\0' ? std::strtod(setting, nullptr) : fallback;
}

// Is a car at this spot known to find no room?
bool
SpotRests(const uint32_t spot)
{
	const auto found = spotRests.find(spot);
	if (found == spotRests.end())
	{
		return false;
	}
	if (SteadyClock::now() < found->second)
	{
		return true;
	}
	spotRests.erase(found);
	return false;
}

// Would the manager throw out a pedestrian at the place of this request?
// mnc: the same rule as EBOOT 0x00359A18, which goes over the people that are there.
bool
PedIsTooFar(const uint32_t manager, const uint32_t request)
{
	const float x = ReadFloat(request + RequestPlace) - ReadFloat(manager + ManagerPlace);
	const float y = ReadFloat(request + RequestPlace + 4) - ReadFloat(manager + ManagerPlace + 4);
	const float z = ReadFloat(request + RequestPlace + 8) - ReadFloat(manager + ManagerPlace + 8);
	const float forwardX = ReadFloat(manager + ManagerForward);
	const float forwardY = ReadFloat(manager + ManagerForward + 4);
	const float forwardZ = ReadFloat(manager + ManagerForward + 8);
	const bool isBehind = x * forwardX + y * forwardY + z * forwardZ < 0.0f;
	const float farthest = ReadFloat(manager + PedDistance) * (isBehind ? BehindPart : 1.0f);
	const float sideways = std::fabs(z * forwardX - x * forwardZ);
	return x * x + z * z > farthest * farthest || sideways > ReadFloat(manager + PedWidth) * 0.5f;
}

// For the log: one is thrown out. Was it in front of the player and near enough to be seen?
void
CountThrownOut(const uint32_t ambient)
{
	++counts.carsOut;
	if (managers.empty())
	{
		return;
	}
	const uint32_t manager = managers.begin()->first;
	const float x = ReadFloat(ambient + AmbientPlace) - ReadFloat(manager + ManagerPlace);
	const float z = ReadFloat(ambient + AmbientPlace + 8) - ReadFloat(manager + ManagerPlace + 8);
	const float metres = std::sqrt(x * x + z * z);
	const float ahead = x * ReadFloat(manager + ManagerForward) + z * ReadFloat(manager + ManagerForward + 8);
	if (metres < SeenMetres && ahead > metres * SeenCosine)
	{
		++counts.seenOut;
		counts.nearestSeenOut = counts.nearestSeenOut > 0.0f ? std::min(counts.nearestSeenOut, metres) : metres;
	}
}

// Prints and starts over.
void
LogCounts()
{
	static SteadyClock::time_point next = SteadyClock::now();
	const SteadyClock::time_point now = SteadyClock::now();
	if (now < next)
	{
		return;
	}
	next = now + std::chrono::seconds(4);
	std::fprintf(stderr, "[traffic-placing] asked=%u blocked spots=%u far people=%u manager turns=%u thrown out=%u in view=%u nearest=%.0f m\n",
		counts.asked, counts.blockedSpots, counts.farPeds, counts.turns, counts.carsOut, counts.seenOut, static_cast<double>(counts.nearestSeenOut));
	counts = {};
}

} // namespace

// mnc: EBOOT 0x00339700, puts a request in the queue. Turning it down gives -1, as when the queue is full.
void
AskForAmbient(ppu_context *ctx)
{
	static const bool wanted = !IsSetTo("MNC_TRAFFIC_PLACING", "0");
	static const bool logs = IsSetTo("MNC_TRAFFIC_PLACING_LOG", "1");
	const uint32_t request = static_cast<uint32_t>(ctx->gpr[4]);
	const bool isPed = (vm_read32(request + RequestFlags) >> 11 & 1) != 0;
	const uint32_t spot = vm_read32(request + RequestSpot);

	const bool isFarPed = isPed && pedManager != 0 && PedIsTooFar(pedManager, request);
	const bool isBlockedSpot = !isPed && spot != 0 && SpotRests(spot);
	++counts.asked;
	counts.farPeds += isFarPed ? 1u : 0u;
	counts.blockedSpots += isBlockedSpot ? 1u : 0u;
	if (logs)
	{
		LogCounts();
	}
	if (wanted && g_ppu_crowd_pace_off == 0 && (isFarPed || isBlockedSpot))
	{
		ctx->gpr[3] = ~uint64_t{0};
		return;
	}
	LiftedAskForAmbient(ctx);
}

// mnc: EBOOT 0x0033C9E8, asks for an ambient to be taken away. A new car without room calls it on itself.
void
ThrowOutAmbient(ppu_context *ctx)
{
	if (static_cast<uint32_t>(ctx->gpr[5]) == NoRoom)
	{
		if (const uint32_t spot = vm_read32(static_cast<uint32_t>(ctx->gpr[4]) + AmbientSpot); spot != 0)
		{
			spotRests[spot] = SteadyClock::now() + SpotRest;
		}
	}
	else
	{
		CountThrownOut(static_cast<uint32_t>(ctx->gpr[4]));
	}
	static const bool logsEach = IsSetTo("MNC_TRAFFIC_PLACING_LOG", "2");
	if (logsEach && static_cast<uint32_t>(ctx->gpr[5]) != NoRoom)
	{
		std::fprintf(stderr, "[traffic-placing] out %08X reason %u\n", static_cast<uint32_t>(ctx->gpr[4]), static_cast<uint32_t>(ctx->gpr[5]));
	}
	LiftedThrowOutAmbient(ctx);
}

// mnc: EBOOT 0x0035DBC8, picks places for new pedestrians and asks for them.
void
PlacePeds(ppu_context *ctx)
{
	pedManager = static_cast<uint32_t>(ctx->gpr[3]);
	LiftedPlacePeds(ctx);
	RunQueuedTailCalls(ctx);
	pedManager = 0;
}

// mnc: EBOOT 0x0035EC90, looks after the traffic around one racer, once a frame. It does half of its work in one
// frame, taking cars away and asking for new ones, and the other half in the next: looking for the roads nearby.
void
ManageTraffic(ppu_context *ctx)
{
	static const double turnsPerSecond = NumberFrom("MNC_TRAFFIC_HZ", ConsoleTurnsPerSecond);
	if (turnsPerSecond <= 0.0)
	{
		LiftedManageTraffic(ctx);
		return;
	}
	const uint32_t manager = static_cast<uint32_t>(ctx->gpr[3]);
	const uint32_t traffic = static_cast<uint32_t>(ctx->gpr[4]);
	ManagerTurns &turns = managers[manager];
	const double moreTraffic = std::max(1.0, WorldOptions_Traffic() / 100.0);
	turns.seconds += ctx->fpr[1];
	turns.due += ctx->fpr[1] * turnsPerSecond * moreTraffic;

	// Both halves have to get their turn. When the time is up in a frame for the half that was done last, the next
	// frame has the other one. What such a wait costs is kept and made good soon after: at 40 or 60 frames a second
	// it would halve the manager's turns, and the streets would fill and empty late, in front of the player.
	const uint32_t half = (vm_read32(traffic + TrafficFrameCounter) + vm_read32(manager + ManagerFrameOffset)) & 1u;
	const bool isDue = turns.due >= AlmostOne && half != turns.half;
	if (!isDue && g_ppu_crowd_pace_off == 0)
	{
		return;
	}
	++counts.turns;
	ctx->fpr[1] = turns.seconds;
	turns = {0.0, std::clamp(turns.due - 1.0, 0.0, MostTurnsOwed), half};
	LiftedManageTraffic(ctx);
}
