// mnc: the render job's mesh commands (SPU job 0x7D4D) as our own code.
//
// What the game does. Most models reach the job as segments, which go to geometry jobs (command 48,
// mnc_render_draw.cpp). The commands here are the others:
//  - 35 and 36 draw vertices as they lie in memory: effects, the sky, 2D.
//  - 51 and 52 draw a whole model with all its materials. The command names the model and which kind of
//    material is wanted; the job itself walks through the model's meshes, looks up the material of each
//    and sets its passes. 52 is for models with bones.
//
// A mesh is drawn from its vertex buffer directly when it has no segments.
//
// mnc_render_commands.cpp calls these functions; it can compare each with the translated code.

#include "mnc_render_job.h"

using namespace RenderJob;

namespace
{

// Places in the local store that say which pass of which material is set. All of them are whole
// registers, of which only the first word means something.
constexpr uint32_t LsTechnique = 0x12400u; // the technique of an effect the material uses, 0 = none
constexpr uint32_t LsTechniqueNumber = 0x12410u; // its number, from 1
constexpr uint32_t LsPassNumber = 0x12420u;
constexpr uint32_t LsPass = 0x12430u; // the pass that is set, 0 = none
constexpr uint32_t LsRestoresStates = 0x12450u; // u8: 1 = the end of a pass puts its render states back
constexpr uint32_t LsMaterialOverride = 0x13C90u; // a material that takes the place of all others, 0 = none
constexpr uint32_t LsOverrideMaterial = 0x13CA0u; // the copy of it
constexpr uint32_t LsOverrideValues = 0x13CD0u; // the copy of what it points to

// The shared block.
constexpr uint32_t SharedOverrideMaterial = 0x380u; // main memory address of the material above
constexpr uint32_t SharedMaterialGroup = 0x38Cu; // s8: which techniques are used, -1 = see the next one
constexpr uint32_t SharedMaterialGroupFlag = 0x38Du; // u8: 0 = group 1, else group 0

// A material of a model, 48 bytes.
constexpr uint32_t MaterialBucket = 0x09u; // u8: what kind it is: opaque, with holes, transparent...
constexpr uint32_t MaterialRecord = 0x10u; // {values, ..} as for command 19
constexpr uint32_t MaterialEffect = 0x14u;
constexpr uint32_t MaterialTechniques = 0x28u; // -> u8 for each group and way to draw: a technique's number, 0 = none

// A model's list of geometries: {-> addresses, u16 count}. A geometry holds meshes:
constexpr uint32_t GeometryMeshes = 0x04u; // -> addresses
constexpr uint32_t GeometryMaterials = 0x10u; // -> u16 each: the material of a mesh
constexpr uint32_t GeometryIsShown = 0x19u; // u8
constexpr uint32_t GeometryMeshCount = 0x1Au; // u16

// A mesh.
constexpr uint32_t MeshStreams = 0x04u; // -> the vertex layout, 168 bytes
constexpr uint32_t MeshSegments = 0x08u; // number of them? mnc: guess, only its being zero is used
constexpr uint32_t MeshBuffers = 0x0Cu; // -> 32 bytes, where the vertices are from byte 24 on
constexpr uint32_t MeshIndices = 0x1Cu; // -> {.., count, .., RSX offset}
constexpr uint32_t MeshBones = 0x38u; // -> u16 each: which bones it needs
constexpr uint32_t MeshBoneCount = 0x3Eu; // u16

// The layout of vertex streams, as commands 35 and 36 and the meshes have it.
constexpr uint32_t LayoutBytes = 168u;
constexpr uint32_t LayoutFormats = 0x00u; // the RSX's format word for each of the 16 attributes
constexpr uint32_t LayoutOffFormats = 0x40u; // the same for attributes the vertex program does not read
constexpr uint32_t LayoutOffsets = 0x80u; // u8 for each attribute: where it is in a vertex
constexpr uint32_t LayoutStreams = 0x90u; // u8 for each attribute: which stream it is in
constexpr uint32_t LayoutDivider = 0xA0u; // u16

constexpr uint32_t AttributeCount = 16u;
constexpr uint32_t PrimitiveTriangles = 5u;

// RSX methods.
constexpr uint32_t MethodInvalidateVertexFile = 0x1714u;
constexpr uint32_t MethodVertexOffset = 0x1680u; // 16 of them
constexpr uint32_t MethodVertexFormat = 0x1740u; // 16 of them
constexpr uint32_t MethodBeginEnd = 0x1808u;
constexpr uint32_t MethodDrawArrays = 0x1814u;
constexpr uint32_t MethodIndexArray = 0x181Cu; // RSX offset, then type << 4 | location
constexpr uint32_t MethodDrawIndices = 0x1824u;
constexpr uint32_t MethodDivider = 0x1FC0u;
constexpr uint32_t NotIncrementing = 0x40000000u; // in a header: all arguments go to the same method

// One argument of a draw method: the first vertex or index, and in the top byte how many, less one.
constexpr uint32_t VerticesPerWord = 256u;
constexpr uint32_t MostArguments = 2047u;

constexpr uint32_t
DrawWord(uint32_t first, uint32_t count)
{
	return (count - 1u) << 24 | first;
}

// mnc: LS 0x740, tells the RSX where the vertices are and what they look like.
// layout: see above. streams: the RSX offset of each stream. mask: attributes the vertex program reads.
void
SetVertexStreams(Job &job, uint32_t layout, uint32_t streams, uint32_t mask)
{
	constexpr uint32_t Words = 36u;
	uint8_t *room = ReserveCommands(job, Words);
	if (room == nullptr)
	{
		return;
	}
	CommandWriter out(room);
	out.Word(RsxCommand(MethodDivider));
	out.Word(job.Half(layout + LayoutDivider));
	out.Word(RsxCommand(MethodVertexFormat, AttributeCount));
	for (uint32_t i = 0; i < AttributeCount; i++)
	{
		out.Word(job.Word(layout + ((mask >> i & 1u) != 0 ? LayoutFormats : LayoutOffFormats) + i * 4u));
	}
	out.Word(RsxCommand(MethodVertexOffset, AttributeCount));
	for (uint32_t i = 0; i < AttributeCount; i++)
	{
		out.Word(job.Word(streams + job.Byte(layout + LayoutStreams + i) * 4u) + job.Byte(layout + LayoutOffsets + i));
	}
	CommitCommands(job, Words);
}

// Sends the arguments for whole blocks of 256 vertices or indices, count of them, under one header.
// Result: false when there was no room.
bool
SendWholeBlocks(Job &job, uint32_t method, uint32_t &first, uint32_t count)
{
	uint8_t *room = ReserveCommands(job, count + 1u);
	if (room == nullptr)
	{
		return false;
	}
	CommandWriter out(room);
	out.Word(NotIncrementing | RsxCommand(method, count));
	for (uint32_t i = 0; i < count; i++)
	{
		out.Word(DrawWord(first, VerticesPerWord));
		first += VerticesPerWord;
	}
	CommitCommands(job, count + 1u);
	return true;
}

// mnc: LS 0xEA50, draws vertices in the order they are in.
void
DrawArrays(Job &job, uint32_t primitive, uint32_t first, uint32_t count)
{
	// The odd vertices go first, the rest is whole blocks.
	const uint32_t oddCount = (count - 1u) % VerticesPerWord + 1u;
	uint32_t blocks = (count - 1u) / VerticesPerWord;
	// The first four empty the RSX's vertex caches; our renderer has none.
	constexpr uint32_t InvalidateWords = 4u;
	const uint32_t begin[] = {NotIncrementing | RsxCommand(MethodInvalidateVertexFile, 3u), 0u, 0u, 0u, RsxCommand(MethodBeginEnd), primitive, RsxCommand(MethodDrawArrays), DrawWord(first, oddCount)};
	const uint32_t skipped = job.NeedsExactCommands() ? 0u : InvalidateWords;
	uint8_t *room = ReserveCommands(job, 8u);
	if (room == nullptr)
	{
		return;
	}
	CommandWriter out(room);
	for (uint32_t i = skipped; i < 8u; i++)
	{
		out.Word(begin[i]);
	}
	CommitCommands(job, 8u - skipped);
	first += oddCount;
	while (blocks != 0)
	{
		const uint32_t now = blocks < MostArguments ? blocks : MostArguments;
		if (!SendWholeBlocks(job, MethodDrawArrays, first, now))
		{
			return;
		}
		blocks -= now;
	}
	SendCommand(job, {RsxCommand(MethodBeginEnd), 0u});
}

// mnc: LS 0xEF60, draws with 16 bit indices from main memory. offset: the first one's RSX offset.
void
DrawIndices(Job &job, uint32_t primitive, uint32_t offset, uint32_t count)
{
	constexpr uint32_t OffsetMask = 0x1FFFFFFFu;
	constexpr uint32_t Index16 = 1u;
	constexpr uint32_t MainMemory = 1u;
	constexpr uint32_t FetchBytes = 128u; // the RSX reads that much at once
	constexpr uint32_t MostIndices = MostArguments * VerticesPerWord;

	const uint32_t address = offset & OffsetMask;
	if (job.NeedsExactCommands())
	{
		SendCommand(job, {RsxCommand(MethodInvalidateVertexFile), 0u});
	}
	SendCommand(job, {RsxCommand(MethodIndexArray, 2u), address, Index16 << 4 | MainMemory, RsxCommand(MethodBeginEnd), primitive});
	uint32_t first = 0;
	// The indices up to the next fetch border are a draw argument of their own.
	const uint32_t toBorder = ((0u - address) & (FetchBytes - 1u)) / 2u;
	if (toBorder != 0 && count > toBorder)
	{
		SendCommand(job, {RsxCommand(MethodDrawIndices), DrawWord(0u, toBorder)});
		first = toBorder;
		count -= toBorder;
	}
	// The original asks for the room of everything that follows at once.
	const uint32_t words = count / MostIndices * (MostArguments + 1u) + (count % MostIndices + VerticesPerWord - 1u) / VerticesPerWord + 3u;
	uint8_t *room = ReserveCommands(job, words);
	if (room == nullptr)
	{
		return;
	}
	CommandWriter out(room);
	uint32_t written = 0;
	while (count > MostIndices)
	{
		out.Word(NotIncrementing | RsxCommand(MethodDrawIndices, MostArguments));
		for (uint32_t i = 0; i < MostArguments; i++)
		{
			out.Word(DrawWord(first, VerticesPerWord));
			first += VerticesPerWord;
		}
		count -= MostIndices;
		written += MostArguments + 1u;
	}
	out.Word(NotIncrementing | RsxCommand(MethodDrawIndices, (count + VerticesPerWord - 1u) / VerticesPerWord));
	written++;
	while (count != 0)
	{
		const uint32_t now = count < VerticesPerWord ? count : VerticesPerWord;
		out.Word(DrawWord(first, now));
		first += now;
		count -= now;
		written++;
	}
	out.Word(RsxCommand(MethodBeginEnd));
	out.Word(0u);
	CommitCommands(job, written + 2u);
}

// Loads what a pointer in local store points to, and lets it point to the copy.
uint32_t
LoadPointer(Job &job, uint32_t pointer, uint32_t bytes)
{
	const uint32_t copy = LoadBlock(job, job.Word(pointer), bytes);
	job.SetWord(pointer, copy);
	return copy;
}

} // namespace

