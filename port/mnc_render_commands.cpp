// mnc: the render job's command loop (SPU job 0x7D4D) with our own commands in it.
//
// What the game does. The PPU records what a frame draws as a list of commands. The render job copies
// the list into its local store piece by piece, and a loop there (LS 0xA680) looks at each command and
// jumps to the code for it: 53 kinds, and plain RSX commands that are only copied through.
//
// How it is replaced. The lifter puts one call at the start of that loop's translated code
// (tools/spu_lifter.py --native-entry 0xA680=mnc_render_command_entry). Every command passes there.
// The hook does all commands it has code of its own for (mnc_render_draw.cpp, mnc_render_state.cpp,
// mnc_render_matrices.cpp, mnc_render_meshes.cpp), one after the other, then moves the loop's command
// register to the first one it does not know, and the translated loop goes on with that one. So
// commands can be replaced one kind at a time.
//
// MNC_RENDER_COMMANDS picks what the hook does. Unset or 0: nothing, the translated code runs
// (mnc_runtime_defaults.cpp may set another default).
//   native   our commands run in place of the translated ones.
//   shadow   the translated code runs and is what the game gets. For one command in seven of the kinds
//            we have, our code runs first on a copy of the whole job, with its writes to main
//            memory only written down. When the loop comes to the next command, the
//            translated code is done with this one, and both results are compared byte for byte.
// MNC_RENDER_COMMANDS_TIME=1 prints every few seconds how many commands of each kind there were and how
// long they took. With SPURS_AB=rcmd our code and the translated code take turns in one run.

#include "mnc_render_job.h"

#include <spu_coherency.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <iterator>
#include <memory>
#include <x86intrin.h>

using namespace RenderJob;

// The hook the translated job calls at the top of its command loop.
extern "C" int mnc_render_command_entry(spu_context *ctx);

// What the runtime does for every DMA put (runtime/spu/spu_dma.h): the RSX side is told.
extern "C" void (*g_spu_put_hook)(uint32_t address, uint32_t size);

// The runtime's table of translated code (runtime/spu/spu_channels.c).
using TranslatedFunction = void (*)(spu_context *);
extern "C" TranslatedFunction spu_lifted_lookup(const spu_context *ctx, uint32_t address);

// ps3recomp's in-run comparison (libs/spurs/cellSpurs.c, SPURS_AB=rcmd) flips this while a run is
// measured: nonzero = let the translated code run although MNC_RENDER_COMMANDS=native.
extern "C" volatile int g_spu_render_commands_off;

