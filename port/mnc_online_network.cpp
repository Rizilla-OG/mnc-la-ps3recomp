// mnc: online play, the players' network.
//
// What the game does. Players find each other through a list of matches, which has the address of every host. Then their
// consoles send UDP packets straight to each other. The encryption on them is the game's own, from 2008, and everybody
// in a match, and everybody who searches for one, learns the others' internet addresses. Between two home routers it
// takes a third service (NAT negotiation) to get through at all, and it does not always.
//
// What happens here. Our server gives every account an address that only exists inside the game, 198.18.x.x. The internet
// does not use that range. The game takes it for a real one: it is in the list of matches, in what players tell each other
// about themselves, and the game sends its packets there. The runtime asks us about every packet
// (sys_net_set_datagram_hooks). One to such an address gets sealed, goes to our server, and the server passes it on to the
// player behind the address, sealed with that player's key. So nobody but the server sees where a player is, no router
// needs an open port, and a packet from somebody who is not in the match never reaches the game.
//
// The game's registration of a match (UDP port 27900 of the old service) goes the same way.
//
// A LAN match has the consoles' real addresses and goes straight from one to the other, as always.
//
// A sealed packet: 1 byte mark, 8 bytes session, 8 bytes counter, then the content, encrypted with ChaCha20-Poly1305, and
// 16 bytes that prove that nobody has changed any of it, the first 17 bytes included. Each direction has its own key, new
// for every session, and the counter never repeats. A packet that comes a second time is thrown away.
// The content: 1 byte kind, 4 bytes place (the other player's address, or the port of a service), the game's packet.
//
// The server can lose a session: it starts again, or the player was away for long. It does not answer a packet that it
// cannot open, so we ask it from time to time whether it still hears us (EchoWanted). Without an answer the account's
// thread gets a new session (OnlineAccount_JoinNetwork).

#include "mnc_online_network.h"

#include "mnc_online_account.h"
#include "mnc_online_radio.h"

#include <sysNet.h>

#include <openssl/crypto.h>
#include <openssl/evp.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <memory>
#include <mutex>
#include <numeric>
#include <optional>
#include <span>
#include <utility>

namespace
{

using Clock = std::chrono::steady_clock;

constexpr uint8_t SealedMark = 0xC7;
constexpr size_t SessionSize = 8;
constexpr size_t CounterSize = 8;
constexpr size_t HeadSize = 1 + SessionSize + CounterSize;
constexpr size_t TagSize = 16;
constexpr size_t NonceSize = 12; // 4 bytes of zero and the counter

// The kinds of content.
constexpr uint8_t KindPlayer = 1;
constexpr uint8_t KindService = 2;
constexpr uint8_t EchoWanted = 0x80; // added to the kind. The answer has a kind of its own (3) and nothing in it for the game
constexpr size_t PlaceSize = 4;
constexpr size_t ContentHeadSize = 1 + PlaceSize;

// The service that the game registers a match with, over UDP. The same port answers whether online play is available at
// all, before anybody has signed in. That question and its answer go as they are.
constexpr uint16_t RegistrationPort = 27900;
constexpr uint8_t AvailableQuestion = 9;
constexpr std::array<uint8_t, 3> AvailableAnswer = {0xFE, 0xFD, 9};

// The first 15 bits of every address inside the network: 198.18.0.0/15.
constexpr bool
IsInNetwork(const uint8_t address[4])
{
	return address[0] == 198 && (address[1] & 0xFE) == 18;
}

// When the server has been silent for this long we ask whether it still hears us, and after the second time we give up on
// the session.
constexpr std::chrono::seconds SilentTime{2};
constexpr std::chrono::seconds EchoTime{2};
// Not more often than this a new session.
constexpr std::chrono::seconds JoinPause{5};

struct FreeCipher
{
	void
	operator()(EVP_CIPHER_CTX *const cipher) const
	{
		EVP_CIPHER_CTX_free(cipher);
	}
};
using Cipher = std::unique_ptr<EVP_CIPHER_CTX, FreeCipher>;

// Remembers which counters of the server's packets have been there, for the newest 1024 of them. Older ones count as
// repeated.
class RepeatCheck
{
  public:
	bool
	IsNew(const uint64_t counter) const
	{
		return counter > newest || (newest - counter < seen.size() && !seen[counter % seen.size()]);
	}
	void
	Add(const uint64_t counter)
	{
		if (counter > newest)
		{
			const uint64_t steps = std::min<uint64_t>(counter - newest, seen.size());
			for (uint64_t i = 0; i < steps; i++)
			{
				seen[(counter - i) % seen.size()] = false;
			}
			newest = counter;
		}
		seen[counter % seen.size()] = true;
	}

