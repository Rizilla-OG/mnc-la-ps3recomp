// mnc: online play, the client's side in the port.
//
// The LAN line of the pause menu. The game has a complete LAN mode: search, host, join. On the PS3 nobody could reach
// it. The menus are text files (scxml), and the lines for LAN sit in blocks marked for the other console:
//   <ifdef expr="XENON"> <state id="PM_Lan" .../> </ifdef>
// The PS3's menu reader (EBOOT 0x003F4868) keeps the blocks marked "PSN" and throws the others away. It reads a
// block's mark with the same function as the attributes of every other element, so that function is the place to
// step in: for the blocks that belong to LAN we hand the reader "PSN" in place of "XENON".
//
// Which blocks those are. 30 blocks carry the mark, and most have to stay out: they are about storage devices and
// gamer cards that a PS3 does not have. The LAN blocks are the ones that follow the matching line for online play:
//   <state id="ol_Tournament" ...>        then the menu line itself (pause menu, page "Modes")
//   <onenter expr="block(PM_Online...)">  then the same for LAN, which greys the line out in a lobby or a match
//
// Host names. The game's online services were run by GameSpy and are gone. PS3_NET_HOST_MAP (sysNet.c) sends their
// names to a server of ours. This file sets it when nobody else has: to the server that the player has set
// (mnc_online_server.h), or else to this PC, so that a run with the network on never asks the real DNS for them and never
// talks to a stranger who may hold the old names today. With a server set the network is on.
//
// MNC_LAN_MENU=0 leaves the pause menu as it was.
//
// The port in a player's address. Players tell each other where they can be reached: address and port. The game asks
// for its own address when the player signs in, which is before it opens its network socket, and then leaves the port
// at 0. It never asks again for the player's entry, so everybody else gets that 0. Two things went wrong: a player
// who joined did not recognise the host (the host's address of the match has the real port), so there was no common
// clock and challenges were thrown away as too late; and with three or more players the guests sent to each other at
// port 0, never met, and were dropped from the match. OwnConsoleAddress below fills in the port the game is going to
// use.
//
// The player's address over the internet. In a match over the internet the game gets an address that only our server's
// network knows (mnc_online_network.cpp) in place of the real one. It is both the local and the public address of the
// player: to the game that means a console without a router in between, which can be reached directly. The game writes a
// player's description at the sign-in, when it cannot know yet which kind of match the player is going to choose. So
// AuthenticateGamer below, which every page for a match goes through first, writes it again.
//
// Races on a LAN. A race start registers the match with GameSpy's result service, opens a report for the results
// there, and only then sends everybody off. Without a GameSpy login the game skips the first step and calls it done, but
// not the second one: every LAN race ended at the end of its countdown with "a network problem has occurred".
// OpenResultReport below skips the second step whenever the first one was skipped. The end of a race copes without a
// report as it is.
// With a login it takes both steps, on a LAN too. A LAN race is nobody's business but the players', it has to start
// whether or not the service answers, and the players in it need not all be signed in. So on a LAN, HostCreatesReport,
// HostRegistersMatch and GuestRegistersMatch below skip the first step for everybody. Over the internet our server is the
// result service.
//
// How it gets called: the linker's --wrap option (mnc_online.cmake) sends every call to the lifted functions named
// below to the functions at the end of this file.

// The lifted code's own header (ppu_context and guest memory access), from the build's RECOMP_DIR.
#include <ppu_recomp.h>

#include "mnc_lifted_calls.h"
#include "mnc_online_network.h"
#include "mnc_online_server.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