namespace
{

// Registers of the loop.
constexpr uint32_t RegisterStack = 1u;
constexpr uint32_t RegisterCommand = 84u; // the command the loop is at
constexpr uint32_t RegisterEnd = 88u; // end of the commands in local store
constexpr uint32_t RegisterScratchStart = 92u; // the scratch area starts here again for every command

constexpr uint32_t RegisterCallerEnd = 93u; // in a called list: end of the list that called it
constexpr uint32_t RegisterReturnTo = 94u; // and the command to go on with there; 0 = not in a called list

constexpr uint32_t CommandLoopEnd = 0xA8D4u; // where every command goes when it is done

// How far below the job's stack pointer the functions of the translated code leave bytes behind.
constexpr uint32_t DeadStackBytes = 0x1000u;
constexpr uint32_t LinkAreaBytes = 0xC0u; // above it: their return address, then the loop's own short-lived values

// Our code for a kind of command, null when there is none.
CommandFunction
FunctionForKind(uint32_t kind)
{
	switch (kind)
	{
		case 10:
			return GlobalParameterCommand;
		case 11:
			return GlobalTextureCommand;
		case 13:
			return SetMatricesCommand;
		case 14:
			return SetViewportCommand;
		case 19:
			return DrawStateCommand;
		case 20:
			return DrawMaterialCommand;
		case 21:
			return EndPassCommand;
		case 35:
			return DrawArraysCommand;
		case 36:
			return DrawIndicesCommand;
		case 44:
			return SelectModelMatrixCommand;
		case 45:
			return LoadModelMatricesCommand;
		case 47:
			return OverrideMaterialCommand;
		case 48:
			return DrawModelCommand;
		case 49:
			return DrawSkinnedModelCommand;
		case 51:
			return DrawWholeModelCommand;
		case 52:
			return DrawBonedModelCommand;
		default:
			return StateCommandForKind(kind);
	}
}

// One command in the list: {u16 bytes, u8 argument, u8 kind << 1 | 1}, then its data.
constexpr uint32_t KindCall = 32u;
constexpr uint32_t KindReturn = 33u;
constexpr uint32_t KindJump = 34u;
constexpr uint32_t PlainRsxKind = 64u; // our number for RSX commands in the list
constexpr uint32_t KindCount = 65u;

uint32_t
KindOfCommand(const Job &job, uint32_t command)
{
	const uint32_t code = job.Byte(command + 3u);
	const uint32_t kind = code >> 1;
	return (code & 1u) == 0 || kind >= PlainRsxKind ? PlainRsxKind : kind;
}

// Where the command behind this one starts. RSX commands come in runs that end at the next
// command of the game, or at the end of the list.
uint32_t
NextCommand(const Job &job, uint32_t command, uint32_t end, uint32_t kind)
{
	if (kind != PlainRsxKind)
	{
		return command + job.Half(command);
	}
	constexpr uint32_t JumpBits = 0x20020002u; // jumps, calls and returns have no arguments
	uint32_t next = command;
	while (next < end)
	{
		const uint32_t header = job.Word(next);
		if ((header & 1u) != 0)
		{
			break;
		}
		next += (header & JumpBits) != 0 ? 4u : ((header >> 18 & 0x7FFu) + 1u) * 4u;
	}
	return next;
}

// All of them, looked up once.
struct CommandTable
{
	CommandFunction functions[KindCount];

	CommandTable()
	{
		for (uint32_t kind = 0; kind < KindCount; kind++)
		{
			functions[kind] = FunctionForKind(kind);
		}
	}
};

const CommandTable s_commands;

// Runs our code for one command. next: where the command ends.
// Result: false when the translated code has to do it.
bool
RunCommand(Job &job, uint32_t command, uint32_t next, uint32_t kind)
{
	if (kind == PlainRsxKind)
	{
		return CopyRsxCommands(job, command, next);
	}
	const auto function = s_commands.functions[kind];
	if (function == nullptr)
	{
		return false;
	}
	return function(job, command);
}

enum class CommandMode
{
	Off,
	Shadow,
	Native
};

// Reads MNC_RENDER_COMMANDS (see the top of this file).
CommandMode
ParseMode()
{
	const char *text = getenv("MNC_RENDER_COMMANDS");
	if (text == nullptr || *text == 0 || strcmp(text, "0") == 0)
	{
		return CommandMode::Off;
	}
	if (strcmp(text, "native") == 0 || strcmp(text, "shadow") == 0)
	{
		fprintf(stderr, "[mnc-commands] MNC_RENDER_COMMANDS=%s\n", text);
		return *text == 'n' ? CommandMode::Native : CommandMode::Shadow;
	}
	fprintf(stderr, "[mnc-commands] MNC_RENDER_COMMANDS=%s not understood, hook off\n", text);
	return CommandMode::Off;
}

CommandMode
Mode()
{
	static const CommandMode mode = ParseMode();
	return mode;
}

bool
MeasuresTime()
{
	static const bool wanted = []
	{
		const char *text = getenv("MNC_RENDER_COMMANDS_TIME");
		return text != nullptr && strcmp(text, "1") == 0;
	}();
	return wanted;
}

std::atomic<uint64_t> s_nextPrintNs; // when the next totals are printed

// True once every five seconds, for whoever asks first.
bool
IsPrintDue()
{
	timespec time;
	clock_gettime(CLOCK_MONOTONIC, &time);
	const uint64_t now = static_cast<uint64_t>(time.tv_sec) * 1000000000ull + static_cast<uint64_t>(time.tv_nsec);
	uint64_t due = s_nextPrintNs.load();
	return now >= due && s_nextPrintNs.compare_exchange_strong(due, now + 5000000000ull);
}

// Time-stamp counter cycles spent on each kind of command since the last print, [1] = our code.
struct KindTime
{
	std::atomic<uint64_t> commands;
	std::atomic<uint64_t> cycles;
};

KindTime s_times[KindCount][2];

void
CountTime(uint32_t kind, bool ours, uint64_t cycles)
{
	s_times[kind][ours ? 1 : 0].commands.fetch_add(1u, std::memory_order_relaxed);
	s_times[kind][ours ? 1 : 0].cycles.fetch_add(cycles, std::memory_order_relaxed);
}

void
PrintTimes()
{
	for (uint32_t kind = 0; kind < KindCount; kind++)
	{
		for (uint32_t ours = 0; ours < 2; ours++)
		{
			const uint64_t commands = s_times[kind][ours].commands.exchange(0u);
			const uint64_t cycles = s_times[kind][ours].cycles.exchange(0u);
			if (commands != 0)
			{
				fprintf(stderr, "[mnc-commands] time kind %u %s: %llu commands, %llu cycles each, %.1f ms\n", kind, ours == 1 ? "ours" : "translated", static_cast<unsigned long long>(commands), static_cast<unsigned long long>(cycles / commands), static_cast<double>(cycles) / 3700000.0);
			}
		}
	}
}

// What the last pass through the loop left to be finished when the next command comes. The render
// job runs on one thread at a time, but not always on the same one.
struct LoopState
{
	uint64_t translatedStart = 0; // time-stamp counter when the translated code got a command, 0 = none
	uint32_t translatedKind = 0;