  private:
	std::array<bool, 1024> seen{};
	uint64_t newest = 0;
};

// The bytes of a number in network order, and back.
std::array<uint8_t, CounterSize>
BytesOf(uint64_t number)
{
	std::array<uint8_t, CounterSize> bytes;
	for (size_t i = bytes.size(); i > 0; i--, number >>= 8)
	{
		bytes[i - 1] = static_cast<uint8_t>(number);
	}
	return bytes;
}

uint64_t
NumberOf(std::span<const uint8_t, CounterSize> bytes)
{
	return std::accumulate(bytes.begin(), bytes.end(), uint64_t{0}, [](const uint64_t number, const uint8_t byte)
		{ return number << 8 | byte; });
}

class PlayersNetwork
{
  public:
	void Enter(const NetworkAccess &newAccess);
	void Leave();
	void SetPlaysOnline(bool newValue);
	bool OwnAddress(NetworkAddress &address);

	// The runtime's questions, see sysNet.h.
	int Send(uint8_t address[4], uint16_t &port, std::span<const uint8_t> packet, std::span<uint8_t> sealed);
	int Receive(uint8_t address[4], uint16_t &port, std::span<const uint8_t> packet, std::span<uint8_t> opened);

  private:
	// With the lock held.
	int Seal(uint8_t kind, std::span<const uint8_t, PlaceSize> place, std::span<const uint8_t> payload, std::span<uint8_t> sealed);
	bool Open(std::span<const uint8_t> sealed, std::span<uint8_t> content);
	void WantNewSession(Clock::time_point now);

