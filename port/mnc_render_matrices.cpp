// mnc: the matrix commands of the render job (SPU job 0x7D4D) as our own code.
//
// What the game does. The PPU records the view, projection and model matrices of what it draws. The
// job multiplies them, sends the products to the vertex programs as constants (registers 0 to 11: model,
// model and view, all three) and keeps the rows its box tests need in the shared block.
//
// The products must come out bit for bit as on the SPU, so they use the runtime's float helpers: the SPU
// rounds toward zero and has no denormals. This file is built with SPU_RZ_FLOAT, like the job itself.
//
// mnc_render_commands.cpp calls these functions; it can compare each with the translated code.

#include "mnc_render_job.h"

#include <spu_helpers.h>

#include <algorithm>
#include <iterator>

using namespace RenderJob;

namespace
{

// The shared block. Matrices are 4 rows of 4 floats.
constexpr uint32_t SharedModel = 0x180u;
constexpr uint32_t SharedCamera = 0x1C0u; // mnc: guess, world to view
constexpr uint32_t SharedProjection = 0x200u; // mnc: guess, view to screen
constexpr uint32_t SharedWorldToScreen = 0x290u; // both together, for the box tests; rows and columns swapped
constexpr uint32_t SharedModelRows = 0x3D0u; // a list of model matrices, 3 rows each, for command 44

struct Matrix
{
	u128 rows[4];
};

Matrix
ReadMatrix(const Job &job, uint32_t address)
{
	Matrix matrix;
	for (uint32_t row = 0; row < 4u; row++)
	{
		matrix.rows[row] = spu_ls_read128(job.ctx, address + row * 16u);
	}
	return matrix;
}

// All four lanes = one lane of a vector.
u128
Splat(const u128 &vector, uint32_t lane)
{
	u128 result;
	std::fill(std::begin(result._u32), std::end(result._u32), vector._u32[lane]);
	return result;
}

// first, then second, in the SPU's order of operations.
Matrix
Multiply(const Matrix &first, const Matrix &second)
{
	Matrix product;
	for (uint32_t row = 0; row < 4u; row++)
	{
		const u128 &from = first.rows[row];
		const u128 xAndZ = spu_fma(second.rows[2], Splat(from, 2u), spu_fm(second.rows[0], Splat(from, 0u)));
		const u128 yAndW = spu_fma(second.rows[3], Splat(from, 3u), spu_fm(second.rows[1], Splat(from, 1u)));
		product.rows[row] = spu_fa(xAndZ, yAndW);
	}
	return product;
}

Matrix
SwapRowsAndColumns(const Matrix &matrix)
{
	Matrix swapped;
	for (uint32_t row = 0; row < 4u; row++)
	{
		for (uint32_t column = 0; column < 4u; column++)
		{
			swapped.rows[row]._u32[column] = matrix.rows[column]._u32[row];
		}
	}
	return swapped;
}

void
WriteRows(Job &job, uint32_t address, const Matrix &matrix, uint32_t rowCount)
{
	for (uint32_t row = 0; row < rowCount; row++)
	{
		spu_ls_write128(job.ctx, address + row * 16u, matrix.rows[row]);
	}
}

void
SendMatrix(Job &job, uint32_t reg, const Matrix &matrix)
{
	constexpr uint32_t MethodVertexConstants = 0x1EFCu;
	uint32_t words[18] = {RsxCommand(MethodVertexConstants, 17u), reg};
	for (uint32_t i = 0; i < 16u; i++)
	{
		words[2u + i] = matrix.rows[i / 4u]._u32[i % 4u];
	}
	SendCommand(job, words);
}

// Sends the model matrix and its products with the current view and projection.
void
SendProducts(Job &job, uint32_t shared, const Matrix &model)
{
	const Matrix modelView = Multiply(model, ReadMatrix(job, shared + SharedCamera));
	SendMatrix(job, 0u, model);
	SendMatrix(job, 4u, modelView);
	SendMatrix(job, 8u, Multiply(modelView, ReadMatrix(job, shared + SharedProjection)));
}

} // namespace

