// mnc: the render job's cache of shader effects (SPU job 0x7D4D) as our own code.
//
// What the game does. Effects (shaders with their passes, bindings and parameters) are in main memory.
// The job keeps up to 8 of them in local store. A new one takes a free slot, then room behind the last
// one, then the slot that was used longest ago and is big enough; when nothing fits, the whole cache
// is emptied. When the game changes a value of an effect, the effect is dropped, so in a race most
// draw states load theirs again.
//
// mnc_render_loaders.cpp does the loading itself.

#include "mnc_render_job.h"

using namespace RenderJob;

namespace
{

// The cache, in local store.
constexpr uint32_t CacheHeader = 0x00u; // the last effect's first 48 bytes, for its size
constexpr uint32_t CacheHeaderBytes = 48u;
constexpr uint32_t CacheEffectBytes = 0x24u; // in that header: the effect's size without its first part
constexpr uint32_t CacheSlots = 0x30u; // 8 slots of 16 bytes
constexpr uint32_t CacheSlotCount = 0xB0u; // slots in use
constexpr uint32_t CacheClock = 0xB4u; // counts lookups
constexpr uint32_t CacheStart = 0xB8u; // the memory for effects
constexpr uint32_t CacheEnd = 0xBCu;
// Statistics.
constexpr uint32_t CacheHits = 0xC0u;
constexpr uint32_t CacheMisses = 0xC4u;
constexpr uint32_t CacheDrops = 0xC8u;
constexpr uint32_t CacheResets = 0xCCu;
constexpr uint32_t CacheSlotsLost = 0xD0u;
constexpr uint32_t CacheMostSlots = 0xD4u;
constexpr uint32_t CacheLargestEffect = 0xD8u;
constexpr uint32_t CacheSearchSteps = 0xDCu;

// A slot.
constexpr uint32_t SlotBytes = 16u;
constexpr uint32_t SlotMemory = 0x0u; // local store
constexpr uint32_t SlotEffect = 0x4u; // main memory, 0 = free
constexpr uint32_t SlotSize = 0x8u;
constexpr uint32_t SlotLastUse = 0xCu; // the clock then
constexpr uint32_t MostSlots = 8u;

constexpr uint32_t FunctionLoadSlot = 0x6458u; // (slot)

void
Add(Job &job, uint32_t address, uint32_t amount)
{
	job.SetWord(address, job.Word(address) + amount);
}

void
Raise(Job &job, uint32_t address, uint32_t value)
{
	if (value > job.Word(address))
	{
		job.SetWord(address, value);
	}
}

} // namespace

void
RenderJob::LoadMaterialAt(Job &job, uint32_t material)
{
	constexpr uint32_t FunctionLoadMaterial = 0x4BF8u; // (material record)
	if (!LoadMaterial(job.localStore, material))
	{
		CallTranslated(job, FunctionLoadMaterial, &material, 1u);
	}
}

uint32_t
RenderJob::LoadEffectAt(Job &job, uint32_t pointer)
{
	constexpr uint32_t FunctionLoadEffect = 0x5EB8u; // (where the address is)
	uint32_t loaded;
	return LoadEffect(job.localStore, pointer, loaded) ? loaded : CallTranslated(job, FunctionLoadEffect, &pointer, 1u);
}

