// mnc: online play, the connection to our own server.
//
// The game's online services were run by GameSpy and are gone. A server of ours takes their place, and everything the
// port says to it goes through a connection of this kind: TLS 1.3, to a server whose key we know. The accounts
// (mnc_online_account.cpp) and the game's own connections (mnc_online_streams.cpp) are built on it.
//
// A message is two bytes of length (big endian, counts what follows), one byte of type and the values. A text is one
// byte of length and its bytes, numbers are big endian. A connection starts with messages. After OpenStream it belongs
// to one of the game's connections and carries that one's bytes as they are.

#ifndef MNC_ONLINE_SERVER_H
#define MNC_ONLINE_SERVER_H

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

struct ssl_st;

// Where our server is, and how to know that it is ours.
struct OnlineServer
{
	std::array<uint8_t, 4> address{};
	uint16_t port = 36200;
	std::string addressText;
	std::string keyFingerprint; // SHA-256 of its public key, 64 hex digits in small letters
};

// The server that the player has set, from $XDG_CONFIG_HOME/mnc-la-ps3recomp/online.cfg (~/.config without that variable), with
// "server", "port" and "key" lines, or from MNC_ONLINE_SERVER=address[:port] and MNC_ONLINE_KEY. Null when there is
// none: then the port has no online accounts at all. Read once.
const OnlineServer *OnlineServer_Get();

// The folder of the port's settings. Empty when neither variable is set.
std::string OnlineServer_SettingsFolder();

// 32 random bytes that stand for something: a sign-in, or a ticket for the game's own login.
using OnlineSecret = std::array<uint8_t, 32>;

// A short text that must not stay in memory: it has a fixed place and is wiped at the end.
class SecretText
{
  public:
	static constexpr size_t MaximumSize = 128;

	SecretText() = default;
	~SecretText();
	SecretText(const SecretText &other) = default;
	SecretText &operator=(const SecretText &other) = default;

	bool Add(char character); // false when it is full
	void RemoveLast();
	void Clear();

	std::string_view
	Text() const
	{
		return {characters.data(), size};
	}

  private:
	std::array<char, MaximumSize> characters{};
	size_t size = 0;
};

enum class OnlineRequest : uint8_t
{
	SignUp = 1, // name, password
	SignIn = 2, // name, password
	Resume = 3, // token
	SignOut = 4, // token
	Ticket = 5, // token
	OpenStream = 6, // token, 2 bytes port of the game's service, the game's key for the match list (else empty)
	ChangePassword = 7, // name, old password, new password
	JoinNetwork = 8, // token
	OpenFriends = 9, // token. The connection then stays, for the requests below, and brings Friends and Invitation
	StillHere = 10, // nothing
	AskFriend = 11, // name
	AnswerFriend = 12, // 4 bytes account, 1 byte: 1 = yes, 0 = no
	RemoveFriend = 13, // 4 bytes account
	Invite = 14 // 4 bytes account, 8 bytes number of the match, 4 bytes its host's address
};

enum class OnlineReply : uint8_t
{
	SignedIn = 128, // token (empty after Resume), 4 bytes account, name, modulus and exponent of the server's key
	Done = 129,
	Error = 130, // 1 byte OnlineError
	Ticket = 131, // ticket, 4 bytes of seconds that it is good for
	Network = 132, // 4 bytes address inside the players' network, 2 bytes UDP port, session (8 bytes), key to the server, key back
	Friends = 133, // 1 byte count, and for each: 4 bytes account, 1 byte Friendship, 1 byte: 1 = online, name
	Invitation = 134 // 4 bytes account, name, 8 bytes number of the match, 4 bytes its host's address
};

enum class OnlineError : uint8_t
{
	BadMessage = 1,
	WrongLogin = 2,
	NameTaken = 3,
	NameNotAllowed = 4,
	PasswordNotAllowed = 5,
	TooManyTries = 6,
	NotSignedIn = 7,
	ServerFailure = 8,
	Banned = 9,
	NoSuchPlayer = 10,
	ListFull = 11,
	PlayerBusy = 12, // has too many questions to answer
	NotOnline = 13,
	NotInMatch = 14 // who invites is not in that match, or it is not one of the server's
};