	bool comparePending = false; // copy and recorder hold what our code made of the command now running
	uint32_t compareKind = 0;
	uint32_t compareCommand = 0;
	uint32_t commandCount = 0;
	std::unique_ptr<spu_context> copy; // allocated on first use
	std::unique_ptr<PutRecorder> recorder;
};

thread_local LoopState t_loop;
thread_local bool t_onCopy; // our code is running on a copy: hooks it comes across stay out of the way

struct ShadowTotals
{
	std::atomic<uint32_t> compared;
	std::atomic<uint32_t> notHandled; // our code left them to the translated code
	std::atomic<uint32_t> gaveUp; // needed something that cannot be done on a copy
	std::atomic<uint32_t> wrongStore;
	std::atomic<uint32_t> wrongMemory;
};

ShadowTotals s_totals[KindCount];
std::atomic<uint32_t> s_detailsPrinted[KindCount];

// True for the parts of the local store that hold nothing once a command is done, or that the
// translated code fills with leftovers of its 16-byte registers.
bool
IsIgnored(const Job &job, uint32_t address, uint32_t stackPointer)
{
	if (address + DeadStackBytes >= stackPointer && address < stackPointer + LinkAreaBytes)
	{
		return true;
	}
	if (address >= job.Word(LsScratchNext) && address < job.Word(LsScratchLimit))
	{
		return true;
	}
	// Single words the translated code stores as a whole register.
	constexpr uint32_t LoneWords[] = {LsScratchNext, 0x12400u, 0x12410u, 0x12420u, 0x12440u, 0x12450u, 0x13C90u, LsVertexMask, LsLockedStates, 0x12480u};
	const auto isBehindWord = [address](uint32_t word)
	{ return address >= word + 4u && address < word + 16u; };
	if (std::any_of(std::begin(LoneWords), std::end(LoneWords), isBehindWord))
	{
		return true;
	}
	if (address >= LsLockedStates + 2u && address < LsLockedStates + 4u)
	{
		return true;
	}
	// A clock: how long the job has waited for room in the pixel program ring.
	const uint32_t waitTime = job.Word(LsSharedPointer) + 0x39Cu;
	return address >= waitTime && address < waitTime + 4u;
}

// Compares two local stores. Result: the first address that differs, or LocalStoreBytes.
uint32_t
FirstStoreDifference(const uint8_t *ours, const Job &translated, uint32_t stackPointer)
{
	for (uint32_t block = 0; block < LocalStoreBytes; block += 256u)
	{
		if (memcmp(ours + block, translated.localStore + block, 256) == 0)
		{
			continue;
		}
		for (uint32_t address = block; address < block + 256u; address++)
		{
			if (ours[address] != translated.localStore[address] && !IsIgnored(translated, address, stackPointer))
			{
				return address;
			}
		}
	}
	return LocalStoreBytes;
}

// Compares what our code would have put into main memory with what is there now. Result: the first
// address that differs, or 0.
uint32_t
FirstMemoryDifference(const PutRecorder &recorder)
{
	for (uint32_t i = 0; i < recorder.putCount; i++)
	{
		const RecordedPut &put = recorder.puts[i];
		if (memcmp(vm_base + put.address, recorder.data + put.dataOffset, put.size) == 0)
		{
			continue;
		}
		for (uint32_t offset = 0; offset < put.size; offset++)
		{
			if (vm_base[put.address + offset] != recorder.data[put.dataOffset + offset])
			{
				return put.address + offset;
			}
		}
	}
	return 0;
}

// shadow: the translated code has finished the command our code ran on the copy. Compares both.
void
FinishComparison(const Job &job, LoopState &loop)
{
	loop.comparePending = false;
	ShadowTotals &totals = s_totals[loop.compareKind];
	totals.compared.fetch_add(1u);
	const uint32_t storeAddress = FirstStoreDifference(loop.copy->ls, job, job.Register(RegisterStack));
	const uint32_t memoryAddress = FirstMemoryDifference(*loop.recorder);
	const bool wrongNext = loop.copy->gpr[RegisterCommand]._u32[0] != job.Register(RegisterCommand);
	totals.wrongStore.fetch_add(storeAddress != LocalStoreBytes || wrongNext ? 1u : 0u);
	totals.wrongMemory.fetch_add(memoryAddress != 0 ? 1u : 0u);
	if ((storeAddress != LocalStoreBytes || memoryAddress != 0 || wrongNext) && s_detailsPrinted[loop.compareKind].fetch_add(1u) < 6u)
	{
		const uint32_t word = storeAddress & (LocalStoreBytes - 4u);
		fprintf(stderr, "[mnc-commands] MISMATCH kind %u at %05X: local store %05X ours %08X translated %08X, main memory %08X, next %05X %05X, buffer %05X %05X, shared block %05X, effect cache %05X\n", loop.compareKind, loop.compareCommand, storeAddress, Load32(loop.copy->ls + word), job.Word(word), memoryAddress, loop.copy->gpr[RegisterCommand]._u32[0], job.Register(RegisterCommand), Load32(loop.copy->ls + LsCommandBuffer + 8u), job.Word(LsCommandBuffer + 8u), job.Word(LsSharedPointer), job.Register(RegisterEffectCache));
	}
}

// shadow: runs our code for the command at hand on a copy of the job, before the translated code
// gets it.
void
StartComparison(const Job &job, LoopState &loop, uint32_t command, uint32_t next, uint32_t kind)
{
	// After the last command in local store the translated code also ends the job, which changes more.
	if (next >= job.Register(RegisterEnd) || (kind != PlainRsxKind && s_commands.functions[kind] == nullptr) || job.ctx->ls != job.ctx->ls_store || loop.commandCount++ % 7u != 0)
	{
		return;
	}
	if (loop.copy == nullptr)
	{
		loop.copy.reset(new spu_context);
		loop.recorder.reset(new PutRecorder);
	}
	memcpy(static_cast<void *>(loop.copy.get()), job.ctx, sizeof(spu_context));
	loop.copy->ls = loop.copy->ls_store;
	loop.recorder->putCount = 0;
	loop.recorder->dataBytes = 0;
	Job copy = {loop.copy.get(), loop.copy->ls, loop.recorder.get(), false};
	copy.SetWord(LsScratchNext, copy.Register(RegisterScratchStart));
	t_onCopy = true;
	const bool handled = RunCommand(copy, command, next, kind);
	t_onCopy = false;
	ShadowTotals &totals = s_totals[kind];
	if (!handled)
	{
		totals.notHandled.fetch_add(1u);
	}
	else if (copy.gaveUp)
	{
		totals.gaveUp.fetch_add(1u);
	}
	else
	{
		loop.copy->gpr[RegisterCommand]._u32[0] = next;
		loop.comparePending = true;
		loop.compareKind = kind;
		loop.compareCommand = command;
	}
}

void
PrintTotals()
{
	for (uint32_t kind = 0; kind < KindCount; kind++)
	{
		const ShadowTotals &totals = s_totals[kind];
		if (totals.compared.load() + totals.notHandled.load() + totals.gaveUp.load() != 0)
		{
			fprintf(stderr, "[mnc-commands] shadow kind %u: %u compared, %u wrong local store, %u wrong main memory, %u left to the translated code, %u not possible on a copy\n", kind, totals.compared.load(), totals.wrongStore.load(), totals.wrongMemory.load(), totals.notHandled.load(), totals.gaveUp.load());
		}
	}
}

// The loop's place in the list. A list can call another one, which then has its own small buffer at
// the start of the scratch area.
struct LoopPlace
{
	uint32_t command;
	uint32_t end;
	uint32_t scratchStart;
	uint32_t callerEnd;
	uint32_t returnTo; // 0 = not in a called list

