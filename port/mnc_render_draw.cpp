// mnc: the render job's draw commands (SPU job 0x7D4D) as our own code.
//
// What the game does. The render job reads a list of commands the PPU recorded and turns them into
// RSX commands. One of them, "draw state", comes before nearly every mesh: it names a shader effect, one
// of its passes and a material, and everything the RSX has to know for them is sent: render states,
// vertex program and constants, textures, and the pixel program. The RSX has no constants for pixel
// programs, so the job patches the values into a copy of the program and sends that copy to a ring in
// the graphics card's memory, again for every draw.
//
// What we do instead. Our renderer knows the programs already and only wants the values. So a small
// block goes to the ring that names the program and lists the values (ps3recomp's
// rsx_pixel_values.h), and the renderer puts the two together. The ring holds many times as many
// draws like that, and this thread no longer stands still because the RSX thread is behind.
// MNC_PIXEL_VALUES=0 goes back to whole programs. MNC_PIXEL_VALUES=check sends blocks, but builds
// each program too, as the game does, and compares it with what the block says.
//
// Why replace it. It is the biggest part of the render job's time, and the render job's thread is
// what the frame rate hangs on. mnc_render_commands.cpp calls these functions, and has a mode that
// compares each of them with the translated code.
//
// Layouts. All the structures here are the game's, big endian, in the job's local store; the offsets
// below were read from the job's code.

#include "mnc_render_job.h"

// The block of values our renderer takes in place of a pixel program.
#include <rsx_pixel_values.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

using namespace RenderJob;

namespace
{

// More fixed places in the render job's local store.
constexpr uint32_t LsKeptProgramAddress = 0x12480u; // main memory address of the pixel program kept at LsKeptProgram
constexpr uint32_t LsKeptProgram = 0x12490u;
constexpr uint32_t LargestKeptProgram = 0x1800u; // bigger ones go through the scratch area every time

// The state block shared with the PPU.
constexpr uint32_t SharedProgramOffset = 0x04u; // RSX offset of the last pixel program sent to the ring
constexpr uint32_t SharedProgramAddress = 0x0Cu; // its main memory address, 0 = none yet
constexpr uint32_t SharedBooleans = 0x20u; // the vertex program's boolean constants, a bit each
constexpr uint32_t SharedUnitMaxLod = 0x30u; // u16 per texture unit: its largest mip level
constexpr uint32_t SharedUnitMinLod = 0x50u; // u16 per texture unit
constexpr uint32_t SharedUnitAnisotropy = 0x70u; // u8 per texture unit
constexpr uint32_t SharedRing = 0x140u; // the pixel program ring, see below
constexpr uint32_t SharedProgramLocation = 0x38Fu; // s8: 0 = pixel programs of the ring are in main memory; mnc: guess

// The pixel program ring in the graphics card's memory, which is part of guest memory like any other.
constexpr uint32_t RingRsxPosition = 0x00u; // how far the RSX has come, as last read
constexpr uint32_t RingPosition = 0x04u; // where the next program goes
constexpr uint32_t RingBytes = 0x08u;
constexpr uint32_t RingAddress = 0x0Cu; // its guest address
constexpr uint32_t RingSemaphore = 0x10u; // index of the semaphore the RSX writes its position to
constexpr uint32_t RingRsxOffset = 0x1Cu; // the ring as the RSX addresses it

// A pass of an effect, 48 bytes.
constexpr uint32_t PassVertexProgram = 0x00u; // index
constexpr uint32_t PassVertexBindings = 0x04u; // -> {u8 value, u8 slot}, count (u16) at 0x08
constexpr uint32_t PassPixelProgram = 0x14u; // index
constexpr uint32_t PassPixelBindings = 0x18u; // -> {u8 value, u8 slot}, count at 0x1C
constexpr uint32_t PassGlobalBindings = 0x20u; // -> {u8 global parameter, u8 slot}, count at 0x24; pixel program
constexpr uint32_t PassRenderStates = 0x28u; // -> {state, value}, count at 0x2C

// Programs. Slots tell where a value goes: {u8 type, u8 patch count, u16 register, unit or first patch}.
constexpr uint32_t VertexProgramBytes = 44u;
constexpr uint32_t PixelProgramBytes = 52u;
constexpr uint32_t ProgramSlots = 0x04u; // -> 8 bytes each
constexpr uint32_t VertexProgramCommands = 0x14u; // RSX offset of the commands that load and set it
constexpr uint32_t VertexProgramMask = 0x1Cu; // u16: the attributes it reads
constexpr uint32_t PixelProgramCode = 0x0Cu; // main memory address of its microcode
constexpr uint32_t PixelProgramCodeBytes = 0x10u; // u16
constexpr uint32_t PixelProgramPatches = 0x14u; // -> u16 each: row in the program << 4 | row of the value
constexpr uint32_t PixelProgramReady = 0x1Cu; // RSX offset of a program that needs no patches, or 0
constexpr uint32_t PixelProgramInputs = 0x20u; // the vertex program outputs it reads
constexpr uint32_t PixelProgramCoordMask = 0x24u; // u16: texture coordinates with settings of their own
constexpr uint32_t PixelProgramCoordBits = 0x26u; // u16: bit 0 of each setting
constexpr uint32_t PixelProgramCoordBits4 = 0x28u; // u16: bit 4 of each setting
constexpr uint32_t PixelProgramControl = 0x2Cu;
constexpr uint32_t PixelProgramRegisters = 0x30u; // u8

// Tables in the job's image.
constexpr uint32_t LsWrapTable = 0x10720u; // address mode of a sampler -> the RSX's
constexpr uint32_t LsMagFilterTable = 0x10740u;
constexpr uint32_t LsConvolutionTable = 0x10730u;
constexpr uint32_t LsMinFilterTable = 0x10750u; // 7 entries for each mip filter
constexpr uint32_t LsAnisotropyTable = 0x10770u;
constexpr uint32_t LsRowsOfType = 0x10B10u; // constant registers a value of a type takes

// Functions of the translated job that are still used.
constexpr uint32_t FunctionSetVertexTexture = 0x4BB0u; // (program, slot, texture, override count, overrides)
constexpr uint32_t FunctionSetVertexTextureOnly = 0x4B8u; // (program, slot, texture), sampled as before
constexpr uint32_t FunctionSetVertexSampler = 0x4458u; // (unit, type, texture, override count, overrides)
constexpr uint32_t FunctionSubmitSegment = 0x8280u; // (streams, command buffer, segment, skin, model rows, view, vertex mask, shared block)
constexpr uint32_t FunctionAllocateProgram = 0x6B88u; // (where the offset goes, bytes)

constexpr uint32_t TypeTexture = 0u;
constexpr uint32_t TypeBoolean = 7u;

// RSX methods, as they stand in a command header, and the header of a command with one argument.
constexpr uint32_t MethodPixelProgram = 0x08E4u;
constexpr uint32_t MethodTexCoordControl = 0x0B40u;
constexpr uint32_t MethodTextureControl2 = 0x0B00u;
constexpr uint32_t MethodTextureControl3 = 0x1840u;
constexpr uint32_t MethodTextureOffset = 0x1A00u; // and format; 32 bytes of methods per unit
constexpr uint32_t MethodTextureAddress = 0x1A08u;
constexpr uint32_t MethodTextureControl0 = 0x1A0Cu;
constexpr uint32_t MethodTextureControl1 = 0x1A10u;
constexpr uint32_t MethodTextureFilter = 0x1A14u;
constexpr uint32_t MethodTextureRect = 0x1A18u;
constexpr uint32_t MethodTextureBorder = 0x1A1Cu;
constexpr uint32_t MethodSemaphoreOffset = 0x1D6Cu;
constexpr uint32_t MethodSemaphoreRelease = 0x1D74u;
constexpr uint32_t MethodShaderControl = 0x1D60u;
constexpr uint32_t MethodVertexConstants = 0x1EFCu; // register, then up to 32 words
constexpr uint32_t MethodInvalidateTextures = 0x1FD8u;
constexpr uint32_t MethodOutputMask = 0x1FF4u;
constexpr uint32_t MethodBooleans = 0x1FF8u;
constexpr uint32_t RsxCallBit = 2u; // RSX command: call the commands at the address in the other bits

uint32_t
SharedBlock(const Job &job)
{
	return job.Word(LsSharedPointer);
}

} // namespace

