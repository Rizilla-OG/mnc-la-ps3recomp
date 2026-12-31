// mnc: online play, the player's friends. How it works is written out in mnc_online_friends.cpp. All of it can be called from
// any thread, and nothing here waits for the server.

#ifndef MNC_ONLINE_FRIENDS_H
#define MNC_ONLINE_FRIENDS_H

#include "mnc_online_account.h"

#include <cstdint>
#include <string>
#include <vector>

enum class FriendState
{
	AsksMe, // wants to be a friend, and the player has to say yes or no
	Online,
	Offline,
	Asked // the player wants them for a friend, and there is no answer yet
};

struct OnlineFriend
{
	uint32_t account = 0;
	std::string name;
	FriendState state = FriendState::Offline;

	bool operator==(const OnlineFriend &) const = default;
};

// In the order of FriendState, and by name. Empty while the server cannot be reached.
std::vector<OnlineFriend> OnlineFriends_List();

// Whether the server has told us who they are, and still can be reached.
bool OnlineFriends_AreKnown();

// Another number each time one of the two has changed.
uint32_t OnlineFriends_Changes();

// Asks a player to be a friend.
void OnlineFriends_Ask(const std::string &name, OnlineResult result);
void OnlineFriends_Answer(uint32_t account, bool accepts);
// Ends the friendship, or takes the question back.
void OnlineFriends_Remove(uint32_t account);

// From the account's thread: somebody has signed in, or nobody is signed in any more.
void OnlineFriends_Enter();
void OnlineFriends_Leave();

#endif // MNC_ONLINE_FRIENDS_H
