// mnc: online play, the connection to our own server. What it is for and how messages look: mnc_online_server.h.
//
// How the server is known. It shows a certificate that it made itself, so nobody vouches for it. The player's settings
// name the SHA-256 of its public key instead, and TLS proves that the other side has the private half. With another key,
// or without one in the settings, the connection ends before a name or a password is sent.

#include "mnc_online_server.h"

#include <openssl/crypto.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>

namespace
{

// The name of the protocol in the TLS handshake (ALPN), with its length in front.
constexpr std::string_view ProtocolOffer = "\x0Cmnc-online/1";

constexpr std::chrono::seconds ConnectTime{10};
constexpr std::chrono::seconds AnswerTime{20}; // the server takes its time over a password on purpose

// How much one direction of a carried connection holds at most, until the other side takes it.
constexpr size_t CarryBytes = 16384;

struct FreeTls
{
	void
	operator()(SSL_CTX *const context) const
	{
		SSL_CTX_free(context);
	}
	void
	operator()(X509 *const certificate) const
	{
		X509_free(certificate);
	}
};

// What all connections share: TLS 1.3 and nothing older. Null when OpenSSL cannot do that.
//
// Never freed, and OpenSSL is told not to clean up at the end of the process either: the game may end while one of our
// threads is still talking to the server, and that thread must not find its ground gone.
SSL_CTX *
TlsRules()
{
	static SSL_CTX *const rules = []
	{
		OPENSSL_init_crypto(OPENSSL_INIT_NO_ATEXIT, nullptr); // counts only before anything else of OpenSSL is used
		std::unique_ptr<SSL_CTX, FreeTls> context(SSL_CTX_new(TLS_client_method()));
		if (context == nullptr || SSL_CTX_set_min_proto_version(context.get(), TLS1_3_VERSION) != 1 ||
			SSL_CTX_set_alpn_protos(context.get(), reinterpret_cast<const unsigned char *>(ProtocolOffer.data()),
				static_cast<unsigned int>(ProtocolOffer.size())) != 0)
		{
			return static_cast<SSL_CTX *>(nullptr);
		}
		// OpenSSL has nobody to ask about the certificate. IsOurServer looks at the key, after every handshake.
		SSL_CTX_set_verify(context.get(), SSL_VERIFY_NONE, nullptr);
		SSL_CTX_set_options(context.get(), SSL_OP_CLEANSE_PLAINTEXT);
		SSL_CTX_set_session_cache_mode(context.get(), SSL_SESS_CACHE_OFF);
		SSL_CTX_set_mode(context.get(), SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
		return context.release();
	}();
	return rules;
}

// The value of a variable, empty when it is not set.
std::string
Variable(const char *const name)
{
	const char *const value = getenv(name);
	return value != nullptr ? value : "";
}

// Fills in the address and the port from "address" or "address:port". False when it is neither.
bool
ReadAddress(const std::string &text, OnlineServer &server)
{
	const size_t colon = text.find(':');
	const std::string address = text.substr(0, colon);
	server.addressText = address == "localhost" ? "127.0.0.1" : address;
	if (inet_pton(AF_INET, server.addressText.c_str(), server.address.data()) != 1)
	{
		return false;
	}
	if (colon != std::string::npos)
	{
		char *end = nullptr;
		const unsigned long port = strtoul(text.c_str() + colon + 1, &end, 10);
		if (*end != '\0' || port == 0 || port > 0xFFFF)
		{
			return false;
		}
		server.port = static_cast<uint16_t>(port);
	}
	return true;
}

// Reads the settings, see OnlineServer_Get.
std::optional<OnlineServer>
ReadSettings()
{
	std::string address;
	std::string port;
	std::string key;
	const std::string folder = OnlineServer_SettingsFolder();
	if (!folder.empty())
	{
		std::ifstream file(folder + "/online.cfg");
		std::string name;
		std::string value;
		while (file >> name >> value)
		{
			if (name == "server")
			{
				address = value;
			}
			else if (name == "port")
			{
				port = value;
			}
			else if (name == "key")
			{
				key = value;
			}
		}
	}
	const std::string addressVariable = Variable("MNC_ONLINE_SERVER");
	if (!addressVariable.empty())
	{
		address = addressVariable;
		port.clear();
	}
	const std::string keyVariable = Variable("MNC_ONLINE_KEY");
	key = keyVariable.empty() ? key : keyVariable;
	if (address.empty())
	{
		return std::nullopt;
	}
	OnlineServer server;
	if (!ReadAddress(port.empty() ? address : address + ":" + port, server))
	{
		fprintf(stderr, "[mnc online] the server in the settings is no address like 127.0.0.1 or 127.0.0.1:36200\n");
		return std::nullopt;
	}
	std::transform(key.begin(), key.end(), key.begin(), [](const char digit)
		{ return digit >= 'A' && digit <= 'F' ? static_cast<char>(digit - 'A' + 'a') : digit; });
	if (key.size() != 64 || key.find_first_not_of("0123456789abcdef") != std::string::npos)
	{
		fprintf(stderr, "[mnc online] the settings name a server but not its key (64 hex digits): it stays off\n");
		return std::nullopt;
	}
	server.keyFingerprint = key;
	return server;
}

} // namespace

std::string
OnlineServer_SettingsFolder()
{
	const std::string configHome = Variable("XDG_CONFIG_HOME");
	if (!configHome.empty())
	{
		return configHome + "/mnc-la-ps3recomp";
	}
	const std::string home = Variable("HOME");
	return home.empty() ? std::string() : home + "/.config/mnc-la-ps3recomp";
}

const OnlineServer *
OnlineServer_Get()
{
	static const std::optional<OnlineServer> *const server = new std::optional<OnlineServer>(ReadSettings()); // never freed, see TlsRules
	return *server ? &**server : nullptr;
}

std::string
HexOf(const std::span<const uint8_t> bytes)
{
	constexpr std::string_view digits = "0123456789abcdef";
	std::string hex;
	hex.reserve(bytes.size() * 2);
	for (const uint8_t byte : bytes)
	{
		hex += digits[byte >> 4];
		hex += digits[byte & 0xF];
	}
	return hex;
}

// ---- texts and messages ----

SecretText::~SecretText()
{
	Clear();
}

bool
SecretText::Add(const char character)
{
	if (size == characters.size())
	{
		return false;
	}
	characters[size++] = character;
	return true;
}

void
SecretText::RemoveLast()
{
	if (size > 0)
	{
		characters[--size] = '\0';
	}
}

void
SecretText::Clear()
{
	OPENSSL_cleanse(characters.data(), characters.size());
	size = 0;
}

std::string
OnlineServer_Sentence(const OnlineError error)
{
	switch (error)
	{
		case OnlineError::WrongLogin:
			return "The name or the password is wrong.";
		case OnlineError::NameTaken:
			return "Somebody else has this name already.";
		case OnlineError::NameNotAllowed:
			return "A name has 3 to 16 letters, digits, - or _, and starts with a letter.";
		case OnlineError::PasswordNotAllowed:
			return "Pick another password: 8 characters or more, and not one that everybody uses.";
		case OnlineError::TooManyTries:
			return "Too many tries. Wait a few minutes.";
		case OnlineError::NotSignedIn:
			return "The sign-in has ended. Please sign in again.";
		case OnlineError::Banned:
			return "This account is banned or suspended.";
		case OnlineError::ServerFailure:
			return "The server has a problem. Try again later.";
		case OnlineError::NoSuchPlayer:
			return "There is no other player with this name.";
		case OnlineError::ListFull:
			return "Your list is full. Remove somebody first.";
		case OnlineError::PlayerBusy:
			return "This player has too many requests waiting already.";
		case OnlineError::NotOnline:
			return "This player is not online any more.";
		case OnlineError::NotInMatch:
			return "The server does not know the match you are in.";
		default:
			return "The server's answer makes no sense. Is this version of the game too old?";
	}
}

OnlineMessage::OnlineMessage(const OnlineRequest type)
	: size(2) // the length, filled in by Finish
{
	AddByte(static_cast<uint8_t>(type));
}

OnlineMessage::~OnlineMessage()
{
	OPENSSL_cleanse(bytes.data(), bytes.size());
}

void
OnlineMessage::AddByte(const uint8_t byte)
{
	if (size < bytes.size())
	{
		bytes[size++] = byte;
	}
}

void
OnlineMessage::AddBytes(const std::span<const uint8_t> added)
{
	const std::span<const uint8_t> text = added.first(std::min<size_t>(added.size(), 0xFF));
	AddByte(static_cast<uint8_t>(text.size()));
	for (const uint8_t byte : text)
	{
		AddByte(byte);
	}
}

void
OnlineMessage::AddText(const std::string_view text)
{
	AddBytes({reinterpret_cast<const uint8_t *>(text.data()), text.size()});
}

void
OnlineMessage::AddPort(const uint16_t port)
{
	AddByte(static_cast<uint8_t>(port >> 8));
	AddByte(static_cast<uint8_t>(port));
}

void
OnlineMessage::AddNumber(const uint32_t number)
{
	AddPort(static_cast<uint16_t>(number >> 16));
	AddPort(static_cast<uint16_t>(number));
}

std::span<const uint8_t>
OnlineMessage::Finish()
{
	bytes[0] = static_cast<uint8_t>((size - 2) >> 8);
	bytes[1] = static_cast<uint8_t>(size - 2);
	return std::span(bytes).first(size);
}

OnlineAnswer::~OnlineAnswer()
{
	OPENSSL_cleanse(bytes.data(), bytes.size());
}

bool
OnlineAnswer::ReadByte(uint8_t &byte)
{
	if (place >= size)
	{
		return false;
	}
	byte = bytes[place++];
	return true;
}

bool
OnlineAnswer::ReadPort(uint16_t &port)
{
	uint8_t high = 0;
	uint8_t low = 0;
	if (!ReadByte(high) || !ReadByte(low))
	{
		return false;
	}
	port = static_cast<uint16_t>(high << 8 | low);
	return true;
}

bool
OnlineAnswer::ReadText(std::span<const uint8_t> &text)
{
	uint8_t length = 0;
	if (!ReadByte(length) || size - place < length)
	{
		return false;
	}
	text = std::span<const uint8_t>(bytes).subspan(place, length);
	place += length;
	return true;
}

bool
OnlineAnswer::ReadSecret(OnlineSecret &secret)
{
	std::span<const uint8_t> text;
	if (!ReadText(text) || text.size() != secret.size())
	{
		return false;
	}
	std::copy(text.begin(), text.end(), secret.begin());
	return true;
}

bool
OnlineAnswer::ReadNumber(uint32_t &number)
{
	if (place >= size || size - place < 4)
	{
		return false;
	}
	number = static_cast<uint32_t>(bytes[place]) << 24 | static_cast<uint32_t>(bytes[place + 1]) << 16 |
			 static_cast<uint32_t>(bytes[place + 2]) << 8 | static_cast<uint32_t>(bytes[place + 3]);
	place += 4;
	return true;
}

// ---- the connection ----

OnlineLink::~OnlineLink()
{
	if (tls != nullptr)
	{
		ERR_clear_error();
		SSL_shutdown(tls); // says goodbye, does not wait for the other side
		SSL_free(tls);
	}
	if (connection >= 0)
	{
		close(connection);
	}
}

// Waits until a socket is ready for events. False when the time is up.
static bool
WaitForSocket(const int socket, const short events, const OnlineLink::Clock::time_point end)
{
	while (true)
	{
		const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(end - OnlineLink::Clock::now()).count();
		if (left <= 0)
		{
			return false;
		}
		pollfd entry = {socket, events, 0};
		const int ready = poll(&entry, 1, static_cast<int>(left));
		if (ready > 0 || (ready < 0 && errno != EINTR))
		{
			return ready > 0;
		}
	}
}

bool
OnlineLink::Connect(const OnlineServer &server, const Clock::time_point end)
{
	connection = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	if (connection < 0)
	{
		return false;
	}
	const int on = 1;
	setsockopt(connection, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on)); // only costs speed when it fails
	sockaddr_in address = {};
	address.sin_family = AF_INET;
	address.sin_port = htons(server.port);
	memcpy(&address.sin_addr, server.address.data(), server.address.size());
	if (connect(connection, reinterpret_cast<const sockaddr *>(&address), sizeof(address)) == 0)
	{
		return true;
	}
	int problem = 0;
	socklen_t problemSize = sizeof(problem);
	return errno == EINPROGRESS && WaitForSocket(connection, POLLOUT, end) &&
		   getsockopt(connection, SOL_SOCKET, SO_ERROR, &problem, &problemSize) == 0 && problem == 0;
}