void
RenderJob::SetVertexConstants(Job &job, uint32_t reg, uint32_t words, uint32_t data)
{
	constexpr uint32_t BlockWords = 32u; // the RSX takes 8 registers at once
	const uint32_t blocks = words / BlockWords;
	const uint32_t rest = words % BlockWords;
	const uint32_t commandWords = blocks * (BlockWords + 2u) + (rest != 0 ? rest + 2u : 0u);
	uint8_t *room = ReserveCommands(job, commandWords);
	if (room == nullptr)
	{
		return;
	}
	CommandWriter out(room);
	for (uint32_t i = 0; i < blocks; i++)
	{
		out.Word(RsxCommand(MethodVertexConstants, BlockWords + 1u));
		out.Word(reg);
		out.Words(job.At(data), BlockWords);
		reg += BlockWords / 4u;
		data += BlockWords * 4u;
	}
	if (rest != 0)
	{
		out.Word(RsxCommand(MethodVertexConstants, rest + 1u));
		out.Word(reg);
		out.Words(job.At(data), rest);
	}
	CommitCommands(job, commandWords);
}

namespace
{

// mnc: LS 0x1948, gives a value to the vertex program.
// program, slot: which of its slots. value: local store. count: array elements.
void
SetVertexValue(Job &job, uint32_t program, uint32_t slot, uint32_t value, uint32_t count)
{
	const uint32_t entry = job.Word(program + ProgramSlots) + slot * 8u;
	const uint32_t type = job.Byte(entry);
	const uint32_t reg = job.Half(entry + 2u);
	if (type != TypeBoolean)
	{
		SetVertexConstants(job, reg, job.Byte(LsRowsOfType + type) * count * 4u, value);
		return;
	}
	const uint32_t booleans = SharedBlock(job) + SharedBooleans;
	const uint32_t bit = reg < 32u ? 1u << reg : 0u;
	job.SetWord(booleans, job.Word(value) != 0 ? job.Word(booleans) | bit : job.Word(booleans) & ~bit);
	if (uint8_t *room = ReserveCommands(job, 2u))
	{
		CommandWriter out(room);
		out.Word(RsxCommand(MethodBooleans));
		out.Word(job.Word(booleans));
		CommitCommands(job, 2u);
	}
}

// How a texture is sampled: the game's 13 words, a set of defaults with the parameter's overrides.
struct Sampler
{
	enum
	{
		WrapS,
		WrapT,
		WrapR,
		BorderColor,
		MagFilter,
		MinFilter,
		MipFilter,
		LodBias, // float
		MinLod,
		Anisotropy,
		TrilinearOptimization, // mnc: guess, the low byte of TEXTURE_CONTROL2
		MaxLod,
		DepthCompare, // mnc: guess, bits 28 and up of the address command
		WordCount
	};
	uint32_t words[WordCount];
};

// The bias as the RSX wants it: a signed number with 8 bits behind the point, 13 bits in all.
uint32_t
LodBiasBits(uint32_t floatBits)
{
	float bias;
	memcpy(&bias, &floatBits, sizeof(bias));
	const float scaled = bias * 256.0f;
	constexpr float Limit = 2147483648.0f;
	if (std::isnan(scaled) || scaled >= Limit || scaled < -Limit)
	{
		return (floatBits & 0x80000000u) != 0 ? 0u : 0x1FFFu; // the SPU saturates
	}
	return static_cast<uint32_t>(static_cast<int32_t>(scaled)) & 0x1FFFu;
}

// Switches a texture unit off.
void
ClearPixelTexture(Job &job, uint32_t unit)
{
	SendCommand(job, {RsxCommand(MethodTextureControl0 + (unit & 0xFFu) * 32u), 0u});
}

// What the RSX has to know about a texture itself.
struct TextureBits
{
	uint32_t offset;
	uint32_t format;
	uint32_t control1; // the order of its components
	uint32_t rect; // width and height
	uint32_t control3; // depth and pitch
};

// words: the game's 32 bytes of RSX words for the texture.
TextureBits
BitsOfTexture(const uint8_t *words)
{
	const uint32_t format = words[0];
	const uint32_t mipLevels = words[1];
	const uint32_t dimension = words[2];
	const uint32_t cubeAndBorder = words[3];
	const uint32_t location = words[0xE] + 1u; // main memory is 2, the graphics card's 1
	TextureBits bits;
	bits.offset = Load32(words + 0x14);
	bits.format = mipLevels << 16 | format << 8 | dimension << 4 | cubeAndBorder << 2 | 8u | location;
	bits.control1 = Load32(words + 0x4);
	bits.rect = static_cast<uint32_t>(Load16(words + 0x8)) << 16 | Load16(words + 0xA);
	bits.control3 = static_cast<uint32_t>(Load16(words + 0xC)) << 20 | Load32(words + 0x10);
	return bits;
}

// Writes the commands that tell what a texture is, in the original's order.
constexpr uint32_t TextureWords = 9u;

void
WriteTexture(CommandWriter &out, uint32_t unit, const TextureBits &bits)
{
	const uint32_t unitMethods = (unit & 0xFFu) * 32u;
	out.Word(RsxCommand(MethodTextureOffset + unitMethods, 2u));
	out.Word(bits.offset);
	out.Word(bits.format);
	out.Word(RsxCommand(MethodTextureRect + unitMethods));
	out.Word(bits.rect);
	out.Word(RsxCommand(MethodTextureControl3 + (unit & 0xFFu) * 4u));
	out.Word(bits.control3);
	out.Word(RsxCommand(MethodTextureControl1 + unitMethods));
	out.Word(bits.control1);
}

// How a texture is sampled, as the RSX wants it.
struct SamplerBits
{
	uint32_t address; // wrap modes, gamma
	uint32_t control0; // mip levels, anisotropy, on or off
	uint32_t filter;
	uint32_t border; // its color
	uint32_t control2;
};

// Writes the commands for the sampling, in the original's order.
constexpr uint32_t SamplerWords = 10u;

void
WriteSampler(CommandWriter &out, uint32_t unit, const SamplerBits &bits)
{
	const uint32_t unitMethods = (unit & 0xFFu) * 32u;
	out.Word(RsxCommand(MethodTextureControl0 + unitMethods));
	out.Word(bits.control0);
	out.Word(RsxCommand(MethodTextureFilter + unitMethods));
	out.Word(bits.filter);
	out.Word(RsxCommand(MethodTextureControl2 + (unit & 0xFFu) * 4u));
	out.Word(bits.control2);
	out.Word(RsxCommand(MethodTextureBorder + unitMethods));
	out.Word(bits.border);
	out.Word(RsxCommand(MethodTextureAddress + unitMethods));
	out.Word(bits.address);
}

// Writes all of a unit in three commands instead of nine: eight of its registers follow one another.
constexpr uint32_t ShortUnitWords = 13u;

void
WriteShortUnit(CommandWriter &out, uint32_t unit, const TextureBits &texture, const SamplerBits &sampler)
{
	out.Word(RsxCommand(MethodTextureOffset + (unit & 0xFFu) * 32u, 8u));
	out.Word(texture.offset);
	out.Word(texture.format);
	out.Word(sampler.address);
	out.Word(sampler.control0);
	out.Word(texture.control1);
	out.Word(sampler.filter);
	out.Word(texture.rect);
	out.Word(sampler.border);
	out.Word(RsxCommand(MethodTextureControl3 + (unit & 0xFFu) * 4u));
	out.Word(texture.control3);
	out.Word(RsxCommand(MethodTextureControl2 + (unit & 0xFFu) * 4u));
	out.Word(sampler.control2);
}

// The command that switches a unit on: mip levels it may use and anisotropic filtering.
uint32_t
TextureControl0Bits(uint32_t mipLevels, uint32_t minLod, uint32_t maxLod, uint32_t anisotropy)
{
	const uint32_t lastLevel = (mipLevels - 1u) & 0xFFFFu;
	const uint32_t usedMaxLod = maxLod < lastLevel ? maxLod : lastLevel;
	const uint32_t usedMinLod = minLod < lastLevel ? minLod : lastLevel;
	return 0x80000000u | usedMinLod << 27 | (usedMaxLod << 8 & 0xFFFFu) << 7 | anisotropy << 4;
}

// mnc: LS 0x5038, sets a texture unit.
// texture: the game's record of it (local store), 0 = switch the unit off.
// overrides: overrideCount pairs {sampler word, value}.
void
SetPixelTexture(Job &job, uint32_t unit, uint32_t texture, uint32_t overrideCount, uint32_t overrides)
{
	if (texture == 0)
	{
		ClearPixelTexture(job, unit);
		return;
	}
	constexpr uint32_t CommandWords = TextureWords + SamplerWords;
	static_assert(ShortUnitWords <= CommandWords);
	uint8_t *room = ReserveCommands(job, CommandWords + 1u); // the original asks for one more than it writes
	if (room == nullptr)
	{
		return;
	}
	CommandWriter out(room);
	const uint8_t *words = job.At(texture);
	const TextureBits textureBits = BitsOfTexture(words);

	// How it is sampled.
	Sampler sampler;
	for (uint32_t i = 0; i < Sampler::WordCount; i++)
	{
		sampler.words[i] = job.Word(LsSamplerDefaults + i * 4u);
	}
	for (uint32_t i = 0; i < overrideCount; i++)
	{
		const uint32_t which = job.Word(overrides + i * 8u);
		if (which < Sampler::WordCount)
		{
			sampler.words[which] = job.Word(overrides + i * 8u + 4u);
		}
	}
	const uint32_t magFilter = sampler.words[Sampler::MagFilter];
	const uint32_t minFilter = sampler.words[Sampler::MinFilter];
	const uint32_t mipFilter = sampler.words[Sampler::MipFilter];
	const uint32_t maxLod = sampler.words[Sampler::MaxLod] & 0xFFFFu;
	const uint32_t minLod = sampler.words[Sampler::MinLod] & 0xFFFFu;
	constexpr uint32_t FilterAnisotropic = 3u;
	const bool anisotropic = magFilter == FilterAnisotropic || minFilter == FilterAnisotropic;
	const uint32_t anisotropy = anisotropic ? job.Byte(LsAnisotropyTable + sampler.words[Sampler::Anisotropy]) : 0u;
	const uint32_t shared = SharedBlock(job);
	Store16(job.At(shared + SharedUnitMaxLod + unit * 2u), static_cast<uint16_t>(maxLod));
	Store16(job.At(shared + SharedUnitMinLod + unit * 2u), static_cast<uint16_t>(minLod));
	*job.At(shared + SharedUnitAnisotropy + unit) = static_cast<uint8_t>(anisotropy);

	SamplerBits bits;
	bits.control0 = TextureControl0Bits(words[1], minLod, maxLod, anisotropy);
	const uint32_t strongerFilter = magFilter > minFilter ? magFilter : minFilter;
	const uint32_t convolution = job.Byte(LsConvolutionTable + strongerFilter);
	const uint32_t minAndMipFilter = job.Byte(LsMinFilterTable + mipFilter * 7u + minFilter);
	const uint32_t rsxMagFilter = job.Byte(LsMagFilterTable + magFilter);
	bits.filter = LodBiasBits(sampler.words[Sampler::LodBias]) | convolution << 13 | minAndMipFilter << 16 | rsxMagFilter << 24;
	bits.control2 = (sampler.words[Sampler::TrilinearOptimization] & 0xFFu) | 0x2D00u;
	bits.border = sampler.words[Sampler::BorderColor];
	const uint32_t wrapS = job.Byte(LsWrapTable + sampler.words[Sampler::WrapS]);
	const uint32_t wrapT = job.Byte(LsWrapTable + sampler.words[Sampler::WrapT]);
	const uint32_t wrapR = job.Byte(LsWrapTable + sampler.words[Sampler::WrapR]);
	const uint32_t gamma = words[0xF] & 7u;
	bits.address = wrapS | wrapT << 8 | wrapR << 16 | gamma << 20 | sampler.words[Sampler::DepthCompare] << 28;

	if (!job.NeedsExactCommands())
	{
		WriteShortUnit(out, unit, textureBits, bits);
		CommitCommands(job, ShortUnitWords);
		return;
	}
	WriteTexture(out, unit, textureBits);
	WriteSampler(out, unit, bits);
	CommitCommands(job, CommandWords);
}

// mnc: LS 0x3F30, puts another texture into a unit that goes on sampling as before.
void
ChangePixelTexture(Job &job, uint32_t unit, uint32_t texture)
{
	if (texture == 0)
	{
		ClearPixelTexture(job, unit);
		return;
	}
	const uint8_t *words = job.At(texture);
	if (uint8_t *room = ReserveCommands(job, TextureWords))
	{
		CommandWriter out(room);
		WriteTexture(out, unit, BitsOfTexture(words));
		CommitCommands(job, TextureWords);
	}
	// Only the number of mip levels can be different now.
	const uint32_t shared = SharedBlock(job);
	const uint32_t minLod = job.Half(shared + SharedUnitMinLod + unit * 2u);
	const uint32_t maxLod = job.Half(shared + SharedUnitMaxLod + unit * 2u);
	const uint32_t anisotropy = job.Byte(shared + SharedUnitAnisotropy + unit);
	SendCommand(job, {RsxCommand(MethodTextureControl0 + (unit & 0xFFu) * 32u), TextureControl0Bits(words[1], minLod, maxLod, anisotropy)});
}

// mnc: LS 0x390, makes a vertex program the current one. The PPU has written the commands for it already.
void
SetVertexProgram(Job &job, uint32_t program)
{
	const uint32_t shared = SharedBlock(job);
	const uint32_t commands = job.Word(program + VertexProgramCommands);
	if (commands == job.Word(shared + SharedVertexProgram))
	{
		return;
	}
	if (uint8_t *room = ReserveCommands(job, 1u))
	{
		Store32(room, commands | RsxCallBit);
		CommitCommands(job, 1u);
	}
	job.SetWord(shared + SharedVertexProgram, commands);
	job.SetWord(LsVertexMask, job.Half(program + VertexProgramMask));
}

// mnc: LS 0x37F0, patches one value into a pixel program.
// program, slot: which of its slots. value, code: local store, the value and the microcode.
void
PatchPixelValue(Job &job, uint32_t program, uint32_t slot, uint32_t value, uint32_t code)
{
	const uint32_t entry = job.Word(program + ProgramSlots) + slot * 8u;
	const uint32_t patchCount = job.Byte(entry + 1u);
	const uint8_t *patch = job.At(job.Word(program + PixelProgramPatches) + job.Half(entry + 2u) * 2u);
	for (uint32_t i = 0; i < patchCount; i++, patch += 2)
	{
		const uint32_t place = Load16(patch);
		const uint8_t *from = job.At((value + (place & 15u) * 16u) & ~15u);
		uint8_t *to = job.At((code + (place >> 4) * 16u) & ~15u);
		// Pixel programs hold their constants with the halves of each word swapped.
		for (uint32_t word = 0; word < 16u; word += 4u)
		{
			uint32_t bits;
			memcpy(&bits, from + word, sizeof(bits));
			bits = bits << 16 | bits >> 16;
			memcpy(to + word, &bits, sizeof(bits));
		}
	}
}

// mnc: LS 0x6B88, finds room for a pixel program in the ring.
// Result: its main memory address; its RSX offset is in the shared block then.
uint32_t
AllocatePixelProgram(Job &job, uint32_t bytes)
{
	const uint32_t shared = SharedBlock(job);
	const uint32_t ring = shared + SharedRing;
	const uint32_t size = (bytes + 127u) & ~127u;
	const uint32_t ringBytes = job.Word(ring + RingBytes);
	const uint32_t rsxPosition = job.Word(ring + RingRsxPosition);
	uint32_t position = job.Word(ring + RingPosition);
	bool mustWait = rsxPosition > position && rsxPosition <= position + size;
	if (!mustWait && position + size > ringBytes)
	{
		mustWait = rsxPosition <= size;
		position = mustWait ? position : 0u;
	}
	if (mustWait)
	{
		// The RSX is not that far yet. The translated function reads its position again until it is.
		if (job.recorder != nullptr)
		{
			job.gaveUp = true;
			return 0;
		}
		const uint32_t arguments[] = {shared + SharedProgramOffset, bytes};
		return CallTranslated(job, FunctionAllocateProgram, arguments, 2u);
	}
	job.SetWord(ring + RingPosition, position + size);
	const uint32_t ringAddress = job.Word(ring + RingAddress);
	const uint32_t address = ringAddress + position;

	// Once the RSX comes by here it is done with everything before the last program. The original says so
	// before each program. We do it once in every ReleaseBytes of the ring, and when it starts over:
	// room comes free in larger pieces then, and the RSX thread has that many fewer commands to run.
	constexpr uint32_t ReleaseBytes = 0x8000u;
	const uint32_t lastAddress = job.Word(shared + SharedProgramAddress);
	const uint32_t lastPosition = lastAddress - ringAddress;
	const bool due = job.NeedsExactCommands() || position < lastPosition || position / ReleaseBytes != lastPosition / ReleaseBytes;
	if (lastAddress != 0 && due)
	{
		if (uint8_t *room = ReserveCommands(job, 4u))
		{
			CommandWriter out(room);
			out.Word(RsxCommand(MethodSemaphoreOffset));
			out.Word((job.Word(ring + RingSemaphore) & 0xFFu) << 4);
			out.Word(RsxCommand(MethodSemaphoreRelease));
			out.Word(lastAddress == ringAddress + ringBytes ? 0u : lastAddress - ringAddress);
			CommitCommands(job, 4u);
		}
	}
	job.SetWord(shared + SharedProgramOffset, position + job.Word(ring + RingRsxOffset));
	job.SetWord(shared + SharedProgramAddress, address);
	return address;
}

// Calls use(slot, value) for each value that a pass puts into its pixel program: the slot of the
// program and the local store address of the value.
// pass: local store. material: the values and their types.
template <typename Use>
void
ForEachPixelValue(const Job &job, uint32_t pass, uint32_t material, const Use &use)
{
	const uint32_t values = job.Word(material);
	const uint32_t types = job.Word(material + 0xCu);
	const uint32_t bindings = job.Word(pass + PassPixelBindings);
	const uint32_t bindingCount = job.Half(pass + PassPixelBindings + 4u);
	for (uint32_t i = 0; i < bindingCount; i++)
	{
		const uint32_t value = job.Byte(bindings + i * 2u);
		if (job.Byte(types + value) != TypeTexture)
		{
			use(job.Byte(bindings + i * 2u + 1u), job.Word(values + value * 4u));
		}
	}
	const uint32_t globals = job.Word(pass + PassGlobalBindings);
	const uint32_t globalCount = job.Half(pass + PassGlobalBindings + 4u);
	for (uint32_t i = 0; i < globalCount; i++)
	{
		const uint32_t parameter = LsParameters + job.Byte(globals + i * 2u) * 32u;
		use(job.Byte(globals + i * 2u + 1u), job.Word(parameter + 0x18u));
	}
}

// The first part of LS 0x6DE0: a copy of a pixel program with the current values in it.
// Result: where it is in local store.
uint32_t
BuildPixelProgram(Job &job, uint32_t pass, uint32_t program, uint32_t material)
{
	const uint32_t codeAddress = job.Word(program + PixelProgramCode);
	const uint32_t codeBytes = job.Half(program + PixelProgramCodeBytes);
	uint32_t code = LsKeptProgram;
	if (codeAddress != job.Word(LsKeptProgramAddress))
	{
		if (codeBytes > LargestKeptProgram)
		{
			code = job.Word(LsScratchNext);
		}
		else
		{
			job.SetWord(LsKeptProgramAddress, codeAddress);
		}
		memcpy(job.At(code), vm_base + codeAddress, codeBytes);
	}

	ForEachPixelValue(job, pass, material, [&job, program, code](uint32_t slot, uint32_t value)
		{ PatchPixelValue(job, program, slot, value, code); });
	return code;
}

// What MNC_PIXEL_VALUES asks for (see the top of this file).
enum class PixelValueMode
{
	Off,
	On,
	Check
};

PixelValueMode
WantedPixelValueMode()
{
	static const PixelValueMode mode = []
	{
		const char *text = getenv("MNC_PIXEL_VALUES");
		if (text == nullptr || strcmp(text, "1") == 0)
		{
			return PixelValueMode::On;
		}
		if (strcmp(text, "check") == 0)
		{
			fprintf(stderr, "[mnc-values] comparing blocks of values with whole pixel programs\n");
			return PixelValueMode::Check;
		}
		fprintf(stderr, "[mnc-values] MNC_PIXEL_VALUES=%s: whole pixel programs\n", text);
		return PixelValueMode::Off;
	}();
	return mode;
}

// Is a block what the game's own code makes of the program? For MNC_PIXEL_VALUES=check. Prints the
// first differences, and now and then how many blocks were looked at.
void
CheckPixelValues(Job &job, uint32_t pass, uint32_t program, uint32_t material, const uint8_t *block)
{
	static uint32_t s_checked;
	static uint32_t s_different;
	const uint32_t codeAddress = job.Word(program + PixelProgramCode);
	const uint32_t codeBytes = job.Half(program + PixelProgramCodeBytes);
	const uint8_t *const theirs = job.At(BuildPixelProgram(job, pass, program, material));

	static uint8_t s_ours[RSX_PIXEL_VALUES_ROWS * 16u];
	memcpy(s_ours, vm_base + codeAddress, codeBytes);
	const uint32_t count = Load32(block + RSX_PIXEL_VALUES_COUNT);
	const uint8_t *const values = block + RSX_PIXEL_VALUES_DATA;
	const uint8_t *const rows = values + count * 16u;
	for (uint32_t i = 0; i < count; i++)
	{
		for (uint32_t word = 0; word < 16u; word += 4u)
		{
			const uint32_t bits = Load32(values + i * 16u + word);
			Store32(s_ours + Load16(rows + i * 2u) * 16u + word, bits << 16 | bits >> 16);
		}
	}

	s_checked++;
	if (memcmp(s_ours, theirs, codeBytes) != 0)
	{
		s_different++;
		uint32_t row = 0;
		while (memcmp(s_ours + row * 16u, theirs + row * 16u, 16u) == 0)
		{
			row++;
		}
		if (s_different <= 20u)
		{
			fprintf(stderr, "[mnc-values] DIFFERENT: program %08X (%u bytes), %u values, first in row %u\n", codeAddress, codeBytes, count, row);
		}
	}
	if (s_checked % 200000u == 0)
	{
		fprintf(stderr, "[mnc-values] %u blocks compared, %u different\n", s_checked, s_different);
	}
}

// Our own way of LS 0x6DE0: a block for our renderer that names the program and lists its values.
// Result: false when the program has to go out whole; nothing has been sent then.
bool
SendPixelValues(Job &job, uint32_t pass, uint32_t program, uint32_t material)
{
	const uint32_t codeBytes = job.Half(program + PixelProgramCodeBytes);
	if (job.NeedsExactCommands() || g_spu_render_pixel_values_off != 0 || WantedPixelValueMode() == PixelValueMode::Off ||
		codeBytes > RSX_PIXEL_VALUES_ROWS * 16u)
	{
		return false;
	}
	alignas(16) uint8_t block[RSX_PIXEL_VALUES_SIZE(RSX_PIXEL_VALUES_MOST)];
	uint8_t rows[RSX_PIXEL_VALUES_MOST * 2u];
	uint32_t count = 0;
	bool fits = true;
	ForEachPixelValue(job, pass, material, [&](uint32_t slot, uint32_t value)
		{
		const uint32_t entry = job.Word(program + ProgramSlots) + slot * 8u;
		const uint32_t patchCount = job.Byte(entry + 1u);
		const uint8_t *patch = job.At(job.Word(program + PixelProgramPatches) + job.Half(entry + 2u) * 2u);
		if (count + patchCount > RSX_PIXEL_VALUES_MOST)
		{
			fits = false;
			return;
		}
		// As in PatchPixelValue. The renderer wants the values as they are, not swapped.
		for (uint32_t i = 0; i < patchCount; i++, patch += 2, count++)
		{
			const uint32_t place = Load16(patch);
			fits = fits && (place >> 4) < RSX_PIXEL_VALUES_ROWS;
			rows[count * 2u] = static_cast<uint8_t>(place >> 12);
			rows[count * 2u + 1u] = static_cast<uint8_t>(place >> 4);
			memcpy(block + RSX_PIXEL_VALUES_DATA + count * 16u, job.At((value + (place & 15u) * 16u) & ~15u), 16u);
		} });
	if (!fits)
	{
		return false;
	}
	memcpy(block, RSX_PIXEL_VALUES_MARK, 16u);
	Store32(block + RSX_PIXEL_VALUES_PROGRAM, job.Word(program + PixelProgramCode));
	Store32(block + RSX_PIXEL_VALUES_BYTES, codeBytes);
	Store32(block + RSX_PIXEL_VALUES_COUNT, count);
	Store32(block + RSX_PIXEL_VALUES_COUNT + 4u, 0u);
	memcpy(block + RSX_PIXEL_VALUES_DATA + count * 16u, rows, count * 2u);
	if (WantedPixelValueMode() == PixelValueMode::Check)
	{
		CheckPixelValues(job, pass, program, material, block);
	}
	const uint32_t blockBytes = RSX_PIXEL_VALUES_SIZE(count);
	PutToMainMemory(job, AllocatePixelProgram(job, blockBytes), block, blockBytes);
	return true;
}

// mnc: LS 0x6DE0, sends a pixel program with the current values in it to the ring, or a block of values
// in its place. pass, program: local store. material: the values and their types.
// Result: the program's RSX offset, or the block's.
uint32_t
SendPixelProgram(Job &job, uint32_t pass, uint32_t program, uint32_t material)
{
	if (!SendPixelValues(job, pass, program, material))
	{
		const uint32_t code = BuildPixelProgram(job, pass, program, material);
		const uint32_t codeBytes = job.Half(program + PixelProgramCodeBytes);
		const uint32_t address = AllocatePixelProgram(job, codeBytes);
		if (!job.gaveUp)
		{
			PutToMainMemory(job, address, job.At(code), codeBytes);
		}
	}
	return job.Word(SharedBlock(job) + SharedProgramOffset);
}

// mnc: LS 0x9F0, makes a pixel program the current one.
// program: local store. offset: the program as the RSX addresses it.
void
SetPixelProgram(Job &job, uint32_t program, uint32_t offset)
{
	const uint32_t shared = SharedBlock(job);
	const uint32_t inputs = job.Word(program + PixelProgramInputs);
	const uint32_t outputMask = (job.Word(shared + SharedBooleans) >> 20 & 0xFC0u) | inputs;
	if (outputMask == inputs && job.Word(shared + SharedPixelProgram) == offset)
	{
		return;
	}
	job.SetWord(shared + SharedPixelProgram, offset);
	uint32_t location = 1u; // main memory is 2, the graphics card's 1
	if (job.Word(program + PixelProgramCode) != 0)
	{
		// The program is new at this address: the RSX may have old bytes of it in its texture cache.
		// Our renderer looks at the program's bytes themselves.
		uint8_t *const room = job.NeedsExactCommands() ? ReserveCommands(job, 2u) : nullptr;
		if (room != nullptr)
		{
			CommandWriter out(room);
			out.Word(RsxCommand(MethodInvalidateTextures));
			out.Word(1u);
			CommitCommands(job, 2u);
		}
		location = static_cast<uint32_t>(static_cast<int8_t>(job.Byte(shared + SharedProgramLocation)) + 1);
	}
	uint8_t *room = ReserveCommands(job, 4u);
	if (room == nullptr)
	{
		return;
	}
	CommandWriter out(room);
	out.Word(RsxCommand(MethodPixelProgram));
	out.Word((offset & 0x1FFFFFFFu) | location);
	out.Word(RsxCommand(MethodOutputMask));
	out.Word(outputMask);
	CommitCommands(job, 4u);

	uint32_t mask = job.Half(program + PixelProgramCoordMask);
	uint32_t bits = job.Half(program + PixelProgramCoordBits);
	uint32_t bits4 = job.Half(program + PixelProgramCoordBits4);
	// Neighbors go out in one command, unless the original's are wanted.
	const uint32_t longestRun = job.NeedsExactCommands() ? 1u : 16u;
	for (uint32_t method = MethodTexCoordControl; mask != 0;)
	{
		uint32_t run = 0;
		while (run < longestRun && (mask >> run & 1u) != 0)
		{
			run++;
		}
		if (run != 0)
		{
			room = ReserveCommands(job, run + 1u);
			if (room == nullptr)
			{
				return;
			}
			CommandWriter coordinates(room);
			coordinates.Word(RsxCommand(method, run));
			for (uint32_t i = 0; i < run; i++)
			{
				coordinates.Word((bits >> i & 1u) | (bits4 >> i & 1u) << 4);
			}
			CommitCommands(job, run + 1u);
		}
		const uint32_t passed = run != 0 ? run : 1u;
		method += passed * 4u;
		mask >>= passed;
		bits >>= passed;
		bits4 >>= passed;
	}

	const uint32_t registers = job.Byte(program + PixelProgramRegisters);
	room = ReserveCommands(job, 2u);
	if (room != nullptr)
	{
		CommandWriter control(room);
		control.Word(RsxCommand(MethodShaderControl));
		control.Word(job.Word(program + PixelProgramControl) | (registers > 1u ? registers : 2u) << 24);
		CommitCommands(job, 2u);
	}
}

// The parts of an effect a pass is set from, local store addresses.
struct EffectTables
{
	uint32_t parameters;
	uint32_t vertexPrograms;
	uint32_t pixelPrograms;
};

// The sampler overrides of a value: they belong to the effect's parameter of the same number.
struct SamplerOverrides
{
	uint32_t count;
	uint32_t pairs;
};

SamplerOverrides
OverridesOfValue(const Job &job, const EffectTables &effect, uint32_t value)
{
	const uint32_t parameter = effect.parameters + value * 32u;
	return {job.Byte(parameter + 2u), job.Word(parameter + 0x18u)};
}

// How much of a pass has to be set.
enum class PassPart
{
	All, // mnc: LS 0x71F0
	Material // mnc: LS 0x7680: the pass is set already, only the material is another one
};

// Sets what one pass of an effect needs.
// pass: local store. material: the loaded record {values, ..., types at 0xC}.
void
SetPass(Job &job, uint32_t pass, const EffectTables &effect, uint32_t material, PassPart part)
{
	const uint32_t vertexProgram = effect.vertexPrograms + job.Word(pass + PassVertexProgram) * VertexProgramBytes;
	if (part == PassPart::All)
	{
		const uint32_t states = job.Word(pass + PassRenderStates);
		const uint32_t stateCount = job.Half(pass + PassRenderStates + 4u);
		for (uint32_t i = 0; i < stateCount && !job.gaveUp; i++)
		{
			SetRenderState(job, job.Word(states + i * 8u), job.Word(states + i * 8u + 4u));
		}
		SetVertexProgram(job, vertexProgram);
	}

	const uint32_t values = job.Word(material);
	const uint32_t types = job.Word(material + 0xCu);
	const uint32_t vertexBindings = job.Word(pass + PassVertexBindings);
	const uint32_t vertexBindingCount = job.Half(pass + PassVertexBindings + 4u);
	for (uint32_t i = 0; i < vertexBindingCount && !job.gaveUp; i++)
	{
		const uint32_t value = job.Byte(vertexBindings + i * 2u);
		const uint32_t slot = job.Byte(vertexBindings + i * 2u + 1u);
		const uint32_t type = job.Byte(types + value);
		const uint32_t data = job.Word(values + value * 4u);
		if (type != TypeTexture)
		{
			// For the values of a material the type is also how many of them there are.
			SetVertexValue(job, vertexProgram, slot, data, type);
		}
		else if (part == PassPart::All)
		{
			const SamplerOverrides overrides = OverridesOfValue(job, effect, value);
			const uint32_t arguments[] = {vertexProgram, slot, data, overrides.count, overrides.pairs};
			CallTranslated(job, FunctionSetVertexTexture, arguments, 5u);
		}
		else
		{
			const uint32_t arguments[] = {vertexProgram, slot, data};
			CallTranslated(job, FunctionSetVertexTextureOnly, arguments, 3u);
		}
	}

	const uint32_t pixelProgram = effect.pixelPrograms + job.Word(pass + PassPixelProgram) * PixelProgramBytes;
	const uint32_t pixelBindings = job.Word(pass + PassPixelBindings);
	const uint32_t pixelBindingCount = job.Half(pass + PassPixelBindings + 4u);
	for (uint32_t i = 0; i < pixelBindingCount && !job.gaveUp; i++)
	{
		const uint32_t value = job.Byte(pixelBindings + i * 2u);
		if (job.Byte(types + value) != TypeTexture)
		{
			continue;
		}
		const uint32_t slot = job.Word(pixelProgram + ProgramSlots) + job.Byte(pixelBindings + i * 2u + 1u) * 8u;
		const uint32_t unit = job.Half(slot + 2u);
		const uint32_t texture = job.Word(values + value * 4u);
		if (part == PassPart::All)
		{
			const SamplerOverrides overrides = OverridesOfValue(job, effect, value);
			SetPixelTexture(job, unit, texture, overrides.count, overrides.pairs);
		}
		else
		{
			ChangePixelTexture(job, unit, texture);
		}
	}

	uint32_t offset = job.Word(pixelProgram + PixelProgramReady);
	if (offset == 0)
	{
		offset = SendPixelProgram(job, pass, pixelProgram, material);
	}
	SetPixelProgram(job, pixelProgram, offset);
}

EffectTables
TablesOfEffect(const Job &job, uint32_t effect)
{
	return {job.Word(effect + 0x8u), job.Word(effect + 0x10u), job.Word(effect + 0x18u)};
}

// The pass a command of the kinds 19 to 21 means. The effect is loaded when it is not there, and its
// local store address is left in the command, as the original does.
struct CommandPass
{
	EffectTables effect;
	uint32_t pass;
};

CommandPass
FindPass(Job &job, uint32_t command)
{
	const uint32_t effect = FindEffect(job, job.Word(command + 0x8u));
	job.SetWord(command + 0x8u, effect);
	const uint32_t technique = job.Word(effect) + (job.Half(command + 0x4u) - 1u) * 16u;
	CommandPass found;
	found.effect = TablesOfEffect(job, effect);
	found.pass = job.Word(technique + 0x8u) + job.Half(command + 0x6u) * PassBytes;
	return found;
}

bool
SetPassAndMaterial(Job &job, uint32_t command, PassPart part)
{
	constexpr uint32_t MaterialRecordBytes = 24u;
	const CommandPass found = FindPass(job, command);
	const uint32_t material = LoadBlock(job, job.Word(command + 0xCu), MaterialRecordBytes);
	LoadMaterialAt(job, material);
	if (!job.gaveUp)
	{
		SetPass(job, found.pass, found.effect, material, part);
	}
	return true;
}

} // namespace

