// mnc: online play, the player's friends: who they are, whether they are online, and invitations to a match.
//
// What it takes the place of. On the console PSN had the list of friends. The game asked it for the friends, who of them
// was online and played it too, and had it carry the invitations; adding somebody was a matter for the console's own
// menu. Here our server has the list. The game gets it through the runtime (np_friends.h), so its own pages FRIENDS LIST
// and INVITATIONS work, and a page of the pause menu (mnc_graphics_menu.cpp) adds and removes friends.
//
// How it works. While the player is signed in there is one connection to the server that stays, on a thread of its own.
// The server takes the player for online as long as it is there, and sends the whole list each time something in it
// changes, and invitations. The other way go the player's wishes, one answer for each, in order. Every now and then we
// say that we are still here; a server that does not answer to that is gone, and the thread tries again later.
//
// Invitations. The game writes the match's number and its host's address into a message of its own, for the friend's
// game to read. The message itself never leaves this PC: the server gets the number and the address, checks that the
// player is in that match, and the other side writes the message for its game anew. So nobody can feed another player's
// game with bytes of their own.
//
// What happens while the player is doing something else shows as a notice in the upper right (mnc_trophy_popup.h).

#include "mnc_online_friends.h"

#include "mnc_online_network.h"
#include "mnc_trophy_popup.h"

#include <np_friends.h>

#include <poll.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <deque>
#include <iterator>
#include <map>
#include <mutex>
#include <optional>
#include <random>
#include <set>
#include <span>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>

namespace
{

using Clock = std::chrono::steady_clock;

// How often we say that we are still here. The server gives up on a player after 50 seconds without a word.
constexpr std::chrono::seconds StillHereTime{20};

// How long to wait before the next try to reach the server: from the first to the second, doubled each time.
constexpr std::chrono::seconds FirstRetry{5};
constexpr std::chrono::seconds LastRetry{300};
constexpr std::chrono::seconds GoodTime{60}; // a connection that lasted this long was a good one: start over

// Somebody who comes and goes all the time is only news every now and then.
constexpr std::chrono::minutes OnlineNoticeTime{5};

constexpr const char *ServerGone = "The server does not answer.";

// ---- the game's invitation ----

// The match that an invitation is for.
struct Match
{
	uint64_t number = 0;
	NetworkAddress host{};
};

// mnc: EBOOT 0x0082B2E0 writes the message for sceNpBasicSendMessage and 0x00749518 reads it: one byte of type, for an
// invitation 24 bytes about the match, and a text with a zero at its end. The 24 bytes, big endian: the host's address and
// its address behind a router, the port there, the number of the match with the lower half in front, and the address and
// the port once more.
constexpr uint8_t InvitationType = 1;
constexpr size_t MatchAt = 1;
constexpr size_t MatchBytes = 24;
constexpr size_t NumberAt = 10; // in these
constexpr std::array<int, 8> NumberShifts = {24, 16, 8, 0, 56, 48, 40, 32}; // of the number's bytes, in their order

// What the players' network has for addresses (mnc_online_network.h).
bool
IsInNetwork(const NetworkAddress &address)
{
	return address[0] == 198 && (address[1] == 18 || address[1] == 19);
}

// Reads the match from a message of the game. Nothing when it is no invitation, or one to a match on a LAN.
std::optional<Match>
ReadInvitation(const std::span<const uint8_t> message)
{
	if (message.size() < MatchAt + MatchBytes || message[0] != InvitationType)
	{
		return std::nullopt;
	}
	Match match;
	const std::span<const uint8_t> bytes = message.subspan(MatchAt, MatchBytes);
	std::copy_n(bytes.begin(), match.host.size(), match.host.begin());
	for (size_t i = 0; i < NumberShifts.size(); i++)
	{
		match.number |= static_cast<uint64_t>(bytes[NumberAt + i]) << NumberShifts[i];
	}
	return IsInNetwork(match.host) && match.number != 0 ? std::optional(match) : std::nullopt;
}

// Writes the message as the game would have got it from the friend's.
std::vector<uint8_t>
WriteInvitation(const Match &match, const std::string_view text)
{
	std::vector<uint8_t> message = {InvitationType};
	const auto addAddress = [&message, &match]
	{ message.insert(message.end(), match.host.begin(), match.host.end()); };
	const auto addPort = [&message]
	{ message.insert(message.end(), {static_cast<uint8_t>(GamePort >> 8), static_cast<uint8_t>(GamePort & 0xFF)}); };
	addAddress();
	addAddress();
	addPort();
	std::transform(NumberShifts.begin(), NumberShifts.end(), std::back_inserter(message), [&match](const int shift)
		{ return static_cast<uint8_t>(match.number >> shift); });
	addAddress();
	addPort();
	message.insert(message.end(), text.begin(), text.end());
	message.push_back(0);
	return message;
}

// ---- the friends ----

// Something for the server to do, and who wants to know how it went.
struct Errand
{
	OnlineRequest request = OnlineRequest::StillHere;
	std::string name;
	uint32_t account = 0;
	bool accepts = false;
	Match match;
	OnlineResult result; // may be empty
	Clock::time_point sent;
};

bool
IsFriend(const FriendState state)
{
	return state == FriendState::Online || state == FriendState::Offline;
}

const OnlineFriend *
FindFriend(const std::vector<OnlineFriend> &list, const uint32_t account)
{
	const auto place = std::find_if(list.begin(), list.end(), [account](const OnlineFriend &person)
		{ return person.account == account; });
	return place != list.end() ? &*place : nullptr;
}

class Friends
{
  public:
	void SetSignedIn(bool isSignedInNow);
	std::vector<OnlineFriend> List();
	bool AreKnown();
	uint32_t Changes();
	void Do(Errand errand);