// mnc: command 35 (LS 0xC534), draws vertices.
// {.., u8 primitive, .., layout, first vertex, count, attribute mask, RSX offset of each stream}
bool
RenderJob::DrawArraysCommand(Job &job, uint32_t command)
{
	const uint32_t layout = LoadPointer(job, command + 4u, LayoutBytes);
	SetVertexStreams(job, layout, command + 20u, job.Word(command + 16u));
	DrawArrays(job, job.Byte(command + 2u), job.Word(command + 8u), job.Word(command + 12u));
	return true;
}

// mnc: command 36 (LS 0xC5B8), draws vertices by their indices.
// {.., u8 primitive, .., layout, RSX offset of the indices, count, attribute mask, RSX offset of each stream}
bool
RenderJob::DrawIndicesCommand(Job &job, uint32_t command)
{
	const uint32_t layout = LoadPointer(job, command + 4u, LayoutBytes);
	SetVertexStreams(job, layout, command + 20u, job.Word(command + 16u));
	DrawIndices(job, job.Byte(command + 2u), job.Word(command + 8u), job.Word(command + 12u));
	return true;
}

namespace
{

// mnc: LS 0x3A90, draws a mesh from its vertex buffer.
void
DrawWholeMesh(Job &job, uint32_t mesh)
{
	const uint32_t layout = LoadPointer(job, mesh + MeshStreams, LayoutBytes);
	const uint32_t buffers = LoadPointer(job, mesh + MeshBuffers, 32u);
	const uint32_t indices = LoadPointer(job, mesh + MeshIndices, 16u);
	SetVertexStreams(job, layout, buffers + 24u, job.Word(LsVertexMask));
	DrawIndices(job, PrimitiveTriangles, job.Word(indices + 12u), job.Word(indices + 4u));
}

// mnc: LS 0x3BB0, sends the matrices of the bones a mesh needs. skin: {.., matrices from byte 32 on}.
void
SendBones(Job &job, uint32_t mesh, uint32_t skin)
{
	constexpr uint32_t FirstBoneRegister = 64u;
	constexpr uint32_t RowsPerBone = 3u;
	const uint32_t count = job.Half(mesh + MeshBoneCount);
	const uint32_t bones = job.Word(mesh + MeshBones);
	for (uint32_t i = 0; i < count && !job.gaveUp; i++)
	{
		const uint32_t matrix = skin + 32u + job.Half(bones + i * 2u) * RowsPerBone * 16u;
		SetVertexConstants(job, FirstBoneRegister + i * RowsPerBone, RowsPerBone * 4u, matrix);
	}
}

// mnc: LS 0x69E0, finds the technique a material is drawn with now and loads its effect.
// way: 0 or 1; mnc: guess, 1 = with bones the vertex program has to apply. Result: its number of passes.
uint32_t
BeginMaterial(Job &job, uint32_t material, uint32_t way)
{
	constexpr uint32_t NoGroup = 0xFFu;
	constexpr uint32_t TechniqueBytes = 16u;

	const uint32_t shared = job.Word(LsSharedPointer);
	const uint32_t given = job.Byte(shared + SharedMaterialGroup);
	const uint32_t standard = job.Byte(shared + SharedMaterialGroupFlag) == 0 ? 1u : 0u;
	const uint32_t group = given != NoGroup ? static_cast<uint32_t>(static_cast<int8_t>(given)) : standard;

	const uint32_t effect = LoadEffectAt(job, material + MaterialEffect);
	job.SetWord(material + MaterialEffect, effect);
	if (job.Word(material + MaterialRecord) >= FirstMainMemoryAddress)
	{
		LoadMaterialAt(job, material + MaterialRecord);
	}
	const uint32_t number = job.Byte(job.Word(material + MaterialTechniques) + group * 2u + way);
	job.SetWord(LsTechniqueNumber, number);
	if (number == 0)
	{
		return 0;
	}
	const uint32_t technique = job.Word(effect) + (number - 1u) * TechniqueBytes;
	*job.At(LsRestoresStates) = 1u;
	job.SetWord(LsTechnique, technique);
	return job.Half(technique + 0xCu);
}

// mnc: LS 0x7650, sets one pass of the technique BeginMaterial has found.
void
BeginPass(Job &job, uint32_t material, uint32_t number)
{
	const uint32_t pass = job.Word(job.Word(LsTechnique) + 8u) + number * PassBytes;
	job.SetWord(LsPassNumber, number);
	job.SetWord(LsPass, pass);
	SetWholePass(job, pass, job.Word(material + MaterialEffect), material + MaterialRecord);
}

// mnc: LS 0x7A98 and 0x7990, the end of a pass.
void
EndPass(Job &job)
{
	if (job.Byte(LsRestoresStates) != 0)
	{
		RestorePassStates(job, job.Word(LsPass));
	}
	memset(job.At(LsPass), 0, 16u);
}

// mnc: LS 0x9790 (skin 0) and 0x9418, draws the meshes of a geometry whose material is in a bucket.
// materials: {.., -> addresses at 8}. skin: the loaded bones, 0 = none.
void
DrawGeometry(Job &job, uint32_t geometry, uint32_t materials, uint32_t skin, uint32_t bucket)
{
	const uint32_t count = job.Half(geometry + GeometryMeshCount);
	for (uint32_t i = 0; i < count && !job.gaveUp; i++)
	{
		uint32_t material = job.Word(LsMaterialOverride);
		if (material == 0)
		{
			const uint32_t index = job.Half(job.Word(geometry + GeometryMaterials) + i * 2u);
			material = job.Word(job.Word(materials + 8u) + index * 4u);
		}
		if (job.Byte(material + MaterialBucket) != bucket)
		{
			continue;
		}
		const uint32_t mesh = job.Word(job.Word(geometry + GeometryMeshes) + i * 4u);
		const bool hasSegments = job.Word(mesh + MeshSegments) != 0;
		const uint32_t way = skin != 0 && !hasSegments ? 1u : 0u;
		const uint32_t passCount = BeginMaterial(job, material, way);
		for (uint32_t pass = 0; pass < passCount && !job.gaveUp; pass++)
		{
			BeginPass(job, material, pass);
			if (hasSegments)
			{
				SubmitModel(job, mesh, skin != 0 ? job.Word(skin + 4u) : 0u);
			}
			else
			{
				if (skin != 0)
				{
					SendBones(job, mesh, skin);
				}
				DrawWholeMesh(job, mesh);
			}
			EndPass(job);
		}
		memset(job.At(LsTechnique), 0, 16u);
	}
}

// What both commands say about the model, as local store addresses.
struct ModelParts
{
	uint32_t materials;
	uint32_t geometries; // -> addresses, 0 = nothing there
	uint32_t geometryCount;
};

ModelParts
PartsOfModel(const Job &job, uint32_t model, uint32_t detail)
{
	const uint32_t list = job.Word(model + 0x40u + detail * 4u);
	return {job.Word(model + 8u), job.Word(list), job.Half(list + 4u)};
}

// mnc: LS 0x58C8, copies a model with everything that belongs to it to local store.
void
LoadModel(Job &job, uint32_t pointer)
{
	constexpr uint32_t FunctionLoadModel = 0x58C8u;
	if (job.Word(pointer) >= FirstMainMemoryAddress)
	{
		CallTranslated(job, FunctionLoadModel, &pointer, 1u);
	}
}

} // namespace

