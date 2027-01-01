// On the scene lane: material records, object extras, technique rows and the pipeline constants the render thread posts back.

#include "Internal.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/Extensions/MaterialPorts.h"
#include "SceneRenderer/Extensions/Materials.h"
#include "Utils/Zones.h"

#include "SceneRenderer/Gpu/FrameValues.h"
#include "SceneRenderer/Gpu/TexcoordWrites.h"
#include "SceneRenderer/Shading/EngineShaders.h"
#include "SceneRenderer/Shading/MaterialWrites.h"

#include "RenderGraph/Async/Lanes.h"
#include "SceneRenderer/Shading/LightingDescriptors.h"

#include <cmath>

namespace SceneRenderer::Scene
{
	void Coordinator::PrepareMaterials(std::string_view a_zone, std::size_t a_count, const std::function<void(std::size_t, std::size_t)>& a_body)
	{
		// Pure chunks over frozen inputs. The lane applies their results after, in order.
		const bool pool = UsePool(a_count);
		auto chunk = [&](std::size_t a_begin, std::size_t a_end, bool a_worker) {
			ShardScope scope(*this, a_worker);
			a_body(a_begin, a_end);
		};
		if (pool) {
			::RenderGraph::Frame::SharedExecutor().ParallelFor(a_zone, a_count, kFanoutGrain, [&](std::size_t a_begin, std::size_t a_end) { chunk(a_begin, a_end, true); });
			return;
		}
		for (std::size_t begin = 0; begin < a_count; begin += kFanoutGrain)
			chunk(begin, std::min(a_count, begin + kFanoutGrain), false);
	}

	void Coordinator::EvaluateMaterial(const MaterialPort::MaterialSnapshot& a_snapshot, std::uint32_t a_pass, const MaterialPort::MaterialFrame& a_sources,
		std::uint32_t a_slot, MaterialEvaluation& a_out) const
	{
		a_out.record = MaterialRecord{};
		a_out.same = false;
		a_out.made = MaterialPort::Evaluate(a_snapshot, a_pass, a_sources, a_out.record);
		if (!a_out.made)
			return;
		// The character light's t11 view is the frame's, never the record's.
		MaterialSources::StripFrameViews(a_out.record, a_pass);
		if (a_slot == kNoMaterialSlot)
			return;
		// The frame values own the texture transform, so a rewrite keeps the slot's.
		const auto& held = tables.materials[a_slot];
		MaterialSources::KeepFrameVariables(held, a_out.record);
		a_out.same = a_out.record == held;
	}

	void Coordinator::RefreshMaterialRecords()
	{
		DCLF_ZONE("CS.DCLF.Scene.MaterialRecords");
		RewriteCapturedMaterials();
	}