	// For the game, on its threads.
	void TellGame();
	bool Invite(const std::string &name, std::span<const uint8_t> message);

  private:
	// These run on the thread.
	[[noreturn]] void Run();
	uint32_t WaitToConnect(Clock::time_point end, uint32_t before);
	std::string Serve(uint32_t thisSignIn);
	bool SendErrands(OnlineLink &link, std::deque<Errand> &sent);
	bool TakeFriends(OnlineAnswer &answer, bool isFirst);
	static bool TakeInvitation(OnlineAnswer &answer);
	void TakeList(const std::vector<OnlineFriend> &list, bool isFirst, bool isFromServer);
	void TellPlayer(const OnlineFriend &person, const OnlineFriend *before, bool isFirst);
	void ClearWake() const;

	void Wake() const;

	std::mutex lock;
	const int wakeHandle = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
	bool isRunning = false;
	bool isSignedIn = false;
	uint32_t signIn = 0; // counts them. The connection belongs to one
	std::deque<Errand> errands;
	std::vector<OnlineFriend> friends; // empty without a connection
	bool areKnown = false; // the connection's first list has come
	uint32_t changes = 0;

	// Only for the thread.
	std::map<uint32_t, Clock::time_point> onlineNotices; // when the player last heard that this friend is online
	std::set<uint32_t> questionNotices; // whose questions the player knows of
};

// Never freed: its thread uses it until the process ends.
Friends &
AllFriends()
{
	static Friends *const all = new Friends;
	return *all;
}

void
Friends::Wake() const
{
	const uint64_t one = 1;
	if (write(wakeHandle, &one, sizeof(one)) < 0)
	{
		return; // it is full, so the thread wakes up anyway
	}
}

void
Friends::ClearWake() const
{
	uint64_t count = 0;
	if (read(wakeHandle, &count, sizeof(count)) < 0)
	{
		return; // nobody has woken us
	}
}

void
Friends::SetSignedIn(const bool isSignedInNow)
{
	const std::lock_guard<std::mutex> hold(lock);
	isSignedIn = isSignedInNow;
	signIn++;
	if (isSignedIn && !isRunning)
	{
		isRunning = true;
		std::thread(&Friends::Run, this).detach();
	}
	Wake();
}

std::vector<OnlineFriend>
Friends::List()
{
	const std::lock_guard<std::mutex> hold(lock);
	return friends;
}

bool
Friends::AreKnown()
{
	const std::lock_guard<std::mutex> hold(lock);
	return areKnown;
}

uint32_t
Friends::Changes()
{
	const std::lock_guard<std::mutex> hold(lock);
	return changes;
}

void
Friends::Do(Errand errand)
{
	const std::lock_guard<std::mutex> hold(lock);
	errands.push_back(std::move(errand));
	Wake();
}

// What the game has to know about a friend.
void
TellGameAbout(const OnlineFriend &person)
{
	if (IsFriend(person.state))
	{
		// The friend is in this game, since nothing else signs in to our server. Which match they are in stays with them.
		np_friends_post(person.state == FriendState::Online ? NP_FRIENDS_PRESENCE : NP_FRIENDS_OFFLINE, 0, person.name.c_str(), nullptr, 0);
	}
}

void
Friends::TellGame()
{
	const std::lock_guard<std::mutex> hold(lock);
	for (const OnlineFriend &person : friends)
	{
		TellGameAbout(person);
	}
}

bool
Friends::Invite(const std::string &name, const std::span<const uint8_t> message)
{
	const std::optional<Match> match = ReadInvitation(message);
	if (!match)
	{
		if (!message.empty() && message[0] == InvitationType)
		{
			Notice_Show("Invitation", "Not sent", "Friends can only be invited to a match over the internet, not to one on a LAN.");
		}
		return false;
	}
	const std::lock_guard<std::mutex> hold(lock);
	const auto person = std::find_if(friends.begin(), friends.end(), [&name](const OnlineFriend &entry)
		{ return entry.name == name; });
	if (person == friends.end() || person->state != FriendState::Online)
	{
		return false;
	}
	Errand errand;
	errand.request = OnlineRequest::Invite;
	errand.account = person->account;
	errand.match = *match;
	errand.result = [name](const std::string &problem, bool)
	{
		if (!problem.empty())
		{
			Notice_Show("Invitation", name + " did not get it", problem);
		}
	};
	errands.push_back(std::move(errand));
	Wake();
	return true;
}

// Until the time has come, somebody has an errand, or somebody signs in: before is the sign-in that the last connection
// was for. Returns the one that the next connection is for.
uint32_t
Friends::WaitToConnect(const Clock::time_point end, const uint32_t before)
{
	while (true)
	{
		{
			const std::lock_guard<std::mutex> hold(lock);
			if (isSignedIn && (!errands.empty() || signIn != before || Clock::now() >= end))
			{
				return signIn;
			}
		}
		const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(end - Clock::now()).count();
		pollfd entry = {wakeHandle, POLLIN, 0};
		poll(&entry, 1, left > 0 ? static_cast<int>(left) : -1); // -1: nobody is signed in, so only a wake can change something
		ClearWake();
	}
}

void
Friends::Run()
{
	// As in mnc_online_account.cpp: a connection that breaks is no reason to end the game.
	sigset_t brokenPipe;
	sigemptyset(&brokenPipe);
	sigaddset(&brokenPipe, SIGPIPE);
	pthread_sigmask(SIG_BLOCK, &brokenPipe, nullptr);

	std::minstd_rand random(std::random_device{}());
	std::chrono::seconds retry = FirstRetry;
	Clock::time_point next = Clock::now();
	uint32_t thisSignIn = 0;
	while (true)
	{
		thisSignIn = WaitToConnect(next, thisSignIn);
		const Clock::time_point start = Clock::now();
		const std::string problem = Serve(thisSignIn);
		if (!problem.empty())
		{
			fprintf(stderr, "[mnc online] no connection to the friends: %s\n", problem.c_str());
		}
		TakeList({}, true, false);
		std::deque<Errand> failed;
		{
			const std::lock_guard<std::mutex> hold(lock);
			failed.swap(errands);
		}
		for (const Errand &errand : failed)
		{
			if (errand.result)
			{
				errand.result(problem.empty() ? ServerGone : problem, false);
			}
		}
		// After a restart of the server not everybody comes in the same second.
		retry = Clock::now() - start > GoodTime ? FirstRetry : retry;
		const std::chrono::milliseconds most = retry;
		next = Clock::now() + most + std::chrono::milliseconds(random() % static_cast<uint32_t>(most.count()));
		retry = std::min(retry * 2, LastRetry);
	}
}

// Sends what there is to do. False when the connection is broken.
bool
Friends::SendErrands(OnlineLink &link, std::deque<Errand> &sent)
{
	std::deque<Errand> added;
	{
		const std::lock_guard<std::mutex> hold(lock);
		added.swap(errands);
	}
	bool goesOn = true;
	for (Errand &errand : added)
	{
		OnlineMessage message(errand.request);
		switch (errand.request)
		{
			case OnlineRequest::AskFriend:
				message.AddText(errand.name);
				break;
			case OnlineRequest::AnswerFriend:
				message.AddNumber(errand.account);
				message.AddByte(errand.accepts ? 1 : 0);
				break;
			case OnlineRequest::RemoveFriend:
				message.AddNumber(errand.account);
				break;
			case OnlineRequest::Invite:
				message.AddNumber(errand.account);
				message.AddNumber(static_cast<uint32_t>(errand.match.number >> 32));
				message.AddNumber(static_cast<uint32_t>(errand.match.number));
				for (const uint8_t byte : errand.match.host)
				{
					message.AddByte(byte);
				}
				break;
			default: // StillHere has no values
				break;
		}
		errand.sent = Clock::now();
		goesOn = goesOn && link.Send(message);
		sent.push_back(std::move(errand));
	}
	return goesOn;
}

// One connection, from its beginning to its end. The result is why it ended, empty when the sign-in did.
std::string
Friends::Serve(const uint32_t thisSignIn)
{
	OnlineLogin login;
	if (!OnlineAccount_Login(login))
	{
		return {};
	}
	OnlineLink link;
	std::string problem = link.Open(*OnlineServer_Get());
	if (!problem.empty())
	{
		return problem;
	}
	OnlineMessage hello(OnlineRequest::OpenFriends);
	hello.AddBytes(login.token);
	if (!link.Send(hello))
	{
		return ServerGone;
	}

	std::deque<Errand> sent; // what the server has not answered yet, in order
	bool hasList = false;
	Clock::time_point nextSign = Clock::now() + StillHereTime;
	while (problem.empty())
	{
		{
			const std::lock_guard<std::mutex> hold(lock);
			if (!isSignedIn || signIn != thisSignIn)
			{
				break;
			}
			if (Clock::now() >= nextSign)
			{
				errands.emplace_back(); // StillHere
				nextSign = Clock::now() + StillHereTime;
			}
		}
		const bool isSilent = !sent.empty() && Clock::now() - sent.front().sent > StillHereTime;
		if (isSilent || !SendErrands(link, sent))
		{
			problem = ServerGone;
			break;
		}
		const OnlineWait wait = link.Wait(wakeHandle, nextSign);
		if (wait != OnlineWait::Input)
		{
			ClearWake();
			continue;
		}
		OnlineAnswer answer;
		if (!link.Receive(answer))
		{
			problem = ServerGone;
			break;
		}
		bool makesSense = true;
		std::string trouble;
		switch (answer.Type())
		{
			case OnlineReply::Friends:
				makesSense = TakeFriends(answer, !hasList);
				hasList = true;
				continue;
			case OnlineReply::Invitation:
				makesSense = TakeInvitation(answer);
				continue;
			case OnlineReply::Done:
				makesSense = !sent.empty();
				break;
			case OnlineReply::Error:
			{
				uint8_t number = 0;
				makesSense = answer.ReadByte(number);
				const auto error = static_cast<OnlineError>(number);
				trouble = OnlineServer_Sentence(error);
				if (error == OnlineError::NotSignedIn || error == OnlineError::Banned)
				{
					OnlineAccount_SignInEnded(login);
					problem = trouble;
				}
				else if (sent.empty())
				{
					problem = trouble; // it does not want this connection
				}
				break;
			}
			default:
				makesSense = false;
				break;
		}
		if (!makesSense)
		{
			problem = OnlineServer_Sentence(OnlineError::BadMessage);
		}
		else if (!sent.empty())
		{
			if (sent.front().result)
			{
				sent.front().result(trouble, false);
			}
			sent.pop_front();
		}
	}
	for (const Errand &errand : sent)
	{
		if (errand.result)
		{
			errand.result(problem.empty() ? ServerGone : problem, false);
		}
	}
	return problem;
}

// A name as the server's rules allow it. It goes to the game and on the screen, so we look ourselves.
bool
IsName(const std::span<const uint8_t> text)
{
	return !text.empty() && text.size() <= 16 &&
		   std::all_of(text.begin(), text.end(), [](const uint8_t letter)
			   { return letter > ' ' && letter <= '~'; });
}

bool
Friends::TakeFriends(OnlineAnswer &answer, const bool isFirst)
{
	// The server's word for how two players stand to each other.
	enum class Friendship : uint8_t
	{
		Friends,
		Asked,
		AsksMe
	};
	uint8_t count = 0;
	if (!answer.ReadByte(count))
	{
		return false;
	}
	std::vector<OnlineFriend> list;
	for (int i = 0; i < count; i++)
	{
		OnlineFriend person;
		uint8_t friendship = 0;
		uint8_t isOnline = 0;
		std::span<const uint8_t> name;
		if (!answer.ReadNumber(person.account) || !answer.ReadByte(friendship) || !answer.ReadByte(isOnline) || !answer.ReadText(name) ||
			!IsName(name) || friendship > static_cast<uint8_t>(Friendship::AsksMe))
		{
			return false;
		}
		person.name.assign(name.begin(), name.end());
		switch (static_cast<Friendship>(friendship))
		{
			case Friendship::Friends:
				person.state = isOnline != 0 ? FriendState::Online : FriendState::Offline;
				break;
			case Friendship::Asked:
				person.state = FriendState::Asked;
				break;
			case Friendship::AsksMe:
				person.state = FriendState::AsksMe;
				break;
		}
		list.push_back(std::move(person));
	}
	std::sort(list.begin(), list.end(), [](const OnlineFriend &first, const OnlineFriend &second)
		{ return std::tie(first.state, first.name) < std::tie(second.state, second.name); });
	TakeList(list, isFirst, true);
	return true;
}

// Tells the player what is new about somebody. isFirst: with the first list of a connection nobody has just come online.
void
Friends::TellPlayer(const OnlineFriend &person, const OnlineFriend *const before, const bool isFirst)
{
	if (person.state == FriendState::AsksMe)
	{
		if (questionNotices.insert(person.account).second)
		{
			Notice_Show("Friend request", person.name, "Answer in the pause menu: SETTINGS, ONLINE ACCOUNT, FRIENDS.");
		}
		return;
	}
	questionNotices.erase(person.account);
	if (person.state == FriendState::Asked || isFirst)
	{
		return;
	}
	if (before != nullptr && before->state == FriendState::Asked)
	{
		Notice_Show("Friend request", person.name + " said yes", "");
	}
	else if (before != nullptr && before->state == FriendState::Offline && person.state == FriendState::Online)
	{
		const auto known = onlineNotices.find(person.account);
		if (known == onlineNotices.end() || Clock::now() - known->second > OnlineNoticeTime)
		{
			onlineNotices[person.account] = Clock::now();
			Notice_Show("Friends", person.name + " is online", "");
		}
	}
}

// Puts a new list in place of the one before, and tells the game and the player what is different.
void
Friends::TakeList(const std::vector<OnlineFriend> &list, const bool isFirst, const bool isFromServer)
{
	std::vector<OnlineFriend> before;
	{
		const std::lock_guard<std::mutex> hold(lock);
		before = friends;
		if (friends != list || areKnown != isFromServer)
		{
			changes++;
		}
		friends = list;
		areKnown = isFromServer;
		// The game knows friends by their names. Those who are gone come first, in case a new one has the same name.
		for (const OnlineFriend &person : before)
		{
			const OnlineFriend *const now = FindFriend(list, person.account);
			if (IsFriend(person.state) && (now == nullptr || !IsFriend(now->state)))
			{
				np_friends_post(NP_FRIENDS_REMOVED, 0, person.name.c_str(), nullptr, 0);
			}
		}
		for (const OnlineFriend &person : list)
		{
			const OnlineFriend *const known = FindFriend(before, person.account);
			if (known == nullptr || known->state != person.state)
			{
				TellGameAbout(person);
			}
		}
	}
	for (const OnlineFriend &person : list)
	{
		TellPlayer(person, FindFriend(before, person.account), isFirst);
	}
}

bool
Friends::TakeInvitation(OnlineAnswer &answer)
{
	uint32_t account = 0;
	std::span<const uint8_t> name;
	uint32_t high = 0;
	uint32_t low = 0;
	Match match;
	if (!answer.ReadNumber(account) || !answer.ReadText(name) || !IsName(name) || !answer.ReadNumber(high) || !answer.ReadNumber(low))
	{
		return false;
	}
	match.number = static_cast<uint64_t>(high) << 32 | low;
	for (uint8_t &byte : match.host)
	{
		if (!answer.ReadByte(byte))
		{
			return false;
		}
	}
	if (!IsInNetwork(match.host))
	{
		return false;
	}
	const std::string sender(name.begin(), name.end());
	const std::vector<uint8_t> message = WriteInvitation(match, sender + " invites you to a match.");
	if (np_friends_post(NP_FRIENDS_MESSAGE, 0, sender.c_str(), message.data(), static_cast<uint32_t>(message.size())) != 0)
	{
		Notice_Show("Invitation", sender + " invites you", "Accept it in FRIENDS LIST, INVITATIONS: in the pause menu, or under MODES, ONLINE, COMMUNITY.");
	}
	return true;
}

// ---- what the game asks for (np_friends.h) ----

void
GameListens()
{
	AllFriends().TellGame();
}

int
GameSends(const char *const name, const uint8_t *const data, const uint32_t size)
{
	return AllFriends().Invite(name, {data, size}) ? 1 : 0;
}

// The lobby has an entry for it, on a player's name.
int
GameAdds(const char *const name)
{
	Errand errand;
	errand.request = OnlineRequest::AskFriend;
	errand.name = name;
	errand.result = [asked = std::string(name)](const std::string &problem, bool)
	{
		np_friends_post(NP_FRIENDS_ADD_RESULT, problem.empty() ? 0 : -1, asked.c_str(), nullptr, 0);
		Notice_Show("Friend request", problem.empty() ? "Sent to " + asked : asked + " did not get it", problem);
	};
	AllFriends().Do(std::move(errand));
	return 1;
}

constexpr NpFriendsRequests GameRequests = {GameListens, nullptr, GameSends, GameAdds};

} // namespace