// mnc: LS 0x1050, loads the material that takes the place of all others, if there is one.
void
RenderJob::LoadOverrideMaterial(Job &job)
{
	constexpr uint32_t MaterialValues = 0x28u;
	const uint32_t material = job.Word(job.Word(LsSharedPointer) + SharedOverrideMaterial);
	if (material == 0)
	{
		job.SetWord(LsMaterialOverride, 0u);
		return;
	}
	memcpy(job.At(LsOverrideMaterial), vm_base + (material & ~15u), 48u);
	memcpy(job.At(LsOverrideValues), vm_base + (job.Word(LsOverrideMaterial + MaterialValues) & ~15u), 128u);
	job.SetWord(LsMaterialOverride, LsOverrideMaterial);
	job.SetWord(LsOverrideMaterial + MaterialValues, LsOverrideValues);
}

// mnc: command 47 (LS 0xCF30), another material for all others, or none.
bool
RenderJob::OverrideMaterialCommand(Job &job, uint32_t command)
{
	job.SetWord(job.Word(LsSharedPointer) + SharedOverrideMaterial, job.Word(command + 4u));
	LoadOverrideMaterial(job);
	return true;
}

// mnc: command 51 (LS 0xD070), draws a model.
// {.., model, material list, u8 bucket, u8 detail, .., matrix at 16}
bool
RenderJob::DrawWholeModelCommand(Job &job, uint32_t command)
{
	constexpr uint32_t GroupBytes = 8u;
	LoadOverrideMaterial(job);
	LoadModel(job, command + 4u);
	if (job.Word(command + 8u) != 0) // mnc: LS 0x3990
	{
		const uint32_t group = LoadPointer(job, command + 8u, GroupBytes);
		LoadPointer(job, group, job.Half(group + 4u) * 4u);
	}
	if (job.gaveUp)
	{
		return true;
	}
	const uint32_t bucket = job.Byte(command + 12u);
	const ModelParts parts = PartsOfModel(job, job.Word(command + 4u), job.Byte(command + 13u));
	SendModelMatrix(job, command + 16u);
	for (uint32_t i = 0; i < parts.geometryCount && !job.gaveUp; i++)
	{
		const uint32_t geometry = job.Word(parts.geometries + i * 4u);
		if (geometry != 0)
		{
			DrawGeometry(job, geometry, parts.materials, 0u, bucket);
		}
	}
	return true;
}