void
RenderJob::SetWholePass(Job &job, uint32_t pass, uint32_t effect, uint32_t material)
{
	SetPass(job, pass, TablesOfEffect(job, effect), material, PassPart::All);
}

void
RenderJob::RestorePassStates(Job &job, uint32_t pass)
{
	const uint32_t states = job.Word(pass + PassRenderStates);
	const uint32_t stateCount = job.Half(pass + PassRenderStates + 4u);
	for (uint32_t i = 0; i < stateCount && !job.gaveUp; i++)
	{
		const uint32_t state = job.Word(states + i * 8u);
		SetRenderState(job, state, job.Word(LsStateDefaults + state * 4u));
	}
}

// mnc: command 19 (LS 0xBDE8), sets the state for the meshes that follow.
bool
RenderJob::DrawStateCommand(Job &job, uint32_t command)
{
	return SetPassAndMaterial(job, command, PassPart::All);
}

// mnc: command 20 (LS 0xBED0), the same pass with another material.
bool
RenderJob::DrawMaterialCommand(Job &job, uint32_t command)
{
	return SetPassAndMaterial(job, command, PassPart::Material);
}

// mnc: command 21 (LS 0xABB4), the end of a pass: its render states go back to their defaults.
bool
RenderJob::EndPassCommand(Job &job, uint32_t command)
{
	RestorePassStates(job, FindPass(job, command).pass);
	return true;
}

