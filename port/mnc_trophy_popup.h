// mnc: the title's trophies for the pause menu, and the notice that shows one, or something else that is new. How it works
// is written out in mnc_trophy_popup.cpp. Safe on any thread.

#ifndef MNC_TROPHY_POPUP_H
#define MNC_TROPHY_POPUP_H

#include <cstdint>
#include <string>

// How many trophies the set on the disc has. 0 when it has none, and before the game has asked for its set.
uint32_t Trophies_Count();

// A menu's line for one of them, in capitals and plain ASCII: "STREAKER: LOCKED".
std::string Trophies_Line(uint32_t number);

// Shows one of them the way an unlocked one is shown, with its description. Takes the place of the one before.
void Trophies_Show(uint32_t number);

// Shows a notice of the same kind that is not about a trophy, after those that wait already: a small heading, one line in
// large letters, and an explanation of up to three lines under it, or none. UTF-8.
void Notice_Show(const std::string &heading, const std::string &line, const std::string &detail);

#endif // MNC_TROPHY_POPUP_H
