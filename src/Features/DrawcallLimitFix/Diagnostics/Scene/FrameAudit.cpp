#include "FrameAudit.h"

#include "EnginePorts/Textures/GpuTextures.h"
#include "Features/DrawcallLimitFix/Features/Effects/EffectConstants.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Gpu/FrameValues.h"
#include "SceneRenderer/Gpu/SceneTreeQueries.h"
#include "SceneRenderer/Scene/FrameView/FrameView.h"
#include "SceneRenderer/Shading/LightingConstants.h"
#include "TextureStreaming/Streamer.h"

#include <fmt/ranges.h>

#include <algorithm>
#include <cmath>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>

namespace DCLF::Diagnostics
{
	namespace
	{
		// Vanilla land ends near 2^18 units; past 2^20 is no place.
		constexpr float kFarUnits = 1048576.0f;
		// A skin bone's palette translation farther than this from its bound (or 4 radii) is an exploded mesh.
		constexpr float kExplodedUnits = 2000.0f;

		/** @brief One kind of bad value: how often it was found, and the first few by name. */
		struct Finding
		{
			std::string_view what;
			std::uint32_t count = 0;
			std::string first;
			void Add(const std::string& a_who)
			{
				if (count++ < 8)
					first += "\n    " + a_who;
			}
			std::string Text() const { return fmt::format("  {}: {}{}\n", what, count, first); }
		};

		/** @brief Files a 3x4 row-major transform that no engine transform can be. */
		void CheckTransform(std::span<const float, 12> a_m, Finding& a_notFinite, Finding& a_far, const auto& a_who)
		{
			const auto text = [&] { return fmt::format("{} [{:.6g}]", a_who(), fmt::join(a_m, " ")); };
			if (!std::ranges::all_of(a_m, [](float a_value) { return std::isfinite(a_value); }))
				a_notFinite.Add(text());
			else if (std::abs(a_m[3]) > kFarUnits || std::abs(a_m[7]) > kFarUnits || std::abs(a_m[11]) > kFarUnits)
				a_far.Add(text());
		}

		/** @brief From the mirror's chain facts, which are CS's copy. */
		std::string Who(const Scene::FrameView::Tables& a_tables, std::uint32_t a_slot)
		{
			ScenePublish::ChainFacts facts;
			const auto state = ScenePublish::ChainFactsOf(a_tables.objectGeometry[a_slot], facts);
			// With no set phase and no kObjectMember it is not drawn this frame.
			const std::string drawn = fmt::format("flags {:#x}, set {:#x}", a_tables.objects[a_slot].flags,
				a_slot < a_tables.setPhases.size() ? a_tables.setPhases[a_slot] : 0u);
			if (state == ScenePublish::ChainState::Unknown || !facts.ownerID)
				return fmt::format("slot {} (owner not in the mirror; {})", a_slot, drawn);
			return fmt::format("slot {} ({} {:08X}{}; {})", a_slot, RE::FormTypeToString(facts.ownerType), facts.ownerID,
				state == ScenePublish::ChainState::OutOfWorld ? ", out of the world" : "", drawn);
		}
	}

