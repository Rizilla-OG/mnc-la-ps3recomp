// mnc: online play, the game's own connections to its services.
//
// What the game does. To sign in it talks to several GameSpy servers over TCP: a web service that takes the PSN ticket
// and gives out a certificate (port 80), the messenger (29900) and the list of matches (28910). Those servers are gone,
// and what the game sends them was never safe: the messenger and the list use no real encryption, the web service
// SSL 3.0, which nobody should use any more.
//
// What this file does. The runtime asks us at every TCP connection that the game opens (sys_net_set_connect_hook). When
// it goes to one of those services, the game gets one end of a pair of sockets, and a thread of ours carries what it
// says through a TLS 1.3 connection to our server (mnc_online_server.h), together with the token of the player's
// sign-in. Nothing the game sends goes over the network as it is, and the server knows who is talking before it reads
// the first byte of the game's own protocols. Without a sign-in the game's connections are refused.
//
// Two things in the game have to change for that:
//   - The addresses of the web services for the login and for the players' statistics (GameSpy called it Sake) start with
//     "https://". The game would do its SSL 3.0 inside our TLS. They get "http://" instead. The third web service, for the
//     results of matches, never had more than that.
//   - The game checks the signature of its certificate with GameSpy's public key, which is in the EBOOT as text. Only
//     GameSpy could sign for that one. Our server signs with a key of its own, and its public half takes the place of
//     GameSpy's in the game's memory. It comes with the player's sign-in, so there is no key in this file.
//
// How it gets called: the linker's --wrap option (mnc_online_account.cmake) sends every call to the two lifted functions
// that make the addresses of these web services to the ones at the end of this file.

// The lifted code's own header (ppu_context and guest memory access), from the build's RECOMP_DIR.
#include <ppu_recomp.h>

#include "mnc_lifted_calls.h"
#include "mnc_online_account.h"

#include <sysNet.h>

#include <pthread.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

// The names the linker's --wrap option gives the two sides: calls to the lifted function land in ours, and the second
// name is the lifted function itself.
void MakeLoginAddress(ppu_context *ctx) __asm__("__wrap__Z13func_007BDAB8P11ppu_context");
void LiftedMakeLoginAddress(ppu_context *ctx) __asm__("__real__Z13func_007BDAB8P11ppu_context");
void StartStorageRequest(ppu_context *ctx) __asm__("__wrap__Z13func_007C14E0P11ppu_context");
void LiftedStartStorageRequest(ppu_context *ctx) __asm__("__real__Z13func_007C14E0P11ppu_context");

namespace
{

// The services that our server has, by the ports GameSpy ran them on.
constexpr uint16_t WebPort = 80;
constexpr uint16_t MatchListPort = 28910;
constexpr uint16_t MessengerPort = 29900;

// What the runtime wants to hear, see sysNet.h.
constexpr int64_t Refuse = -1;
constexpr int64_t NotOurs = -2;

// The game has three connections at once at most. More than this means that something goes wrong over and over.
constexpr int MaximumStreams = 16;
std::atomic<int> streams;

// EBOOT 0x00E367BC: the guest address of the game's online system. 0xB0 bytes into that is the description of the title:
// its GameSpy name, 16 bytes, and its GameSpy key, 16 bytes. The key is for the encryption of the list of matches. It
// belongs to the game: the server gets it from here each time and does not keep it.
constexpr uint32_t OnlineSystemPointer = 0x00E367BC;
constexpr uint32_t TitleKeyOffset = 0xB0 + 0x10;
constexpr size_t TitleKeyBytes = 16;

// EBOOT 0x00BC8930: the address of the web service, 0x80 bytes, empty until it is first needed.
constexpr uint32_t LoginAddress = 0x00BC8930;
constexpr size_t LoginAddressBytes = 0x80;

// EBOOT 0x00E369DC: whether the address of the storage service gets an "https://", 0 for "http://". The game makes the
// address before its first request there and keeps it.
constexpr uint32_t StorageIsSecure = 0x00E369DC;

// EBOOT 0x009D2A90: GameSpy's public key as hex digits. The modulus with 256 digits, and the exponent 0x108 bytes after
// its start, in a place for 8 characters.
constexpr uint32_t LoginKeyModulus = 0x009D2A90;
constexpr uint32_t LoginKeyExponent = LoginKeyModulus + 0x108;
constexpr size_t ModulusDigits = 256;
constexpr size_t ExponentBytes = 8;

// The game's key for the list of matches. Empty before the game has set it.
std::string
TitleKey()
{
	const uint32_t onlineSystem = vm_read32(OnlineSystemPointer);
	if (onlineSystem == 0)
	{
		return {};
	}
	const char *const key = reinterpret_cast<const char *>(vm_base + onlineSystem + TitleKeyOffset);
	return {key, strnlen(key, TitleKeyBytes)};
}

// One of the game's connections, on a thread of its own from its start to its end.
void
RunStream(const int ourEnd, const uint16_t port, const OnlineLogin &login, const std::string &titleKey)
{
	// A server that goes away must not end the game. This only counts for this thread.
	sigset_t brokenPipe;
	sigemptyset(&brokenPipe);
	sigaddset(&brokenPipe, SIGPIPE);
	pthread_sigmask(SIG_BLOCK, &brokenPipe, nullptr);

	OnlineLink link;
	OnlineMessage message(OnlineRequest::OpenStream);
	message.AddBytes(login.token);
	message.AddPort(port);
	message.AddText(titleKey);
	OnlineAnswer answer;
	const std::string problem = link.Open(*OnlineServer_Get());
	if (!problem.empty())
	{
		fprintf(stderr, "[mnc online] port %u: %s\n", port, problem.c_str());
	}
	else if (!link.Ask(message, answer) || answer.Type() != OnlineReply::Done)
	{
		fprintf(stderr, "[mnc online] port %u: the server does not take the connection\n", port);
	}
	else
	{
		link.Carry(ourEnd);
	}
	close(ourEnd); // the game sees the end of its connection
	streams--;
}

// The runtime's question about a connection that the game opens, on the game's thread.
int64_t
OpenStream(const uint8_t address[4], const uint16_t port)
{
	const OnlineServer *const server = OnlineServer_Get();
	if (server == nullptr || !std::equal(server->address.begin(), server->address.end(), address))
	{
		return NotOurs;
	}
	OnlineLogin login;
	if ((port != WebPort && port != MatchListPort && port != MessengerPort) || !OnlineAccount_Login(login))
	{
		printf("[mnc online] connection to port %u refused\n", port);
		return Refuse;
	}
	int ends[2];
	if (streams >= MaximumStreams || socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, ends) != 0)
	{
		return Refuse;
	}
	streams++;
	try
	{
		std::thread(RunStream, ends[1], port, login, port == MatchListPort ? TitleKey() : std::string()).detach();
	}
	catch (const std::system_error &)
	{
		streams--;
		close(ends[0]);
		close(ends[1]);
		return Refuse;
	}
	printf("[mnc online] connection to port %u goes to our server\n", port);
	return ends[0];
}

