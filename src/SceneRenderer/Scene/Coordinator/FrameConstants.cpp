// The coordinator's frame-dependent constants on the scene lane: material records refreshed from captures and frame sources,
// object extras, technique rows, and the pipeline constants the render thread posts back.

#include "Internal.h"
#include "Utils/Zones.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/Extensions/MaterialPorts.h"
#include "SceneRenderer/Extensions/Materials.h"

#include "SceneRenderer/Gpu/FrameValues.h"
#include "SceneRenderer/Gpu/WriterPublish.h"
#include "SceneRenderer/Shading/EngineShaders.h"
#include "SceneRenderer/Shading/MaterialWrites.h"

#include "SceneRenderer/Runtime/SceneScheduler.h"
#include "SceneRenderer/Observe/ReportSchedule.h"

#include <cmath>
#include <optional>

namespace SceneRenderer::Scene
{
	namespace
	{
		/** @brief The frame sources every applied signature was last evaluated against. Scene lane only. */
		struct SignatureWitness
		{
			std::optional<MaterialPort::FrameComponentsWitness> applied;
			std::uint64_t passes = 0, moved = 0, held = 0;
		} signatureWitness;
		constexpr std::uint64_t kSignatureReportPasses = 600;
	}

	bool Coordinator::PrepareMaterials(std::string_view a_zone, std::size_t a_count, const std::function<void(std::size_t, std::size_t)>& a_body)
	{
		// Pure chunks over frozen inputs. The lane applies their results after, in order.
		const bool pool = FanoutMode(a_count) == 2;
		auto chunk = [&](std::size_t a_begin, std::size_t a_end, bool a_worker) {
			ShardScope scope(*this, a_worker);
			a_body(a_begin, a_end);
		};
		if (pool) {
			::RenderGraph::Frame::SharedExecutor().ParallelFor(a_zone, a_count, kFanoutGrain, [&](std::size_t a_begin, std::size_t a_end) { chunk(a_begin, a_end, true); });
			return true;
		}
		for (std::size_t begin = 0; begin < a_count; begin += kFanoutGrain)
			chunk(begin, std::min(a_count, begin + kFanoutGrain), false);
		return false;
	}

	void Coordinator::EvaluateMaterial(const MaterialPort::MaterialSnapshot& a_snapshot, std::uint32_t a_pass, const MaterialPort::MaterialFrame& a_sources,
		std::uint32_t a_slot, MaterialEvaluation& a_out) const
	{
		using Outcome = MaterialEvaluation::Outcome;
		a_out.record = MaterialRecord{};
		a_out.same = false;
		if (!MaterialPort::Evaluate(a_snapshot, a_pass, a_sources, a_out.record)) {
			// An input the frame's sources lack yet, such as an Advanced Skin key not set up, is retried with a later pass. Else the port does not cover the class.
			a_out.outcome = Extensions::MaterialRetryable({ a_snapshot, a_snapshot.materialClass, a_pass, a_sources.hook, a_sources.contributors }) ?
			                    Outcome::Retry :
			                    Outcome::Uncovered;
			return;
		}
		a_out.outcome = Outcome::Made;
		// The character light's t11 view is the frame's, never the record's.
		MaterialSources::StripFrameViews(a_out.record, a_pass);
		if (a_slot == kNoMaterialSlot)
			return;
		// A rewrite keeps the slot's frame parts, so only the material's own values are compared and rewritten.
		const auto& held = tables.materials[a_slot];
		MaterialSources::CopyFrameComponents(held, a_out.record, a_pass);
		MaterialSources::KeepUnreadFloats(held, a_out.record);
		a_out.same = a_out.record == held;
	}