// The error as a sentence for the player.
std::string OnlineServer_Sentence(OnlineError error);

// A message on its way out. Wiped at the end, since most of them have a password or a token in them.
class OnlineMessage
{
  public:
	explicit OnlineMessage(OnlineRequest type);
	~OnlineMessage();
	OnlineMessage(const OnlineMessage &) = delete;
	OnlineMessage &operator=(const OnlineMessage &) = delete;

	void AddText(std::string_view text); // at most 255 bytes
	void AddBytes(std::span<const uint8_t> bytes); // the same
	void AddPort(uint16_t port);
	void AddNumber(uint32_t number);
	void AddByte(uint8_t byte);

	// The whole message, with its length filled in.
	std::span<const uint8_t> Finish();

  private:
	std::array<uint8_t, 1024> bytes{};
	size_t size = 0;
};

// A message that came in, read from front to back and never past its end. Wiped at the end.
class OnlineAnswer
{
  public:
	OnlineAnswer() = default;
	~OnlineAnswer();
	OnlineAnswer(const OnlineAnswer &) = delete;
	OnlineAnswer &operator=(const OnlineAnswer &) = delete;

	OnlineReply
	Type() const
	{
		return static_cast<OnlineReply>(size > 0 ? bytes[0] : 0);
	}
	bool ReadText(std::span<const uint8_t> &text); // points into the message
	bool ReadSecret(OnlineSecret &secret);
	bool ReadNumber(uint32_t &number);
	bool ReadPort(uint16_t &port);
	bool ReadByte(uint8_t &byte);

  private:
	friend class OnlineLink;

	std::array<uint8_t, 4096> bytes{}; // the list of friends is the longest
	size_t size = 0;
	size_t place = 1; // behind the type
};

// How a wait for the server or for something else ended.
enum class OnlineWait
{
	Input, // there is something to read, or the connection has ended
	Woken,
	TimeIsUp
};

// One connection to the server. For one thread, which should not be one of the game's: everything here waits.
class OnlineLink
{
  public:
	using Clock = std::chrono::steady_clock;

	OnlineLink() = default;
	~OnlineLink();
	OnlineLink(const OnlineLink &) = delete;
	OnlineLink &operator=(const OnlineLink &) = delete;

	// Connects and makes sure that the other side is our server, before anything is said. The result is empty, or why
	// it did not work, as a sentence for the player.
	std::string Open(const OnlineServer &server);

	// Sends a message and waits for the answer. False when the connection breaks or the answer makes no sense.
	bool Ask(OnlineMessage &message, OnlineAnswer &answer);

	// The two halves of it, for a connection on which the server says something without being asked. Receive waits for
	// a message that has begun to come in, which Wait tells: until there is one, or wakeHandle can be read from.
	bool Send(OnlineMessage &message);
	bool Receive(OnlineAnswer &answer);
	OnlineWait Wait(int wakeHandle, Clock::time_point end) const;

	// Carries bytes between the server and a socket until one of them ends. For after OpenStream.
	void Carry(int gameSocket);

  private:
	bool Connect(const OnlineServer &server, Clock::time_point end);
	bool Handshake(Clock::time_point end);
	bool IsOurServer(const OnlineServer &server) const;
	// Waits until OpenSSL can go on after it gave result. False when it cannot.
	bool WaitFor(int result, Clock::time_point end);
	bool ReadAll(std::span<uint8_t> data, Clock::time_point end);
	bool WriteAll(std::span<const uint8_t> data, Clock::time_point end);

	int connection = -1;
	ssl_st *tls = nullptr;
};

// Bytes as hex digits in small letters.
std::string HexOf(std::span<const uint8_t> bytes);

#endif // MNC_ONLINE_SERVER_H
