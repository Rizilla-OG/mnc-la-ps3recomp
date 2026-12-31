// mnc: online play, keeps a Wi-Fi radio awake during a match. How and why is written out in mnc_online_radio.cpp.

#ifndef MNC_ONLINE_RADIO_H
#define MNC_ONLINE_RADIO_H

// To be called for every packet that goes to another player. From any thread, and it does not wait for anything.
void OnlineRadio_MatchGoesOn();

#endif // MNC_ONLINE_RADIO_H
