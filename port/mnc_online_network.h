// mnc: online play, the players' network: what the game sends to other players over the internet. How it works is written
// out in mnc_online_network.cpp. All of it can be called from any thread, and nothing here waits for the server.

#ifndef MNC_ONLINE_NETWORK_H
#define MNC_ONLINE_NETWORK_H

#include "mnc_online_server.h"

#include <array>
#include <cstdint>

using NetworkAddress = std::array<uint8_t, 4>;

// The UDP port that the game opens for playing with others (EBOOT 0x001B2818). Its option "netPort" would change it;
// nothing on the PS3 sets that option.
constexpr uint16_t GamePort = 11111;

// What the server gives a player who joins its network.
struct NetworkAccess
{
	NetworkAddress address{}; // the player's own, inside the network
	uint16_t port = 0; // the server's, for UDP
	std::array<uint8_t, 8> session{};
	OnlineSecret keyToServer{};
	OnlineSecret keyToPlayer{};

	NetworkAccess() = default;
	~NetworkAccess();
	NetworkAccess(const NetworkAccess &) = default;
	NetworkAccess &operator=(const NetworkAccess &) = default;
};

// From the account's thread: in with new keys, or out.
void OnlineNetwork_Enter(const NetworkAccess &access);
void OnlineNetwork_Leave();

// The player is in the game's menus for playing over the internet, or in those for a LAN.
void OnlineNetwork_SetPlaysOnline(bool playsOnline);

// The player's own address inside the network. False while the player does not play over the internet, or is not in the
// network.
bool OnlineNetwork_OwnAddress(NetworkAddress &address);

#endif // MNC_ONLINE_NETWORK_H