// The names the linker's --wrap option gives the two sides: calls to the lifted function land in ours,
// and the second name is the lifted function itself.
void ReadMenuAttributes(ppu_context *ctx) __asm__("__wrap__Z13func_00726E68P11ppu_context");
void LiftedReadMenuAttributes(ppu_context *ctx) __asm__("__real__Z13func_00726E68P11ppu_context");
void OwnConsoleAddress(ppu_context *ctx) __asm__("__wrap__Z13func_00745298P11ppu_context");
void LiftedOwnConsoleAddress(ppu_context *ctx) __asm__("__real__Z13func_00745298P11ppu_context");
void AuthenticateGamer(ppu_context *ctx) __asm__("__wrap__Z13func_001DA0A0P11ppu_context");
void LiftedAuthenticateGamer(ppu_context *ctx) __asm__("__real__Z13func_001DA0A0P11ppu_context");
void OpenResultReport(ppu_context *ctx) __asm__("__wrap__Z13func_007D3C60P11ppu_context");
void LiftedOpenResultReport(ppu_context *ctx) __asm__("__real__Z13func_007D3C60P11ppu_context");
void HostCreatesReport(ppu_context *ctx) __asm__("__wrap__Z13func_007D4820P11ppu_context");
void LiftedHostCreatesReport(ppu_context *ctx) __asm__("__real__Z13func_007D4820P11ppu_context");
void HostRegistersMatch(ppu_context *ctx) __asm__("__wrap__Z13func_007D42E0P11ppu_context");
void LiftedHostRegistersMatch(ppu_context *ctx) __asm__("__real__Z13func_007D42E0P11ppu_context");
void GuestRegistersMatch(ppu_context *ctx) __asm__("__wrap__Z13func_007D4BA8P11ppu_context");
void LiftedGuestRegistersMatch(ppu_context *ctx) __asm__("__real__Z13func_007D4BA8P11ppu_context");

namespace
{

// What the reader makes of an element: a table of guest addresses, one for each attribute it was asked for, in the
// order of the request. The first one is "id" for a state, "expr" for ifdef and onenter.
constexpr const char *MarkOfTheOtherConsole = "XENON";
constexpr const char *MarkOfThePs3 = "PSN";
constexpr const char *StateBeforeLanLine = "ol_Tournament";
constexpr const char *BlockOnlineLine = "block(PM_Online";

// The text at a guest address. Address 0 gives an empty one.
const char *
GuestText(const uint32_t address)
{
	return address != 0 ? reinterpret_cast<const char *>(vm_base + address) : "";
}

// The guest address stored at a guest address (big endian).
uint32_t
GuestPointer(const uint32_t address)
{
	const uint8_t *const bytes = vm_base + address;
	return static_cast<uint32_t>(bytes[0]) << 24 | static_cast<uint32_t>(bytes[1]) << 16 | static_cast<uint32_t>(bytes[2]) << 8 |
		   static_cast<uint32_t>(bytes[3]);
}

// How the game describes a console's address, 12 bytes: the address in the local network at 0, the port at 4 (16 bit),
// two unused bytes, and the address that the internet sees at 8 (0 when the game does not know it).
constexpr uint32_t PortOffset = 4;
constexpr uint32_t PublicAddressOffset = 8;

// The game's address for "no network at all", 127.0.0.1. Nobody can be reached there, so it gets no port.
constexpr uint32_t NoNetworkAddress = 0x7F000001;

// EBOOT 0x00E55C6C: the guest address of the game's network manager. Its table of players begins with the one at this
// console. A player's record has the description that others get to see (rage::rlGamerInfo): the console's address in
// front, and flags, one of which says that there is a description at all.
constexpr uint32_t NetworkManagerPointer = 0x00E55C6C;
constexpr uint32_t PlayerTableOffset = 0x544;
constexpr uint32_t GamerInfoOffset = 0x10;
constexpr uint32_t GamerFlagsOffset = 0x80; // 64 bit
constexpr uint64_t GamerIsKnown = 0x800000;

// The manager's settings, behind two pointers. One is the kind of match that the player has chosen in the menu: its place
// in a list of names that the menu files fill, "Online" first and then "LAN", or -1 before the first choice.
constexpr uint32_t SettingsOffset = 0x558;
constexpr uint32_t KindOfMatchOffset = 0x930;
constexpr uint32_t KindOfMatchNamesOffset = 0x8E8 + 8; // guest addresses of the names
constexpr uint32_t KindsOfMatch = 16;
constexpr const char *OverTheInternet = "Online";

// Where a match's result reporter keeps its connection to GameSpy's result service: the service's object, 0 until
// the match is registered there.
constexpr uint32_t ResultServiceOffset = 0x20;

// A match (rage::rlMatch) begins with a pointer to its session (rage::rlSession) and has its result reporter inside it.
constexpr uint32_t ReporterInMatch = 0x16C4;

// How the players of a session reach each other: 1 over the internet, 2 on a LAN. The game answers searches on the LAN only
// in a session with a 2 (0x0073B7D8), and refuses to start a match without a login only in one with a 1 (0x0075A970).
constexpr uint32_t SessionModeOffset = 0xC8;
constexpr uint32_t SessionModeLan = 2;

// A task's progress (rage::netStatus): two numbers, the state and the result.
constexpr uint32_t ProgressDone = 3;
constexpr uint32_t ProgressResultOffset = 4;

// True unless MNC_LAN_MENU=0.
bool
ShowsLanLine()
{
	const char *setting = getenv("MNC_LAN_MENU");
	return setting == nullptr || strcmp(setting, "0") != 0;
}

// Sends the game's online services to our server when the player has set one (mnc_online_server.h), else to this PC,
// where nobody answers. With a server the network is on, without one it is on only for who asks for it.
void
SetNetworkDefaults()
{
	const OnlineServer *const server = OnlineServer_Get();
	const std::string hostMap = "gamespy.com=" + (server != nullptr ? server->addressText : "127.0.0.1");
	setenv("PS3_NET_HOST_MAP", hostMap.c_str(), 0);
	if (server != nullptr)
	{
		setenv("PS3_NET_ONLINE", "1", 0);
	}
}

// The registration of a match with the result service: skips it for a match on a LAN, in the way the game itself does it
// without a login, and says true. The caller's "progress" is done at once, and r3 is 1 for "on its way".
bool
SkipsRegistration(ppu_context *ctx, const uint32_t progress)
{
	const uint32_t match = static_cast<uint32_t>(ctx->gpr[3]) - ReporterInMatch;
	const uint32_t session = GuestPointer(match);
	if (progress == 0 || session == 0 || GuestPointer(session + SessionModeOffset) != SessionModeLan)
	{
		return false;
	}
	vm_write32(progress + ProgressResultOffset, 0);
	vm_write32(progress, ProgressDone);
	ctx->gpr[3] = 1;
	return true;
}

// Whether the player has chosen to play over the internet. Null-safe: before the menus are read there is nothing yet.
bool
HasChosenTheInternet(const uint32_t networkManager)
{
	const uint32_t place = GuestPointer(networkManager + SettingsOffset);
	const uint32_t settings = place != 0 ? GuestPointer(place) : 0;
	const uint32_t kind = settings != 0 ? GuestPointer(settings + KindOfMatchOffset) : KindsOfMatch;
	return kind < KindsOfMatch && strcmp(GuestText(GuestPointer(settings + KindOfMatchNamesOffset + 4 * kind)), OverTheInternet) == 0;
}

// Writes the address in the description of the player at this console again.
void
RenewOwnDescription(const ppu_context *ctx, const uint32_t networkManager)
{
	const uint32_t player = GuestPointer(networkManager + PlayerTableOffset);
	if (player == 0 || (vm_read64(player + GamerInfoOffset + GamerFlagsOffset) & GamerIsKnown) == 0)
	{
		return;
	}
	ppu_context registers = *ctx; // the call in progress needs its own afterwards
	registers.gpr[3] = player + GamerInfoOffset;
	OwnConsoleAddress(&registers);
}

// Static initialisation runs before main(), so the runtime finds the values when it starts.
[[maybe_unused]] const bool networkDefaultsAreSet = []
{
	SetNetworkDefaults();
	return true;
}();

} // namespace