bool
OnlineLink::WaitFor(const int result, const Clock::time_point end)
{
	const int reason = SSL_get_error(tls, result);
	ERR_clear_error();
	return (reason == SSL_ERROR_WANT_READ || reason == SSL_ERROR_WANT_WRITE) &&
		   WaitForSocket(connection, reason == SSL_ERROR_WANT_READ ? POLLIN : POLLOUT, end);
}

bool
OnlineLink::Handshake(const Clock::time_point end)
{
	SSL_CTX *const rules = TlsRules();
	tls = rules != nullptr ? SSL_new(rules) : nullptr;
	if (tls == nullptr || SSL_set_fd(tls, connection) != 1)
	{
		return false;
	}
	while (true)
	{
		ERR_clear_error();
		const int result = SSL_connect(tls);
		if (result == 1)
		{
			return true;
		}
		if (!WaitFor(result, end))
		{
			return false;
		}
	}
}

bool
OnlineLink::IsOurServer(const OnlineServer &server) const
{
	const std::unique_ptr<X509, FreeTls> certificate(SSL_get1_peer_certificate(tls));
	if (certificate == nullptr)
	{
		return false;
	}
	unsigned char *key = nullptr;
	const int keySize = i2d_PUBKEY(X509_get0_pubkey(certificate.get()), &key);
	if (keySize <= 0)
	{
		return false;
	}
	std::array<uint8_t, 32> fingerprint{};
	const bool hashed = EVP_Digest(key, static_cast<size_t>(keySize), fingerprint.data(), nullptr, EVP_sha256(), nullptr) == 1;
	OPENSSL_free(key);
	return hashed && HexOf(fingerprint) == server.keyFingerprint;
}

