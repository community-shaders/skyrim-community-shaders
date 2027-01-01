// Each main payload's list, built from the previous one plus the slots that moved, and installed for the row set at adoption.

#include "Features/DrawcallLimitFix/Features/TextureTransforms/TextureTransforms.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Extensions/MaterialPorts.h"
#include "SceneRenderer/Extensions/PayloadProducts.h"
#include "SceneRenderer/Scene/Model/Tables.h"
#include "Utils/Zones.h"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <vector>

namespace DCLF::Features::TextureTransforms
{
	namespace
	{
		/** @brief One of the record's variables into a_value, zero where the record has none. Returns whether it has any of it. */
		bool ReadRecord(const ::SceneRenderer::ConstantBlock& a_block, const ::SceneRenderer::StageLayout& a_layout, std::uint32_t a_variable, std::array<float, 4>& a_value)
		{
			bool written = false;
			for (std::uint32_t c = 0; a_variable < a_layout.count && c < a_layout.size[a_variable] && c < a_value.size(); ++c)
				if (const std::uint32_t at = a_layout.offset[a_variable] + c; a_block.Written(at)) {
					a_value[c] = a_block.floats[at];
					written = true;
				}
			return written;
		}

		MaterialFrameList::Slot SlotOf(const SceneTables& a_tables, std::uint32_t m, MaterialFrameRow& a_first)
		{
			a_first = {};
			const auto& [material, pass] = a_tables.materialSlotKey[m];
			if (!material)
				return {};
			const auto& record = a_tables.materials[m];
			const auto& space = Extensions::MaterialSpaceOf(record.kind);
			std::uint8_t reads = ReadRecord(record.vs, space.vs.layout, Extensions::PortRules(record.kind).frameVSVariable, a_first[0]) ? 1u : 0u;
			const auto variables = Extensions::FrameVariablesOf(record.kind);
			for (std::size_t i = 0; i < variables.size(); ++i) {
				const bool pixel = variables[i].pixel;
				if (ReadRecord(pixel ? record.ps : record.vs, pixel ? space.ps.layout : space.vs.layout, variables[i].variable, a_first[1 + i]))
					reads |= static_cast<std::uint8_t>(2u << i);
			}
			return reads ? MaterialFrameList::Slot{ material, pass, record.kind, reads } : MaterialFrameList::Slot{};
		}

		std::shared_ptr<const void> Build(const Api::PayloadProductBuild& a_build)
		{
			DCLF_ZONE("CS.DCLF.BuildMain.TextureTransforms");
			const auto& tables = a_build.tables;
			const auto count = static_cast<std::uint32_t>(std::min(tables.materials.size(), tables.materialSlotKey.size()));
			auto previous = a_build.previous && !a_build.everyMaterial ? std::static_pointer_cast<const MaterialFrameList>(*a_build.previous) : nullptr;
			if (previous && previous->slots.size() > count)
				previous = nullptr;
			const auto kept = static_cast<std::uint32_t>(previous ? previous->slots.size() : 0);
			MaterialFrameRow row;
			if (previous && kept == count &&
				std::ranges::none_of(a_build.dirtyMaterials, [&](std::uint32_t m) { return m < kept && SlotOf(tables, m, row) != previous->slots[m]; }))
				return previous;
			auto list = previous ? std::make_shared<MaterialFrameList>(*previous) : std::make_shared<MaterialFrameList>();
			list->slots.resize(count);
			list->first.resize(count);
			const auto write = [&](std::uint32_t m) { list->slots[m] = SlotOf(tables, m, list->first[m]); };
			if (previous)
				for (const std::uint32_t m : a_build.dirtyMaterials)
					if (m < kept)
						write(m);
			for (std::uint32_t m = kept; m < count; ++m)
				write(m);
			list->index.Build(list->slots);
			list->variables.clear();
			for (std::uint32_t m = 0; m < count; ++m)
				if (list->slots[m].reads & ~1u)
					list->variables.push_back(m);
			return list;
		}
	}

	void RegisterProduct(Api::InstallContext& a_context)
	{
		a_context.RegisterPayloadProduct({ .name = "texture-transforms", .build = &Build, .install = &InstallList });
	}
}