// mnc: EBOOT 0x00726E68, reads the attributes of the element that the menu reader is at: r3 is the reader, r4 the
// element's name, r5 the names of the attributes, r6 the room for each value (256 bytes), r7 the table of the
// addresses the values go to. Other files are read with it too; only the menus have the elements we look for.
void
ReadMenuAttributes(ppu_context *ctx)
{
	static const bool isOn = ShowsLanLine();
	const uint32_t elementName = static_cast<uint32_t>(ctx->gpr[4]);
	const uint32_t values = static_cast<uint32_t>(ctx->gpr[7]);
	LiftedReadMenuAttributes(ctx);
	if (!isOn || values == 0)
	{
		return;
	}
	RunQueuedTailCalls(ctx);

	// True after the element that a LAN block follows. The menus are read one after the other on one thread; the
	// value is kept for each thread all the same, in case another file is read at that time.
	static thread_local bool lanBlockIsNext;
	const char *const element = GuestText(elementName);
	const uint32_t firstValue = GuestPointer(values);
	if (strcmp(element, "state") == 0)
	{
		lanBlockIsNext = strcmp(GuestText(firstValue), StateBeforeLanLine) == 0;
	}
	else if (strcmp(element, "onenter") == 0)
	{
		lanBlockIsNext = strncmp(GuestText(firstValue), BlockOnlineLine, strlen(BlockOnlineLine)) == 0;
	}
	else if (strcmp(element, "ifdef") == 0)
	{
		if (lanBlockIsNext && firstValue != 0 && strcmp(GuestText(firstValue), MarkOfTheOtherConsole) == 0)
		{
			memcpy(vm_base + firstValue, MarkOfThePs3, strlen(MarkOfThePs3) + 1);
			printf("[mnc online] menu: LAN block kept\n");
		}
		lanBlockIsNext = false;
	}
}