std::string
OnlineLink::Open(const OnlineServer &server)
{
	const Clock::time_point end = Clock::now() + ConnectTime;
	if (!Connect(server, end) || !Handshake(end))
	{
		return "The server does not answer.";
	}
	if (!IsOurServer(server))
	{
		return "This is not our server, its key is a different one. Nothing was sent.";
	}
	return {};
}

bool
OnlineLink::ReadAll(std::span<uint8_t> data, const Clock::time_point end)
{
	while (!data.empty())
	{
		size_t count = 0;
		ERR_clear_error();
		const int result = SSL_read_ex(tls, data.data(), data.size(), &count);
		if (result == 1)
		{
			data = data.subspan(count);
		}
		else if (!WaitFor(result, end))
		{
			return false;
		}
	}
	return true;
}

bool
OnlineLink::WriteAll(std::span<const uint8_t> data, const Clock::time_point end)
{
	while (!data.empty())
	{
		size_t count = 0;
		ERR_clear_error();
		const int result = SSL_write_ex(tls, data.data(), data.size(), &count);
		if (result == 1)
		{
			data = data.subspan(count);
		}
		else if (!WaitFor(result, end))
		{
			return false;
		}
	}
	return true;
}

bool
OnlineLink::Ask(OnlineMessage &message, OnlineAnswer &answer)
{
	return Send(message) && Receive(answer);
}