	std::mutex lock;
	bool playsOnline = false;
	std::optional<NetworkAccess> access;
	Cipher toServer;
	Cipher toPlayer;
	uint64_t counter = 0; // of the last packet to the server
	RepeatCheck repeatCheck;
	Clock::time_point heard; // the last time that the server said anything
	std::optional<Clock::time_point> echoAsked; // when we first asked and have not heard since
	Clock::time_point joinWanted; // the last time that we wanted a new session
};

// The one network. Never freed: the game's threads use it until the process ends.
PlayersNetwork &
Network()
{
	static PlayersNetwork *const network = new PlayersNetwork;
	return *network;
}

Cipher
MakeCipher(const OnlineSecret &key, const bool isForSealing)
{
	Cipher cipher(EVP_CIPHER_CTX_new());
	if (cipher && EVP_CipherInit_ex(cipher.get(), EVP_chacha20_poly1305(), nullptr, key.data(), nullptr, isForSealing ? 1 : 0) != 1)
	{
		cipher.reset();
	}
	return cipher;
}

void
PlayersNetwork::Enter(const NetworkAccess &newAccess)
{
	Cipher newToServer = MakeCipher(newAccess.keyToServer, true);
	Cipher newToPlayer = MakeCipher(newAccess.keyToPlayer, false);
	if (!newToServer || !newToPlayer || !IsInNetwork(newAccess.address.data()))
	{
		fprintf(stderr, "[mnc online] the server's access to the players' network cannot be used\n");
		return;
	}
	const std::lock_guard<std::mutex> hold(lock);
	access = newAccess;
	toServer = std::move(newToServer);
	toPlayer = std::move(newToPlayer);
	counter = 0;
	repeatCheck = RepeatCheck();
	heard = Clock::now();
	echoAsked.reset();
	printf("[mnc online] in the players' network\n");
}

void
PlayersNetwork::Leave()
{
	const std::lock_guard<std::mutex> hold(lock);
	access.reset();
	toServer.reset();
	toPlayer.reset();
}

// With the lock held. The account's thread does the work, and does not come back to us before the lock is free.
void
PlayersNetwork::WantNewSession(const Clock::time_point now)
{
	if (now - joinWanted >= JoinPause)
	{
		joinWanted = now;
		OnlineAccount_JoinNetwork();
	}
}

void
PlayersNetwork::SetPlaysOnline(const bool newValue)
{
	if (OnlineServer_Get() == nullptr)
	{
		return; // then there is only the LAN
	}
	const std::lock_guard<std::mutex> hold(lock);
	if (playsOnline != newValue)
	{
		printf("[mnc online] the game plays %s\n", newValue ? "over the internet" : "on a LAN");
	}
	playsOnline = newValue;
	const Clock::time_point now = Clock::now();
	if (playsOnline && (!access || now - heard > std::chrono::seconds(30)))
	{
		WantNewSession(now); // the old one may be gone, and this is a better time to notice than the start of a match
	}
}

bool
PlayersNetwork::OwnAddress(NetworkAddress &address)
{
	const std::lock_guard<std::mutex> hold(lock);
	if (!playsOnline || !access)
	{
		return false;
	}
	address = access->address;
	return true;
}

// Puts a packet for the server together. The result is its size, or that nothing can be sent.
int
PlayersNetwork::Seal(const uint8_t kind, std::span<const uint8_t, PlaceSize> place, std::span<const uint8_t> payload,
	std::span<uint8_t> sealed)
{
	const size_t size = HeadSize + ContentHeadSize + payload.size() + TagSize;
	if (size > sealed.size())
	{
		return SYS_NET_DATAGRAM_TAKEN;
	}
	const std::array<uint8_t, CounterSize> count = BytesOf(++counter);
	std::array<uint8_t, NonceSize> nonce{};
	std::copy(count.begin(), count.end(), nonce.end() - count.size());
	sealed[0] = SealedMark;
	std::copy(access->session.begin(), access->session.end(), sealed.begin() + 1);
	std::copy(count.begin(), count.end(), sealed.begin() + 1 + SessionSize);
	std::array<uint8_t, ContentHeadSize> contentHead = {kind};
	std::copy(place.begin(), place.end(), contentHead.begin() + 1);

	uint8_t *const content = sealed.data() + HeadSize;
	int written = 0;
	const bool worked = EVP_EncryptInit_ex(toServer.get(), nullptr, nullptr, nullptr, nonce.data()) == 1 &&
						EVP_EncryptUpdate(toServer.get(), nullptr, &written, sealed.data(), HeadSize) == 1 &&
						EVP_EncryptUpdate(toServer.get(), content, &written, contentHead.data(), ContentHeadSize) == 1 &&
						(payload.empty() || EVP_EncryptUpdate(toServer.get(), content + ContentHeadSize, &written, payload.data(), static_cast<int>(payload.size())) == 1) &&
						EVP_EncryptFinal_ex(toServer.get(), content + ContentHeadSize + payload.size(), &written) == 1 &&
						EVP_CIPHER_CTX_ctrl(toServer.get(), EVP_CTRL_AEAD_GET_TAG, TagSize, sealed.data() + size - TagSize) == 1;
	return worked ? static_cast<int>(size) : SYS_NET_DATAGRAM_TAKEN;
}

// Opens a packet from the server. content has the room for exactly what is in it. False when it is not genuine.
bool
PlayersNetwork::Open(std::span<const uint8_t> sealed, std::span<uint8_t> content)
{
	std::array<uint8_t, NonceSize> nonce{};
	std::copy_n(sealed.begin() + 1 + SessionSize, CounterSize, nonce.end() - CounterSize);
	std::array<uint8_t, TagSize> tag;
	std::copy(sealed.end() - TagSize, sealed.end(), tag.begin());
	int written = 0;
	return EVP_DecryptInit_ex(toPlayer.get(), nullptr, nullptr, nullptr, nonce.data()) == 1 &&
		   EVP_DecryptUpdate(toPlayer.get(), nullptr, &written, sealed.data(), HeadSize) == 1 &&
		   EVP_DecryptUpdate(toPlayer.get(), content.data(), &written, sealed.data() + HeadSize, static_cast<int>(content.size())) == 1 &&
		   EVP_CIPHER_CTX_ctrl(toPlayer.get(), EVP_CTRL_AEAD_SET_TAG, TagSize, tag.data()) == 1 &&
		   EVP_DecryptFinal_ex(toPlayer.get(), content.data() + content.size(), &written) == 1;
}

int
PlayersNetwork::Send(uint8_t address[4], uint16_t &port, std::span<const uint8_t> packet, std::span<uint8_t> sealed)
{
	constexpr uint8_t ToEverybody = 255; // how a search on the LAN begins its address
	if (port == GamePort && address[0] != ToEverybody)
	{
		OnlineRadio_MatchGoesOn();
	}
	const OnlineServer *const server = OnlineServer_Get();
	if (server == nullptr)
	{
		return SYS_NET_DATAGRAM_AS_IS;
	}
	const bool isForPlayer = IsInNetwork(address);
	const bool isForService = std::equal(server->address.begin(), server->address.end(), address) && port == RegistrationPort;
	if (!isForPlayer && (!isForService || packet.empty() || packet[0] == AvailableQuestion))
	{
		return SYS_NET_DATAGRAM_AS_IS;
	}
	const std::lock_guard<std::mutex> hold(lock);
	const Clock::time_point now = Clock::now();
	if (!access)
	{
		WantNewSession(now);
		return SYS_NET_DATAGRAM_TAKEN;
	}
	if (!echoAsked && now - heard > SilentTime)
	{
		echoAsked = now;
	}
	else if (echoAsked && now - *echoAsked > EchoTime)
	{
		WantNewSession(now);
	}
	std::array<uint8_t, PlaceSize> place = {0, 0, static_cast<uint8_t>(port >> 8), static_cast<uint8_t>(port)};
	if (isForPlayer)
	{
		std::copy_n(address, PlaceSize, place.begin());
	}
	const uint8_t kind = isForPlayer ? KindPlayer : KindService;
	std::copy(server->address.begin(), server->address.end(), address);
	port = access->port;
	return Seal(static_cast<uint8_t>(echoAsked ? kind | EchoWanted : kind), place, packet, sealed);
}

int
PlayersNetwork::Receive(uint8_t address[4], uint16_t &port, std::span<const uint8_t> packet, std::span<uint8_t> opened)
{
	const OnlineServer *const server = OnlineServer_Get();
	if (server == nullptr)
	{
		return SYS_NET_DATAGRAM_AS_IS;
	}
	const std::lock_guard<std::mutex> hold(lock);
	const bool isFromServer = std::equal(server->address.begin(), server->address.end(), address);
	if (!access || !isFromServer || port != access->port)
	{
		// On a LAN the other consoles talk to the game directly. Over the internet nobody does: only the server's word on
		// whether online play is available comes as it is.
		const bool isAnswer = isFromServer && port == RegistrationPort && packet.size() >= AvailableAnswer.size() &&
							  std::equal(AvailableAnswer.begin(), AvailableAnswer.end(), packet.begin());
		return playsOnline && !isAnswer ? SYS_NET_DATAGRAM_TAKEN : SYS_NET_DATAGRAM_AS_IS;
	}
	std::array<uint8_t, SYS_NET_DATAGRAM_ROOM> content;
	if (packet.size() < HeadSize + ContentHeadSize + TagSize || packet.size() > content.size() || packet[0] != SealedMark ||
		!std::equal(access->session.begin(), access->session.end(), packet.begin() + 1))
	{
		return SYS_NET_DATAGRAM_TAKEN;
	}
	const uint64_t count = NumberOf(packet.subspan<1 + SessionSize, CounterSize>());
	const size_t contentSize = packet.size() - HeadSize - TagSize;
	if (!repeatCheck.IsNew(count) || !Open(packet, std::span(content).first(contentSize)))
	{
		return SYS_NET_DATAGRAM_TAKEN;
	}
	repeatCheck.Add(count);
	heard = Clock::now();
	echoAsked.reset();
	const uint8_t *const place = &content[1];
	const size_t size = contentSize - ContentHeadSize;
	if (content[0] == KindPlayer && IsInNetwork(place))
	{
		std::copy_n(place, PlaceSize, address);
		port = GamePort;
	}
	else if (content[0] == KindService)
	{
		port = static_cast<uint16_t>(place[2] << 8 | place[3]); // the address is the server's already
	}
	else
	{
		return SYS_NET_DATAGRAM_TAKEN; // an echo, or something newer than this port
	}
	if (size > opened.size())
	{
		return SYS_NET_DATAGRAM_TAKEN;
	}
	std::copy_n(content.begin() + ContentHeadSize, size, opened.begin());
	return static_cast<int>(size);
}

int
SendHook(uint8_t address[4], uint16_t *const port, const void *const data, const uint32_t size, void *const out, const uint32_t room)
{
	return Network().Send(address, *port, {static_cast<const uint8_t *>(data), size}, {static_cast<uint8_t *>(out), room});
}

int
ReceiveHook(uint8_t address[4], uint16_t *const port, const void *const data, const uint32_t size, void *const out, const uint32_t room)
{
	return Network().Receive(address, *port, {static_cast<const uint8_t *>(data), size}, {static_cast<uint8_t *>(out), room});
}

// Static initialisation runs before main(), so the runtime asks us from the first packet on.
// The game opens its port once, at the start. When another program had it, the game took itself for signed out and asked
// for a PlayStation Network account. It can have any port: on a LAN it tells the others which one it got, and over the
// internet the packets go through the server.
[[maybe_unused]] const bool hooksAreSet = []
{
	static constexpr sys_net_datagram_hooks hooks = {SendHook, ReceiveHook};
	sys_net_set_datagram_hooks(&hooks);
	sys_net_set_movable_port(GamePort);
	return true;
}();

} // namespace

NetworkAccess::~NetworkAccess()
{
	OPENSSL_cleanse(keyToServer.data(), keyToServer.size());
	OPENSSL_cleanse(keyToPlayer.data(), keyToPlayer.size());
}

void
OnlineNetwork_Enter(const NetworkAccess &access)
{
	Network().Enter(access);
}

void
OnlineNetwork_Leave()
{
	Network().Leave();
}

void
OnlineNetwork_SetPlaysOnline(const bool playsOnline)
{
	Network().SetPlaysOnline(playsOnline);
}

bool
OnlineNetwork_OwnAddress(NetworkAddress &address)
{
	return Network().OwnAddress(address);
}