	void Coordinator::RefreshMaterialRecords()
	{
		// No engine read. The captures and the frame's sample are the inputs.
		DCLF_ZONE("CS.DCLF.Scene.MaterialRecords");
		++materialRecordStats.passes;
		stats.materialWrites = stats.materialsRewritten = stats.materialsHeld = stats.frameMaterialSamples = 0;
		RewriteCapturedMaterials();
		RefreshMaterialSignatures();
		// Once per report window, since the coordinator's clock may skip frame numbers.
		auto& r = materialRecordStats;
		auto& s = materialSnapshotStats;
		const std::uint32_t window = sceneFrame / DCLF::Reports::Interval();
		if (window != materialReportWindow && DCLF::Diagnostics::Observe().stats) {
			materialReportWindow = window;
			logger::info("[DCLF] material captures: {} deduplicated ({} transforms only), {} relisted; evaluations pooled {} in {} rounds, joins' {} prepared "
						 "{} inline; transform captures left to the frame values {}; applications pooled {}",
				s.deduped, s.transformsOnly, s.relisted, r.evaluationsPooled, r.poolRounds, r.joinPrepared, r.joinInline, r.transformsWatched, r.appliedPooled);
			auto& mw = materialBindings.work;
			auto& sw = sharedBindings.work;
			auto& lr = lookupsResolve;
			logger::info("[DCLF] material bindings: owner blocks sealed {} shared {}, waiters deduplicated {}; masks resolved {} of {} checked, {} sweeps; "
						 "pipeline lookups resolved {} of {} witnessed, {} sweeps; shadow lookups resolved {} skipped {}",
				mw.sealed, mw.sealShared, mw.waitersDeduped, sw.masksResolved, sw.masksChecked, sw.maskSweeps, lr.pipelinesResolved, lr.pipelinesChecked,
				lr.pipelineSweeps, lr.shadowResolved, lr.shadowSkipped);
			s.deduped = s.transformsOnly = s.relisted = 0;
			r.evaluationsPooled = r.poolRounds = r.joinPrepared = r.joinInline = r.watchesSkipped = r.watchesDropped = r.appliedPooled = 0;
			mw = {};
			sw.masksChecked = sw.masksResolved = sw.maskSweeps = 0;
			lr.pipelinesChecked = lr.pipelinesResolved = lr.pipelineSweeps = lr.shadowResolved = lr.shadowSkipped = 0;
		}
	}

