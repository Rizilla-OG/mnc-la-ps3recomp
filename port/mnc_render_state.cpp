// mnc: render states and the other small commands of the render job (SPU job 0x7D4D) as our own code.
//
// What the game does. A render state is a number from 0 to 44 with a value: depth test, blending,
// stencil, colour mask and so on. The job keeps the last value of each in the block it shares with the
// PPU and sends the RSX command for it; states that share an RSX command are sent together. A second
// table holds the defaults, which every pass of an effect goes back to when it ends. Some commands do
// nothing but write one value into the shared block, and two change values of a material or an effect
// in main memory.
//
// mnc_render_commands.cpp calls these functions; it can compare each with the translated code.

#include "mnc_render_job.h"

using namespace RenderJob;

namespace
{

// The render states, by the RSX commands they end up in. Names in the game are not known.
enum RenderState : uint32_t
{
	StateDepthTest = 0,
	StatePolygonMode = 1,
	StateDepthWrite = 2,
	StateAlphaTest = 3,
	StateBlendSource = 4,
	StateBlendTarget = 5,
	StateCullFace = 6,
	StateDepthFunction = 7,
	StateAlphaReference = 8,
	StateAlphaFunction = 9,
	StateBlend = 10,
	StateStencilTest = 11,
	StateStencilFail = 12, // three in a row: fail, depth fail, pass
	StateStencilFunction = 15, // three in a row: function, reference, mask
	StateStencilWriteMask = 18,
	StateColorMask = 19,
	StateColorMask1 = 20, // three in a row: colour targets 1 to 3
	StateBlendEquation = 23,
	StateBlendEquationAlpha = 24,
	StateSeparateAlphaBlend = 25, // takes effect with the next blend state
	StateBlendSourceAlpha = 26,
	StateBlendTargetAlpha = 27,
	StateDepthSlopeBias = 29,
	StateDepthBias = 30,
	StateBlendColor = 31,
	StateAlphaToCoverage = 32,
	StateTwoSidedStencil = 35,
	StateBackStencilFail = 36, // three in a row
	StateBackStencilFunction = 39, // three in a row
	StateBackStencilWriteMask = 42,
	StateShaderPacker = 43, // mnc: guess, the name of the RSX's method 0x1FEC
	StateSampleMask = 44,
	StateCount = 45
};

// The shared block.
constexpr uint32_t SharedStates = 0x80u; // the value of each render state
constexpr uint32_t SharedCullFace = 0x38Eu; // u8: the cull state once more
constexpr uint32_t SharedLockedStates = 0x390u; // u16, see LsLockedStates
constexpr uint32_t SharedDepthFormat = 0x3B1u; // u8: 2 = 24 bits
constexpr uint32_t SharedColorFormat = 0x3B0u; // u8
constexpr uint32_t SharedWaitTimes = 0x394u; // 3 clocks

// Bits of the locked state mask.
constexpr uint32_t LockDepth = 0x1u;
constexpr uint32_t LockAlphaTest = 0x2u;
constexpr uint32_t LockCoverage = 0x4u;
constexpr uint32_t LockColorTarget1 = 0x8u; // and the next two bits for targets 2 and 3
constexpr uint32_t LockStencil = 0x40u;
constexpr uint32_t LockMultisample = 0x80u; // mnc: guess, goes out as bit 0 of the multisample command
constexpr uint32_t LockColorMask = 0x100u;

uint32_t
SharedBlock(const Job &job)
{
	return job.Word(LsSharedPointer);
}

uint32_t
StateValue(const Job &job, uint32_t state)
{
	return job.Word(SharedBlock(job) + SharedStates + state * 4u);
}

// Sends the command for three states in a row.
void
SendThreeStates(Job &job, uint32_t method, uint32_t firstState, uint32_t maskOfLastTwo)
{
	SendCommand(job, {RsxCommand(method, 3u), StateValue(job, firstState), StateValue(job, firstState + 1u) & maskOfLastTwo, StateValue(job, firstState + 2u) & maskOfLastTwo});
}

// The colour mask of one target: the game's bits red 1, green 2, blue 4, alpha 8 to the RSX's
// alpha 1, red 2, green 4, blue 8.
uint32_t
TargetColorMask(uint32_t mask)
{
	return (mask & 7u) << 1 | (mask >> 3 & 1u);
}

void
SendColorMasks(Job &job, uint32_t locked)
{
	uint32_t masks = 0;
	for (uint32_t target = 0; target < 3u; target++)
	{
		if ((locked & LockColorTarget1 << target) == 0)
		{
			masks |= TargetColorMask(StateValue(job, StateColorMask1 + target) & 15u) << (4u + target * 4u);
		}
	}
	SendCommand(job, {RsxCommand(0x370u), masks});
}

void
SendBlendFunction(Job &job)
{
	const uint32_t source = StateValue(job, StateBlendSource) & 0xFFFFu;
	const uint32_t target = StateValue(job, StateBlendTarget) & 0xFFFFu;
	const bool separateAlpha = StateValue(job, StateSeparateAlphaBlend) != 0;
	const uint32_t sourceAlpha = separateAlpha ? StateValue(job, StateBlendSourceAlpha) : source;
	const uint32_t targetAlpha = separateAlpha ? StateValue(job, StateBlendTargetAlpha) : target;
	SendCommand(job, {RsxCommand(0x314u, 2u), sourceAlpha << 16 | source, targetAlpha << 16 | target});
}

void
SendBlendEquation(Job &job)
{
	const uint32_t equation = StateValue(job, StateBlendEquation);
	const uint32_t colorFormat = job.Byte(SharedBlock(job) + SharedColorFormat);
	uint32_t both = (equation & 0xFFFFu) * 0x10001u;
	if ((colorFormat == 9u || colorFormat == 10u) && (equation == 0x8006u || equation == 0x800Bu))
	{
		// These two formats have signed values, and add and reverse subtract have signed forms.
		both = equation == 0x8006u ? 0xF006F006u : 0xF005F005u;
	}
	else if (StateValue(job, StateSeparateAlphaBlend) != 0)
	{
		both = StateValue(job, StateBlendEquationAlpha) << 16 | (equation & 0xFFFFu);
	}
	SendCommand(job, {RsxCommand(0x320u), both});
}

// Multiplies the bits of a float with 2^exponent as the SPU does: no denormals, no infinity.
uint32_t
ScaleFloatBits(uint32_t bits, uint32_t exponent)
{
	const uint32_t oldExponent = bits >> 23 & 0xFFu;
	if (oldExponent == 0)
	{
		return 0;
	}
	return oldExponent + exponent > 0xFFu ? bits | 0x7FFFFFFFu : bits + (exponent << 23);
}

void
SendDepthBias(Job &job)
{
	constexpr uint32_t ExponentBits = 0x7F800000u;
	const uint32_t slopeBias = StateValue(job, StateDepthSlopeBias);
	const uint32_t bias = StateValue(job, StateDepthBias);
	if (((slopeBias | bias) & ExponentBits) == 0)
	{
		SendCommand(job, {RsxCommand(0xA68u), 0u});
		return;
	}
	SendCommand(job, {RsxCommand(0xA68u), 1u});
	// The game gives the bias as a part of the depth range, the RSX counts in depth buffer steps.
	const uint32_t depthBits = job.Byte(SharedBlock(job) + SharedDepthFormat) == 2u ? 24u : 16u;
	SendCommand(job, {RsxCommand(0xA78u, 2u), slopeBias, ScaleFloatBits(bias, depthBits)});
}

void
SendBlendColor(Job &job, uint32_t color)
{
	const uint32_t byte0 = color & 0xFFu;
	const uint32_t byte1 = color >> 8 & 0xFFu;
	const uint32_t byte2 = color >> 16 & 0xFFu;
	const uint32_t byte3 = color >> 24;
	uint32_t first = byte0 << 24 | byte1 << 16 | byte2 << 8 | byte3;
	uint32_t second = 0;
	if (job.Byte(SharedBlock(job) + SharedColorFormat) == 11u)
	{
		// Half float targets take 16 bits for each channel, in two commands.
		first = (byte2 * 0x101u) << 16 | byte1 * 0x101u;
		second = (byte0 * 0x101u) << 16 | byte3 * 0x101u;
	}
	SendCommand(job, {RsxCommand(0x31Cu), first, RsxCommand(0x37Cu), second});
}

} // namespace