	void Coordinator::RewriteCapturedMaterials()
	{
		// The pool evaluates each slot read-only, and the lane stores the changed ones in slot order.
		// A texture captured before the engine stored its renderer texture has a view now, which each held capture naming it takes.
		MaterialWrites::textureLoads.Drain([&](MaterialWrites::TextureLoaded&& a_loaded) {
			// A failed load has no view: the null one the captures hold is the texture's.
			if (const auto sequence = a_loaded.sequence; a_loaded.view)
				textureLoaded.Add(std::move(a_loaded), sequence);
		});
		bool diffuseLoaded = false;
		textureLoaded.Apply(materialCaptureFloor, [&](const MaterialWrites::TextureLoaded& a_loaded) {
			for (auto& [material, entry] : materialSnapshots) {
				if (!entry.held)
					continue;
				auto& held = *entry.held;
				bool named = false;
				for (std::uint32_t i = 0; i < held.snapshot.textureCount; ++i) {
					auto& field = held.snapshot.textures[i];
					const bool stale = a_loaded.replaced && held.sequence < a_loaded.sequence;
					if ((field.view && !stale) || held.snapshot.At<const void*>(field.offset) != a_loaded.texture)
						continue;
					field.view = a_loaded.view.get();
					held.views[i] = a_loaded.view;
					named = true;
					// The property records hold the diffuse view too, for the casters' alpha test.
					if (!held.snapshot.port && field.offset == kDiffuseTextureField) {
						mirror.WriteMaterial(material, { .diffuse = { a_loaded.view, a_loaded.sequence } });
						diffuseLoaded = true;
					}
				}
				if (named)
					materialRewritesPending.push_back(material);
			}
		});
		if (diffuseLoaded)
			FollowRecordChanges();
		// The globals and the contributors' frame inputs may be in any record, so a change evaluates every one again.
		const auto& sources = FrameGlobals::Current().material;
		if (sources.vanilla.sampled && materialsMadeFor != sources.components) {
			materialsMadeFor = sources.components;
			for (const auto& [material, slots] : materialDependents)
				materialRewritesPending.push_back(material);
		}
		std::vector<const RE::BSShaderMaterial*> materials = std::exchange(materialsCaptured, {});
		materials.insert(materials.end(), materialRewritesPending.begin(), materialRewritesPending.end());
		materialRewritesPending.clear();
		if (materials.empty())
			return;
		SortUnique(materials);
		auto& items = materialRewriteItems;
		items.clear();
		auto gather = [&](const RE::BSShaderMaterial* a_material) {
			const auto held = materialSnapshots.find(a_material);
			if (held != materialSnapshots.end())
				held->second.listed = false;
			const auto dependents = materialDependents.find(a_material);
			if (dependents == materialDependents.end())
				return;  // a join makes its record from the capture
			if (held == materialSnapshots.end() || !held->second.held)
				return;  // no mirror property names it, and the slot goes with its geometry
			const auto& snapshot = held->second.held->snapshot;
			for (const std::uint32_t slot : dependents->second)
				if (slot < tables.materials.size() && tables.materialSlots.Alive(slot) && tables.materialSlotKey[slot].first == a_material)
					items.push_back({ a_material, &snapshot, slot });
		};
		for (const auto* material : materials)
			gather(material);
		if (items.empty())
			return;
		auto& results = materialRewriteResults;
		results.resize(items.size());
		// A slot belongs to one material, so no other chunk writes the record a result reads.
		PrepareMaterials("CS.DCLF.Scene.MaterialRewritesShards", items.size(), [&](std::size_t a_begin, std::size_t a_end) {
			for (std::size_t i = a_begin; i < a_end; ++i)
				EvaluateMaterial(*items[i].snapshot, tables.materialSlotKey[items[i].slot].second, sources, items[i].slot, results[i]);
		});
		for (std::size_t i = 0; i < items.size(); ++i) {
			const auto& item = items[i];
			auto& result = results[i];
			if (!result.made) {
				++defects.materialsUncovered;
				continue;
			}
			if (result.same)
				continue;
			tables.materials[item.slot] = std::move(result.record);
			PinMaterialViews(item.slot, *materialSnapshots.find(item.material)->second.held, sources);
			tables.materialVersion[item.slot] = ++materialVersions;
			tables.NoteMaterial(item.slot);
		}
	}

	void Coordinator::ListMaterialDependent(const RE::BSShaderMaterial* a_material, std::uint32_t a_slot)
	{
		if (a_material)
			materialDependents[a_material].push_back(a_slot);
	}

	void Coordinator::UnlistMaterialDependent(const RE::BSShaderMaterial* a_material, std::uint32_t a_slot)
	{
		if (auto it = materialDependents.find(a_material); it != materialDependents.end()) {
			auto& slots = it->second;
			std::erase(slots, a_slot);
			if (slots.empty())
				materialDependents.erase(it);
		}
	}

	void Coordinator::NameShading(std::uint32_t a_slot, bool a_member)
	{
		if (a_slot >= tables.objects.size() || a_slot >= tables.objectGeometry.size() || (tables.objects[a_slot].flags & (kObjectNoBindings | kObjectFree)))
			return;
		auto* property = SlotProperty(a_slot);
		if (!property)
			return;
		auto& item = shadingNamed.emplace_back();
		item.property.reset(property);
		item.geometry.reset(tables.objectGeometry[a_slot]);
		item.slot = a_slot;
		item.pass = tables.pipelines[tables.objects[a_slot].pipelineIndex].passDescriptor;
		item.member = a_member;
		item.emissive = EmissiveUnitsOfSlot(a_slot);
	}

