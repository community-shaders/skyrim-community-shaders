// The frame audit: the installed tables and the frame's placement rows against the engine now. A frame that draws the wrong scene
// tells from it whether the tables (stale buffers) or the rows (stale transforms) are wrong. Diagnostics only, at cs-test's shots.
#include "FrameAudit.h"
#include "Snapshot/EngineReads.h"

#include "Features/DrawcallLimitFix/Core/Gpu/FrameValues.h"
#include "Features/DrawcallLimitFix/Core/Gpu/GpuTextures.h"
#include "Features/DrawcallLimitFix/Core/Scene/FrameView/FrameView.h"
#include "Features/DrawcallLimitFix/Core/Shading/LightingConstants.h"
#include "TextureStreaming/Streamer.h"
#include "Utils/Switches.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace DCLF::Diagnostics
{
	namespace
	{
		struct AuditCounts
		{
			std::uint32_t objects = 0, land = 0;
			std::uint32_t bufferChecked = 0, bufferMismatch = 0, landBufferMismatch = 0;
			std::uint32_t rowChecked = 0, rowMismatch = 0, landRowMismatch = 0;
			std::string firstMismatches;
			std::uint32_t named = 0;
		};

		bool SameWorld(const float (&a_a)[12], const float (&a_b)[12])
		{
			for (std::uint32_t i = 0; i < 12; ++i) {
				// Translation in units, rotation and scale in fractions.
				const float tolerance = (i % 4 == 3) ? 1.0f : 0.01f;
				if (!(std::abs(a_a[i] - a_b[i]) <= tolerance))
					return false;
			}
			return true;
		}

		void Name(AuditCounts& a_counts, const RE::BSGeometry& a_geometry, std::uint32_t a_slot, std::string_view a_what, std::string_view a_detail = {})
		{
			if (a_counts.named++ >= 4)
				return;
			a_counts.firstMismatches += fmt::format("{}{} slot {} '{}'{}", a_counts.firstMismatches.empty() ? "" : ", ", a_what, a_slot, a_geometry.name.c_str(), a_detail);
		}

		// A translation rounded to whole units, to find which object a row's transform belongs to.
		std::uint64_t PlaceKey(const float (&a_world)[12])
		{
			const auto unit = [](float a_value) { return static_cast<std::uint64_t>(static_cast<std::int64_t>(std::lround(a_value)) & 0x1FFFFF); };
			return unit(a_world[3]) | (unit(a_world[7]) << 21) | (unit(a_world[11]) << 42);
		}
	}

	namespace
	{
		/**
		 * @brief Each material an installed object draws with against the engine and the texture imports: whether the entry is the
		 * object's material now, and whether each texture index is its import's, the import not replaced, and a shell's import its
		 * current window. A frame that draws flat or black textures with right rows tells from it which binding is wrong.
		 */
		std::string AuditMaterialBindings(const Scene::FrameView::Tables& a_tables)
		{
			const auto& lookups = Scene::FrameView::Get().GetLookups();
			struct Counts
			{
				std::uint32_t materials = 0, land = 0, otherMaterial = 0, textures = 0, unresolved = 0, indexDiffers = 0, superseded = 0, staleWindow = 0;
				std::uint32_t landBad = 0, named = 0;
				std::string first;
			} c;
			const auto name = [&](const RE::BSGeometry& a_geometry, std::uint32_t a_material, std::string_view a_what) {
				if (c.named++ < 4)
					c.first += fmt::format("{}material {} of '{}': {}", c.first.empty() ? "" : ", ", a_material, a_geometry.name.c_str(), a_what);
			};
			std::unordered_set<std::uint32_t> seen;
			for (std::uint32_t slot = 0; slot < a_tables.objects.size() && slot < a_tables.objectGeometry.size(); ++slot) {
				const auto* geometry = a_tables.objectGeometry[slot];
				const auto& object = a_tables.objects[slot];
				if (!geometry || (object.flags & kObjectNoBindings) || object.materialIndex >= lookups.materials.size() || !seen.insert(object.materialIndex).second)
					continue;
				const auto* property = geometry->GetGeometryRuntimeData().shaderProperty.get();
				const bool land = property && property->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kMultiTextureLandscape);
				const auto& entry = lookups.materials[object.materialIndex];
				++c.materials;
				c.land += land ? 1u : 0u;
				bool bad = false;
				if (property && entry.key.first != property->material) {
					++c.otherMaterial;
					bad = true;
					name(*geometry, object.materialIndex, "another material's entry");
				}
				for (std::uint32_t t = 0; t < Lookups::kTextureSlots; ++t) {
					auto* view = entry.views[t];
					if (!view)
						continue;
					++c.textures;
					const void* owner = entry.bindingBlock ? entry.bindingBlock->textures[t].get() : nullptr;
					if (!entry.resolved || !owner) {
						++c.unresolved;
						continue;
					}
					std::string what;
					if (GpuTextures::ImportedIndex(owner) != entry.textureIndex[t]) {
						++c.indexDiffers;
						what = fmt::format("t{} index {} but its import's {}", t, entry.textureIndex[t], GpuTextures::ImportedIndex(owner));
					} else if (GpuTextures::Superseded(owner)) {
						++c.superseded;
						what = fmt::format("t{} import replaced", t);
					} else if (TextureStreaming::IdOf(view)) {
						winrt::com_ptr<ID3D11ShaderResourceView> window;
						window.attach(TextureStreaming::CurrentWindow(view));
						TextureStreaming::GraphWindow graph;
						if (GpuTextures::ImportedWindow(owner) != window.get()) {
							++c.staleWindow;
							what = fmt::format("t{} imported another window than the current one", t);
						} else if (window && TextureStreaming::GraphWindowOf(view, window.get(), graph) && graph.index != entry.textureIndex[t]) {
							++c.indexDiffers;
							what = fmt::format("t{} index {} but its window's {}", t, entry.textureIndex[t], graph.index);
						}
					}
					if (!what.empty()) {
						bad = true;
						name(*geometry, object.materialIndex, what);
					}
				}
				c.landBad += land && bad ? 1u : 0u;
			}
			return fmt::format("materials {} ({} land): {} another material's, {} land wrong; textures {}: {} unresolved, {} index differs, {} replaced, {} stale window{}{}",
				c.materials, c.land, c.otherMaterial, c.landBad, c.textures, c.unresolved, c.indexDiffers, c.superseded, c.staleWindow, c.first.empty() ? "" : "; first: ",
				c.first);
		}
	}

	namespace
	{
		/**
		 * @brief Whether the audits may compare with the engine now. They read every drawn object's engine memory on the render thread,
		 * outside the write hooks, racing the writers like observe's live compares, so they share its switch.
		 */
		bool LiveCompare()
		{
			static const bool on = Switches::On("CS_MIRROR_OBSERVE_LIVE");
			return on;
		}
	}

	std::string AuditFrameRows()
	{
		if (!LiveCompare()) {
			const auto p = FrameValues::Get().TakeCounters();
			return fmt::format("audit: off (it reads the engine outside the write hooks: CS_MIRROR_OBSERVE_LIVE=1 runs it); producer since the last take: "
							   "{} plans ({} resets, {} items), {} sampled, {} settled, {} failures",
				p.plans, p.planResets, p.planItems, p.sampled, p.settled, p.failures);
		}
		const auto& tables = Scene::FrameView::Get().GetTables();
		const auto* rows = FrameValues::Get().RowsIfDone();
		AuditCounts c;
		// Where each object is now, so a wrong row can name whose transform it holds.
		std::unordered_map<std::uint64_t, std::uint32_t> slotAt;
		std::vector<BindlessPlacement> now(tables.objects.size());
		std::vector<std::uint8_t> sampled(tables.objects.size(), 0);
		for (std::uint32_t slot = 0; slot < tables.objects.size() && slot < tables.objectGeometry.size(); ++slot)
			if (tables.objectGeometry[slot] && FrameValues::SampleSlot(tables, slot, now[slot])) {
				sampled[slot] = 1;
				slotAt.emplace(PlaceKey(now[slot].world), slot);
			}
		for (std::uint32_t slot = 0; slot < tables.objects.size() && slot < tables.objectGeometry.size(); ++slot) {
			const auto* geometry = tables.objectGeometry[slot];
			if (!geometry)
				continue;
			++c.objects;
			const auto& data = geometry->GetGeometryRuntimeData();
			const auto* property = data.shaderProperty.get();
			const bool land = property && property->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kMultiTextureLandscape);
			c.land += land ? 1u : 0u;
			// Plain shapes only: a skin draws its partitions' buffers and particles build theirs.
			const auto g = tables.objects[slot].geometryIndex;
			if (geometry->GetType() == RE::BSGeometry::Type::kTriShape && !data.skinInstance && data.rendererData && g < tables.geometries.size()) {
				++c.bufferChecked;
				const auto& buffers = tables.geometries[g];
				if (buffers.vertexBuffer != reinterpret_cast<ID3D11Buffer*>(data.rendererData->vertexBuffer) ||
					buffers.indexBuffer != reinterpret_cast<ID3D11Buffer*>(data.rendererData->indexBuffer)) {
					++c.bufferMismatch;
					c.landBufferMismatch += land ? 1u : 0u;
					Name(c, *geometry, slot, "buffers");
				}
			}
			if (rows && slot < rows->size() && sampled[slot]) {
				++c.rowChecked;
				// A row drawn blended (presentation interpolation) compares its newest sample, which is what the engine holds.
				const float* newestWorld = FrameValues::Get().NewestWorld(slot);
				const auto& world = newestWorld ? *reinterpret_cast<const float(*)[12]>(newestWorld) : (*rows)[slot].world;
				if (!SameWorld(world, now[slot].world)) {
					++c.rowMismatch;
					c.landRowMismatch += land ? 1u : 0u;
					const auto owner = slotAt.find(PlaceKey(world));
					Name(c, *geometry, slot, "row",
						fmt::format(" holds ({:.0f} {:.0f} {:.0f}){}", world[3], world[7], world[11],
							owner != slotAt.end() ? fmt::format(", slot {}'s place", owner->second) : std::string(", no object's place")));
				}
			}
		}
		// The producer since the last shot (the reports take these too, with CS_DCLF_STATS).
		const auto p = FrameValues::Get().TakeCounters();
		const std::string materials = AuditMaterialBindings(tables);
		return fmt::format(
			"audit: {} objects ({} land); buffers {} checked, {} differ ({} land); rows {}, {} checked, {} differ ({} land){}{}; producer since the last take: "
			"{} plans ({} resets, {} items), {} sampled, {} settled, {} failures; {}",
			c.objects, c.land, c.bufferChecked, c.bufferMismatch, c.landBufferMismatch, rows ? "held" : "not done", c.rowChecked, c.rowMismatch, c.landRowMismatch,
			c.firstMismatches.empty() ? "" : "; first: ", c.firstMismatches, p.plans, p.planResets, p.planItems, p.sampled, p.settled, p.failures, materials);
	}
	std::string AuditFramePalettes()
	{
		if (!LiveCompare())
			return "palettes: audit off (CS_MIRROR_OBSERVE_LIVE=1 runs it)";
		const auto& tables = Scene::FrameView::Get().GetTables();
		const auto* palettes = FrameValues::Get().PalettesIfDone();
		if (!palettes)
			return "palettes: not ready";
		struct Entry
		{
			std::uint32_t slot = 0, offset = 0, rows = 0;
			float toSkin = 0.0f, toBones = 0.0f, toBound = 0.0f;
			RE::NiPoint3 drawn;
			const RE::BSGeometry* geometry = nullptr;
			bool junk = false;
		};
		std::vector<Entry> entries;
		std::uint32_t sizeDiffers = 0, outOfRange = 0, noSkin = 0, overlaps = 0;
		std::uint32_t noSkinCasters = 0;
		std::string noSkinNames;
		std::string firstOverlap;
		std::unordered_map<std::uint32_t, std::uint32_t> blockOwner;  // by first row
		const auto mean = [](const float* a_rows, std::uint32_t a_count) {
			double sum[3]{};
			for (std::uint32_t r = 0; r < a_count; ++r)
				sum[r % 3] += a_rows[r * 4 + 3];
			const double bones = (std::max)(a_count / 3, 1u);
			return RE::NiPoint3{ static_cast<float>(sum[0] / bones), static_cast<float>(sum[1] / bones), static_cast<float>(sum[2] / bones) };
		};
		const auto distance = [](const RE::NiPoint3& a_a, const RE::NiPoint3& a_b) {
			const float x = a_a.x - a_b.x, y = a_a.y - a_b.y, z = a_a.z - a_b.z;
			return std::sqrt(x * x + y * y + z * z);
		};
		for (std::uint32_t slot = 0; slot < tables.objects.size() && slot < tables.objectGeometry.size() && slot < tables.boneOffset.size() && slot < tables.boneRows.size(); ++slot) {
			const auto* geometry = tables.objectGeometry[slot];
			if (!geometry || !(tables.objects[slot].flags & kObjectPaletteBlock))
				continue;
			const auto* skin = geometry->GetGeometryRuntimeData().skinInstance.get();
			if (!skin || !skin->boneMatrices) {
				++noSkin;
				// A member with a block and no skin (a particle member's quads): whether a shadow view may draw it, and its rows' range.
				if (!(tables.objects[slot].flags & kObjectNoShadow)) {
					++noSkinCasters;
					const std::uint32_t offset = tables.boneOffset[slot], rows = tables.boneRows[slot];
					const auto at = PaletteRowsOf(offset, rows);
					float largest = 0.0f;
					if (std::size_t(at.current) + rows <= palettes->size())
						for (std::uint32_t r = 0; r < rows; ++r)
							for (std::uint32_t c = 0; c < 4; ++c)
								largest = (std::max)(largest, std::abs((*palettes)[at.current + r].v[c]));
					if (noSkinCasters <= 6)
						noSkinNames += fmt::format(" ['{}' < '{}' slot {} flags {:#x} block {}+{} largest value {:.0f}, bound r {:.0f}]", geometry->name.c_str() ? geometry->name.c_str() : "",
							geometry->parent && geometry->parent->name.c_str() ? geometry->parent->name.c_str() : "", slot, tables.objects[slot].flags, offset, rows, largest,
							geometry->worldBound.radius);
				}
				continue;
			}
			Entry e;
			e.slot = slot;
			e.offset = tables.boneOffset[slot];
			e.rows = tables.boneRows[slot];
			e.geometry = geometry;
			if (const auto [owner, added] = blockOwner.emplace(e.offset, slot); !added && tables.objectGeometry[owner->second] != geometry) {
				if (overlaps++ == 0)
					firstOverlap = fmt::format("; first shared block: row {} by slots {} and {}", e.offset, owner->second, slot);
			}
			const auto at = PaletteRowsOf(e.offset, e.rows);
			if (e.rows < 3 || std::size_t(at.current) + e.rows > palettes->size()) {
				++outOfRange;
				continue;
			}
			if (skin->numMatrices * 3 != e.rows)
				++sizeDiffers;
			std::vector<float> drawn(std::size_t(e.rows) * 4);
			for (std::uint32_t r = 0; r < e.rows; ++r)
				for (std::uint32_t c = 0; c < 4; ++c) {
					drawn[r * 4 + c] = (*palettes)[at.current + r].v[c];
					e.junk |= !std::isfinite(drawn[r * 4 + c]) || std::abs(drawn[r * 4 + c]) > (c < 3 ? 50.0f : 2.0e6f);
				}
			e.drawn = mean(drawn.data(), e.rows);
			const std::uint32_t engineRows = (std::min)(e.rows, skin->numMatrices * 3);
			e.toSkin = distance(e.drawn, mean(static_cast<const float*>(skin->boneMatrices), engineRows));
			// Where the bones are now. The pointers are the ones the skin's own update reads.
			if (skin->bones && skin->numMatrices) {
				double sum[3]{};
				std::uint32_t counted = 0;
				for (std::uint32_t i = 0; i < skin->numMatrices; ++i)
					if (const auto* bone = skin->bones[i]) {
						sum[0] += bone->world.translate.x;
						sum[1] += bone->world.translate.y;
						sum[2] += bone->world.translate.z;
						++counted;
					}
				if (counted)
					e.toBones = distance(e.drawn, { static_cast<float>(sum[0] / counted), static_cast<float>(sum[1] / counted), static_cast<float>(sum[2] / counted) });
			}
			e.toBound = distance(e.drawn, geometry->worldBound.center);
			entries.push_back(e);
		}
		// The face shapes' position rows: each row's snapshot values (a head's own space, some tens of units), and regions two rows share.
		std::string faces;
		{
			std::uint32_t rows = 0, empty = 0, large = 0, shared = 0;
			std::string names;
			std::vector<std::pair<std::uint32_t, std::uint32_t>> regions;  // (first, slot)
			for (std::uint32_t slot = 0; slot < tables.streamRow.size() && slot < tables.objectGeometry.size(); ++slot) {
				const std::uint32_t index = tables.streamRow[slot];
				if (index == kNoStreamRow || index >= tables.streamRows.size())
					continue;
				const auto& row = tables.streamRows[index];
				++rows;
				float largest = 0.0f;
				bool finite = true;
				if (!row.vertices || !row.owner) {
					++empty;
				} else {
					for (std::uint32_t v = 0; v < row.count; ++v)
						for (std::uint32_t c = 0; c < 3; ++c) {
							const float value = row.vertices[v * 4 + c];
							finite &= std::isfinite(value);
							largest = (std::max)(largest, std::abs(value));
						}
				}
				regions.emplace_back(row.first, slot);
				const bool bad = !row.vertices || !row.owner || !finite || largest > 300.0f || row.object != slot;
				large += bad ? 1u : 0u;
				if (bad && large <= 6) {
					const auto* geometry = tables.objectGeometry[slot];
					names += fmt::format(" [slot {} '{}' row {} (object {}) first {} count {} generation {} largest {:.0f}{}{}]", slot,
						geometry && geometry->name.c_str() ? geometry->name.c_str() : "", index, row.object, row.first, row.count, row.generation, largest, finite ? "" : " NOT FINITE",
						row.vertices && row.owner ? "" : " NO POSITIONS");
				}
			}
			std::sort(regions.begin(), regions.end());
			for (std::size_t i = 1; i < regions.size(); ++i)
				shared += regions[i].first == regions[i - 1].first ? 1u : 0u;
			faces = fmt::format("; face position rows {}: {} without positions or with values no head has, {} sharing a region{}", rows, large, shared, names);
			(void)empty;
		}
		if (entries.empty())
			return fmt::format("palettes: no skinned objects ({} without a skin)", noSkin) + faces;
		const auto median = [&](float Entry::*a_field) {
			std::vector<float> values;
			for (const auto& e : entries)
				values.push_back(e.*a_field);
			std::nth_element(values.begin(), values.begin() + values.size() / 2, values.end());
			return values[values.size() / 2];
		};
		const float medianSkin = median(&Entry::toSkin), medianBones = median(&Entry::toBones), medianBound = median(&Entry::toBound);
		// The farthest from the rest: by how far each distance lies from its median.
		const auto score = [&](const Entry& a_e) {
			// The skin's own matrices are not kept current for a skin whose palette comes from the published record, so they do not rank.
			return (std::max)({ std::abs(a_e.toBones - medianBones), std::abs(a_e.toBound - medianBound), a_e.junk ? 1.0e9f : 0.0f });
		};
		std::sort(entries.begin(), entries.end(), [&](const Entry& a_a, const Entry& a_b) { return score(a_a) > score(a_b); });
		std::uint32_t farCount = 0, junkCount = 0;
		for (const auto& e : entries) {
			farCount += score(e) > 500.0f ? 1u : 0u;
			junkCount += e.junk ? 1u : 0u;
		}
		std::string first;
		for (std::size_t k = 0; k < entries.size() && k < 5; ++k) {
			const auto& e = entries[k];
			if (score(e) <= 500.0f)
				break;
			std::string chain;
			std::uint32_t depth = 0;
			for (const RE::NiAVObject* at = e.geometry; at && depth < 5; at = at->parent, ++depth)
				chain += fmt::format("{}'{}'", depth ? " < " : "", at->name.c_str() ? at->name.c_str() : "");
			first += fmt::format("{}slot {} {} ({}, parent {}, refs {}) block {}+{}{}: drawn mean ({:.0f} {:.0f} {:.0f}), {:.0f} from its skin's matrices, {:.0f} from its bones, {:.0f} from "
								 "its bound ({:.0f} {:.0f} {:.0f} r {:.0f})",
				k ? " | " : "; farthest: ", e.slot, chain, static_cast<const void*>(e.geometry), static_cast<const void*>(e.geometry->parent), e.geometry->GetRefCount(), e.offset,
				e.rows, e.junk ? " JUNK VALUES" : "", e.drawn.x, e.drawn.y, e.drawn.z, e.toSkin, e.toBones, e.toBound, e.geometry->worldBound.center.x,
				e.geometry->worldBound.center.y, e.geometry->worldBound.center.z, e.geometry->worldBound.radius);
		}
		return fmt::format("palettes: {} skins ({} members without a skin), {} far from the rest, {} with junk values, {} of another size, {} past the rows, {} sharing a block{}; "
						   "medians {:.0f} to the skin's matrices, {:.0f} to the bones, {:.0f} to the bound{}",
			entries.size(), noSkin, farCount, junkCount, sizeDiffers, outOfRange, overlaps, firstOverlap, medianSkin, medianBones, medianBound, first) +
			   fmt::format("; members without a skin that may cast: {}{}", noSkinCasters, noSkinNames) + faces;
	}
	bool WriteSlotTable(const std::filesystem::path& a_path)
	{
		const auto& tables = Scene::FrameView::Get().GetTables();
		std::FILE* file = nullptr;
		_wfopen_s(&file, a_path.c_str(), L"w");
		if (!file)
			return false;
		for (std::uint32_t slot = 0; slot < tables.objects.size() && slot < tables.objectGeometry.size(); ++slot) {
			const auto* geometry = tables.objectGeometry[slot];
			if (!geometry)
				continue;
			std::string chain;
			std::uint32_t depth = 0;
			for (const RE::NiAVObject* at = geometry; at && depth < 5; at = at->parent, ++depth)
				chain += fmt::format("{}'{}'", depth ? " < " : "", at->name.c_str() ? at->name.c_str() : "");
			const auto& w = geometry->world;
			const auto line = fmt::format("{}\tflags {:#x}\tgeometry {}\tparent {}\trefs {}\tbound ({:.0f} {:.0f} {:.0f}) r {:.0f}\tworld ({:.0f} {:.0f} {:.0f}) scale {:.3g}\tbones {}+{}\tskin {}\t{}\n",
				slot, tables.objects[slot].flags, static_cast<const void*>(geometry), static_cast<const void*>(geometry->parent), geometry->GetRefCount(),
				geometry->worldBound.center.x, geometry->worldBound.center.y, geometry->worldBound.center.z, geometry->worldBound.radius, w.translate.x, w.translate.y,
				w.translate.z, w.scale, slot < tables.boneOffset.size() ? tables.boneOffset[slot] : 0u, slot < tables.boneRows.size() ? tables.boneRows[slot] : 0u,
				geometry->GetGeometryRuntimeData().skinInstance ? 1 : 0,
				fmt::format("{} desc {:#x} engine desc {:#x} technique {:#x} type {} stream {}", chain,
					tables.objects[slot].geometryIndex < tables.geometries.size() ? tables.geometries[tables.objects[slot].geometryIndex].vertexDesc : 0ull,
					*reinterpret_cast<const std::uint64_t*>(&geometry->GetGeometryRuntimeData().vertexDesc), slot < tables.shadowTechnique.size() ? tables.shadowTechnique[slot] : 0u,
					static_cast<std::uint32_t>(geometry->GetType().get()), slot < tables.streamRow.size() && tables.streamRow[slot] != kNoStreamRow && tables.streamRow[slot] < tables.streamRows.size() ?
					fmt::format("first {} count {} generation {}", tables.streamRows[tables.streamRow[slot]].first, tables.streamRows[tables.streamRow[slot]].count, tables.streamRows[tables.streamRow[slot]].generation) : std::string("none")));
			std::fputs(line.c_str(), file);
		}
		std::fclose(file);
		return true;
	}
}