namespace
{

// Loads the effect a slot names into the slot's memory.
void
LoadSlot(Job &job, uint32_t slot)
{
	const uint32_t scratch = job.Word(LsScratchNext);
	job.SetWord(LsScratchNext, job.Word(slot + SlotMemory));
	// The loader puts the local store address where it found the main memory address, so it gets a
	// copy, below the stack pointer where nothing lives now.
	constexpr uint32_t RegisterStack = 1u;
	const uint32_t effectWord = job.Register(RegisterStack) - 0x200u;
	job.SetWord(effectWord, job.Word(slot + SlotEffect));
	uint32_t loaded;
	const bool done = LoadEffect(job.localStore, effectWord, loaded);
	job.SetWord(LsScratchNext, scratch);
	if (!done)
	{
		CallTranslated(job, FunctionLoadSlot, &slot, 1u);
	}
}

uint32_t
SlotAddress(uint32_t cache, uint32_t index)
{
	return cache + CacheSlots + index * SlotBytes;
}

// A free slot that is big enough. Result: its number, or MostSlots.
uint32_t
FindFreeSlot(const Job &job, uint32_t cache, uint32_t slotCount, uint32_t size)
{
	for (uint32_t i = 0; i < slotCount; i++)
	{
		const uint32_t slot = SlotAddress(cache, i);
		if (job.Word(slot + SlotEffect) == 0 && size <= job.Word(slot + SlotSize))
		{
			return i;
		}
	}
	return MostSlots;
}

// The slot that was used longest ago of those that are big enough. Result: as above.
uint32_t
FindOldestSlot(const Job &job, uint32_t cache, uint32_t slotCount, uint32_t size)
{
	uint32_t oldest = MostSlots;
	int32_t oldestUse = 0x7FFFFFFF;
	for (uint32_t i = 0; i < slotCount; i++)
	{
		const uint32_t slot = SlotAddress(cache, i);
		const int32_t lastUse = static_cast<int32_t>(job.Word(slot + SlotLastUse));
		if (lastUse < oldestUse && size <= job.Word(slot + SlotSize))
		{
			oldest = i;
			oldestUse = lastUse;
		}
	}
	return oldest;
}

// Where a slot behind the last one would start.
uint32_t
EndOfSlots(const Job &job, uint32_t cache, uint32_t slotCount)
{
	if (slotCount == 0)
	{
		return job.Word(cache + CacheStart);
	}
	const uint32_t last = SlotAddress(cache, slotCount - 1u);
	return job.Word(last + SlotMemory) + job.Word(last + SlotSize);
}

// mnc: LS 0x5DD8, empties the cache.
void
ResetCache(Job &job, uint32_t cache)
{
	Add(job, cache + CacheResets, 1u);
	Add(job, cache + CacheSlotsLost, job.Word(cache + CacheSlotCount));
	memset(job.At(cache + CacheSlots), 0, job.Word(cache + CacheSlotCount) * SlotBytes);
	job.SetWord(cache + CacheSlotCount, 0u);
	job.SetWord(cache + CacheClock, 0u);
}

// mnc: the part of LS 0x6710 for an effect that is not in the cache.
// Result: the effect's local store address.
uint32_t
LoadIntoCache(Job &job, uint32_t cache, uint32_t effect)
{
	Add(job, cache + CacheMisses, 1u);
	memcpy(job.At(cache + CacheHeader), vm_base + (effect & ~15u), CacheHeaderBytes);
	const uint32_t size = (job.Word(cache + CacheEffectBytes) + 63u) & ~15u;

	uint32_t slotCount = job.Word(cache + CacheSlotCount);
	uint32_t index = FindFreeSlot(job, cache, slotCount, size);
	const bool fitsBehind = slotCount < MostSlots && size <= job.Word(cache + CacheEnd) - EndOfSlots(job, cache, slotCount);
	if (index == MostSlots && !fitsBehind)
	{
		index = FindOldestSlot(job, cache, slotCount, size);
		if (index == MostSlots)
		{
			ResetCache(job, cache);
			slotCount = 0;
		}
	}

	uint32_t slot;
	if (index != MostSlots)
	{
		slot = SlotAddress(cache, index); // keeps its memory and size
	}
	else
	{
		slot = SlotAddress(cache, slotCount);
		job.SetWord(slot + SlotSize, size);
		job.SetWord(slot + SlotMemory, EndOfSlots(job, cache, slotCount));
		slotCount++;
		job.SetWord(cache + CacheSlotCount, slotCount);
	}
	job.SetWord(slot + SlotEffect, effect);
	job.SetWord(slot + SlotLastUse, job.Word(cache + CacheClock));
	Add(job, cache + CacheSearchSteps, slotCount);
	LoadSlot(job, slot);
	Raise(job, cache + CacheLargestEffect, size);
	Raise(job, cache + CacheMostSlots, slotCount);
	return job.Word(slot + SlotMemory);
}

} // namespace

// mnc: LS 0x6710
uint32_t
RenderJob::FindEffect(Job &job, uint32_t effect)
{
	if (effect < FirstMainMemoryAddress)
	{
		return effect; // was replaced by its local store address before
	}
	const uint32_t cache = job.Register(RegisterEffectCache);
	const uint32_t clock = job.Word(cache + CacheClock) + 1u;
	job.SetWord(cache + CacheClock, clock);
	const uint32_t slotCount = job.Word(cache + CacheSlotCount);
	for (uint32_t i = 0; i < slotCount; i++)
	{
		const uint32_t slot = SlotAddress(cache, i);
		if (job.Word(slot + SlotEffect) == effect)
		{
			Add(job, cache + CacheHits, 1u);
			Add(job, cache + CacheSearchSteps, slotCount);
			job.SetWord(slot + SlotLastUse, clock);
			return job.Word(slot + SlotMemory);
		}
	}
	return LoadIntoCache(job, cache, effect);
}

// mnc: LS 0x1B8
void
RenderJob::DropEffect(Job &job, uint32_t effect)
{
	const uint32_t cache = job.Register(RegisterEffectCache);
	const uint32_t slotCount = job.Word(cache + CacheSlotCount);
	for (uint32_t i = 0; i < slotCount; i++)
	{
		const uint32_t slot = SlotAddress(cache, i);
		if (job.Word(slot + SlotEffect) == effect)
		{
			job.SetWord(slot + SlotEffect, 0u);
			job.SetWord(slot + SlotLastUse, 0u);
			Add(job, cache + CacheDrops, 1u);
			Add(job, cache + CacheSlotsLost, 1u);
		}
	}
}