	EmissiveUnits Coordinator::EmissiveUnitsOfSlot(std::uint32_t a_slot) const
	{
		EmissiveUnits units = shadingUnits;
		units.scale *= shadingEmissive.Of(tables.featureBits[a_slot]);
		return units;
	}

	void Coordinator::NameShadingKeys(const std::vector<const void*>& a_keys, std::vector<std::uint32_t>* a_slots)
	{
		// Prepared by key chunks, pure over the frozen index and tables. Applied on the pass's thread in key order.
		struct Named
		{
			std::uint32_t slot = kNoObjectSlot;
			RE::BSShaderProperty* property = nullptr;  // none: NameShading names nothing (free, unbound or propertyless)
			std::uint32_t pass = 0;
			bool member = false;
		};
		constexpr std::size_t kGrain = 64;
		std::vector<std::vector<Named>> prepared((a_keys.size() + kGrain - 1) / kGrain);
		auto prepare = [&](std::size_t a_begin, std::size_t a_end) {
			auto& out = prepared[a_begin / kGrain];
			for (std::size_t k = a_begin; k < a_end; ++k) {
				const auto* dependents = propertyDependents.Find(a_keys[k]);
				if (!dependents)
					continue;
				for (auto* geometry : *dependents) {
					const auto it = tracked.find(geometry);
					if (it == tracked.end() || it->second.slot == kNoObjectSlot)
						continue;
					for (const std::uint32_t slot : { it->second.slot, it->second.layerSlot }) {
						if (slot == kNoObjectSlot || slot >= tables.objects.size())
							continue;
						auto& named = out.emplace_back();
						named.slot = slot;
						if (slot >= tables.objectGeometry.size() || (tables.objects[slot].flags & (kObjectNoBindings | kObjectFree)))
							continue;
						if ((named.property = SlotProperty(slot))) {
							named.pass = tables.pipelines[tables.objects[slot].pipelineIndex].passDescriptor;
							named.member = IsResidentSlot(slot);
						}
					}
				}
			}
		};
		if (UsePool(a_keys.size())) {
			::RenderGraph::Frame::SharedExecutor().ParallelFor("CS.DCLF.Scene.ShadingShards", a_keys.size(), kGrain, [&](std::size_t a_begin, std::size_t a_end) {
				DCLF_ZONE("CS.DCLF.Scene.ShadingShards");
				const auto scope = ShardScope(*this, true);
				prepare(a_begin, a_end);
			});
		} else {
			for (std::size_t k = 0; k < a_keys.size(); k += kGrain)
				prepare(k, std::min(k + kGrain, a_keys.size()));
		}
		for (const auto& chunk : prepared)
			for (const auto& named : chunk) {
				const std::uint32_t slot = named.slot;
				if (named.property) {
					auto& item = shadingNamed.emplace_back();
					item.property.reset(named.property);
					item.geometry.reset(tables.objectGeometry[slot]);
					item.slot = slot;
					item.pass = named.pass;
					item.member = named.member;
					item.emissive = EmissiveUnitsOfSlot(slot);
				}
				if ((tables.objects[slot].flags & (kObjectProjectedUV | kObjectLandBlend)) && WriteObjectExtras(slot))
					tables.NoteChange(slot, kChangeExtras);
				if (a_slots)
					a_slots->push_back(slot);
			}
	}

	void Coordinator::NameShadingEvents(std::vector<std::uint32_t>* a_slots)
	{
		// Dependents are sampled at the next frame start, so a value that changes during this frame is drawn a frame after the engine would show it.
		lodFadeChanged.clear();
		DrainLodFadeEvents(lodFadeChanged);
		DrainEmittanceEvents(lodFadeChanged);
		MaterialWrites::DrainShadingChanges(lodFadeChanged);
		const auto emissive = Extensions::CurrentEmissiveScale(frameInterior);
		const bool rescaled = emissive.scale != std::exchange(shadingEmissive, emissive).scale;
		const auto units = EmissiveUnitsOf(FrameGlobals::Current().material.contributors);
		const bool converted = !(units == std::exchange(shadingUnits, units));
		if (!shadingNamedAll) {
			// The events name changes only, so the first walk names every slot.
			shadingNamedAll = true;
			for (std::uint32_t o = 0; o < tables.objects.size() && o < tables.objectGeometry.size(); ++o) {
				NameShading(o, IsResidentSlot(o));
				if ((tables.objects[o].flags & (kObjectProjectedUV | kObjectLandBlend)) && WriteObjectExtras(o))
					tables.NoteChange(o, kChangeExtras);
			}
			return;
		}
		// No event names a change of the scale or the units themselves.
		if (rescaled || converted)
			for (std::uint32_t o = 0; o < tables.objects.size() && o < tables.objectGeometry.size(); ++o)
				if (converted || (tables.featureBits[o] & shadingEmissive.bit))
					NameShading(o, IsResidentSlot(o));
		SortUnique(lodFadeChanged);
		NameShadingKeys(lodFadeChanged, a_slots);
	}