// mnc: command 10 (LS 0xB210), changes a parameter all effects share.
bool
RenderJob::GlobalParameterCommand(Job &job, uint32_t command)
{
	constexpr uint32_t NoRegister = 0xFFFFu;

	const uint32_t parameter = LsParameters + job.Byte(command + 2u) * 32u;
	const uint32_t bytes = job.Half(command) - 4u;
	const uint32_t reg = job.Half(parameter + 0x1Cu);
	if (reg != NoRegister)
	{
		SetVertexConstants(job, reg, (bytes >> 4) * 4u, command + 4u);
	}
	const uint32_t value = job.Word(parameter + 0x18u);
	if (value != 0 && bytes != 0)
	{
		memmove(job.At(value), job.At(command + 4u), bytes);
	}
	return true;
}

// mnc: command 11 (LS 0xB330), changes a texture all effects share.
bool
RenderJob::GlobalTextureCommand(Job &job, uint32_t command)
{
	constexpr uint32_t TextureRecordBytes = 24u;
	constexpr uint32_t NoUnit = 0xFFFFu;

	const uint32_t parameter = LsParameters + job.Byte(command + 2u) * 32u;
	const uint32_t texture = LoadBlock(job, job.Word(command + 4u), TextureRecordBytes);
	const uint32_t overrideCount = job.Byte(parameter + 2u);
	const uint32_t overrides = job.Word(parameter + 0x18u);
	const uint32_t vertexUnit = job.Half(parameter + 0x1Cu);
	const uint32_t pixelUnit = job.Half(parameter + 0x1Eu);
	if (vertexUnit != NoUnit)
	{
		const uint32_t arguments[] = {vertexUnit, job.Byte(parameter), texture, overrideCount, overrides};
		CallTranslated(job, FunctionSetVertexSampler, arguments, 5u);
	}
	if (pixelUnit != NoUnit)
	{
		SetPixelTexture(job, pixelUnit, texture, overrideCount, overrides);
	}
	return true;
}

