// mnc: online play, keeps a Wi-Fi radio awake during a match.
//
// Why. A Wi-Fi radio saves power by sleeping between packets, and meanwhile the access point holds back what is for it.
// The driver keeps the radio awake when there is a lot to do. In a match the game sends and gets about 15 small packets a
// second, and to some drivers that is not a lot. Measured on a Steam Deck (Realtek RTL8822CE, driver rtw88):
//
//   up to 25 packets a second      an answer takes 140 to 240 ms on average, and up to 890
//   50 packets a second and more   5 ms, and never more than 9
//
// So the other cars stood still and jumped, up to 17 m at once, on a connection that was perfectly good.
//
// What happens here. As long as the game sends packets to other players, we send 40 more a second with one byte in each. They
// go to an address that nobody has (192.0.2.1 is reserved for examples in documents, RFC 5737) and may only make one hop
// (TTL 1), so the home's own router throws them away. That is enough for the radio, nothing of it reaches the internet, and
// our server has no work with it.
//
// A cable needs none of this. So nothing is sent unless the way out leads through a wireless card.

#include "mnc_online_radio.h"

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <string>
#include <system_error>
#include <thread>

namespace
{

using Clock = std::chrono::steady_clock;

// Nobody's address, and the port that has meant "throw it away" since 1983 (RFC 863).
constexpr const char *NobodysAddress = "192.0.2.1";
constexpr uint16_t DiscardPort = 9;
constexpr int OneHop = 1;

constexpr std::chrono::milliseconds PacketPause{25};
// The match counts as over when the game has sent nothing to other players for this long.
constexpr std::chrono::seconds MatchOverTime{2};

// When the game last sent something to another player, and whether a thread looks after the radio at the moment.
constinit std::atomic<Clock::rep> lastPacket{0};
constinit std::atomic<bool> isLookedAfter{false};

bool
IsMatchOn()
{
	const Clock::duration last{lastPacket.load(std::memory_order_relaxed)};
	return Clock::now().time_since_epoch() - last < MatchOverTime;
}

// A socket, closed at the end.
class Socket
{
  public:
	Socket() : number(socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0))
	{
	}
	~Socket()
	{
		if (number >= 0)
		{
			close(number);
		}
	}
	Socket(const Socket &) = delete;
	Socket &operator=(const Socket &) = delete;
	int
	Number() const
	{
		return number;
	}

  private:
	const int number;
};

// Points the socket to nobody's address. That sends nothing yet, but the system picks the way out. False when there is none.
bool
PointToNobody(const Socket &way)
{
	sockaddr_in nobody{};
	nobody.sin_family = AF_INET;
	nobody.sin_port = htons(DiscardPort);
	return way.Number() >= 0 && inet_pton(AF_INET, NobodysAddress, &nobody.sin_addr) == 1 &&
		   setsockopt(way.Number(), IPPROTO_IP, IP_TTL, &OneHop, sizeof(OneHop)) == 0 &&
		   connect(way.Number(), reinterpret_cast<const sockaddr *>(&nobody), sizeof(nobody)) == 0;
}

// The name of the network card that the socket's packets leave through, empty when it cannot be told.
std::string
CardOf(const Socket &way)
{
	sockaddr_in own{};
	socklen_t size = sizeof(own);
	ifaddrs *cards = nullptr;
	if (getsockname(way.Number(), reinterpret_cast<sockaddr *>(&own), &size) != 0 || getifaddrs(&cards) != 0)
	{
		return {};
	}
	std::string name;
	for (const ifaddrs *card = cards; card != nullptr && name.empty(); card = card->ifa_next)
	{
		if (card->ifa_addr != nullptr && card->ifa_addr->sa_family == AF_INET &&
			reinterpret_cast<const sockaddr_in *>(card->ifa_addr)->sin_addr.s_addr == own.sin_addr.s_addr)
		{
			name = card->ifa_name;
		}
	}
	freeifaddrs(cards);
	return name;
}

bool
IsWireless(const std::string &card)
{
	std::error_code failed;
	return !card.empty() && std::filesystem::exists("/sys/class/net/" + card + "/phy80211", failed);
}

// A thread of its own for each match. It looks for the way out anew every time: a Deck goes in and out of its dock.
void
LookAfterRadio()
{
	{
		const Socket way;
		const bool isNeeded = PointToNobody(way) && IsWireless(CardOf(way));
		if (isNeeded)
		{
			printf("[mnc online] Wi-Fi: the radio is kept awake during the match\n");
		}
		while (IsMatchOn())
		{
			if (isNeeded)
			{
				// One that does not get out is no loss, the next one follows at once.
				constexpr std::array<uint8_t, 1> nothing = {0};
				[[maybe_unused]] const ssize_t sent = send(way.Number(), nothing.data(), nothing.size(), MSG_DONTWAIT | MSG_NOSIGNAL);
				std::this_thread::sleep_for(PacketPause);
			}
			else
			{
				std::this_thread::sleep_for(MatchOverTime);
			}
		}
	}
	isLookedAfter.store(false);
}

} // namespace

void
OnlineRadio_MatchGoesOn()
{
	lastPacket.store(Clock::now().time_since_epoch().count(), std::memory_order_relaxed);
	if (!isLookedAfter.exchange(true))
	{
		try
		{
			std::thread(LookAfterRadio).detach();
		}
		catch (const std::system_error &)
		{
			isLookedAfter.store(false); // no thread to be had right now, the next packet tries again
		}
	}
}