// mnc: command 52 (LS 0xAE08), draws a model with bones.
// {.., model, bones, u8 has a matrix, u8 bucket, u8 detail, .., matrix at 16}
bool
RenderJob::DrawBonedModelCommand(Job &job, uint32_t command)
{
	constexpr uint32_t SkinBytes = 32u;
	constexpr uint32_t BoneBytes = 48u;
	LoadOverrideMaterial(job);
	LoadModel(job, command + 4u);
	const uint32_t bones = job.Word(command + 8u);
	const uint32_t skin = LoadBlock(job, bones, SkinBytes);
	job.SetWord(skin + 4u, bones + SkinBytes);
	LoadBlock(job, bones + SkinBytes, job.Half(skin) * BoneBytes); // lands right behind the first block
	if (job.gaveUp)
	{
		return true;
	}
	const uint32_t bucket = job.Byte(command + 13u);
	const ModelParts parts = PartsOfModel(job, job.Word(command + 4u), job.Byte(command + 14u));
	bool matrixSent = false;
	for (uint32_t i = 0; i < parts.geometryCount && !job.gaveUp; i++)
	{
		const uint32_t geometry = job.Word(parts.geometries + i * 4u);
		if (geometry == 0 || job.Byte(geometry + GeometryIsShown) == 0)
		{
			continue;
		}
		if (!matrixSent)
		{
			if (job.Byte(command + 12u) != 0)
			{
				SendModelMatrix(job, command + 16u);
			}
			else
			{
				SendTranslation(job, skin + 16u);
			}
			matrixSent = true;
		}
		DrawGeometry(job, geometry, parts.materials, skin, bucket);
	}
	return true;
}