// Puts our server's public key where the game has GameSpy's. False when a key does not fit or the place looks wrong.
bool
PutLoginKey(const OnlineLogin &login)
{
	char *const modulus = reinterpret_cast<char *>(vm_base + LoginKeyModulus);
	char *const exponent = reinterpret_cast<char *>(vm_base + LoginKeyExponent);
	const std::string ourModulus = HexOf(login.keyModulus);
	const auto firstDigit = std::find_if(login.keyExponent.begin(), login.keyExponent.end(), [](const uint8_t byte)
		{ return byte != 0; }); // the place has no room for zeros in front
	const std::string ourExponent = HexOf(std::vector<uint8_t>(firstDigit, login.keyExponent.end()));
	const std::string_view there(modulus, ModulusDigits);
	if (ourModulus.size() != ModulusDigits || ourExponent.empty() || ourExponent.size() >= ExponentBytes ||
		there.find_first_not_of("0123456789ABCDEFabcdef") != std::string_view::npos || modulus[ModulusDigits] != '\0')
	{
		return false;
	}
	memcpy(modulus, ourModulus.data(), ModulusDigits);
	memset(exponent, 0, ExponentBytes);
	memcpy(exponent, ourExponent.data(), ourExponent.size());
	return true;
}

// Static initialisation runs before main(), so the runtime asks us from the first connection on.
[[maybe_unused]] const bool hookIsSet = []
{
	sys_net_set_connect_hook(OpenStream);
	return true;
}();

} // namespace

// mnc: EBOOT 0x007BDAB8, makes sure that the address of the web service is there, before each of the two requests of a
// login: r3 is 1 when the game's online name is set and the address can be used. The function fills it in once.
void
MakeLoginAddress(ppu_context *ctx)
{
	LiftedMakeLoginAddress(ctx);
	RunQueuedTailCalls(ctx);
	OnlineLogin login;
	if (static_cast<uint32_t>(ctx->gpr[3]) == 0 || !OnlineAccount_Login(login))
	{
		return;
	}
	if (!PutLoginKey(login))
	{
		fprintf(stderr, "[mnc online] the server's key does not fit into the game, the login will fail\n");
	}
	constexpr std::string_view secure = "https://";
	char *const address = reinterpret_cast<char *>(vm_base + LoginAddress);
	const std::string_view text(address, strnlen(address, LoginAddressBytes - 1));
	if (text.starts_with(secure))
	{
		const size_t letter = secure.find('s'); // the one to take out
		memmove(address + letter, address + letter + 1, text.size() - letter);
	}
}

// mnc: EBOOT 0x007C14E0, starts a request to the storage service, where the players' statistics are: r3 is the request, r4
// the description of its kind; r3 is 0 when it is on its way. The first one makes the address of the service.
void
StartStorageRequest(ppu_context *ctx)
{
	OnlineLogin login;
	if (OnlineAccount_Login(login))
	{
		vm_write32(StorageIsSecure, 0);
	}
	LiftedStartStorageRequest(ctx);
}