// mnc: EBOOT 0x00745298, this console's own address: r3 is the room for the description (see above), the result in r3
// is 1 when there is one. With the socket open the game copies the socket's address and port; before that it asks the
// system for the address and has no port to give.
void
OwnConsoleAddress(ppu_context *ctx)
{
	const uint32_t description = static_cast<uint32_t>(ctx->gpr[3]);
	LiftedOwnConsoleAddress(ctx);
	RunQueuedTailCalls(ctx);
	if (static_cast<uint32_t>(ctx->gpr[3]) == 0 || description == 0)
	{
		return;
	}
	uint8_t *const port = vm_base + description + PortOffset;
	NetworkAddress inNetwork;
	if (OnlineNetwork_OwnAddress(inNetwork))
	{
		std::copy(inNetwork.begin(), inNetwork.end(), vm_base + description);
		std::copy(inNetwork.begin(), inNetwork.end(), vm_base + description + PublicAddressOffset);
		vm_write16(description + PortOffset, GamePort);
		return;
	}
	const uint32_t address = GuestPointer(description);
	if (address != 0 && address != NoNetworkAddress && port[0] == 0 && port[1] == 0)
	{
		port[0] = static_cast<uint8_t>(GamePort >> 8);
		port[1] = static_cast<uint8_t>(GamePort & 0xFF);
	}
}

// mnc: EBOOT 0x001DA0A0, checks that the player at this console may play with others: r3 is what hears about it, r4 the name
// of what the player wants (null for a match); r3 is 1 when all is well. The game's menus ask it on every page for
// playing with others, after the choice between the internet and a LAN and before any match.
void
AuthenticateGamer(ppu_context *ctx)
{
	const uint32_t networkManager = GuestPointer(NetworkManagerPointer);
	if (networkManager != 0)
	{
		OnlineNetwork_SetPlaysOnline(HasChosenTheInternet(networkManager));
		RenewOwnDescription(ctx, networkManager);
	}
	LiftedAuthenticateGamer(ctx);
}

// mnc: EBOOT 0x007D3C60, opens the report for a race's results: r3 is the match's result reporter, r4 the number of
// players, r5 whether they race in teams; r3 is 1 when the report is open. Only the start of a match calls it
// (0x0075A500), and a 0 ends the race before it begins. A match that was registered with GameSpy still needs its
// report; one that never was has nobody to report to, and starts.
void
OpenResultReport(ppu_context *ctx)
{
	const uint32_t resultReporter = static_cast<uint32_t>(ctx->gpr[3]);
	if (GuestPointer(resultReporter + ResultServiceOffset) == 0)
	{
		printf("[mnc online] race starts without a GameSpy report\n");
		ctx->gpr[3] = 1;
		return;
	}
	LiftedOpenResultReport(ctx);
}

// mnc: EBOOT 0x007D4820, the host asks the result service for a new report: r3 is the match's result reporter, r4 a
// setting for it, r5 the progress that the start of the race waits for; r3 is 1 when the question is on its way. Only
// the task that creates a match calls it (0x0075A970), and only with a login.
void
HostCreatesReport(ppu_context *ctx)
{
	if (!SkipsRegistration(ctx, static_cast<uint32_t>(ctx->gpr[5])))
	{
		LiftedHostCreatesReport(ctx);
	}
}

// mnc: EBOOT 0x007D42E0, the host then registers itself as a player of the match, with the same registers. Only the task
// that registers a match calls it (0x0075AB18), and only with a login.
void
HostRegistersMatch(ppu_context *ctx)
{
	if (!SkipsRegistration(ctx, static_cast<uint32_t>(ctx->gpr[5])))
	{
		LiftedHostRegistersMatch(ctx);
	}
}

// mnc: EBOOT 0x007D4BA8, the same for a guest, who joins what the host has registered: r5 is the name it got there, r6
// the progress.
void
GuestRegistersMatch(ppu_context *ctx)
{
	if (!SkipsRegistration(ctx, static_cast<uint32_t>(ctx->gpr[6])))
	{
		LiftedGuestRegistersMatch(ctx);
	}
}
