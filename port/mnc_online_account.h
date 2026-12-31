// mnc: online play, the player's account at our server. How it works is written out in mnc_online_account.cpp. All of it
// can be called from any thread, and nothing here waits for the server.

#ifndef MNC_ONLINE_ACCOUNT_H
#define MNC_ONLINE_ACCOUNT_H

#include "mnc_online_server.h"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

enum class OnlineState
{
	Off, // no server is set
	SignedOut,
	Trying, // signed in the last time, and asking the server about it
	SignedIn
};

struct OnlineStatus
{
	OnlineState state = OnlineState::Off;
	std::string name; // of the account, when it is SignedIn
	uint32_t changes = 0; // another number each time one of the others has changed
};

OnlineStatus OnlineAccount_Status();

// How something that the player asked for went: empty, or what went wrong as a sentence. Comes on a thread of ours.
using OnlineResult = std::function<void(const std::string &problem, bool isWrongPassword)>;

void OnlineAccount_SignUp(const std::string &name, const SecretText &password, OnlineResult result);
void OnlineAccount_SignIn(const std::string &name, const SecretText &password, OnlineResult result);
// Ends the sign-in on every other PC too.
void OnlineAccount_ChangePassword(const SecretText &oldPassword, const SecretText &newPassword, OnlineResult result);
void OnlineAccount_SignOut();

// Asks the server for a new place in the players' network (mnc_online_network.h). Does nothing when nobody is signed in.
void OnlineAccount_JoinNetwork();

// What the game's own connections need of the sign-in.
struct OnlineLogin
{
	OnlineSecret token{};
	std::vector<uint8_t> keyModulus; // of the key that signs the certificates for the game's login
	std::vector<uint8_t> keyExponent;

	OnlineLogin() = default;
	~OnlineLogin();
	OnlineLogin(const OnlineLogin &) = default;
	OnlineLogin &operator=(const OnlineLogin &) = default;
};

// False when nobody is signed in.
bool OnlineAccount_Login(OnlineLogin &login);

// The server says that the token of this one is good for nothing any more.
void OnlineAccount_SignInEnded(const OnlineLogin &login);

#endif // MNC_ONLINE_ACCOUNT_H