// mnc: LS 0x9660 and 0x92E0, draws a model: every segment of it goes to the geometry submit
// (mnc_geometry_submit.cpp), which draws it or hands it to a geometry job.
// skin: main memory address of what a skinned model needs, 0 = not skinned; mnc: guess, the meaning.
void
RenderJob::SubmitModel(Job &job, uint32_t model, uint32_t skin)
{
	if (job.recorder != nullptr)
	{
		job.gaveUp = true; // the submit starts jobs; it has a comparison of its own
		return;
	}
	constexpr uint32_t ModelSegments = 0xCu; // -> 128 bytes each, count at 0x10
	constexpr uint32_t SegmentBytes = 128u;

	const uint32_t segmentCount = job.Word(model + ModelSegments + 4u);
	const uint32_t segments = LoadBlock(job, job.Word(model + ModelSegments), segmentCount * SegmentBytes);
	job.SetWord(model + ModelSegments, segments);
	const uint32_t shared = SharedBlock(job);
	const uint32_t vertexMask = job.Word(LsVertexMask);
	for (uint32_t i = 0; i < segmentCount; i++)
	{
		const uint32_t arguments[] = {shared + SharedVertexStreams, LsCommandBuffer, segments + i * SegmentBytes, skin, shared + SharedWorldRows, shared + SharedView, vertexMask, shared};
		CallTranslated(job, FunctionSubmitSegment, arguments, 8u);
	}
}

