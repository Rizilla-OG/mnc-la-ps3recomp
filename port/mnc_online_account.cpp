// mnc: online play, the player's account at our server.
//
// What it takes the place of. On the console the player was signed in to PSN, and the game asked PSN for a ticket: a
// proof for GameSpy of who the player is. Here the player signs in to our server, from the pause menu
// (mnc_sign_in_form.cpp). The runtime then tells the game that the console is signed in under the account's name
// (np_account.h), and gets the game's ticket from our server.
//
// What is kept on this PC. Never the password, only a token: 32 random bytes from the server that stand for the sign-in.
// It is in $XDG_CONFIG_HOME/mnc-la-ps3recomp/online_account (~/.config without that variable), which only the player can read, and
// it goes to no other server than the one that gave it out. The server forgets it when the player signs out, and after
// 90 days. With a token there, the port signs in by itself at the start, and tries again later when the server does not
// answer.
//
// Everything that talks to the server runs on one thread of its own, one thing after the other. It starts with the
// game's first frame, and only when the player has set a server (mnc_online_server.h): without one this file does
// nothing.

#include "mnc_online_account.h"

#include "mnc_frame_hooks.h"
#include "mnc_online_friends.h"
#include "mnc_online_network.h"

#include <np_account.h>

#include <openssl/crypto.h>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>