	std::string AuditDrawnValues()
	{
		const auto& tables = Scene::FrameView::Get().GetTables();
		const auto* rows = FrameValues::Get().RowsIfDone();
		const auto* palettes = FrameValues::Get().PalettesIfDone();
		const std::uint32_t slots = static_cast<std::uint32_t>((std::min)(tables.objects.size(), tables.objectGeometry.size()));
		const auto live = [&](std::uint32_t a_slot) { return tables.objectGeometry[a_slot] && !(tables.objects[a_slot].flags & kObjectFree); };
		std::string text = fmt::format("DCLF drawn values audit, scene frame {}, {} object slots\n", Scene::FrameView::Get().SceneStep(), slots);

		if (rows) {
			std::uint32_t checked = 0;
			Finding notFinite{ "not finite" }, distant{ "far from any worldspace" };
			for (std::uint32_t slot = 0; slot < slots && slot < rows->size(); ++slot) {
				const auto& row = (*rows)[slot];
				if (!live(slot) || row.bound[3] == kHiddenBoundRadius)
					continue;
				++checked;
				CheckTransform(std::span<const float, 12>(row.world, 12), notFinite, distant, [&] { return Who(tables, slot); });
			}
			text += fmt::format("\n[placement rows] {} checked\n", checked) + notFinite.Text() + distant.Text();
		} else
			text += "\n[placement rows] not ready this frame\n";

		if (palettes) {
			std::uint32_t skins = 0;
			Finding notFinite{ "not finite" }, distant{ "far from any worldspace" }, exploded{ "exploded, a bone far from the bound" };
			for (std::uint32_t slot = 0; slot < slots && slot < tables.boneOffset.size() && slot < tables.boneRows.size(); ++slot) {
				const auto& object = tables.objects[slot];
				if (!live(slot) || !(object.flags & kObjectPaletteBlock) || !tables.boneRows[slot])
					continue;
				// A particle member's block holds its quads, not bones.
				if (!(object.flags & kObjectNoBindings) && object.materialIndex < tables.materials.size() &&
					tables.materials[object.materialIndex].kind == Features::Effects::kMaterialKindEffect && object.pipelineIndex < tables.pipelines.size() &&
					(tables.pipelines[object.pipelineIndex].passDescriptor & (Features::Effects::EffectFlag::Particles | Features::Effects::EffectFlag::StripParticles)))
					continue;
				const std::uint32_t bones = tables.boneRows[slot] / 3, first = PaletteRowsOf(tables.boneOffset[slot], tables.boneRows[slot]).current;
				if (std::size_t(first) + bones * 3 > palettes->size())
					continue;
				++skins;
				const float* bound = rows && slot < rows->size() && (*rows)[slot].bound[3] > 0.0f && (*rows)[slot].bound[3] < kFarUnits ? (*rows)[slot].bound : nullptr;
				float farthest = 0.0f;
				std::uint32_t farBone = 0;
				for (std::uint32_t bone = 0; bone < bones; ++bone) {
					float m[12];
					for (std::uint32_t i = 0; i < 12; ++i)
						m[i] = (*palettes)[first + bone * 3 + i / 4].v[i % 4];
					CheckTransform(m, notFinite, distant, [&] { return fmt::format("{} bone {} of {}", Who(tables, slot), bone, bones); });
					if (!bound)
						continue;
					if (const float distance = std::hypot(m[3] - bound[0], m[7] - bound[1], m[11] - bound[2]); std::isfinite(distance) && distance > farthest) {
						farthest = distance;
						farBone = bone;
					}
				}
				if (bound && farthest > (std::max)(kExplodedUnits, 4.0f * bound[3]))
					exploded.Add(fmt::format("{}: bone {} of {} is {:.0f} units from its bound ({:.0f} {:.0f} {:.0f} r {:.0f})", Who(tables, slot), farBone, bones, farthest,
						bound[0], bound[1], bound[2], bound[3]));
			}
			text += fmt::format("\n[palettes] {} skins checked\n", skins) + notFinite.Text() + distant.Text() + exploded.Text();
		} else
			text += "\n[palettes] not ready this frame\n";

		const auto& lookups = Scene::FrameView::Get().GetLookups();
		std::uint32_t textures = 0;
		Finding nothing{ "bind nothing" }, null{ "bind the null texture" };
		std::unordered_set<std::uint32_t> seen;
		for (std::uint32_t slot = 0; slot < slots; ++slot) {
			const auto& object = tables.objects[slot];
			if (!live(slot) || (object.flags & kObjectNoBindings) || object.materialIndex >= lookups.materials.size() || !seen.insert(object.materialIndex).second)
				continue;
			const auto& entry = lookups.materials[object.materialIndex];
			// An entry with no views to resolve, or one still on its way, says nothing yet.
			if (!entry.resolved || !entry.bindingBlock)
				continue;
			for (std::uint32_t t = 0; t < Lookups::kTextureSlots; ++t) {
				auto* view = entry.views[t];
				const void* owner = entry.bindingBlock->textures[t].get();
				if (!view || !owner)
					continue;
				++textures;
				const bool unbound = entry.textureIndex[t] == Lookups::kNone;
				if (!unbound && entry.textureIndex[t] != lookups.nullTexture && GpuTextures::ImportedIndex(owner) != GpuTextures::kInvalid)
					continue;
				std::string path;
				std::uint32_t residentTop = 0, wantedTop = 0;
				const auto file = TextureStreaming::Describe(view, path, residentTop, wantedTop) ? fmt::format(" ({}, resident top {}, wanted {})", path, residentTop, wantedTop) : std::string();
				(unbound ? nothing : null).Add(fmt::format("material {} of {}: t{}{}", object.materialIndex, Who(tables, slot), t, file));
			}
		}
		return text + fmt::format("\n[materials] {} drawn materials, {} resolved textures\n", seen.size(), textures) + nothing.Text() + null.Text();
	}
}