	explicit LoopPlace(const Job &job)
		: command(job.Register(RegisterCommand)), end(job.Register(RegisterEnd)), scratchStart(job.Register(RegisterScratchStart)), callerEnd(job.Register(RegisterCallerEnd)), returnTo(job.Register(RegisterReturnTo))
	{
	}

	void
	Store(const Job &job) const
	{
		job.ctx->gpr[RegisterCommand]._u32[0] = command;
		job.ctx->gpr[RegisterEnd]._u32[0] = end;
		job.ctx->gpr[RegisterScratchStart]._u32[0] = scratchStart;
		job.ctx->gpr[RegisterCallerEnd]._u32[0] = callerEnd;
		job.ctx->gpr[RegisterReturnTo]._u32[0] = returnTo;
	}
};

// Does the commands that go to another list: call (32, LS 0xC3E8), return (33, LS 0xC484) and
// jump (34, LS 0xC4B8). next: the command behind this one.
// Result: false when the translated code has to do it.
bool
ChangeList(Job &job, LoopPlace &place, uint32_t next, uint32_t kind)
{
	constexpr uint32_t ListBufferBytes = 1024u;
	if (kind == KindReturn)
	{
		if (place.returnTo == 0 || place.returnTo >= place.callerEnd)
		{
			return false; // the end of the caller's list is the translated loop's business
		}
		place.command = place.returnTo;
		place.end = place.callerEnd;
		place.scratchStart -= ListBufferBytes;
		place.returnTo = 0;
		return true;
	}
	if ((kind == KindCall) != (place.returnTo == 0))
	{
		return false;
	}
	const uint32_t buffer = kind == KindCall ? place.scratchStart : place.scratchStart - ListBufferBytes;
	const uint32_t list = job.Word(place.command + 4u); // the address, and in its low 10 bits the size / 16
	const uint32_t listBytes = (list & 0x3FFu) << 4;
	if (buffer + listBytes > LocalStoreBytes)
	{
		return false;
	}
	memcpy(job.At(buffer), vm_base + (list & ~0x3FFu), listBytes);
	place.command = buffer;
	if (kind == KindCall)
	{
		place.returnTo = next;
		place.callerEnd = place.end;
		place.scratchStart += ListBufferBytes;
		place.end = place.scratchStart;
	}
	return true;
}

// native: does commands until one comes up that needs the translated code. The last command in local
// store always goes there, since the loop's end is not at the place this hook returns to.
void
RunCommands(Job &job)
{
	LoopPlace place(job);
	const u128 link = job.ctx->gpr[0];
	const bool measures = MeasuresTime();
	for (;;)
	{
		const uint32_t kind = KindOfCommand(job, place.command);
		const uint32_t next = NextCommand(job, place.command, place.end, kind);
		const uint64_t start = measures ? __rdtsc() : 0;
		if (kind == KindCall || kind == KindReturn || kind == KindJump)
		{
			if (!ChangeList(job, place, next, kind))
			{
				break;
			}
		}
		else
		{
			if (next >= place.end || next <= place.command)
			{
				break;
			}
			job.SetWord(LsScratchNext, place.scratchStart);
			if (!RunCommand(job, place.command, next, kind))
			{
				break;
			}
			place.command = next;
		}
		if (measures)
		{
			CountTime(kind, true, __rdtsc() - start);
		}
	}
	job.ctx->gpr[0] = link;
	place.Store(job);
}

// Makes a DMA put visible to the rest of the machine: an SPU that holds a reservation on one of the
// lines loses it, and the RSX side is told.
void
FinishPut(const spu_context *self, uint32_t address, uint32_t size)
{
	for (uint32_t line = address & ~127u; line < address + size; line += 128u)
	{
		if (spu_coh_is_reserved(line))
		{
			spu_lockline_lock();
			spu_coh_notify_write_except(line, self);
			spu_lockline_unlock();
		}
	}
	if (g_spu_put_hook != nullptr)
	{
		g_spu_put_hook(address, size);
	}
}

// The translated code of a function of the job. The last one found for each address is kept: the
// runtime's lookup is a search.
TranslatedFunction
FindTranslated(const spu_context *ctx, uint32_t address)
{
	struct KnownFunction
	{
		uint32_t address;
		TranslatedFunction function;
	};
	thread_local KnownFunction t_known[64];
	KnownFunction &known = t_known[(address >> 3 ^ address >> 9) % 64u];
	if (known.address != address)
	{
		known.function = spu_lifted_lookup(ctx, address);
		known.address = address;
		if (known.function == nullptr)
		{
			fprintf(stderr, "[mnc-commands] no translated code at %05X\n", address);
			abort();
		}
	}
	return known.function;
}

} // namespace

