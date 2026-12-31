// mnc: what our replacements inside the render job (SPU job 0x7D4D) share: big-endian access to its
// local store and to guest memory, the fixed places in its local store, room in its RSX command
// buffer, and calls back into the translated code.

#ifndef MNC_RENDER_JOB_H
#define MNC_RENDER_JOB_H

#include <spu_context.h>

#include <cstdint>
#include <cstring>

// Guest memory (ps3recomp runtime).
extern "C" uint8_t *vm_base;

// ps3recomp's in-run comparison (libs/spurs/cellSpurs.c, SPURS_AB=rshort) flips this while a run is
// measured: nonzero = the original's commands, word for word.
extern "C" volatile int g_spu_render_short_commands_off;

// The same for the blocks of values that stand in for pixel programs (mnc_render_draw.cpp).
extern "C" volatile int g_spu_render_pixel_values_off;

namespace RenderJob
{

constexpr uint32_t LocalStoreBytes = SPU_LS_SIZE;

// Addresses below this one are local store addresses, all others are main memory.
constexpr uint32_t FirstMainMemoryAddress = 0x40000u;

// Fixed places in the render job's local store.
constexpr uint32_t LsScratchNext = 0x10B80u; // where the next copy from main memory goes
constexpr uint32_t LsScratchLimit = 0x10B90u; // end of that area
constexpr uint32_t LsCommandBuffer = 0x10BA0u; // the RSX command buffer: begin, end, current, callback
constexpr uint32_t LsSharedPointer = 0x10BB0u; // address of the state block shared with the PPU
constexpr uint32_t LsStateDefaults = 0x10910u; // 45 words: what each render state goes back to after an effect
constexpr uint32_t LsSavedStateDefaults = 0x109D0u; // the same, put aside
constexpr uint32_t LsSamplerDefaults = 0x10A90u; // 13 words: how textures are sampled unless told otherwise
constexpr uint32_t LsSavedSamplerDefaults = 0x10AD0u; // the same, put aside
constexpr uint32_t LsParameters = 0x10BE0u; // the parameters all effects share, 32 bytes each
constexpr uint32_t LsVertexMask = 0x12460u; // vertex attributes the current vertex program wants
constexpr uint32_t LsLockedStates = 0x12470u; // u16: groups of render states that must not change now

// Registers of the job's command loop that stay the same from command to command.
constexpr uint32_t RegisterEffectCache = 96u;

// The state block shared with the PPU, as far as more than one file needs it.
constexpr uint32_t SharedPixelProgram = 0x18u; // RSX offset of the pixel program that is set
constexpr uint32_t SharedVertexProgram = 0x1Cu; // RSX offset of the commands of the vertex program that is set
constexpr uint32_t SharedWorldRows = 0x240u; // the current model's matrix, 3 rows
constexpr uint32_t SharedView = 0x280u; // the viewport and its matrices, 128 bytes
constexpr uint32_t SharedVertexStreams = 0x300u; // mnc: guess, what the geometry submit gets as its state

constexpr uint32_t PassBytes = 48u; // a pass of an effect, see mnc_render_draw.cpp

// Big-endian reads and writes, for local store and guest memory alike.
inline uint16_t
Load16(const uint8_t *bytes)
{
	uint16_t value;
	memcpy(&value, bytes, sizeof(value));
	return __builtin_bswap16(value);
}

inline uint32_t
Load32(const uint8_t *bytes)
{
	uint32_t value;
	memcpy(&value, bytes, sizeof(value));
	return __builtin_bswap32(value);
}

inline void
Store16(uint8_t *bytes, uint16_t value)
{
	value = __builtin_bswap16(value);
	memcpy(bytes, &value, sizeof(value));
}

inline void
Store32(uint8_t *bytes, uint32_t value)
{
	value = __builtin_bswap32(value);
	memcpy(bytes, &value, sizeof(value));
}

// One DMA put a replacement makes. In a comparison it is only written down.
struct RecordedPut
{
	uint32_t address; // main memory
	uint32_t size;
	uint32_t dataOffset; // where its bytes start in PutRecorder::data
};

struct PutRecorder
{
	static constexpr uint32_t MaxPuts = 512u;
	static constexpr uint32_t DataBytes = 0x20000u;