static constexpr uint32_t ModelRecordBytes = 20u;

// mnc: command 48 (LS 0xCF64), draws a model.
bool
RenderJob::DrawModelCommand(Job &job, uint32_t command)
{
	const uint32_t model = LoadBlock(job, job.Word(command + 4u), ModelRecordBytes);
	job.SetWord(command + 4u, model);
	job.SetWord(LsVertexMask, job.Word(command + 8u));
	SubmitModel(job, model, 0u);
	return true;
}

// mnc: command 49 (LS 0xCFBC), draws a model with a second record; mnc: guess, a skinned one.
bool
RenderJob::DrawSkinnedModelCommand(Job &job, uint32_t command)
{
	constexpr uint32_t SkinRecordBytes = 32u;
	const uint32_t model = LoadBlock(job, job.Word(command + 4u), ModelRecordBytes);
	job.SetWord(command + 4u, model);
	job.SetWord(LsVertexMask, job.Word(command + 0xCu));
	const uint32_t skinAddress = job.Word(command + 8u);
	const uint32_t skin = LoadBlock(job, skinAddress, SkinRecordBytes);
	job.SetWord(skin + 4u, skinAddress + SkinRecordBytes); // its data follows the record
	SubmitModel(job, model, job.Word(skin + 4u));
	return true;
}