void
RenderJob::SetRenderState(Job &job, uint32_t state, uint32_t value)
{
	const uint32_t shared = SharedBlock(job);
	job.SetWord(shared + SharedStates + state * 4u, value);
	const uint32_t locked = job.Half(LsLockedStates);
	const uint32_t isOn = value != 0 ? 1u : 0u;
	switch (state)
	{
		case StateDepthTest:
			if ((locked & LockDepth) == 0)
			{
				SendCommand(job, {RsxCommand(0xA74u), isOn});
			}
			break;
		case StatePolygonMode:
			SendCommand(job, {RsxCommand(0x1828u), value});
			SendCommand(job, {RsxCommand(0x182Cu), value});
			break;
		case StateDepthWrite:
			if ((locked & LockDepth) == 0)
			{
				SendCommand(job, {RsxCommand(0xA70u), isOn});
			}
			break;
		case StateAlphaTest:
			if ((locked & LockAlphaTest) == 0)
			{
				SendCommand(job, {RsxCommand(0x304u), isOn});
			}
			break;
		case StateBlendSource:
		case StateBlendTarget:
		case StateBlendSourceAlpha:
		case StateBlendTargetAlpha:
			SendBlendFunction(job);
			break;
		case StateCullFace:
			SendCommand(job, {RsxCommand(0x183Cu), isOn});
			if (value != 0)
			{
				SendCommand(job, {RsxCommand(0x1830u), value == 0x900u ? 0x404u : 0x405u});
			}
			*job.At(shared + SharedCullFace) = static_cast<uint8_t>(value);
			break;
		case StateDepthFunction:
			SendCommand(job, {RsxCommand(0xA6Cu), value});
			break;
		case StateAlphaReference:
		case StateAlphaFunction:
		{
			const uint32_t reference = StateValue(job, StateAlphaReference);
			SendCommand(job, {RsxCommand(0x308u, 2u), StateValue(job, StateAlphaFunction), reference < 255u ? reference : 255u});
			break;
		}
		case StateBlend:
			SendCommand(job, {RsxCommand(0x310u), isOn});
			SendCommand(job, {RsxCommand(0x36Cu), isOn * 14u}); // a bit for each of targets 1 to 3
			break;
		case StateStencilTest:
			if ((locked & LockStencil) == 0)
			{
				SendCommand(job, {RsxCommand(0x328u), isOn});
			}
			break;
		case StateStencilFail:
		case StateStencilFail + 1u:
		case StateStencilFail + 2u:
			SendThreeStates(job, 0x33Cu, StateStencilFail, ~0u);
			break;
		case StateStencilFunction:
		case StateStencilFunction + 1u:
		case StateStencilFunction + 2u:
			SendThreeStates(job, 0x330u, StateStencilFunction, 0xFFu);
			break;
		case StateStencilWriteMask:
			if ((locked & LockStencil) == 0)
			{
				SendCommand(job, {RsxCommand(0x32Cu), value & 0xFFu});
			}
			break;
		case StateColorMask:
			if ((locked & LockColorMask) == 0)
			{
				SendCommand(job, {RsxCommand(0x324u), (value & 1u) << 16 | (value & 2u) << 7 | (value >> 2 & 1u) | (value & 8u) << 21});
			}
			break;
		case StateColorMask1:
		case StateColorMask1 + 1u:
		case StateColorMask1 + 2u:
			if ((locked & LockColorMask) == 0)
			{
				SendColorMasks(job, locked);
			}
			break;
		case StateBlendEquation:
		case StateBlendEquationAlpha:
			SendBlendEquation(job);
			break;
		case StateDepthSlopeBias:
		case StateDepthBias:
			SendDepthBias(job);
			break;
		case StateBlendColor:
			SendBlendColor(job, value);
			break;
		case StateAlphaToCoverage:
		case StateSampleMask:
		{
			const bool coverage = (locked & LockCoverage) == 0 && StateValue(job, StateAlphaToCoverage) != 0;
			SendCommand(job, {RsxCommand(0x1D7Cu), StateValue(job, StateSampleMask) << 16 | (coverage ? 0x10u : 0u) | ((locked & LockMultisample) != 0 ? 1u : 0u)});
			break;
		}
		case StateTwoSidedStencil:
			if ((locked & LockStencil) == 0)
			{
				SendCommand(job, {RsxCommand(0x348u), isOn});
			}
			break;
		case StateBackStencilFail:
		case StateBackStencilFail + 1u:
		case StateBackStencilFail + 2u:
			SendThreeStates(job, 0x35Cu, StateBackStencilFail, ~0u);
			break;
		case StateBackStencilFunction:
		case StateBackStencilFunction + 1u:
		case StateBackStencilFunction + 2u:
			SendThreeStates(job, 0x350u, StateBackStencilFunction, 0xFFu);
			break;
		case StateBackStencilWriteMask:
			SendCommand(job, {RsxCommand(0x34Cu), value & 0xFFu});
			break;
		case StateShaderPacker:
			SendCommand(job, {RsxCommand(0x1FECu), isOn});
			break;
		default:
			break; // the others are only kept
	}
}