	RecordedPut puts[MaxPuts] = {};
	uint8_t data[DataBytes] = {};
	uint32_t putCount = 0;
	uint32_t dataBytes = 0;
};

// The job a replacement works on: the real one, or in compare mode a copy of it.
struct Job
{
	spu_context *ctx; // registers and local store
	uint8_t *localStore; // ctx->ls
	PutRecorder *recorder; // null for the real job
	bool gaveUp; // only on a copy: something came up that has effects outside of it

	// True when the RSX commands have to be the original's word for word: on a copy, which is compared
	// with what the translated code writes. The real job may say the same in fewer commands. Reading a
	// command costs the RSX thread more than the words in it, and commands without an effect in our
	// renderer (emptying the RSX's caches) can be left out.
	bool
	NeedsExactCommands() const
	{
		return recorder != nullptr || g_spu_render_short_commands_off != 0;
	}

	// The preferred slot of a register.
	uint32_t
	Register(uint32_t number) const
	{
		return ctx->gpr[number]._u32[0];
	}

	uint8_t *
	At(uint32_t address)
	{
		return localStore + (address & (LocalStoreBytes - 1u));
	}

	const uint8_t *
	At(uint32_t address) const
	{
		return localStore + (address & (LocalStoreBytes - 1u));
	}

	uint32_t
	Word(uint32_t address) const
	{
		return Load32(At(address));
	}

	uint16_t
	Half(uint32_t address) const
	{
		return Load16(At(address));
	}

	uint8_t
	Byte(uint32_t address) const
	{
		return *At(address);
	}

	void
	SetWord(uint32_t address, uint32_t value)
	{
		Store32(At(address), value);
	}
};

// Writes words into the command buffer one after the other.
class CommandWriter
{
  public:
	explicit CommandWriter(uint8_t *start)
		: next(start)
	{
	}

	void
	Word(uint32_t value)
	{
		Store32(next, value);
		next += 4;
	}

	void
	Words(const uint8_t *bigEndianWords, uint32_t count)
	{
		memcpy(next, bigEndianWords, count * 4u);
		next += count * 4u;
	}

