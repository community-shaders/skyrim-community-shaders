#pragma once

// DCLF's pool writes the main pass's rows and the render thread's commit reads them. Features include this header directly, so it must
// stay self-contained.

#include "SceneRenderer/Extensions/MaterialPorts.h"
#include "SceneRenderer/Extensions/PayloadProducts.h"
#include "SceneRenderer/Gpu/Pipelines/DrawPipelines.h"
#include "SceneRenderer/Runtime/KeptState.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace SceneRenderer
{
	struct SceneTables;
}

namespace SceneRenderer::Draws
{
	/** @brief A row holds no addresses, so any backing can take it as is. */
	template <std::size_t Bytes>
	struct RowBytes
	{
		std::array<std::byte, Bytes> bytes{};
	};
	// Types of their own, also when both have the same size.
	struct MaterialRow : RowBytes<kMaterialRowBytes>
	{};
	struct PipelineRow : RowBytes<kPipelineRowBytes>
	{};
	inline MaterialRowHeader& HeaderOf(MaterialRow& a_row) { return *reinterpret_cast<MaterialRowHeader*>(a_row.bytes.data() + kMaterialRowHeader); }
	inline PipelineRowHeader& HeaderOf(PipelineRow& a_row) { return *reinterpret_cast<PipelineRowHeader*>(a_row.bytes.data() + kPipelineRowHeader); }

	/** @brief The main pass's rows, shared by both segments and kept across frames. A row is rewritten only when its key changes. */
	struct MainRows
	{
		KeptArray<MaterialRow> material;
		KeptArray<PipelineRow> pipeline;
		struct MaterialState
		{
			std::array<std::uint32_t, 3> key{};  // the material's, lookup's and shared lookups' versions
			bool written = false;                // false while its textures are not resolved
		};
		struct PipelineState
		{
			std::array<std::uint32_t, 6> key{};
			bool written = false;
		};
		std::vector<MaterialState> materials;
		std::vector<PipelineState> pipelines;
		const void* identity = nullptr;
		std::uint32_t generation = 0;  // the tables generation its rows were written for
		// A build writes the materials these logs name, and every one after a log it cannot continue or another shared version.
		LogCursor materialCursor, lookupCursor;
		std::uint32_t sharedVersion = 0;
		bool active = false;
		/** @brief Material slots whose payload products may have moved since the last build. Builder thread only. */
		struct ProductDirty : MarkedList
		{
			bool every = true;
			LogCursor cursor;  // the tables' material log
			void Mark(std::uint32_t a_slot)
			{
				if (!every)
					Add(a_slot);
			}
			void MarkEvery()
			{
				Clear();
				every = true;
			}
			void Clear()
			{
				MarkedList::Clear();
				every = false;
			}
		} productDirty;
		Extensions::PayloadProducts products;
	};

	/** @brief One constant block of a row: a stage's variables and their places (ConstantPlaces). */
	struct RowBlock
	{
		const StageLayout& layout;
		std::span<const std::uint8_t> places;
		std::uint64_t group = 0;
		std::uint32_t first = 0;
	};
	/** @brief A material row's block for one stage. */
	RowBlock MaterialBlockOf(std::uint8_t a_kind, std::uint32_t a_pass, bool a_pixel);
}