namespace
{

// Commands with a small number in their header (byte 2) and a value behind it.
uint32_t
Argument(const Job &job, uint32_t command)
{
	return job.Byte(command + 2u);
}

uint32_t
Value(const Job &job, uint32_t command)
{
	return job.Word(command + 4u);
}

// mnc: command 2 (LS 0xACC0) does nothing.
bool
SkipCommand(Job &, uint32_t)
{
	return true;
}

// mnc: command 8 (LS 0xB1A0): a render state with a new default.
bool
RenderStateCommand(Job &job, uint32_t command)
{
	const uint32_t state = Argument(job, command);
	job.SetWord(LsStateDefaults + state * 4u, Value(job, command));
	SetRenderState(job, state, Value(job, command));
	return true;
}

// mnc: command 26 (LS 0xC228): the same, but the old default is put aside.
bool
PushRenderStateCommand(Job &job, uint32_t command)
{
	const uint32_t state = Argument(job, command);
	job.SetWord(LsSavedStateDefaults + state * 4u, job.Word(LsStateDefaults + state * 4u));
	return RenderStateCommand(job, command);
}

// mnc: command 27 (LS 0xC260): back to the default that was put aside.
bool
PopRenderStateCommand(Job &job, uint32_t command)
{
	const uint32_t state = Argument(job, command);
	const uint32_t value = job.Word(LsSavedStateDefaults + state * 4u);
	job.SetWord(LsStateDefaults + state * 4u, value);
	SetRenderState(job, state, value);
	return true;
}

// mnc: command 28 (LS 0xC294): sends all render states.
bool
ResetRenderStatesCommand(Job &job, uint32_t)
{
	for (uint32_t state = 0; state < StateCount; state++)
	{
		SetRenderState(job, state, job.Word(LsStateDefaults + state * 4u));
	}
	return true;
}

// mnc: command 9 (LS 0xB1D8): changes how textures are sampled by default.
bool
SamplerDefaultCommand(Job &job, uint32_t command)
{
	job.SetWord(LsSamplerDefaults + Argument(job, command) * 4u, Value(job, command));
	return true;
}

// mnc: command 24 (LS 0xC1B8): the same, but the old value is put aside.
bool
PushSamplerDefaultCommand(Job &job, uint32_t command)
{
	const uint32_t offset = Argument(job, command) * 4u;
	job.SetWord(LsSavedSamplerDefaults + offset, job.Word(LsSamplerDefaults + offset));
	return SamplerDefaultCommand(job, command);
}

// mnc: command 25 (LS 0xC1F0): back to the value that was put aside.
bool
PopSamplerDefaultCommand(Job &job, uint32_t command)
{
	const uint32_t offset = Argument(job, command) * 4u;
	job.SetWord(LsSamplerDefaults + offset, job.Word(LsSavedSamplerDefaults + offset));
	return true;
}

// mnc: commands 12, 15, 30, 46 and 50 write their argument to a byte of the shared block.
template <uint32_t Offset>
bool
SharedByteCommand(Job &job, uint32_t command)
{
	*job.At(SharedBlock(job) + Offset) = static_cast<uint8_t>(Argument(job, command));
	return true;
}

// mnc: commands 39, 42 and 43 write their value to a word of the shared block.
template <uint32_t Offset>
bool
SharedWordCommand(Job &job, uint32_t command)
{
	job.SetWord(SharedBlock(job) + Offset, Value(job, command));
	return true;
}

// mnc: command 18 (LS 0xB830): which groups of render states must not change.
bool
LockStatesCommand(Job &job, uint32_t command)
{
	const uint16_t locked = job.Half(command + 4u);
	Store16(job.At(LsLockedStates), locked);
	Store16(job.At(SharedBlock(job) + SharedLockedStates), locked);
	return true;
}

// mnc: command 29 (LS 0xC2D0): the next draw state sends its programs whatever was set before.
bool
ForgetProgramsCommand(Job &job, uint32_t)
{
	constexpr uint32_t LsVertexDeclaration = 0x12440u; // mnc: guess, the name
	job.SetWord(SharedBlock(job) + SharedVertexProgram, 0u);
	job.SetWord(SharedBlock(job) + SharedPixelProgram, ~0u);
	job.SetWord(LsVertexDeclaration, 0u);
	return true;
}

// mnc: command 22 (LS 0xBFAC): writes new values into an effect in main memory.
// {.., where to, u8 bytes in a row, u8 rows, u8 bytes from row to row there, .., effect, the values}
bool
ChangeEffectCommand(Job &job, uint32_t command)
{
	constexpr uint32_t HeaderBytes = 16u;
	DropEffect(job, job.Word(command + 0xCu));
	uint32_t target = Value(job, command);
	const uint8_t *values = job.At(command + HeaderBytes);
	const uint32_t rowBytes = job.Byte(command + 8u);
	const uint32_t targetRowBytes = job.Byte(command + 10u);
	if (rowBytes == targetRowBytes)
	{
		PutToMainMemory(job, target, values, job.Half(command) - HeaderBytes);
		return true;
	}
	uint32_t rows = job.Byte(command + 9u);
	do
	{
		PutToMainMemory(job, target, values, rowBytes);
		values += rowBytes;
		target += targetRowBytes;
		rows--;
	} while (rows != 0 && !job.gaveUp);
	return true;
}

// mnc: command 23 (LS 0xC0E0): puts another texture into an effect in main memory.
// {.., where the effect's list of values is, the texture, effect}, argument = which value
bool
ChangeEffectTextureCommand(Job &job, uint32_t command)
{
	DropEffect(job, job.Word(command + 0xCu));
	const uint32_t values = Load32(vm_base + Value(job, command));
	PutToMainMemory(job, values + Argument(job, command) * 4u, job.At(command + 8u), 4u);
	return true;
}

// mnc: command 1 (LS 0xAEA0): the clocks that count how long the job has waited start again.
bool
ResetWaitTimesCommand(Job &job, uint32_t)
{
	memset(job.At(SharedBlock(job) + SharedWaitTimes), 0, 12u);
	return true;
}

// mnc: command 17 (LS 0xB778): the RSX jumps to a list of its own, and a word there is made a jump
// back to here. {.., RSX offset to jump to, where the jump back goes in main memory}
bool
CallRsxListCommand(Job &job, uint32_t command)
{
	constexpr uint32_t RsxJump = 0x20000000u;
	constexpr uint32_t SharedBufferOffset = 0x10u; // where the command buffer goes, as the RSX addresses it
	uint8_t *room = ReserveCommands(job, 2u);
	if (room == nullptr)
	{
		return true;
	}
	Store32(room, RsxJump | Value(job, command));
	CommitCommands(job, 1u);
	const uint32_t written = job.Word(LsCommandBuffer + 8u) - job.Word(LsCommandBuffer);
	uint8_t jumpBack[4];
	Store32(jumpBack, RsxJump | (written + job.Word(SharedBlock(job) + SharedBufferOffset)));
	PutToMainMemory(job, job.Word(command + 8u), jumpBack, sizeof(jumpBack));
	return true;
}

// mnc: command 31 (LS 0xC318): writes a byte and a word into main memory. {.., where to, the word}
bool
WriteRecordCommand(Job &job, uint32_t command)
{
	const uint32_t record = Value(job, command);
	PutToMainMemory(job, record, job.At(command + 2u), 1u);
	PutToMainMemory(job, record + 4u, job.At(command + 8u), 4u);
	return true;
}

// mnc: command 37 (LS 0xC630): the formats of the colour and the depth target, and one byte more.
bool
TargetFormatCommand(Job &job, uint32_t command)
{
	memcpy(job.At(SharedBlock(job) + SharedColorFormat), job.At(command + 4u), 3u);
	return true;
}

// mnc: command 38 (LS 0xC6B4): changes two words of a record in main memory.
// {.., the record, its word 7, its word 4}
bool
ChangeRecordCommand(Job &job, uint32_t command)
{
	constexpr uint32_t RecordBytes = 32u;
	const uint32_t record = LoadBlock(job, Value(job, command), RecordBytes);
	job.SetWord(record + 0x1Cu, job.Word(command + 8u));
	job.SetWord(record + 0x10u, job.Word(command + 12u));
	PutToMainMemory(job, Value(job, command) & ~15u, job.At(record & ~15u), RecordBytes);
	return true;
}

// The RSX's 16 bit floats, the way the job makes them: cut off, not rounded. Too small becomes 0, too
// large the largest there is.
uint16_t
HalfFloat(uint32_t bits)
{
	constexpr uint32_t SmallestNormal = 0x387FFFFFu;
	constexpr uint32_t Largest = 0x477FE000u; // 65504
	uint32_t magnitude = bits & 0x7FFFFFFFu;
	if (magnitude < SmallestNormal)
	{
		return 0;
	}
	if (magnitude > Largest)
	{
		magnitude = Largest;
	}
	const uint32_t exponent = (magnitude >> 23) - 112u;
	return static_cast<uint16_t>((bits >> 16 & 0x8000u) | (magnitude >> 13 & 0x3FFu) | exponent << 10);
}

// mnc: command 40 (LS 0xC768): four values the shared block keeps as 16 bit floats.
bool
HalfFloatsCommand(Job &job, uint32_t command)
{
	constexpr uint32_t SharedHalfFloats = 0x3B4u;
	for (uint32_t i = 0; i < 4u; i++)
	{
		Store16(job.At(SharedBlock(job) + SharedHalfFloats + i * 2u), HalfFloat(job.Word(command + 4u + i * 4u)));
	}
	return true;
}

// mnc: command 41 (LS 0xCA10): four vertex constants from main memory, the same for all programs.
bool
CommonConstantsCommand(Job &job, uint32_t command)
{
	constexpr uint32_t SharedCommonConstants = 0x3C0u; // their address
	constexpr uint32_t FirstRegister = 188u;
	constexpr uint32_t ConstantWords = 16u;
	const uint32_t address = Value(job, command);
	const uint32_t copy = job.Word(LsScratchNext); // read at once, so the place stays free
	job.SetWord(SharedBlock(job) + SharedCommonConstants, address);
	memcpy(job.At(copy), vm_base + (address & ~15u), ConstantWords * 4u);
	SetVertexConstants(job, FirstRegister, ConstantWords, copy);
	return true;
}

} // namespace

