// mnc: online play, voice chat: who is heard when.
//
// What the game does. It has voice chat of its own: in a match it hands what the microphone picks up to the other players,
// ten times a second, plays what comes from them, and shows who is talking in its list of players, where players can be muted
// too. On the console the microphone, the codec and the headset belong to the system's voice library. The runtime has one
// in its place (cellVoice, voice_engine.h).
//
// What the game does not have is a talk button. Its microphone was open all the time, which was fine with a headset. With
// loudspeakers the others would hear the game twice. So here the player is heard while they hold a button, and an open
// microphone is a setting.
//
// The button is D-pad down, or the key V. D-pad down does nothing on the road in the game's two layouts, but it moves
// the cursor in menus. So a button of the controller counts from the moment it has been held for a while; what was said
// meanwhile is not lost, the voice engine keeps it.
//
// A sign at the bottom of the picture says that the player is heard, or that they hold the button and have no microphone.
//
// The microphone is only open in a match that somebody else is in.
//
// MNC_VOICE_CHAT, MNC_PUSH_TO_TALK (0 or 1), MNC_TALK_BUTTON (a number, mnc_voice_chat.h) and MNC_VOICE_VOLUME (percent)
// give the first values; the menu's file sets them. PS3_VOICE_MIC_FILE: see voice_engine.c.

// The lifted code's own header (guest memory access), from the build's RECOMP_DIR.
#include <ppu_recomp.h>

#include "mnc_voice_chat.h"

#include "mnc_frame_hooks.h"
#include "mnc_picture.h"

#include <cellPad.h>
#include <rsx_vulkan_backend.h>
#include <voice_engine.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>

namespace
{

using Clock = std::chrono::steady_clock;

// The first controller (rage::ioPad) in guest memory, and the word in it with a bit for each button that is down.
constexpr uint32_t FirstPadButtons = 0x00D59A28u + 0x08u;

// The bits of the talk buttons, in the order of TalkButton*. The game has an order of its own for them, not the console's.
constexpr std::array<uint32_t, TalkButtonCount> ButtonBits = {0x4000, 0x0200, 0x0400, 0x0004, 0x0008, 0x0100, 0};

// The place of V on the keyboard, in USB's numbering, which SDL uses too.
constexpr int TalkKey = 25;

// How long a button of the controller has to be down before it counts as held. A tap in a menu is shorter.
constexpr std::chrono::milliseconds HoldTime(140);

// One setting. Its first value comes from the environment.
class Value
{
  public:
	Value(const char *const variable, const uint32_t standard, const uint32_t most) : highest(most)
	{
		const char *const text = getenv(variable);
		const bool isSet = text != nullptr && *text >= '0' && *text <= '9';
		Set(isSet ? static_cast<uint32_t>(strtoul(text, nullptr, 10)) : standard);
	}
	uint32_t
	Get() const
	{
		return value.load(std::memory_order_relaxed);
	}
	void
	Set(const uint32_t wanted)
	{
		value.store(std::min(wanted, highest), std::memory_order_relaxed);
	}