void
RenderJob::PutToMainMemory(Job &job, uint32_t address, const uint8_t *bytes, uint32_t size)
{
	if (job.recorder == nullptr)
	{
		memcpy(vm_base + address, bytes, size);
		FinishPut(job.ctx, address, size);
		return;
	}
	PutRecorder &recorder = *job.recorder;
	if (recorder.putCount == PutRecorder::MaxPuts || size > PutRecorder::DataBytes - recorder.dataBytes)
	{
		job.gaveUp = true;
		return;
	}
	recorder.puts[recorder.putCount++] = {address, size, recorder.dataBytes};
	memcpy(recorder.data + recorder.dataBytes, bytes, size);
	recorder.dataBytes += size;
}

uint32_t
RenderJob::LoadBlock(Job &job, uint32_t address, uint32_t bytes)
{
	constexpr uint32_t FunctionLoadBlock = 0x38B8u;
	if (address < FirstMainMemoryAddress)
	{
		return address;
	}
	const uint32_t size = (bytes + 15u) & ~15u;
	const uint32_t start = job.Word(LsScratchNext);
	if (start + size > job.Word(LsScratchLimit))
	{
		const uint32_t arguments[] = {address, bytes};
		return CallTranslated(job, FunctionLoadBlock, arguments, 2u);
	}
	memcpy(job.At(start), vm_base + (address & ~15u), size);
	job.SetWord(LsScratchNext, start + size);
	return start | (address & 15u);
}