bool
OnlineLink::Send(OnlineMessage &message)
{
	return tls != nullptr && WriteAll(message.Finish(), Clock::now() + AnswerTime);
}

OnlineWait
OnlineLink::Wait(const int wakeHandle, const Clock::time_point end) const
{
	while (true)
	{
		if (SSL_pending(tls) > 0)
		{
			return OnlineWait::Input; // read from the socket already, which has nothing more to say about it
		}
		const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(end - Clock::now()).count();
		if (left <= 0)
		{
			return OnlineWait::TimeIsUp;
		}
		std::array<pollfd, 2> entries = {pollfd{connection, POLLIN, 0}, pollfd{wakeHandle, POLLIN, 0}};
		const int ready = poll(entries.data(), entries.size(), static_cast<int>(left));
		if (ready > 0 || (ready < 0 && errno != EINTR))
		{
			return ready < 0 || entries[0].revents != 0 ? OnlineWait::Input : OnlineWait::Woken;
		}
	}
}

bool
OnlineLink::Receive(OnlineAnswer &answer)
{
	const Clock::time_point end = Clock::now() + AnswerTime;
	std::array<uint8_t, 2> head{};
	if (tls == nullptr || !ReadAll(head, end))
	{
		return false;
	}
	const size_t length = static_cast<size_t>(head[0]) << 8 | head[1];
	if (length == 0 || length > answer.bytes.size() || !ReadAll(std::span(answer.bytes).first(length), end))
	{
		return false;
	}
	answer.size = length;
	answer.place = 1;
	return true;
}