namespace
{

using Clock = std::chrono::steady_clock;

// How long to wait before the next try to reach the server at the start: from the first to the second, doubled each time.
constexpr std::chrono::seconds FirstRetry{15};
constexpr std::chrono::seconds LastRetry{300};

constexpr const char *NoSense = "The server's answer makes no sense. Is this version of the game too old?";

// ---- the token's file ----

// The file with the token: the fingerprint of the server that it is for, a space, the token in hex.
std::string
TokenFile()
{
	const std::string folder = OnlineServer_SettingsFolder();
	return folder.empty() ? folder : folder + "/online_account";
}

constexpr size_t FingerprintDigits = 64;
constexpr size_t TokenDigits = 2 * std::tuple_size_v<OnlineSecret>;

// The value of a hex digit in small letters, -1 for anything else.
int
DigitValue(const char digit)
{
	return digit >= '0' && digit <= '9' ? digit - '0' : digit >= 'a' && digit <= 'f' ? digit - 'a' + 10
																					 : -1;
}

// Reads the token for this server. False when there is none.
bool
LoadToken(const OnlineServer &server, OnlineSecret &token)
{
	const int file = open(TokenFile().c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	if (file < 0)
	{
		return false;
	}
	fchmod(file, S_IRUSR | S_IWUSR); // in case somebody has opened it up
	std::array<char, FingerprintDigits + 1 + TokenDigits> text{};
	const bool complete = read(file, text.data(), text.size()) == static_cast<ssize_t>(text.size());
	close(file);
	bool good = complete && std::string_view(text.data(), FingerprintDigits) == server.keyFingerprint;
	for (size_t i = 0; good && i < token.size(); i++)
	{
		const char *const digits = &text[FingerprintDigits + 1 + 2 * i];
		const int high = DigitValue(digits[0]);
		const int low = DigitValue(digits[1]);
		good = high >= 0 && low >= 0;
		token[i] = good ? static_cast<uint8_t>(high << 4 | low) : 0;
	}
	OPENSSL_cleanse(text.data(), text.size());
	return good;
}

// Keeps the token, in place of the one before. A file that cannot be written costs the player a sign-in at the next
// start, nothing else.
void
SaveToken(const OnlineServer &server, const OnlineSecret &token)
{
	const std::string path = TokenFile();
	if (path.empty())
	{
		return;
	}
	std::error_code failed;
	std::filesystem::create_directories(std::filesystem::path(path).parent_path(), failed);
	const std::string newPath = path + ".new";
	unlink(newPath.c_str());
	const int file = open(newPath.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, S_IRUSR | S_IWUSR);
	std::string text = server.keyFingerprint + " " + HexOf(token) + "\n";
	const bool written = file >= 0 && write(file, text.data(), text.size()) == static_cast<ssize_t>(text.size()) && fsync(file) == 0;
	OPENSSL_cleanse(text.data(), text.size());
	if (file >= 0)
	{
		close(file);
	}
	if (!written || rename(newPath.c_str(), path.c_str()) != 0)
	{
		unlink(newPath.c_str());
		fprintf(stderr, "[mnc online] the sign-in could not be kept in %s\n", path.c_str());
	}
}

void
ForgetToken()
{
	unlink(TokenFile().c_str());
}

// ---- the account ----

// How a question to the server ended.
struct Outcome
{
	std::string problem; // empty = it worked
	std::optional<OnlineError> error; // what the server said, if it said anything
};

// Opens a connection, asks one thing and checks that the answer is of the expected type.
Outcome
AskServer(const OnlineServer &server, OnlineMessage &message, const OnlineReply expected, OnlineAnswer &answer)
{
	OnlineLink link;
	std::string problem = link.Open(server);
	if (!problem.empty())
	{
		return {std::move(problem), std::nullopt};
	}
	if (!link.Ask(message, answer))
	{
		return {"The connection to the server broke.", std::nullopt};
	}
	uint8_t error = 0;
	if (answer.Type() == OnlineReply::Error && answer.ReadByte(error))
	{
		return {OnlineServer_Sentence(static_cast<OnlineError>(error)), static_cast<OnlineError>(error)};
	}
	return {answer.Type() == expected ? "" : NoSense, std::nullopt};
}

// The runtime calls it on the game's thread when the game asks for a ticket.
void RequestTicket();

class OnlineAccount
{
  public:
	// Starts the thread, once. Not before the game runs: it may still set variables of the environment until then.
	void Start();

	OnlineStatus Status();
	bool Login(OnlineLogin &wanted);

	// Has the thread do something, after what it has to do already. first: before that.
	void Do(std::function<void()> job, bool first = false);

	// These run on the thread.
	Outcome EnterWithPassword(OnlineRequest request, const std::string &name, const SecretText &password);
	Outcome ChangePassword(const SecretText &oldPassword, const SecretText &newPassword);
	void Leave();
	void FetchTicket();
	void JoinNetwork();
	void EndSignIn(const OnlineSecret &token);

  private:
	[[noreturn]] void Run();
	void Resume();
	Outcome Enter(OnlineMessage &message, const OnlineSecret *knownToken);
	void Forget();
	void SetState(OnlineState newState, const std::string &newName);

	std::mutex lock;
	std::condition_variable added;
	std::deque<std::function<void()>> jobs;
	bool running = false;
	OnlineStatus status;
	OnlineLogin login;

	// Only for the thread.
	std::optional<Clock::time_point> resumeAt;
	std::chrono::seconds nextRetry = FirstRetry;
};

void
OnlineAccount::Start()
{
	const std::lock_guard<std::mutex> hold(lock);
	if (running || OnlineServer_Get() == nullptr)
	{
		return;
	}
	running = true;
	status.state = OnlineState::SignedOut;
	OnlineSecret token{};
	if (LoadToken(*OnlineServer_Get(), token))
	{
		status.state = OnlineState::Trying;
		login.token = token;
		resumeAt = Clock::now();
	}
	OPENSSL_cleanse(token.data(), token.size());
	status.changes++;
	std::thread(&OnlineAccount::Run, this).detach();
}

OnlineStatus
OnlineAccount::Status()
{
	const std::lock_guard<std::mutex> hold(lock);
	return status;
}

bool
OnlineAccount::Login(OnlineLogin &wanted)
{
	const std::lock_guard<std::mutex> hold(lock);
	if (status.state != OnlineState::SignedIn)
	{
		return false;
	}
	wanted = login;
	return true;
}

void
OnlineAccount::Do(std::function<void()> job, const bool first)
{
	const std::lock_guard<std::mutex> hold(lock);
	if (first)
	{
		jobs.push_front(std::move(job));
	}
	else
	{
		jobs.push_back(std::move(job));
	}
	added.notify_one();
}

void
OnlineAccount::SetState(const OnlineState newState, const std::string &newName)
{
	const std::lock_guard<std::mutex> hold(lock);
	status.state = newState;
	status.name = newName;
	status.changes++;
}

void
OnlineAccount::Run()
{
	// A server that goes away in the middle of a sentence must not end the game. This only counts for this thread.
	sigset_t brokenPipe;
	sigemptyset(&brokenPipe);
	sigaddset(&brokenPipe, SIGPIPE);
	pthread_sigmask(SIG_BLOCK, &brokenPipe, nullptr);

	np_account_set_ticket_source(RequestTicket);
	std::unique_lock<std::mutex> hold(lock);
	while (true)
	{
		const auto hasJob = [this]
		{ return !jobs.empty(); };
		if (resumeAt)
		{
			added.wait_until(hold, *resumeAt, hasJob);
		}
		else
		{
			added.wait(hold, hasJob);
		}
		std::function<void()> job = [this]
		{ Resume(); };
		if (hasJob())
		{
			job = std::move(jobs.front());
			jobs.pop_front();
		}
		hold.unlock();
		job();
		job = nullptr; // it may hold a password
		hold.lock();
	}
}

// Gets the player into the players' network. Without it the player is signed in all the same, but cannot play with others.
std::optional<OnlineError>
EnterNetwork(const OnlineServer &server, const OnlineSecret &token)
{
	OnlineMessage message(OnlineRequest::JoinNetwork);
	message.AddBytes(token);
	OnlineAnswer answer;
	Outcome outcome = AskServer(server, message, OnlineReply::Network, answer);
	NetworkAccess access;
	uint32_t address = 0;
	std::span<const uint8_t> session;
	if (outcome.problem.empty() &&
		(!answer.ReadNumber(address) || !answer.ReadPort(access.port) || !answer.ReadText(session) ||
			session.size() != access.session.size() || !answer.ReadSecret(access.keyToServer) || !answer.ReadSecret(access.keyToPlayer)))
	{
		outcome.problem = NoSense;
	}
	if (!outcome.problem.empty())
	{
		fprintf(stderr, "[mnc online] not in the players' network: %s\n", outcome.problem.c_str());
		return outcome.error;
	}
	access.address = {static_cast<uint8_t>(address >> 24), static_cast<uint8_t>(address >> 16),
		static_cast<uint8_t>(address >> 8), static_cast<uint8_t>(address)};
	std::copy(session.begin(), session.end(), access.session.begin());
	OnlineNetwork_Enter(access);
	return std::nullopt;
}

// Asks for a sign-in and takes it over. knownToken is the token that the player has already, null when a new one has to
// come with the answer.
Outcome
OnlineAccount::Enter(OnlineMessage &message, const OnlineSecret *const knownToken)
{
	const OnlineServer &server = *OnlineServer_Get();
	OnlineAnswer answer;
	Outcome outcome = AskServer(server, message, OnlineReply::SignedIn, answer);
	if (!outcome.problem.empty())
	{
		return outcome;
	}
	std::span<const uint8_t> token;
	uint32_t account = 0;
	std::span<const uint8_t> name;
	std::span<const uint8_t> modulus;
	std::span<const uint8_t> exponent;
	OnlineLogin entered;
	if (!answer.ReadText(token) || !answer.ReadNumber(account) || !answer.ReadText(name) || !answer.ReadText(modulus) ||
		!answer.ReadText(exponent) || name.empty() || name.size() > 16 ||
		(knownToken == nullptr && token.size() != entered.token.size()))
	{
		return {NoSense, std::nullopt};
	}
	if (knownToken == nullptr)
	{
		std::copy(token.begin(), token.end(), entered.token.begin());
		SaveToken(server, entered.token);
	}
	else
	{
		entered.token = *knownToken;
	}
	EnterNetwork(server, entered.token); // before the game hears of the sign-in and asks for its own address
	entered.keyModulus.assign(modulus.begin(), modulus.end());
	entered.keyExponent.assign(exponent.begin(), exponent.end());
	const std::string accountName(name.begin(), name.end());
	{
		const std::lock_guard<std::mutex> hold(lock);
		login = entered;
	}
	resumeAt.reset();
	nextRetry = FirstRetry;
	SetState(OnlineState::SignedIn, accountName);
	np_account_sign_in(accountName.c_str(), account);
	OnlineFriends_Enter();
	printf("[mnc online] signed in\n");
	return {};
}

Outcome
OnlineAccount::EnterWithPassword(const OnlineRequest request, const std::string &name, const SecretText &password)
{
	OnlineMessage message(request);
	message.AddText(name);
	message.AddText(password.Text());
	return Enter(message, nullptr);
}

Outcome
OnlineAccount::ChangePassword(const SecretText &oldPassword, const SecretText &newPassword)
{
	OnlineMessage message(OnlineRequest::ChangePassword);
	message.AddText(Status().name);
	message.AddText(oldPassword.Text());
	message.AddText(newPassword.Text());
	return Enter(message, nullptr); // all tokens have ended with the old password, a new one comes with the answer
}

// The end of a sign-in on this PC.
void
OnlineAccount::Forget()
{
	{
		const std::lock_guard<std::mutex> hold(lock);
		login = OnlineLogin();
	}
	OnlineNetwork_Leave();
	OnlineFriends_Leave();
	resumeAt.reset();
	ForgetToken();
	SetState(OnlineState::SignedOut, {});
	np_account_sign_out();
}

// Signs in with the token of the last time.
void
OnlineAccount::Resume()
{
	OnlineSecret token{};
	{
		const std::lock_guard<std::mutex> hold(lock);
		token = login.token;
	}
	OnlineMessage message(OnlineRequest::Resume);
	message.AddBytes(token);
	const Outcome outcome = Enter(message, &token);
	OPENSSL_cleanse(token.data(), token.size());
	if (outcome.problem.empty())
	{
		return;
	}
	fprintf(stderr, "[mnc online] no sign-in: %s\n", outcome.problem.c_str());
	if (outcome.error == OnlineError::NotSignedIn || outcome.error == OnlineError::Banned)
	{
		Forget();
		return;
	}
	resumeAt = Clock::now() + nextRetry;
	nextRetry = std::min(nextRetry * 2, LastRetry);
}

void
OnlineAccount::Leave()
{
	OnlineSecret token{};
	{
		const std::lock_guard<std::mutex> hold(lock);
		token = login.token;
	}
	Forget();

	// The server's copy ends too, so that a token that somebody has copied is worth nothing. When the server cannot be
	// reached it ends by itself later.
	OnlineMessage message(OnlineRequest::SignOut);
	message.AddBytes(token);
	OPENSSL_cleanse(token.data(), token.size());
	OnlineAnswer answer;
	const Outcome outcome = AskServer(*OnlineServer_Get(), message, OnlineReply::Done, answer);
	printf("[mnc online] signed out%s%s\n", outcome.problem.empty() ? "" : ", but the server does not know: ", outcome.problem.c_str());
}

void
OnlineAccount::FetchTicket()
{
	OnlineLogin current;
	OnlineSecret ticket{};
	uint32_t seconds = 0;
	Outcome outcome = {"Nobody is signed in.", std::nullopt};
	if (Login(current))
	{
		OnlineMessage message(OnlineRequest::Ticket);
		message.AddBytes(current.token);
		OnlineAnswer answer;
		outcome = AskServer(*OnlineServer_Get(), message, OnlineReply::Ticket, answer);
		if (outcome.problem.empty() && (!answer.ReadSecret(ticket) || !answer.ReadNumber(seconds)))
		{
			outcome.problem = NoSense;
		}
	}
	if (outcome.error == OnlineError::NotSignedIn || outcome.error == OnlineError::Banned)
	{
		Forget(); // the token has ended on the server: another PC changed the password, or it was too old
	}
	if (outcome.problem.empty())
	{
		np_account_give_ticket(ticket.data(), static_cast<uint32_t>(ticket.size()), seconds);
	}
	else
	{
		fprintf(stderr, "[mnc online] no ticket for the game: %s\n", outcome.problem.c_str());
		np_account_give_ticket(nullptr, 0, 0);
	}
	OPENSSL_cleanse(ticket.data(), ticket.size());
}

void
OnlineAccount::JoinNetwork()
{
	OnlineLogin current;
	if (!Login(current))
	{
		return;
	}
	const std::optional<OnlineError> error = EnterNetwork(*OnlineServer_Get(), current.token);
	if (error == OnlineError::NotSignedIn || error == OnlineError::Banned)
	{
		Forget(); // the token has ended on the server, as in FetchTicket
	}
}

void
OnlineAccount::EndSignIn(const OnlineSecret &token)
{
	OnlineLogin current;
	if (Login(current) && current.token == token) // else there is a new one already
	{
		Forget();
	}
}

// Tells the one who asked how it went.
void
Report(const Outcome &outcome, const OnlineResult &result)
{
	result(outcome.problem, outcome.error == OnlineError::WrongLogin);
}

// The one account. Never freed: its thread uses it until the process ends.
OnlineAccount &
Account()
{
	static OnlineAccount *const account = new OnlineAccount;
	return *account;
}

void
RequestTicket()
{
	Account().Do([]
		{ Account().FetchTicket(); }, true);
}

// With the game's first frame. Costs a look at a flag in the ones after it.
void
StartWithTheGame(const ppu_context *)
{
	static bool started = false;
	if (!started)
	{
		started = true;
		Account().Start();
	}
}

// Static initialisation runs before main(), so the hook is there for the first frame.
[[maybe_unused]] const bool startAdded = AddFrameHook(StartWithTheGame);

} // namespace

OnlineLogin::~OnlineLogin()
{
	OPENSSL_cleanse(token.data(), token.size());
}

OnlineStatus
OnlineAccount_Status()
{
	return Account().Status();
}

bool
OnlineAccount_Login(OnlineLogin &login)
{
	return Account().Login(login);
}

void
OnlineAccount_SignUp(const std::string &name, const SecretText &password, OnlineResult result)
{
	Account().Do([name, password, result = std::move(result)]
		{ Report(Account().EnterWithPassword(OnlineRequest::SignUp, name, password), result); });
}

void
OnlineAccount_SignIn(const std::string &name, const SecretText &password, OnlineResult result)
{
	Account().Do([name, password, result = std::move(result)]
		{ Report(Account().EnterWithPassword(OnlineRequest::SignIn, name, password), result); });
}

void
OnlineAccount_ChangePassword(const SecretText &oldPassword, const SecretText &newPassword, OnlineResult result)
{
	Account().Do([oldPassword, newPassword, result = std::move(result)]
		{ Report(Account().ChangePassword(oldPassword, newPassword), result); });
}

void
OnlineAccount_JoinNetwork()
{
	Account().Do([]
		{ Account().JoinNetwork(); });
}

void
OnlineAccount_SignOut()
{
	Account().Do([]
		{ Account().Leave(); });
}

void
OnlineAccount_SignInEnded(const OnlineLogin &login)
{
	Account().Do([login]
		{ Account().EndSignIn(login.token); });
}