uint32_t
RenderJob::CallTranslated(Job &job, uint32_t address, const uint32_t *arguments, uint32_t argumentCount)
{
	// On a copy a called function may fill the command buffer, but must not send it off.
	constexpr uint32_t LargestStateWords = 96u;
	if (job.recorder != nullptr && job.Word(LsCommandBuffer + 8u) + LargestStateWords * 4u > job.Word(LsCommandBuffer + 4u))
	{
		job.gaveUp = true;
	}
	if (job.gaveUp)
	{
		return 0;
	}
	spu_context *ctx = job.ctx;
	const TranslatedFunction function = FindTranslated(ctx, address);
	for (uint32_t i = 0; i < argumentCount; i++)
	{
		ctx->gpr[3u + i]._u32[0] = arguments[i];
	}
	// As the translated code makes a call: the return address is only looked at, never jumped to.
	const u128 link = ctx->gpr[0];
	const int32_t image = static_cast<int32_t>(ctx->image_id);
	const uint32_t outerReturn = ctx->drain_ret_pc;
	ctx->gpr[0] = {};
	ctx->gpr[0]._u32[0] = CommandLoopEnd;
	ctx->drain_ret_pc = CommandLoopEnd;
	ctx->host_depth++;
	function(ctx);
	spu_drain_call(ctx, CommandLoopEnd);
	ctx->host_depth--;
	ctx->drain_ret_pc = outerReturn;
	spu_img_restore(ctx, image);
	ctx->gpr[0] = link;
	return ctx->gpr[3]._u32[0];
}