std::vector<OnlineFriend>
OnlineFriends_List()
{
	return AllFriends().List();
}

bool
OnlineFriends_AreKnown()
{
	return AllFriends().AreKnown();
}

uint32_t
OnlineFriends_Changes()
{
	return AllFriends().Changes();
}

void
OnlineFriends_Ask(const std::string &name, OnlineResult result)
{
	Errand errand;
	errand.request = OnlineRequest::AskFriend;
	errand.name = name;
	errand.result = std::move(result);
	AllFriends().Do(std::move(errand));
}

void
OnlineFriends_Answer(const uint32_t account, const bool accepts)
{
	Errand errand;
	errand.request = OnlineRequest::AnswerFriend;
	errand.account = account;
	errand.accepts = accepts;
	errand.result = [](const std::string &problem, bool)
	{
		if (!problem.empty())
		{
			Notice_Show("Friends", "That did not work", problem);
		}
	};
	AllFriends().Do(std::move(errand));
}

void
OnlineFriends_Remove(const uint32_t account)
{
	Errand errand;
	errand.request = OnlineRequest::RemoveFriend;
	errand.account = account;
	errand.result = [](const std::string &problem, bool)
	{
		if (!problem.empty())
		{
			Notice_Show("Friends", "That did not work", problem);
		}
	};
	AllFriends().Do(std::move(errand));
}

void
OnlineFriends_Enter()
{
	np_friends_set_requests(&GameRequests);
	AllFriends().SetSignedIn(true);
}

void
OnlineFriends_Leave()
{
	AllFriends().SetSignedIn(false);
}
