#pragma once

// The material values that change without a record write: each main material slot's texture transform (TexcoordOffset) and its port's declared
// frame variables. The draws read them by material slot from a frame row set.

#include "Features/DrawcallLimitFix/Features/TextureTransforms/TexcoordFollow.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Api/Feature.h"
#include "SceneRenderer/Api/ObjectContributors.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace RE
{
	class BSShaderMaterial;
}

namespace DCLF::Features::TextureTransforms
{
	/** @brief t100 in every stage. Must match DCLFMaterialFrameRows in Common/DCLFObjects.hlsli. */
	inline constexpr std::uint32_t kMaterialFrameRegister = 100;

	/** @brief A material slot's values: the texture transform, then the port's frame variables in order. Must match DCLFMaterialFrameRow. */
	using MaterialFrameRow = std::array<std::array<float, 4>, 1 + Api::kMaxMaterialFrameVariables>;
	static_assert(sizeof(MaterialFrameRow) == 64);

	/** @brief What a main payload's material slots read each frame, immutable once built. */
	struct MaterialFrameList
	{
		struct Slot
		{
			const RE::BSShaderMaterial* material = nullptr;
			std::uint32_t pass = 0;  // its pass descriptor
			std::uint8_t kind = 0;   // its port
			std::uint8_t reads = 0;  // a bit per value of the row

			bool Texcoord() const { return reads & 1; }
			bool operator==(const Slot&) const = default;
		};
		std::vector<Slot> slots;              // by material slot
		std::vector<MaterialFrameRow> first;  // as the records had them, until a frame start reads the slot
		SlotIndex<RE::BSShaderMaterial> index;
		std::vector<std::uint32_t> variables;  // the slots that read frame variables
	};

	Api::Feature Feature();
	void RegisterRows(Api::InstallContext& a_context);
	void RegisterProduct(Api::InstallContext& a_context);
	/** @brief The descriptor of the frame's rows, 0 without a producer. Render thread. */
	std::uint32_t RowsIndex();
	void InstallList(std::shared_ptr<const void> a_list);
	/** @brief For the stats line, at the end of every sample. */
	void CountPoolLine(std::size_t a_slots, std::uint64_t a_changed, std::uint64_t a_unread);
}