	bool Coordinator::WriteObjectExtras(std::uint32_t a_object)
	{
		if (a_object >= tables.extraOffset.size() || tables.extraOffset[a_object] == kNoExtraRows || a_object >= tables.objectGeometry.size())
			return false;
		const auto& object = tables.objects[a_object];
		const auto* geometry = tables.objectGeometry[a_object];
		const auto leaf = geometry ? mirror.Leaf(geometry) : SceneCapture::LeafView{};
		const auto* property = tables.IsLayer(a_object) ? leaf.layer : leaf.property;
		if (!geometry || !leaf || !property || (object.flags & kObjectNoBindings))
			return false;
		// What of the rows is the object's alone. The shader adds the frame's part (Lighting.hlsl, DCLFLandBlendParamsOf).
		std::array<float, kExtraRows * 4> rows{};
		if (object.flags & kObjectLandBlend) {
			rows[kExtraRowLandBlend * 4 + 0] = property->landBlend[0];  // the landscape material's landBlendParams
			rows[kExtraRowLandBlend * 4 + 1] = property->landBlend[1];
			rows[kExtraRowLandBlend * 4 + 2] = property->landBlend[2];
		}
		if (object.flags & kObjectProjectedUV) {
			const std::uint32_t technique = (tables.pipelines[object.pipelineIndex].passDescriptor >> 24) & 0x3f;
			const float projection = WriteProjectedRows(leaf, *property, technique, rows);
			if (!(object.flags & kObjectLandBlend))
				rows[kExtraRowLandBlend * 4] = projection;
			// The engine's w is a constant the shaders never read, so a feature's value takes its place.
			rows[(kExtraRowProjectedParams + 1) * 4 + 3] = Api::ProjectedValueOf({ *property, leaf, leaf.node ? leaf.node->facts : Extensions::ReferenceFactsNone(), property->contributorBits });
		}
		float* held = &tables.extraRows[std::size_t(tables.extraOffset[a_object]) * 4];
		if (std::memcmp(held, rows.data(), sizeof(rows)) == 0)
			return false;
		std::memcpy(held, rows.data(), sizeof(rows));
		tables.NoteExtrasBlock(tables.extraOffset[a_object]);
		return true;
	}

	void Coordinator::MaterialReference::reset(RE::BSShaderMaterial* a_material)
	{
		// BSIntrusiveRefCounted's count (+0x8), as the engine takes a material reference. A material read off a live
		// property already has one, so it cannot be at zero here.
		if (a_material) {
			InterlockedIncrement(reinterpret_cast<volatile LONG*>(reinterpret_cast<std::byte*>(a_material) + 0x8));
			TexcoordWrites::Hold(a_material);
		}
		MaterialPort::ReleaseTaken(material);
		material = a_material;
	}

	void Coordinator::RefreshTechniqueFrame()
	{
		const auto& globals = FrameGlobals::Current();
		const auto& vanilla = globals.material.vanilla;
		const SceneTables::TechniqueFrame now{ .highDetailRange = globals.technique.highDetailRange, .shadowMaskFilter = globals.technique.shadowMaskFilter, .byte12 = vanilla.techniqueByte12, .byte7 = vanilla.techniqueByte7 };
		if (now == tables.techniqueFrame)
			return;
		tables.techniqueFrame = now;
		// Publishes it.
		tables.NextVersion();
	}
}
