/*
 * mnc: ps3recomp - hold the calling thread for a number of time-stamp counter cycles
 *
 * A measuring aid. To learn which thread a frame waits for, one is slowed by a known amount and
 * the loss is read off the whole (SPURS_AB=slow in libs/spurs/cellSpurs.c): a thread the others
 * wait for passes all of it on, one with time to spare none. It spins, as real work would keep
 * the core busy. Nothing happens on a machine without the counter.
 */
#ifndef PS3EMU_PS3_HOLD_H
#define PS3EMU_PS3_HOLD_H

#if defined(__x86_64__) || defined(_M_X64)
#ifdef _MSC_VER
#include <intrin.h>
#else
#include <x86intrin.h>
#endif

static inline void ps3_hold(unsigned int cycles)
{
    const unsigned long long from = __rdtsc();
    while (__rdtsc() - from < cycles) _mm_pause();
}
#else
static inline void ps3_hold(unsigned int cycles) { (void)cycles; }
#endif

#endif /* PS3EMU_PS3_HOLD_H */