uint8_t *
RenderJob::ReserveCommands(Job &job, uint32_t words)
{
	const uint32_t current = job.Word(LsCommandBuffer + 8u);
	if (current + words * 4u <= job.Word(LsCommandBuffer + 4u))
	{
		return job.At(current);
	}
	if (job.recorder != nullptr)
	{
		job.gaveUp = true;
		return nullptr;
	}
	// The buffer's own callback sends it off and starts it again. Result 0 = there is room now.
	const uint32_t arguments[] = {LsCommandBuffer, words};
	if (CallTranslated(job, job.Word(LsCommandBuffer + 12u), arguments, 2u) != 0)
	{
		return nullptr;
	}
	return job.At(job.Word(LsCommandBuffer + 8u));
}

void
RenderJob::CommitCommands(Job &job, uint32_t words)
{
	job.SetWord(LsCommandBuffer + 8u, job.Word(LsCommandBuffer + 8u) + words * 4u);
}

// mnc: job 0x7D4D LS 0xA680, the top of the command loop (see the top of this file).
// Result: always zero, the translated code goes on with the command in register 84.
int
mnc_render_command_entry(spu_context *ctx)
{
	const CommandMode mode = Mode();
	const bool measures = MeasuresTime();
	if ((mode == CommandMode::Off && !measures) || t_onCopy)
	{
		return 0;
	}
	Job job = {ctx, ctx->ls, nullptr, false};
	LoopState &loop = t_loop;
	if (loop.translatedStart != 0)
	{
		CountTime(loop.translatedKind, false, __rdtsc() - loop.translatedStart);
		loop.translatedStart = 0;
	}
	if (loop.comparePending)
	{
		FinishComparison(job, loop);
	}
	if (mode == CommandMode::Native && !g_spu_render_commands_off)
	{
		RunCommands(job);
	}
	const uint32_t command = job.Register(RegisterCommand);
	const uint32_t kind = KindOfCommand(job, command);
	const uint32_t end = job.Register(RegisterEnd);
	const uint32_t next = NextCommand(job, command, end, kind);
	if (next < end && (kind < KindCall || kind > KindJump)) // others do not come back here right away
	{
		if (mode == CommandMode::Shadow)
		{
			StartComparison(job, loop, command, next, kind);
		}
		if (measures)
		{
			loop.translatedKind = kind;
			loop.translatedStart = __rdtsc();
		}
	}
	if ((measures || mode == CommandMode::Shadow) && IsPrintDue())
	{
		if (measures)
		{
			PrintTimes();
		}
		if (mode == CommandMode::Shadow)
		{
			PrintTotals();
		}
	}
	return 0;
}