namespace
{

// What waits on its way in one direction.
struct CarryBuffer
{
	std::array<uint8_t, CarryBytes> bytes{};
	size_t start = 0;
	size_t end = 0;

	bool
	IsEmpty() const
	{
		return start == end;
	}
	// Notes that count bytes have left.
	void
	Took(const size_t count)
	{
		start += count;
		if (start == end)
		{
			start = end = 0;
		}
	}
};

} // namespace

// Neither side may hold up the other: a direction only reads when what it read before has left. The connection ends when
// the server closes it and everything it sent has reached the game, or when the game closes its end. A game that only
// says that it has nothing more to send still gets its answer.
void
OnlineLink::Carry(const int gameSocket)
{
	const auto toGame = std::make_unique<CarryBuffer>();
	const auto toServer = std::make_unique<CarryBuffer>();
	bool serverEnded = false;
	bool gameEnded = false; // it sends nothing more
	bool gameClosed = false; // it listens no more either
	while (!(serverEnded && toGame->IsEmpty()) && !(gameClosed && toServer->IsEmpty()))
	{
		short serverEvents = 0;
		short gameEvents = 0;
		bool moved = false;
		// Notes what the TLS side has to wait for. True when it has ended.
		const auto hasEnded = [this, &serverEvents](const int result)
		{
			const int reason = SSL_get_error(tls, result);
			ERR_clear_error();
			serverEvents = static_cast<short>(serverEvents | (reason == SSL_ERROR_WANT_READ ? POLLIN : 0) |
											  (reason == SSL_ERROR_WANT_WRITE ? POLLOUT : 0));
			return reason != SSL_ERROR_WANT_READ && reason != SSL_ERROR_WANT_WRITE;
		};

		if (toGame->IsEmpty() && !serverEnded)
		{
			size_t count = 0;
			ERR_clear_error();
			const int result = SSL_read_ex(tls, toGame->bytes.data(), toGame->bytes.size(), &count);
			toGame->end = result == 1 ? count : 0;
			moved = result == 1;
			serverEnded = result != 1 && hasEnded(result);
			moved = moved || serverEnded; // look at the end of the loop before waiting: nothing would wake us
		}
		if (!toGame->IsEmpty())
		{
			const ssize_t count = send(gameSocket, toGame->bytes.data() + toGame->start, toGame->end - toGame->start, MSG_NOSIGNAL | MSG_DONTWAIT);
			if (count > 0)
			{
				toGame->Took(static_cast<size_t>(count));
				moved = true;
			}
			else if (errno != EAGAIN && errno != EINTR)
			{
				toGame->Took(toGame->end - toGame->start);
				gameClosed = true;
				continue;
			}
			else
			{
				gameEvents |= POLLOUT;
			}
		}
		if (toServer->IsEmpty() && !gameEnded)
		{
			const ssize_t count = recv(gameSocket, toServer->bytes.data(), toServer->bytes.size(), MSG_DONTWAIT);
			if (count > 0)
			{
				toServer->end = static_cast<size_t>(count);
				moved = true;
			}
			else if (count == 0 || (errno != EAGAIN && errno != EINTR))
			{
				gameEnded = true;
			}
			else
			{
				gameEvents |= POLLIN;
			}
		}
		if (!toServer->IsEmpty())
		{
			size_t count = 0;
			ERR_clear_error();
			const int result = SSL_write_ex(tls, toServer->bytes.data() + toServer->start, toServer->end - toServer->start, &count);
			if (result == 1)
			{
				toServer->Took(count);
				moved = true;
			}
			else if (hasEnded(result))
			{
				return;
			}
		}
		if (!moved)
		{
			// A side that nobody waits for is left out (-1): it would report its end over and over.
			std::array<pollfd, 2> waits = {{{serverEvents != 0 ? connection : -1, serverEvents, 0},
				{gameClosed ? -1 : gameSocket, gameEvents, 0}}};
			if (poll(waits.data(), waits.size(), -1) < 0 && errno != EINTR)
			{
				return;
			}
			gameClosed = gameClosed || (waits[1].revents & (POLLHUP | POLLERR)) != 0;
		}
	}
}
