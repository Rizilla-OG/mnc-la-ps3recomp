// mnc: how many traffic cars there can be at once. What the console does and how this changes it is written out
// in mnc_traffic_limit.cpp. Safe on any thread.

#ifndef MNC_TRAFFIC_LIMIT_H
#define MNC_TRAFFIC_LIMIT_H

#include <cstdint>

// As many as on the console, and the most we make.
constexpr uint32_t TrafficLimitOriginal = 98;
constexpr uint32_t TrafficLimitMost = 200;

uint32_t TrafficLimit_Get();
void TrafficLimit_Set(uint32_t cars);

#endif // MNC_TRAFFIC_LIMIT_H