// mnc: RSX commands in the list (LS 0xA7E0) are copied as they are.
bool
RenderJob::CopyRsxCommands(Job &job, uint32_t command, uint32_t next)
{
	const uint32_t bytes = next - command;
	const uint32_t current = job.Word(LsCommandBuffer + 8u);
	if (current + bytes > job.Word(LsCommandBuffer + 4u))
	{
		return false;
	}
	memcpy(job.At(current), job.At(command), bytes);
	CommitCommands(job, bytes / 4u);
	return true;
}

RenderJob::CommandFunction
RenderJob::StateCommandForKind(uint32_t kind)
{
	switch (kind)
	{
		case 1:
			return ResetWaitTimesCommand;
		case 2:
			return SkipCommand;
		case 8:
			return RenderStateCommand;
		case 9:
			return SamplerDefaultCommand;
		case 12:
			return SharedByteCommand<0x393u>;
		case 15:
			return SharedByteCommand<0x38Du>;
		case 17:
			return CallRsxListCommand;
		case 18:
			return LockStatesCommand;
		case 22:
			return ChangeEffectCommand;
		case 23:
			return ChangeEffectTextureCommand;
		case 24:
			return PushSamplerDefaultCommand;
		case 25:
			return PopSamplerDefaultCommand;
		case 26:
			return PushRenderStateCommand;
		case 27:
			return PopRenderStateCommand;
		case 28:
			return ResetRenderStatesCommand;
		case 29:
			return ForgetProgramsCommand;
		case 30:
			return SharedByteCommand<SharedCullFace>;
		case 31:
			return WriteRecordCommand;
		case 37:
			return TargetFormatCommand;
		case 38:
			return ChangeRecordCommand;
		case 39:
			return SharedWordCommand<0x3BCu>;
		case 40:
			return HalfFloatsCommand;
		case 41:
			return CommonConstantsCommand;
		case 42:
			return SharedWordCommand<0x3C4u>;
		case 43:
			return SharedWordCommand<0x3C8u>;
		case 46:
			return SharedByteCommand<0x38Cu>;
		case 50:
			return SharedByteCommand<0x3B3u>;
		default:
			return nullptr;
	}
}
