// mnc: online play, voice chat: the player's settings for it. Set by the pause menu (mnc_graphics_menu.cpp), carried out in
// mnc_voice_chat.cpp. Safe on any thread.

#pragma once

#include <cstdint>
#include <string>

// False in a build without the voice codec. Then there is nothing to set.
bool VoiceChat_IsThere();

// 1: the player can talk and hears the others, 0: neither.
uint32_t VoiceChat_Get();
void VoiceChat_Set(uint32_t on);

// 1: the player is heard while the talk button is held, 0: whenever they speak.
uint32_t PushToTalk_Get();
void PushToTalk_Set(uint32_t on);

// The controller's talk button. The key V talks as well.
enum : uint32_t
{
	TalkButtonDown, // of the direction buttons. The game has no use for it while driving.
	TalkButtonL3,
	TalkButtonR3,
	TalkButtonL1,
	TalkButtonR1,
	TalkButtonSelect,
	TalkButtonNone, // only the key
	TalkButtonCount,
};
uint32_t TalkButton_Get();
void TalkButton_Set(uint32_t button);

// How loud the others are, in percent.
uint32_t VoiceVolume_Get();
void VoiceVolume_Set(uint32_t percent);

// Whether the system has a microphone.
bool Microphone_IsThere();