  private:
	uint8_t *next;
};

// The header of an RSX command: a method (register address) and how many arguments follow.
constexpr uint32_t
RsxCommand(uint32_t method, uint32_t argumentCount = 1u)
{
	return argumentCount << 18 | method;
}

// Calls a function of the translated job as the job's own code would. arguments: registers 3 and up.
// Result: register 3. On a copy the function may read main memory, but must not write there.
uint32_t CallTranslated(Job &job, uint32_t address, const uint32_t *arguments, uint32_t argumentCount);

// Copies local store to main memory as a DMA put does.
void PutToMainMemory(Job &job, uint32_t address, const uint8_t *bytes, uint32_t size);

// Makes sure that many words fit into the RSX command buffer; a full buffer is sent off first.
// Result: where to write them, or null when that failed.
uint8_t *ReserveCommands(Job &job, uint32_t words);

// Moves the command buffer's current position over words that have been written.
void CommitCommands(Job &job, uint32_t words);

// Sends one short run of words. Nothing goes out when the buffer cannot be made free.
template <uint32_t WordCount>
void
SendCommand(Job &job, const uint32_t (&words)[WordCount])
{
	if (uint8_t *room = ReserveCommands(job, WordCount))
	{
		CommandWriter out(room);
		for (const uint32_t word : words)
		{
			out.Word(word);
		}
		CommitCommands(job, WordCount);
	}
}

// mnc: LS 0x38B8, copies a block from main memory to the job's scratch area. An address that is in
// local store already is left as it is. Result: the block's local store address.
uint32_t LoadBlock(Job &job, uint32_t address, uint32_t bytes);

// mnc: LS 0xF510 and the main part of 0x1238, sets vertex program constants.
// reg: the first register. words: 4 for each register, at data (local store).
void SetVertexConstants(Job &job, uint32_t reg, uint32_t words, uint32_t data);

// mnc: LS 0x1BA8, changes a render state (mnc_render_state.cpp).
void SetRenderState(Job &job, uint32_t state, uint32_t value);

// The loaders of mnc_render_loaders.cpp, on a local store. Result: false when the translated code has to do it.
bool LoadMaterial(uint8_t *localStore, uint32_t material);
bool LoadEffect(uint8_t *localStore, uint32_t effectWord, uint32_t &loadedAddress);

// The same for a job, with the translated code to fall back on.
// LoadEffectAt: pointer = where the effect's address is; the result is where its copy is.
void LoadMaterialAt(Job &job, uint32_t material);
uint32_t LoadEffectAt(Job &job, uint32_t pointer);

// mnc_render_effects.cpp: the job's cache of effects. effect: main memory address.
// FindEffect loads the effect when it is not there. Result: its local store address.
uint32_t FindEffect(Job &job, uint32_t effect);
// Forgets an effect whose copy in main memory is about to change.
void DropEffect(Job &job, uint32_t effect);

// Our code for a kind of command. command: its address in local store.
// Result: false when the translated code has to do the whole command; then nothing it needs has changed.
using CommandFunction = bool (*)(Job &, uint32_t);

// mnc_render_draw.cpp
bool GlobalParameterCommand(Job &job, uint32_t command); // 10
bool GlobalTextureCommand(Job &job, uint32_t command); // 11
bool DrawStateCommand(Job &job, uint32_t command); // 19
bool DrawMaterialCommand(Job &job, uint32_t command); // 20
bool EndPassCommand(Job &job, uint32_t command); // 21
bool DrawModelCommand(Job &job, uint32_t command); // 48
bool DrawSkinnedModelCommand(Job &job, uint32_t command); // 49

// Sets everything one pass of an effect needs. All of them local store addresses.
void SetWholePass(Job &job, uint32_t pass, uint32_t effect, uint32_t material);
// Puts the render states a pass has changed back to their defaults.
void RestorePassStates(Job &job, uint32_t pass);
// Draws a mesh that consists of segments. skin: main memory address of its bones, 0 = none.
void SubmitModel(Job &job, uint32_t model, uint32_t skin);

// mnc_render_meshes.cpp
bool DrawArraysCommand(Job &job, uint32_t command); // 35
bool DrawIndicesCommand(Job &job, uint32_t command); // 36
bool OverrideMaterialCommand(Job &job, uint32_t command); // 47
bool DrawWholeModelCommand(Job &job, uint32_t command); // 51
bool DrawBonedModelCommand(Job &job, uint32_t command); // 52
void LoadOverrideMaterial(Job &job);

// mnc_render_matrices.cpp
bool SetMatricesCommand(Job &job, uint32_t command); // 13
bool SetViewportCommand(Job &job, uint32_t command); // 14
bool SelectModelMatrixCommand(Job &job, uint32_t command); // 44
bool LoadModelMatricesCommand(Job &job, uint32_t command); // 45

// Sends a model matrix and its products with the view and the projection to the vertex programs.
void SendModelMatrix(Job &job, uint32_t rows); // 4 rows; the fourth column is not looked at
void SendTranslation(Job &job, uint32_t row); // a model that is only moved

// mnc_render_state.cpp: all the small ones. Result: null when there is none for this kind.
CommandFunction StateCommandForKind(uint32_t kind);

// Copies the RSX commands from command up to next into the command buffer.
// Result: false when they do not fit.
bool CopyRsxCommands(Job &job, uint32_t command, uint32_t next);

} // namespace RenderJob

#endif // MNC_RENDER_JOB_H
