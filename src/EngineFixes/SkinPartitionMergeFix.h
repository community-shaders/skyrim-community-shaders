#pragma once

#include "EngineFix.h"

/**
 * @brief Merges fragmented NiSkinPartition draw calls at draw time without mutating engine meshes.
 *
 * Legacy NIF exporters (3ds Max NifTools / Oblivion / Skyrim LE) split skinned meshes into 12–25
 * tiny partitions (capped at 18 bones/partition) even though Skyrim SE already shares a single
 * vertex buffer with global bone indices across all partitions and supports up to 80 bones per
 * draw call. Each extra partition issues a redundant SetBoneMatrices + DrawIndexed call, which
 * severely stalls per-draw UAV barriers (such as OIT) and increases CPU/GPU draw overhead.
 *
 * This fix hooks NiSkinPartition::DrawPartition (vtable 0x25) and ~NiSkinPartition (vtable 0x00)
 * via a non-destructive side-table cache keyed by (NiSkinPartition*, visiblePartitionMask):
 * - Original NiSkinPartition, BSDismemberSkinInstance, and BSGraphics::TriShape data stay untouched
 *   (preserving Faster HDT-SMP collision meshes, RaceMenu/NiOverride dynamic VB updates, weight
 *   sliders, and body-slot dismemberment).
 * - Partitions sharing the same vertex buffer, VertexDesc, and lodCategory (with all bone indices
 *   < 80 and combined triangles <= 65535) are coalesced by concatenating their 16-bit index buffers
 *   into a single immutable ID3D11Buffer and building the union bone list, then dispatched once
 *   through the engine's own DrawPartition path.
 */
struct SkinPartitionMergeFix : EngineFix
{
	std::string GetName() override { return "Skin Partition Merge Fix"; }

	void Install() override;

	[[nodiscard]] static bool IsEnabled() noexcept;
	static void SetEnabled(bool a_enabled) noexcept;

private:
	struct NiSkinPartition_DrawPartition
	{
		static bool thunk(RE::NiSkinPartition* a_this, RE::NiSkinPartition::DrawContext* a_context, std::uint32_t a_index);
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct NiSkinPartition_Dtor
	{
		static void* thunk(RE::NiSkinPartition* a_this, std::uint32_t a_flags);
		static inline REL::Relocation<decltype(thunk)> func;
	};
};