  private:
	const uint32_t highest;
	std::atomic<uint32_t> value{0};
};

struct Settings
{
	Value isOn{"MNC_VOICE_CHAT", 1, 1};
	Value pushToTalk{"MNC_PUSH_TO_TALK", 1, 1};
	Value button{"MNC_TALK_BUTTON", TalkButtonDown, TalkButtonCount - 1};
	Value volume{"MNC_VOICE_VOLUME", 100, 200};
};

// Made on first use, which is after the menu's settings file was read into the environment.
Settings &
Voice()
{
	static Settings settings;
	return settings;
}

// ---- the talk button ----

// For how long the player has been holding it, in milliseconds. 0: they do not. Once a frame, on the game's main thread.
uint32_t
TalkTime()
{
	static Clock::time_point downSince{};
	static bool wasDown = false;
	const Clock::time_point now = Clock::now();
	const bool isKeyDown = pad_key_held(TalkKey) != 0;
	const bool isButtonDown = (vm_read32(FirstPadButtons) & ButtonBits[Voice().button.Get()]) != 0;
	const bool isDown = isKeyDown || isButtonDown;
	if (isDown && !wasDown)
	{
		downSince = now;
	}
	wasDown = isDown;
	if (!isDown || (!isKeyDown && now - downSince < HoldTime))
	{
		return 0;
	}
	const auto held = std::chrono::duration_cast<std::chrono::milliseconds>(now - downSince).count();
	return static_cast<uint32_t>(std::clamp<long long>(held, 1, 60'000));
}

// ---- the sign ----

enum class Sign
{
	None,
	Talking,
	NoMicrophone,
};

constexpr int SignHeight = 64; // pixels of a frame that is 1440 high
constexpr int SignTextLeft = 62;
constexpr int SignTextRight = 24;
constexpr float SignTextSize = 34.0f;
constexpr float SignBaseline = 43.0f;
constexpr Color SignBack = {0.05f, 0.06f, 0.08f, 0.80f};
constexpr Color SignText = {1.0f, 1.0f, 1.0f, 1.0f};
constexpr Color SignOn = {0.45f, 0.90f, 0.45f, 1.0f};
constexpr Color SignOff = {0.95f, 0.45f, 0.40f, 1.0f};

// A microphone: a capsule in a bow, on a foot.
void
DrawMicrophone(Picture *picture, const Color &color)
{
	constexpr float Middle = 36.0f, BowMiddle = 30.0f, BowRadius = 13.0f, BowHalfWidth = 1.7f;
	picture->FillRound(29, 12, 14, 26, 7.0f, color);
	for (int y = static_cast<int>(BowMiddle); y < SignHeight; y++)
	{
		for (int x = 0; x < SignTextLeft; x++)
		{
			const float fromMiddle = std::hypot(static_cast<float>(x) + 0.5f - Middle, static_cast<float>(y) + 0.5f - BowMiddle);
			picture->Blend(x, y, color, std::clamp(BowHalfWidth + 0.5f - std::abs(fromMiddle - BowRadius), 0.0f, 1.0f));
		}
	}
	picture->FillRound(35, 44, 3, 7, 1.0f, color);
	picture->FillRound(28, 50, 17, 3, 1.5f, color);
}

void
ShowSign(const Sign sign)
{
	static Sign shown = Sign::None;
	if (sign == shown)
	{
		return;
	}
	shown = sign;
	if (sign == Sign::None)
	{
		rsx_vulkan_backend_hide_sign();
		return;
	}
	static const Font font; // reads a file, once
	const char *const text = sign == Sign::Talking ? "Talking" : "No microphone";
	const float end = font.DrawLine(nullptr, text, 0.0f, 0.0f, SignTextSize, SignText);
	Picture picture(std::min(SignTextLeft + static_cast<int>(std::ceil(end)) + SignTextRight, static_cast<int>(RSX_VULKAN_SIGN_WIDTH)), SignHeight);
	picture.FillRound(0, 0, picture.Width(), SignHeight, 14.0f, SignBack);
	DrawMicrophone(&picture, sign == Sign::Talking ? SignOn : SignOff);
	font.DrawLine(&picture, text, SignTextLeft, SignBaseline, SignTextSize, SignText);
	rsx_vulkan_backend_show_sign(picture.Bytes(), static_cast<uint32_t>(picture.Width()), static_cast<uint32_t>(picture.Height()));
}

// Runs at the start of each frame, on the game's main thread.
void
UpdateVoice(const ppu_context *)
{
	const bool isOn = Voice().isOn.Get() != 0;
	const bool hasButton = Voice().pushToTalk.Get() != 0;
	voice_engine_set_talk_mode(!isOn ? VOICE_TALK_OFF : hasButton ? VOICE_TALK_BUTTON
																  : VOICE_TALK_OPEN_MIC);
	voice_engine_set_volume(isOn ? Voice().volume.Get() : 0);
	const uint32_t talkTime = TalkTime();
	voice_engine_hold_button(talkTime);
	const bool isMissed = isOn && hasButton && talkTime != 0 && voice_engine_wants_mic() != 0 && voice_engine_mic_is_ready() == 0;
	ShowSign(voice_engine_is_sending() != 0 ? Sign::Talking : isMissed ? Sign::NoMicrophone
																	   : Sign::None);
}

// Static initialisation runs before main(), so no frame is missed.
[[maybe_unused]] const bool added = voice_engine_is_there() != 0 && AddFrameHook(UpdateVoice);

} // namespace

bool
VoiceChat_IsThere()
{
	return voice_engine_is_there() != 0;
}

uint32_t
VoiceChat_Get()
{
	return Voice().isOn.Get();
}

void
VoiceChat_Set(const uint32_t on)
{
	Voice().isOn.Set(on);
}

uint32_t
PushToTalk_Get()
{
	return Voice().pushToTalk.Get();
}

void
PushToTalk_Set(const uint32_t on)
{
	Voice().pushToTalk.Set(on);
}

uint32_t
TalkButton_Get()
{
	return Voice().button.Get();
}

void
TalkButton_Set(const uint32_t button)
{
	Voice().button.Set(button);
}

uint32_t
VoiceVolume_Get()
{
	return Voice().volume.Get();
}

void
VoiceVolume_Set(const uint32_t percent)
{
	Voice().volume.Set(percent);
}

bool
Microphone_IsThere()
{
	return voice_engine_has_mic() != 0;
}
