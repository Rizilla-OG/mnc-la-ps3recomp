// mnc: for our functions that call lifted code and go on after it.
//
// A lifted function that ends in a call to another one does not make that call itself: it leaves it in
// a slot of the runtime and returns, so that the host's stack does not grow. Lifted callers empty the
// slot after every call. Our own code has to do the same before it reads what the function did, or
// calls the next one. A function that calls lifted code last can leave that to its own caller.

#ifndef MNC_LIFTED_CALLS_H
#define MNC_LIFTED_CALLS_H

// The lifted code's own header (ppu_context, PPU_THREAD_LOCAL), from the build's RECOMP_DIR.
#include <ppu_recomp.h>

// The slot, one for each thread. Defined by the ps3recomp runtime, declared here exactly as the lifted
// code declares it.
extern "C" PPU_THREAD_LOCAL void (*g_trampoline_fn)(void *);

// Makes the calls that the lifted function called just before has left behind.
inline void
RunQueuedTailCalls(ppu_context *ctx)
{
	for (void (*tailCall)(void *) = g_trampoline_fn; tailCall != nullptr; tailCall = g_trampoline_fn)
	{
		g_trampoline_fn = nullptr;
		tailCall(ctx);
	}
}

#endif // MNC_LIFTED_CALLS_H