namespace
{

// mnc: LS 0x99A8. The matrix the vertex programs get is the plain kind: 0 0 0 1 in the fourth column.
void
SendPlainModel(Job &job, Matrix &model)
{
	constexpr uint32_t One = 0x3F800000u;
	for (uint32_t row = 0; row < 4u; row++)
	{
		model.rows[row]._u32[3] = row == 3u ? One : 0u;
	}
	SendProducts(job, job.Word(LsSharedPointer), model);
}

} // namespace

void
RenderJob::SendModelMatrix(Job &job, uint32_t rows)
{
	Matrix model = ReadMatrix(job, rows);
	SendPlainModel(job, model);
}

void
RenderJob::SendTranslation(Job &job, uint32_t row)
{
	constexpr uint32_t LsUnitRows = 0x10B50u; // 1 0 0 0, 0 1 0 0, 0 0 1 0
	Matrix model = ReadMatrix(job, LsUnitRows);
	model.rows[3] = spu_ls_read128(job.ctx, row);
	SendPlainModel(job, model);
}

// mnc: command 13 (LS 0xBA18): model, view and projection matrix, 16 bytes behind the header.
bool
RenderJob::SetMatricesCommand(Job &job, uint32_t command)
{
	constexpr uint32_t MatrixBytes = 64u;
	const uint32_t matrices = command + 16u;
	if ((command & 15u) != 0)
	{
		return false;
	}
	const uint32_t shared = job.Word(LsSharedPointer);
	memmove(job.At(shared + SharedModel), job.At(matrices), MatrixBytes * 3u);
	const Matrix model = ReadMatrix(job, matrices);
	SendProducts(job, shared, model);
	WriteRows(job, shared + SharedWorldRows, SwapRowsAndColumns(model), 3u);
	const Matrix worldToScreen = Multiply(ReadMatrix(job, matrices + MatrixBytes), ReadMatrix(job, matrices + MatrixBytes * 2u));
	WriteRows(job, shared + SharedWorldToScreen, SwapRowsAndColumns(worldToScreen), 4u);
	return true;
}

// mnc: command 14 (LS 0xB868): the viewport, for the RSX's box tests as well as the job's own.
bool
RenderJob::SetViewportCommand(Job &job, uint32_t command)
{
	const uint32_t shared = job.Word(LsSharedPointer);
	const uint32_t view = shared + SharedView;
	uint8_t values[48];
	memcpy(values, job.At(command + 4u), sizeof(values));
	memcpy(job.At(view), values, 16u); // u16 x, y, width, height; float depth range
	memcpy(job.At(view + 0x50u), values + 16, 32u); // float scale[4], offset[4]
	*job.At(view + 0x70u) = job.Byte(command + 2u);
	job.SetWord(view + 0x7Cu, job.Word(shared + 0x2Cu));
	return true;
}

// mnc: command 44 (LS 0xCB18): takes a model matrix from the list command 45 has loaded.
bool
RenderJob::SelectModelMatrixCommand(Job &job, uint32_t command)
{
	const uint32_t shared = job.Word(LsSharedPointer);
	const uint32_t rows = shared + SharedModelRows + job.Byte(command + 2u) * 48u;
	memmove(job.At(shared + SharedWorldRows), job.At(rows), 48u);
	Matrix swapped = ReadMatrix(job, rows);
	swapped.rows[3] = spu_ls_read128(job.ctx, 0x106C0u); // 0 0 0 1
	const Matrix model = SwapRowsAndColumns(swapped);
	WriteRows(job, shared + SharedModel, model, 4u);
	SendProducts(job, shared, model);
	return true;
}

// mnc: command 45 (LS 0xCDC8): a list of model matrices and an offset that is added to all of them.
bool
RenderJob::LoadModelMatricesCommand(Job &job, uint32_t command)
{
	const uint32_t shared = job.Word(LsSharedPointer);
	const uint32_t count = job.Byte(command + 2u);
	if ((command & 15u) != 0)
	{
		return false;
	}
	for (uint32_t i = 0; i < count; i++)
	{
		for (uint32_t row = 0; row < 3u; row++)
		{
			u128 values = spu_ls_read128(job.ctx, command + 16u + i * 48u + row * 16u);
			u128 offset = {};
			offset._u32[3] = job.Word(command + 4u + row * 4u);
			values._u32[3] = spu_fa(values, offset)._u32[3];
			spu_ls_write128(job.ctx, shared + SharedModelRows + i * 48u + row * 16u, values);
		}
	}
	return true;
}