	void Coordinator::RewriteCapturedMaterials()
	{
		// The pool evaluates each slot read-only, and the lane stores the changed ones in slot order.
		auto& r = materialRecordStats;
		// A texture captured before the engine stored its renderer texture has a view now. Each held capture naming it takes the view
		// (and a reference on it), and its slots are evaluated again.
		MaterialWrites::textureLoads.Drain([&](MaterialWrites::TextureLoaded&& a_loaded) {
			// A failed load has no view: the null one the captures hold is the texture's.
			if (const auto sequence = a_loaded.sequence; a_loaded.view)
				textureLoaded.Add(std::move(a_loaded), sequence);
		});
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
				}
				if (named)
					materialRewritesPending.push_back(material);
			}
		});
		std::vector<const RE::BSShaderMaterial*> materials = std::exchange(materialsCaptured, {});
		const std::size_t captured = materials.size();
		materials.insert(materials.end(), materialRewritesPending.begin(), materialRewritesPending.end());
		materialRewritesPending.clear();
		if (materials.empty())
			return;
		std::sort(materials.begin(), materials.end());
		materials.erase(std::unique(materials.begin(), materials.end()), materials.end());
		r.captured += captured;
		stats.materialWrites = static_cast<std::uint32_t>(captured);
		const auto& sources = FrameGlobals::Current().material;
		auto& items = materialRewriteItems;
		items.clear();
		auto gather = [&](const RE::BSShaderMaterial* a_material) {
			const auto held = materialSnapshots.find(a_material);
			if (held != materialSnapshots.end())
				held->second.listed = false;
			const auto dependents = materialDependents.find(a_material);
			if (dependents == materialDependents.end())
				return;  // no slot holds it: a join makes its record from the capture
			if (held == materialSnapshots.end() || !held->second.held)
				return;  // let go: no mirror property names it, and the slot goes with its geometry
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
		if (PrepareMaterials("CS.DCLF.Scene.MaterialRewritesShards", items.size(), [&](std::size_t a_begin, std::size_t a_end) {
				for (std::size_t i = a_begin; i < a_end; ++i)
					EvaluateMaterial(*items[i].snapshot, tables.materialSlotKey[items[i].slot].second, sources, items[i].slot, results[i]);
			})) {
			r.evaluationsPooled += items.size();
			++r.poolRounds;
		}
		using Outcome = MaterialEvaluation::Outcome;
		const RE::BSShaderMaterial* retried = nullptr;  // a material's items are contiguous: retried once
		for (std::size_t i = 0; i < items.size(); ++i) {
			const auto& item = items[i];
			auto& result = results[i];
			if (result.outcome == Outcome::Retry) {
				// The slot keeps its record meanwhile.
				if (retried != item.material) {
					retried = item.material;
					materialRewritesPending.push_back(item.material);
					++r.retried;
					++stats.materialsHeld;
				}
				continue;
			}
			if (result.outcome == Outcome::Uncovered) {
				++r.uncovered;
				continue;
			}
			NoteMaterialRecord(item.slot, *item.snapshot);
			if (result.same)
				continue;
			tables.materials[item.slot] = std::move(result.record);
			PinMaterialViews(item.slot, *materialSnapshots.find(item.material)->second.held, sources);
			tables.materialVersion[item.slot] = ++materialVersions;
			tables.NoteMaterial(item.slot);
			++r.rewritten;
			++stats.materialsRewritten;
		}
	}

	void Coordinator::RefreshMaterialSignatures()
	{
		// Frame-sourced components are the same for every record of a signature, so one evaluation of its probe gives them.
		// While the frame witness matches the last one, only new signatures and failed probes need evaluating.
		DCLF_ZONE("CS.DCLF.Scene.MaterialSignatures");
		auto& r = materialRecordStats;
		const auto& sources = FrameGlobals::Current().material;
		auto& w = signatureWitness;
		const bool moved = !w.applied || !(*w.applied == sources.components);
		if (moved)
			w.applied = sources.components;
		++w.passes;
		w.moved += moved ? 1 : 0;
		auto keyed = [&](std::uint32_t a_slot, std::uint32_t a_signature) {
			return a_slot < tables.materials.size() && tables.materialSlots.Alive(a_slot) && tables.materialSlotKey[a_slot].first &&
			       MaterialSources::Signature(tables.materialSlotKey[a_slot].second) == a_signature;
		};
		for (auto& [signature, entry] : materialSignatures) {
			if (!entry.probeValid)
				continue;
			const bool held = !moved && entry.appliedValid && !entry.probeFailed;
			if (held) {
				++w.held;
				continue;
			}
			MaterialRecord live;
			if (!MaterialPort::Evaluate(entry.probe, entry.probePass, sources, live)) {
				// Not evaluable with these sources yet, so tried again next pass. Its slots keep components of an older witness.
				entry.probeFailed = true;
				entry.appliedValid = false;
				continue;
			}
			entry.probeFailed = false;
			++r.samples;
			++stats.frameMaterialSamples;
			if (entry.appliedValid) {
				MaterialRecord probe = entry.applied;
				bool floatsChanged = false;
				if (!MaterialSources::ApplyFrameComponents(live, probe, entry.probePass, &floatsChanged) && !floatsChanged)
					continue;
			}
			// Kept as records hold it, without the frame's t11 view.
			entry.applied = live;
			MaterialSources::StripFrameViews(entry.applied, entry.probePass);
			entry.appliedValid = true;
			++r.applications;
			auto& slots = entry.slots;
			for (std::size_t i = 0; i < slots.size();) {
				const std::uint32_t slot = slots[i];
				if (!keyed(slot, signature)) {
					if (slot < materialSignatureListed.size() && materialSignatureListed[slot] == signature + 1)
						materialSignatureListed[slot] = 0;
					slots[i] = slots.back();
					slots.pop_back();
					continue;
				}
				++i;
			}
			// A slot is on one signature's list once, so chunks write disjoint slots.
			auto& items = materialApplyItems;
			items.resize(slots.size());
			if (PrepareMaterials("CS.DCLF.Scene.MaterialSignaturesShards", slots.size(), [&](std::size_t a_begin, std::size_t a_end) {
					for (std::size_t i = a_begin; i < a_end; ++i) {
						const std::uint32_t slot = slots[i];
						bool floatsChanged = false;
						const bool recordChanged = MaterialSources::ApplyFrameComponents(live, tables.materials[slot], tables.materialSlotKey[slot].second, &floatsChanged);
						items[i] = { slot, 0, static_cast<std::uint8_t>((recordChanged ? 1u : 0u) | (floatsChanged ? 2u : 0u)) };
					}
				}))
				r.appliedPooled += slots.size();
			for (const auto& item : items) {
				if (item.changed & 1)
					tables.materialVersion[item.slot] = ++materialVersions;
				if (item.changed & 2)
					tables.materialFrameVersion[item.slot] = ++materialVersions;
				if (item.changed)
					tables.NoteMaterial(item.slot);
			}
			r.slotsApplied += slots.size();
		}
		if (w.passes >= kSignatureReportPasses && DCLF::Diagnostics::Observe().stats) {
			logger::info("[DCLF] material signature witness: moved on {} of {} passes, {} signature evaluations held", w.moved, w.passes, w.held);
			w.passes = w.moved = w.held = 0;
		}
	}

	void Coordinator::NoteMaterialRecord(std::uint32_t a_slot, const MaterialPort::MaterialSnapshot& a_snapshot)
	{
		// Texture transforms are not in the record. The frame values patch the rows.
		if (a_slot >= tables.materialSlotKey.size())
			return;
		const auto [material, pass] = tables.materialSlotKey[a_slot];
		if (!material)
			return;
		// A port's record without signature components, such as the Effect port's.
		if (a_slot < tables.materials.size() && !Extensions::PortRules(tables.materials[a_slot].kind).signatureComponents)
			return;
		const std::uint32_t signature = MaterialSources::Signature(pass);
		auto& entry = materialSignatures[signature];
		if (materialSignatureListed.size() <= a_slot)
			materialSignatureListed.resize(std::size_t(a_slot) + 1, 0);
		if (materialSignatureListed[a_slot] != signature + 1) {
			// Take the slot out of its old list first. A list is walked only when its signature applies, so a slot cycling between two would gather duplicates.
			if (const std::uint32_t was = materialSignatureListed[a_slot]; was != 0)
				if (const auto old = materialSignatures.find(was - 1); old != materialSignatures.end()) {
					auto& slots = old->second.slots;
					if (const auto at = std::find(slots.begin(), slots.end(), a_slot); at != slots.end()) {
						*at = slots.back();
						slots.pop_back();
					}
				}
			materialSignatureListed[a_slot] = signature + 1;
			entry.slots.push_back(a_slot);
		}
		if (!entry.probeValid || entry.probeFailed) {
			entry.probe = a_snapshot;
			entry.probePass = pass;
			entry.probeValid = true;
			entry.probeFailed = false;
		}
	}

	void Coordinator::ResetMaterialRecords()
	{
		for (auto& item : materialSignatures) {
			item.second.slots.clear();
			item.second.appliedValid = false;
		}
		materialSignatureListed.clear();
		materialRewritesPending.clear();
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
		item.emissiveScale = shadingEmissive.Of(tables.featureBits[a_slot]);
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
				const auto dependents = propertyDependents.find(a_keys[k]);
				if (dependents == propertyDependents.end())
					continue;
				for (auto* geometry : dependents->second) {
					const auto it = tracked.find(geometry);
					if (it == tracked.end() || it->second.slot == kNoObjectSlot || it->second.objectStamp != objectStamp)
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
		if (FanoutMode(a_keys.size()) == 2) {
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
					item.emissiveScale = shadingEmissive.Of(tables.featureBits[slot]);
				}
				if ((tables.objects[slot].flags & (kObjectProjectedUV | kObjectLandBlend)) && WriteObjectExtras(slot))
					tables.NoteChange(slot, kChangeExtras);
				++shadingStats.resampled;
				if (a_slots)
					a_slots->push_back(slot);
			}
	}

	void Coordinator::NameShadingEvents(std::vector<std::uint32_t>* a_slots)
	{
		// Dependents are sampled at the next frame start, so a value that changes during this frame is drawn a frame after the engine
		// would show it. This is an accepted difference.
		lodFadeChanged.clear();
		DrainLodFadeEvents(lodFadeChanged);
		const std::size_t lodFades = lodFadeChanged.size();
		DrainEmittanceEvents(lodFadeChanged);
		shadingStats.emittanceEvents += lodFadeChanged.size() - lodFades;
		MaterialWrites::DrainShadingChanges(lodFadeChanged);
		const auto emissive = Extensions::CurrentEmissiveScale(frameInterior);
		const bool rescaled = emissive.scale != std::exchange(shadingEmissive, emissive).scale;
		if (!shadingNamedAll) {
			// The events name changes only, so the first walk names every slot.
			shadingNamedAll = true;
			for (std::uint32_t o = 0; o < tables.objects.size() && o < tables.objectGeometry.size(); ++o) {
				NameShading(o, IsResidentSlot(o));
				if ((tables.objects[o].flags & (kObjectProjectedUV | kObjectLandBlend)) && WriteObjectExtras(o))
					tables.NoteChange(o, kChangeExtras);
			}
			shadingStats.resampled += tables.objects.size();
			return;
		}
		// No event names a change of the scale itself.
		if (rescaled)
			for (std::uint32_t o = 0; o < tables.objects.size() && o < tables.objectGeometry.size(); ++o)
				if (tables.featureBits[o] & shadingEmissive.bit) {
					NameShading(o, IsResidentSlot(o));
					++shadingStats.resampled;
				}
		std::sort(lodFadeChanged.begin(), lodFadeChanged.end());
		lodFadeChanged.erase(std::unique(lodFadeChanged.begin(), lodFadeChanged.end()), lodFadeChanged.end());
		shadingStats.lodFadeEvents += lodFadeChanged.size();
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
		}
		if (object.flags & kObjectProjectedUV) {
			const bool multiIndex = leaf.Type() == static_cast<std::uint8_t>(RE::BSGeometry::Type::kMultiIndexTriShape);
			const auto& m = leaf.geometry->multiParams;
			const std::uint32_t technique = (tables.pipelines[object.pipelineIndex].passDescriptor >> 24) & 0x3f;
			if (!(object.flags & kObjectLandBlend))
				rows[kExtraRowLandBlend * 4] = multiIndex ? kTextureProjShape : technique == 1 ? kTextureProjProjection : kTextureProjWorld;
			// A multi-index shape's passes take the shape's own projection, as SetupGeometry's ProjectedUV block does.
			if (multiIndex) {
				float* proj = rows.data() + kExtraRowTextureProj * 4;
				for (std::uint32_t r = 0; r < 3; ++r) {
					proj[r * 4 + 0] = m[0 * 4 + r];  // materialProjection.m[column][row], as stored
					proj[r * 4 + 1] = m[1 * 4 + r];
					proj[r * 4 + 2] = m[2 * 4 + r];
					proj[r * 4 + 3] = m[3 * 4 + r];
				}
			}
			// The pixel parameters as FUN_1414e00c0 builds them. The globals are the frame's.
			const std::array<float, 4> params = multiIndex ? std::array<float, 4>{ m[16], m[17], m[18], m[19] } :
			                                                 std::array<float, 4>{ property->projected[0], property->projected[1], property->projected[2], property->projected[3] };
			float* out = rows.data() + kExtraRowProjectedParams * 4;
			const float fade = 1.0f - params[3];
			out[0] = fade * params[0];
			out[1] = 0.0f;  // never written by the engine
			out[2] = params[2];
			out[3] = fade * params[1] + params[3];
			if (multiIndex) {
				out[4] = m[21];  // normalDampener
				out[5] = m[20];  // materialScale
			} else {
				out[4] = property->projected[4];  // projectedUVColor
				out[5] = property->projected[5];
				out[6] = property->projected[6];
			}
			// The engine's w is a constant the shaders never read, so a feature's value takes its place.
			out[7] = Extensions::ProjectedValueOf({ *property, leaf, leaf.node ? leaf.node->facts : Extensions::ReferenceFactsNone(), property->contributorBits });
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
		// BSIntrusiveRefCounted's count (+0x8), as the engine takes a material reference (FUN_1414ac820). A material read off a live
		// property already has one, so it cannot be at zero here.
		if (a_material) {
			InterlockedIncrement(reinterpret_cast<volatile LONG*>(reinterpret_cast<std::byte*>(a_material) + 0x8));
			WriterPublish::HoldTexcoords(a_material);
		}
		MaterialPort::ReleaseTaken(material);
		material = a_material;
	}

	std::uint32_t Coordinator::TechniqueRowFor(std::uint32_t a_passDescriptor)
	{
		const std::uint32_t key = TechniqueKey(a_passDescriptor);
		const auto [it, fresh] = tables.techniqueRow.try_emplace(key, static_cast<std::uint32_t>(tables.techniqueKeys.size()));
		if (fresh) {
			tables.techniqueKeys.push_back(key);
			tables.techniqueConstants.emplace_back().passDescriptor = a_passDescriptor;
			// Evaluated now so it is drawable with this publication.
			EvaluateTechniqueRow(it->second);
			tables.NoteConstantsWrite();
		}
		return it->second;
	}

	void Coordinator::RefreshTechniqueRows()
	{
		// While the witness holds every row is already this sample's. It moves with the loaded grid, the shadow mask target and the INI clamps.
		const auto& g = FrameGlobals::Current();
		auto& w = techniqueWitness;
		if (w.valid && w.byte12 == g.techniqueByte12 && w.byte7 == g.techniqueByte7 && SameTechniqueWitness(w.inputs, g.technique))
			return;
		w.inputs = g.technique;
		w.byte12 = g.techniqueByte12;
		w.byte7 = g.techniqueByte7;
		w.valid = true;
		++constantsPostStats.techniqueInputsMoved;
		for (std::uint32_t r = 0; r < tables.techniqueConstants.size(); ++r)
			EvaluateTechniqueRow(r);
	}

	void Coordinator::EvaluateTechniqueRow(std::uint32_t a_row)
	{
		if (a_row >= tables.techniqueConstants.size())
			return;
		auto& row = tables.techniqueConstants[a_row];
		const auto& inputs = FrameGlobals::Current().technique;
		TechniqueConstants now;
		EvaluateTechnique(row.passDescriptor, inputs, now);
		++constantsPostStats.techniquesEvaluated;
		// The row keeps the fog it was made with, so the time of day versions no row.
		if (row.valid)
			KeepTechniqueFog(row.value, now);
		const bool floats = !row.valid || !SameTechniqueFloats(now, row.value);
		const bool binding = !row.valid || !SameTechniqueBindings(now, row.value);
		if (!floats && !binding)
			return;
		row.value = now;
		row.inputs = inputs;
		if (floats)
			row.constantsVersion = tables.NextVersion();
		if (binding)
			row.bindingVersion = tables.NextVersion();
		row.valid = true;
		tables.NoteConstantsWrite();
		++constantsPostStats.techniquesWritten;
	}

	void Coordinator::ApplyConstantsPosts()
	{
		// A post whose slot holds another key now is dropped. The render thread evaluates the new tenant when it sees it.
		bool wrote = false;
		channels.pipelineConstantsPosted.Drain([&](std::unique_ptr<PipelineConstantsPost>&& a_post) {
			if (!a_post)
				return;
			const auto& post = *a_post;
			const std::uint32_t p = post.slot;
			if (post.generation != tablesGeneration || p >= tables.pipelines.size() || p >= tables.pipelineConstants.size() || !(tables.pipelines[p] == post.key) ||
				tables.pipelineBindingVersion[p] != post.binding) {
				++constantsPostStats.stale;
				return;
			}
			auto& row = tables.pipelineConstants[p];
			row.constants = post.constants;
			row.key = post.key;
			row.binding = post.binding;
			row.version = tables.NextVersion();
			row.valid = true;
			wrote = true;
			++constantsPostStats.pipelinesApplied;
		});
		if (wrote)
			tables.NoteConstantsWrite();
	}
}
