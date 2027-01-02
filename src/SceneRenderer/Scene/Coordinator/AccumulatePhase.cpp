// The accumulate phase on the scene lane: joins bound, residency kept or dropped, pipeline constants made and shadow indices refreshed.

#include "EnginePorts/Textures/TextureFeedbackWord.h"
#include "Features/LinearLighting.h"
#include "Internal.h"
#include "RenderGraph/Async/Lanes.h"
#include "SceneRenderer/Api/LightVolumes.h"
#include "SceneRenderer/EngineAccess/LiveReads.h"
#include "SceneRenderer/Extensions/AncestorValues.h"
#include "SceneRenderer/Extensions/MaterialPorts.h"
#include "SceneRenderer/Extensions/ObjectContributors.h"
#include "SceneRenderer/Extensions/ProgramFamilies.h"
#include "SceneRenderer/Extensions/RootStates.h"
#include "SceneRenderer/Extensions/Views.h"
#include "SceneRenderer/Gpu/Pipelines/DrawPipelines.h"
#include "SceneRenderer/Render/IndirectDraws.h"
#include "SceneRenderer/Shading/EngineShaders.h"
#include "SceneRenderer/Shading/MembershipPass.h"
#include "ShaderCache.h"
#include "Utils/ShaderDescriptor.h"
#include "Utils/Zones.h"

#include <cassert>
#include <numeric>

namespace SceneRenderer::Scene
{
	namespace
	{
		// Read once, since the features install before any scene work.
		std::uint32_t TechniqueFlags(std::uint32_t a_technique)
		{
			static const auto& techniques = Extensions::RegisteredTechniques();
			return Extensions::TechniqueObjectFlags(techniques, a_technique);
		}
	}

	void Coordinator::RefreshAncestorValues()
	{
		for (auto& [geometry, entry] : tracked)
			RefreshAncestorValue(entry);
	}

	void Coordinator::RefreshAncestorValue(Tracked& a_entry)
	{
		std::int32_t value = Api::kNoAncestorValue;
		if (ancestorMap && a_entry.ancestorKey)
			if (const auto found = ancestorMap->find(a_entry.ancestorKey); found != ancestorMap->end())
				value = found->second;
		a_entry.ancestorValue = value;
		a_entry.ancestorMapGeneration = ancestorMapGeneration;
		for (const std::uint32_t slot : { a_entry.slot, a_entry.layerSlot }) {
			if (slot == kNoObjectSlot || slot >= tables.ancestorValue.size() || !tables.residentSlot[slot] || tables.ancestorValue[slot].value == value)
				continue;
			tables.ancestorValue[slot].value = value;
			tables.NoteChange(slot, kChangeAncestorValue);
		}
	}

	void Coordinator::TakeAccumulateInputs()
	{
		// Latest wins. The post holds no engine references.
		if (auto posted = channels.ancestorMapPosted.Take()) {
			ancestorMap = posted->map;
			ancestorMapGeneration = posted->generation;
			if (Api::AncestorValueOn())
				RefreshAncestorValues();
		}
	}

	template <class Result, class Evaluate>
	void Coordinator::EvaluateJoins(std::size_t a_count, std::vector<Result>& a_results, Evaluate&& a_evaluate)
	{
		a_results.clear();
		a_results.resize(a_count);
		const auto evaluate = [&](std::size_t a_begin, std::size_t a_end) {
			for (std::size_t i = a_begin; i < a_end; ++i)
				a_evaluate(i, a_results[i]);
		};
		if (!UsePool(a_count)) {
			evaluate(0, a_count);
			return;
		}
		::RenderGraph::Frame::SharedExecutor().ParallelFor("CS.DCLF.Accumulate.Joins", a_count, kFanoutGrain, [&](std::size_t a_begin, std::size_t a_end) {
			ShardScope scope(*this, true);
			evaluate(a_begin, a_end);
		});
	}

	/** @brief Patches in what the main pass draws the objects with. */
	void Coordinator::BindObjects()
	{
		DCLF_ZONE("CS.DCLF.Accumulate.Tables");
		if (!sceneBuilt)
			return;  // a load screen, or the feature installed mid-frame
		ShardScope passScope(*this, false);
		// Every other record keeps its binding, or has none and is only a culling candidate.
		BindByMembership();
		{
			DCLF_ZONE("CS.DCLF.Accumulate.Objects");
			RunJoins();
		}
		SettleJoinResidency();
		CountJoins();
	}

	void Coordinator::CountJoins()
	{
		DCLF_ZONE("CS.DCLF.Accumulate.StatsAndDecals");
		auto countBits = [](const std::vector<std::uint64_t>& a_bits) {
			std::uint32_t count = 0;
			for (const auto word : a_bits)
				count += static_cast<std::uint32_t>(std::popcount(word));
			return count;
		};
		stats.pipelines = countBits(tables.usedPipelineBits);
		stats.materials = countBits(tables.usedMaterialBits);
		ComponentsJoinsDone();
		stats.geometries = static_cast<std::uint32_t>(tables.geometrySlots.ReferencedCount());
	}

	void Coordinator::RunJoins()
	{
		[[maybe_unused]] const std::size_t geometries = tables.geometries.size();
		[[maybe_unused]] const std::uint32_t generation = tablesGeneration;
		{
			DCLF_ZONE("CS.DCLF.Accumulate.JoinsFanout");
			EvaluateJoins(joins.size(), joinResults, [&](std::size_t a_index, JoinResult& a_out) { EvaluateJoin(joins[a_index], false, a_out); });
		}
		{
			DCLF_ZONE("CS.DCLF.Accumulate.JoinMaterials");
			PrepareJoinMaterials();
		}
		DCLF_ZONE("CS.DCLF.Accumulate.JoinsMerge");
		for (std::size_t i = 0; i < joins.size(); ++i)
			MergeJoin(joins[i], joinResults[i]);
		assert(tables.geometries.size() == geometries && tablesGeneration == generation);
	}

	void Coordinator::MergeJoin(JoinEntry& a_entry, JoinResult& a_result)
	{
		// Runs in order and does everything that reads or writes slots.
		if (a_result.kind == JoinResult::Kind::Skip)
			return;
		Tracked& entry = *a_entry.tracked;
		const bool layer = a_entry.layer;
		const std::uint32_t slot = a_entry.Slot();
		auto& derived = layer ? entry.layerDerived : entry.derived;
		const auto& binding = derived.binding;
		// Earlier joins in this loop may have re-keyed the cached derivation's slots.
		const bool derivedHit = a_result.derivedWitness && binding.pipelineSlot < tables.pipelines.size() && tables.pipelineSlots.Alive(binding.pipelineSlot) &&
		                        tables.pipelines[binding.pipelineSlot] == binding.key &&
		                        binding.materialSlot < tables.materialSlotKey.size() && tables.materialSlots.Alive(binding.materialSlot) &&
		                        tables.materialSlotKey[binding.materialSlot] == std::pair{ derived.witness.material, derived.descriptors.pass };
		if (!derivedHit && !a_result.classified)
			EvaluateJoin(a_entry, true, a_result);

		const Ineligible reason = a_result.reason;
		if (!layer && reason != entry.candidateReason) {
			--stats.ineligible[static_cast<std::size_t>(entry.candidateReason)];
			++stats.ineligible[static_cast<std::size_t>(reason)];
		}
		if (reason != Ineligible::None) {
			if (!layer)
				entry.accumulateReason = reason;
			(void)Refuse(a_entry.Geometry(), reason, true);
			derived.valid = false;
			return;
		}

		if (derivedHit) {
			tables.SetMaterialUsed(binding.materialSlot, true);
			joinMarkedMaterials.push_back(binding.materialSlot);
			if (!tables.PipelineUsed(binding.pipelineSlot)) {
				tables.SetPipelineUsed(binding.pipelineSlot, true);
				joinMarkedPipelines.push_back(binding.pipelineSlot);
			}
		} else {
			a_result.binding.pipelineSlot = BindJoinPipeline(a_result, layer);
			const std::size_t retries = bindRetry.size();
			if (!BindJoinMaterial(a_entry.Geometry(), slot, a_result).IsDrawn()) {
				derived.valid = false;
				// Keeps drawing its current binding until the retry binds it.
				a_entry.settled = a_entry.rebinding && bindRetry.size() > retries;
				return;
			}
			derived = { true, a_result.witness, a_result.descriptors, a_result.binding };
			if (a_entry.pass.fading)
				RequestSettledPipeline(a_entry, a_result);
		}

		a_entry.settled = true;
		if (a_entry.rebinding) {
			// A drawn member switches binding in the publication that can draw it, and draws its current one until then.
			if (MainWaitWith(slot, binding.pipelineSlot, binding.materialSlot) || RefractionGroupWaits(slot, entry.moveKey, binding.pipelineSlot)) {
				StageBinding(slot, binding.pipelineSlot, binding.materialSlot);
				return;
			}
			LeaveMainForRebind(slot);
		}
		PatchJoin(a_entry, derived);
	}

	void Coordinator::RequestSettledPipeline(const JoinEntry& a_entry, const JoinResult& a_result)
	{
		// So the settled fade's rebind finds its pipeline ready.
		const auto settled = MakeSettledMembershipPass(mirror.Leaf(a_entry.Geometry()), a_entry.tracked->membershipDerived);
		if (!settled.ok)
			return;
		JoinEntry entry = a_entry;
		entry.pass = settled.pass;
		JoinResult result;
		EvaluateJoin(entry, true, result);
		const PipelineKey& key = result.binding.key;
		if (result.kind != JoinResult::Kind::Joined || key == a_result.binding.key || pipelineIndex.contains(key))
			return;
		if (settledAsked.insert(key).second)
			DrawPipelines::Get().WarmLighting(key);
	}

	std::uint32_t Coordinator::BindJoinPipeline(const JoinResult& a_result, bool a_layer)
	{
		const PipelineKey& key = a_result.binding.key;
		auto pipelineIt = pipelineIndex.find(key);
		if (pipelineIt == pipelineIndex.end()) {
			const std::uint32_t slot = MakeJoinPipeline(a_result, a_layer);
			pipelineIt = pipelineIndex.emplace(key, slot).first;
		}
		const std::uint32_t pipelineSlot = pipelineIt->second;
		tables.SetPipelineUsed(pipelineSlot, true);
		joinMarkedPipelines.push_back(pipelineSlot);
		return pipelineSlot;
	}

	std::uint32_t Coordinator::MakeJoinPipeline(const JoinResult& a_result, bool a_layer)
	{
		const auto& descriptors = a_result.descriptors;
		const PipelineKey& key = a_result.binding.key;
		const auto* alpha = a_layer ? nullptr : a_result.leaf.alpha;
		const bool alphaBlending = alpha && (alpha->flags & 1u);  // GetAlphaBlending
		const std::uint32_t slot = AllocatePipelineSlot();
		tables.pipelines[slot] = key;

		const auto& rules = Extensions::PortRules(descriptors.port);
		tables.pipelineTechniquePass[slot] = rules.techniqueRows ? descriptors.pass : 0u;

		// Its pulled stages are compiled for them.
		PipelinePermutation permutation;
		permutation.vertexShaderDescriptor = key.runtimeVertex;
		permutation.pixelShaderDescriptor = key.runtimePixel;
		permutation.extraShaderDescriptor = static_cast<std::uint32_t>(State::ExtraShaderDescriptors::InWorld);
		// AdditiveLighting sets destination blend ONE. Only blended decals and forward objects (AE 106585's flag 4) apply their alpha property.
		// A raw-permutation port reads the descriptors as the engine passed them.
		if (!rules.rawPermutation && (descriptors.decalGroup == 2 || descriptors.forward) && alphaBlending &&
			static_cast<RE::NiAlphaProperty::AlphaFunction>((alpha->flags >> 5) & 0xF) == RE::NiAlphaProperty::AlphaFunction::kOne)  // GetDestBlendMode
			permutation.extraShaderDescriptor |= static_cast<std::uint32_t>(State::ExtraShaderDescriptors::AdditiveLighting);
		permutation.extraFeatureDescriptor = rules.rawPermutation || RasterRefraction(key.rasterFlags) ? 0u : Api::LightingKeyPermutation(RasterLightingSpare(key.rasterFlags));
		// One key bit with two meanings: only ENABLE_LL's Effect and particle shaders read the first, only Lighting's hair the second.
		if ((key.rasterFlags & kRasterSourceAlphaBlend) && !RasterRefraction(key.rasterFlags))
			permutation.extraShaderDescriptor |= static_cast<std::uint32_t>((key.rasterFlags & (kRasterEffect | kRasterParticleShader)) ?
																				State::ExtraShaderDescriptors::SourceAlphaBlend :
																				State::ExtraShaderDescriptors::HairNormalFlow);
		// The engine's auxiliary-target switch, 1 in its blended draw: the shader marks the TAA mask.
		if (!Extensions::FamilyRules(key.rasterFlags).kind && RasterForward(key.rasterFlags))
			permutation.extraShaderDescriptor |= static_cast<std::uint32_t>(State::ExtraShaderDescriptors::Forward);
		// Decals lie on another surface, so a two-sided one is not a free-standing card.
		const bool decal = RasterDecalGroup(key.rasterFlags) || (key.rasterFlags & kRasterDecalNudge);
		if (!Extensions::FamilyRules(key.rasterFlags).kind && !RasterRefraction(key.rasterFlags) &&
			(SIE::ShaderCache::GetLightingTechnique(key.runtimeVertex) == SIE::ShaderCache::LightingShaderTechniques::TreeAnim || ((key.rasterFlags & kRasterTwoSided) && !decal)))
			permutation.extraShaderDescriptor |= static_cast<std::uint32_t>(State::ExtraShaderDescriptors::LeafCards);
		tables.permutations[slot] = permutation;
		tables.pipelineBindingVersion[slot] = tables.NextVersion();
		return slot;
	}

	std::string Coordinator::DescribeUncaptured(const RE::BSGeometry* a_geometry, const JoinResult& a_result) const
	{
		std::string out = fmt::format("geometry '{}' of reference {:08X}: {}", NameOf(a_geometry), OwnerFormOf(a_geometry), DescribeChain(a_geometry));
		const auto* property = a_result.witness.property;
		const auto* material = a_result.witness.material;
		const auto* record = mirror.Property(property);
		if (!record || record->material != material)
			return out + fmt::format("; its property {:p} {}", static_cast<const void*>(property), record ? "names another material now" : "has no record");
		const auto* rtti = static_cast<const RE::NiRTTI*>(record->rtti);  // lifetime-ok: an RTTI is static data
		return out + fmt::format("; named by the {} {:p}: capture {} of frame {} on thread {}, applied in frame {}; {} properties name it", rtti && rtti->name ? rtti->name : "?",
						 static_cast<const void*>(property), record->sequence, record->capturedFrame, record->thread, record->writtenFrame,
						 mirror.PropertiesOfMaterial(material).size());
	}

	Placement Coordinator::BindJoinMaterial(const RE::BSGeometry* a_geometry, std::uint32_t a_slot, JoinResult& a_result)
	{
		const auto* material = a_result.witness.material;
		const std::pair key{ material, a_result.descriptors.pass };
		auto materialIt = materialIndex.find(key);
		if (materialIt == materialIndex.end()) {
			// The material's hooks push its capture before the event that names it, and it is drained first. So a join that finds none is a coverage
			// gap, and it waits.
			const auto held = materialSnapshots.find(material);
			if (held == materialSnapshots.end() || !held->second.held) {
				if (materialMissNoted.insert(material).second)
					Engine::LiveReads::NoteMiss(Engine::LiveReads::Miss::Material, material, [&] { return DescribeUncaptured(a_geometry, a_result); });
				bindRetry.push_back(a_slot);
				return Placement::Waits("the capture of its material");
			}
			const MaterialEvaluation* evaluation = nullptr;
			std::optional<MaterialEvaluation> here;
			if (const auto prepared = joinMaterialPrepared.find(key); prepared != joinMaterialPrepared.end()) {
				evaluation = &joinMaterialResults[prepared->second];
			} else {
				EvaluateMaterial(held->second.held->snapshot, key.second, FrameGlobals::Current().material, kNoMaterialSlot, here.emplace());
				evaluation = &*here;
			}
			if (!evaluation->made) {
				++defects.materialsUncovered;
				auto& waiting = materialUncoveredJoins[material];
				if (std::find(waiting.begin(), waiting.end(), a_slot) == waiting.end())
					waiting.push_back(a_slot);
				return LeaveOut(a_geometry, "no port covers its material");
			}
			// The character light's t11 view is the frame's, never the record's.
			const MaterialRecord& record = evaluation->record;
			const std::uint32_t slot = AllocateMaterialSlot();
			materialOwners.resize(tables.materials.size());
			// The capture holds a count, so the material is alive.
			if (materialOwners[slot])
				Snapshot::Retire::PushOwner(std::make_shared<MaterialReference>(std::move(materialOwners[slot])));
			materialOwners[slot].reset(const_cast<RE::BSShaderMaterial*>(material));
			tables.materials[slot] = record;
			PinMaterialViews(slot, *held->second.held, FrameGlobals::Current().material);
			tables.materialVersion[slot] = ++materialVersions;
			tables.materialTenancy[slot] = DCLF::TextureFeedback::TenancyOf(tables.materialSlots.Generation(slot));
			tables.NoteMaterial(slot);
			tables.materialSlotKey[slot] = key;
			materialIt = materialIndex.emplace(key, slot).first;
			ListMaterialDependent(material, slot);
		}
		const std::uint32_t materialSlot = a_result.binding.materialSlot = materialIt->second;
		tables.SetMaterialUsed(materialSlot, true);
		joinMarkedMaterials.push_back(materialSlot);
		return Placement::Drawn();
	}

	void Coordinator::PatchJoin(const JoinEntry& a_entry, const Tracked::Derived& a_derived)
	{
		const std::uint32_t slot = a_entry.Slot();
		const AccumulatedPass& pass = a_entry.pass;
		const auto& descriptors = a_derived.descriptors;
		const auto& binding = a_derived.binding;
		if (Api::AncestorValueOn() && a_entry.tracked->ancestorMapGeneration != ancestorMapGeneration)
			RefreshAncestorValue(*a_entry.tracked);
		const auto columnsBefore = tables.ColumnsOf(slot);
		const bool member = (PhasesIn(tables, slot) & kSetMain) != 0;
		if (member)
			++defects.patchedMembers;
		const bool landBlend = Extensions::TechniqueExtras(descriptors.technique) == Api::ObjectExtras::LandBlend;
		auto& object = tables.objects[slot];
		object.materialIndex = binding.materialSlot;
		object.pipelineIndex = binding.pipelineSlot;
		// Membership is CommitSet's, which keeps a record being bound out of the set.
		object.flags = (object.flags & kSceneKeptFlags) | binding.staticFlags | (pass.sunTest ? kObjectSunTest : 0u) |
		               (pass.fadeDistance != 0.0f ? kObjectFadeTest : 0u) | (pass.heightTest ? kObjectHeightTest : 0u) |
		               (descriptors.projectedUV ? kObjectProjectedUV : 0u) | (landBlend ? kObjectLandBlend : 0u) | (member ? kObjectMember : 0u);
		tables.fadeDistance[slot] = pass.fadeDistance;
		tables.featureBits[slot] = binding.featureBits;
		tables.draws[slot].pipelineIndex = binding.pipelineSlot;
		ObjectAncestorValue ancestor{};
		if (Api::AncestorValueOn())
			ancestor.value = a_entry.tracked->ancestorValue;
		tables.ancestorValue[slot] = ancestor;
		if (descriptors.projectedUV || landBlend) {
			if (tables.extraOffset[slot] == kNoExtraRows)
				tables.extraOffset[slot] = tables.AllocateExtras();
			WriteObjectExtras(slot);
		} else {
			tables.FreeExtras(slot);
		}
		tables.residentSlot[slot] = 1;
		tables.NoteWrite(slot, columnsBefore);
		// The earliest it can join the set is the next frame's values.
		NameShading(slot, true);
		// The engine draws a group's buckets in ascending pass enum, so effect decals precede Lighting ones.
		std::uint64_t decalKey = 0;
		if (descriptors.decalGroup) {
			const std::uint32_t passEnum = pass.technique + Extensions::PortRules(descriptors.port).passEnumBase;
			decalKey = (std::uint64_t(descriptors.decalGroup) << 60) | (std::uint64_t(passEnum) << 27) | (std::uint64_t(pass.subPass & 7) << 24);
		}
		ComponentsAccumulated(slot, decalKey);
		UnstageBinding(slot);
		MarkResidentSlot(slot, pass.fading);
	}

	void Coordinator::SettleJoinResidency()
	{
		DCLF_ZONE("CS.DCLF.Accumulate.Residents");
		for (const auto& entry : joins) {
			if (entry.settled)
				continue;
			if (entry.rebinding)
				LeaveMainForRebind(entry.Slot());
			DropResidentSlot(entry.Slot(), true);
		}
		// The set is by geometry, so a base without its layer leaves.
		for (const auto& entry : joins) {
			const auto& t = *entry.tracked;
			if (t.layerSlot == kNoObjectSlot || t.slot == kNoObjectSlot || IsResidentSlot(t.slot) == IsResidentSlot(t.layerSlot))
				continue;
			DropResidentSlot(IsResidentSlot(t.slot) ? t.slot : t.layerSlot, true);
		}
		KeepResidentsAlive();
		// Slots are freed only when unreferenced.
		if (DCLF::Diagnostics::Observe().parity && (slotsFreedThisFrame || DCLF::Diagnostics::ParityDue(passSerial)))
			CheckObjectSlots();
		slotsFreedThisFrame = false;
	}

	void Coordinator::PrepareJoinMaterials()
	{
		// Evaluated here once each, so the merges only allocate and store.
		auto& items = joinMaterialItems;
		items.clear();
		joinMaterialPrepared.clear();
		for (const auto& result : joinResults) {
			const auto* material = result.witness.material;
			if (result.kind != JoinResult::Kind::Joined || !result.classified || !material)
				continue;
			const std::pair key{ material, result.descriptors.pass };
			if (materialIndex.contains(key))
				continue;
			const auto held = materialSnapshots.find(material);
			if (held == materialSnapshots.end() || !held->second.held)
				continue;  // the merge makes the join wait
			if (joinMaterialPrepared.try_emplace(key, static_cast<std::uint32_t>(items.size())).second)
				items.push_back({ &held->second.held->snapshot, result.descriptors.pass });
		}
		if (items.empty())
			return;
		auto& results = joinMaterialResults;
		results.resize(items.size());
		const auto& sources = FrameGlobals::Current().material;
		PrepareMaterials("CS.DCLF.Accumulate.JoinMaterialsShards", items.size(), [&](std::size_t a_begin, std::size_t a_end) {
			for (std::size_t i = a_begin; i < a_end; ++i)
				EvaluateMaterial(*items[i].snapshot, items[i].pass, sources, kNoMaterialSlot, results[i]);
		});
	}

	void Coordinator::LeaveMainForRebind(std::uint32_t a_slot)
	{
		// A join never patches a member, so a rebinding record first leaves the main phases. The commit later readmits it if ready.
		// Every view's member draws with its main bindings, so it leaves those too.
		LeaveSet(a_slot, static_cast<std::uint8_t>(kSetMain | Extensions::Views().phases));
	}

	bool Coordinator::RefractionGroupWaits(std::uint32_t a_slot, const void* a_group, std::uint32_t a_pipeline) const
	{
		// SetRefraction changes every part of a reference at once, so its parts switch together, or the skin under the armour would show until
		// its pipelines build. A part waits only for what a build or a load will settle (StagedWaitSettles), so one that can never be ready does
		// not hold the rest.
		const auto refraction = [&](std::uint32_t a_p) { return a_p < tables.pipelines.size() && RasterRefraction(tables.pipelines[a_p].rasterFlags); };
		if (!a_group || stagedBindings.empty() || (!refraction(a_pipeline) && !refraction(tables.objects[a_slot].pipelineIndex)))
			return false;
		for (const auto& [slot, staged] : stagedBindings) {
			if (slot == a_slot || slot >= tables.objects.size() || !IsResidentSlot(slot) || (!refraction(staged.pipeline.slot) && !refraction(tables.objects[slot].pipelineIndex)))
				continue;
			const auto* geometry = slot < tables.objectGeometry.size() ? tables.objectGeometry[slot] : nullptr;
			const auto entry = geometry ? tracked.find(const_cast<RE::BSGeometry*>(geometry)) : tracked.end();
			if (entry == tracked.end() || entry->second.moveKey != a_group)
				continue;
			if (const auto why = MainWaitWith(slot, staged.pipeline.slot, staged.material.slot); why && StagedWaitSettles(slot, staged.pipeline.slot, *why))
				return true;
		}
		return false;
	}

	bool Coordinator::StagedWaitSettles(std::uint32_t a_slot, std::uint32_t a_pipeline, WaitReason a_why) const
	{
		// A pipeline settles when its build ends or fails, a material when its textures are answered, and the lookups with the next publication.
		// No event promises to lift the limits on a decal's ordered slots and the indirect draw's room.
		switch (a_why) {
		case WaitReason::Pipeline:
			{
				if (a_slot < tables.objects.size() && (tables.objects[a_slot].flags & kObjectNoBindings))
					return false;
				const auto* entry = lookupsCatalog && a_pipeline < tables.pipelines.size() ? lookupsCatalog->Find(tables.pipelines[a_pipeline]) : nullptr;
				return !entry || !entry->failed;
			}
		case WaitReason::RefractionPipeline:
			return !lookupsCatalog || a_pipeline >= tables.pipelines.size() || !lookupsCatalog->RefractionOf(tables.pipelines[a_pipeline].rasterFlags).failed;
		case WaitReason::Material:
		case WaitReason::ShadowMask:
		case WaitReason::SharedLookups:
		case WaitReason::Geometry:
			return true;
		default:
			return false;
		}
	}

	bool Coordinator::RebindKeepsDrawing(std::uint32_t a_slot) const
	{
		if (a_slot >= tables.objects.size() || !(PhasesIn(tables, a_slot) & kSetMain) || !IsResidentSlot(a_slot))
			return false;
		return tables.PartnerOf(a_slot) == kNoObjectSlot;
	}

	void Coordinator::BindByMembership()
	{
		DCLF_ZONE("CS.DCLF.Accumulate.BindByMembership");
		joins.clear();
		// Every resident rebinds. Each keeps drawing until its new binding is ready.
		if (const std::uint32_t witness = sceneInputs.membershipWitness; witness != membershipWitness) {
			for (const std::uint32_t slot : residents)
				if (const auto it = slot < tables.objectGeometry.size() ? tracked.find(const_cast<RE::BSGeometry*>(tables.objectGeometry[slot])) : tracked.end(); it != tracked.end())
					(tables.IsLayer(slot) ? it->second.layerDerived : it->second.derived).valid = false;
			bindQueue.insert(bindQueue.end(), residents.begin(), residents.end());
			membershipWitness = witness;
		}
		// Before the first sample every record would fail.
		if (!EngineShaders::Lighting() || !FrameGlobals::Current().material.vanilla.sampled)
			return;
		bindQueue.insert(bindQueue.end(), bindRetry.begin(), bindRetry.end());
		bindRetry.clear();
		// Evaluations read the state before the merges, and each merge handles what earlier merges changed.
		auto queue = std::exchange(bindQueue, {});
		SortUnique(queue);
		{
			DCLF_ZONE("CS.DCLF.Accumulate.BindFanout");
			EvaluateJoins(queue.size(), joinPres, [&](std::size_t a_index, JoinPre& a_out) { EvaluateJoinPre(queue[a_index], a_out); });
		}
		{
			DCLF_ZONE("CS.DCLF.Accumulate.BindMerge");
			for (std::size_t i = 0; i < queue.size(); ++i) {
				const std::uint32_t slot = queue[i];
				auto& pre = joinPres[i];
				// Its partner failed after it was evaluated.
				if (pre.kind == JoinPre::Kind::Kept && !IsResidentSlot(slot))
					EvaluateJoinPre(slot, pre);
				// Skins, faces and movers are rewritten every frame for transforms alone, and keep their binding.
				if (pre.kind == JoinPre::Kind::Skip || pre.kind == JoinPre::Kind::Kept)
					continue;
				auto& entry = tracked.find(pre.geometry)->second;
				(pre.layer ? entry.membershipLayerDerived : entry.membershipDerived) = pre.derived;
				if (pre.kind == JoinPre::Kind::Failed) {
					// Or the commit would keep it with a binding it no longer has.
					DropResidentSlot(slot, true);
					(void)LeaveOut(pre.geometry, pre.layer ? "the pass of its extra layer is not modelled" : "its main pass is not modelled");
					continue;
				}
				const bool rebinding = RebindKeepsDrawing(slot);
				if (!rebinding)
					LeaveMainForRebind(slot);
				joins.push_back({ .tracked = &entry, .pass = pre.pass, .layer = pre.layer, .rebinding = rebinding });
			}
		}
	}

	void Coordinator::EvaluateJoinPre(std::uint32_t a_slot, JoinPre& a_out) const
	{
		// Pure. The membership pass reads the frame globals the ShardScope binds.
		const std::uint32_t slot = a_slot;
		auto& r = a_out;
		r = JoinPre{};
		if (slot >= tables.objects.size() || (tables.objects[slot].flags & (kObjectFree | kObjectShadowOnly)))
			return;
		auto* geometry = const_cast<RE::BSGeometry*>(tables.objectGeometry[slot]);
		const auto trackedIt = geometry ? tracked.find(geometry) : tracked.end();
		const bool layer = tables.IsLayer(slot);
		if (trackedIt == tracked.end() || (layer ? trackedIt->second.layerSlot : trackedIt->second.slot) != slot ||
			trackedIt->second.candidateReason != Ineligible::None)
			return;
		const auto& entry = trackedIt->second;
		r.geometry = geometry;
		r.layer = layer;
		if (IsResidentSlot(slot) && MemberBindingStands(slot, entry)) {
			r.kind = JoinPre::Kind::Kept;
			return;
		}
		const auto leaf = mirror.Leaf(geometry);
		const auto& cached = layer ? entry.membershipLayerDerived : entry.membershipDerived;
		const auto membership = layer ? MakeMembershipLayerPass(leaf, cached) : MakeMembershipPass(leaf, cached);
		r.derived = membership.derived;
		if (!membership.ok) {
			r.kind = JoinPre::Kind::Failed;
			return;
		}
		r.pass = membership.pass;
		if (const auto* fadeNode = leaf.fadeNode) {
			const auto test = Api::TestRoot(*fadeNode);
			r.pass.fadeDistance = test.distance;
			r.pass.heightTest = test.height;
		}
		r.kind = JoinPre::Kind::Pass;
	}

	void Coordinator::EvaluateJoin(const JoinEntry& a_entry, bool a_classify, JoinResult& a_out) const
	{
		// Pure. Anything touching slots or records is the merge's.
		const Tracked& entry = *a_entry.tracked;
		const AccumulatedPass& pass = a_entry.pass;
		const bool layer = a_entry.layer;
		auto& r = a_out;
		r = JoinResult{};
		r.leaf = mirror.Leaf(a_entry.Geometry());
		const auto* propertyRecord = layer ? r.leaf.layer : r.leaf.property;
		if (!propertyRecord || !propertyRecord->key || propertyRecord->key != entry.HeldProperty(layer))
			return;
		r.witness = WitnessOf(r.leaf, layer, tables.objects[a_entry.Slot()].geometryIndex);
		r.witness.technique = pass.technique;
		r.witness.subPass = pass.subPass;
		r.witness.fading = pass.fading;
		r.witness.blendFade = pass.blendFade;
		const auto& derived = layer ? entry.layerDerived : entry.derived;
		r.derivedWitness = derived.valid && derived.witness == r.witness;
		r.classified = a_classify || !r.derivedWitness;
		Ineligible reason = Ineligible::None;
		if (r.classified)
			reason = layer ? Eligibility::Layer(r.leaf, &r.descriptors, &pass) : Eligibility::Static(r.leaf, &r.descriptors, &pass);
		if (r.classified && reason == Ineligible::None && !layer)
			ViewDecalForward(entry, r.descriptors);
		// Every time, since an object just hidden must lose its bindings now or DCLF keeps drawing what the engine stopped.
		if (reason == Ineligible::None)
			reason = ClassifyFrame(entry);
		r.reason = reason;
		if (reason != Ineligible::None) {
			r.kind = JoinResult::Kind::Rejected;
			return;
		}
		r.kind = JoinResult::Kind::Joined;
		if (r.classified)
			KeyJoin(layer, *propertyRecord, r);
	}

	namespace
	{
		std::uint32_t ShapeRasterFlags(const LightingDescriptors& a_descriptors, std::uint8_t a_type)
		{
			return (a_descriptors.wireframe ? kRasterWireframe : 0u) | (LineGeometryType(a_type) ? kRasterLines : 0u);
		}
	}

	void Coordinator::KeyJoin(bool a_layer, const SceneCapture::PropertyRecord& a_property, JoinResult& a_out) const
	{
		auto& r = a_out;
		const auto& decalBiasMode = frameDecalBias;
		const auto& descriptors = r.descriptors;
		const Api::LightingJoinView view{ a_property, r.leaf, r.leaf.node->facts, a_property.contributorBits };
		using PropertyFlag = RE::BSShaderProperty::EShaderPropertyFlag;
		const bool twoSided = (a_property.flags & static_cast<std::uint64_t>(PropertyFlag::kTwoSided)) != 0 || descriptors.twoSided;
		// A layer's draws apply no alpha property.
		const auto* alpha = a_layer ? nullptr : r.leaf.alpha;
		const bool alphaTest = alpha && (alpha->flags & (1u << 9));  // GetAlphaTesting
		const bool alphaBlending = alpha && (alpha->flags & 1u);     // GetAlphaBlending
		// A decal's key carries the engine's fixed-function state indices.
		std::uint32_t rasterFlags = twoSided ? kRasterTwoSided : 0u;
		if (descriptors.decalGroup)
			rasterFlags |= PackDecalRasterFlags(descriptors.decalGroup, descriptors.opaqueInDecalGroup ? 0u : decalBiasMode[descriptors.decalGroup & 3], descriptors.decalBlendMode,
							   descriptors.decalWriteMode) |  // an opaque effect in decal group 1 has no bias (DeriveEffectDescriptors)
			               (descriptors.opaqueInDecalGroup ? 0u : kRasterDecalNudge);
		// As Terrain Blending's replay sets it.
		if (descriptors.terrainGroup)
			rasterFlags |= PackTerrainRasterFlags(descriptors.terrainGroup, descriptors.terrainGroup == 1 ? 1u : 0u, 1u);
		// As the engine's blended draw (AE 106585) leaves it, or its block-out group for a block-out host.
		if (descriptors.forward)
			rasterFlags |= PackForwardRasterFlags(descriptors.forwardBlendMode, descriptors.forwardWriteMode, descriptors.forwardDepthTest, descriptors.forwardDepthWrite);
		if (descriptors.forward && descriptors.forwardDecalGroup)
			rasterFlags |= ((decalBiasMode[descriptors.forwardDecalGroup & 3] & 15u) << kRasterDepthBiasShift) | kRasterDecalNudge;
		if (descriptors.refraction)
			rasterFlags |= PackRefractionRasterFlags(descriptors.refractionFalloff, descriptors.refractionClamp, LineGeometryType(r.leaf.Type()));
		else
			rasterFlags |= ShapeRasterFlags(descriptors, r.leaf.Type());
		// A refraction key never draws its Lighting pipeline.
		if (!descriptors.port && !descriptors.refraction)
			rasterFlags |= Api::LightingKeyBitsOf(view) << kRasterLightingSpareShift;
		const auto& family = Extensions::FamilyRulesOfKind(descriptors.port);
		rasterFlags |= family.keyBit;
		if (descriptors.port && family.keyBit)
			rasterFlags |= (descriptors.familyKeyBits & kProgramFamilySpareBits) << family.spareShift;
		if ((family.keyBit & (kRasterEffect | kRasterParticleShader)) && alpha && LinearLighting::DecodesSourceAlpha(a_property.flags, alpha->flags))
			rasterFlags |= kRasterSourceAlphaBlend;
		if (!descriptors.port && !descriptors.refraction && Util::ShaderDescriptor::HasHairNormalFlow(a_property.flags))
			rasterFlags |= kRasterHairNormalFlow;
		// The runtime descriptors are the permutation block's, as MakeJoinPipeline writes it.
		r.binding.key = PipelineKey{ { descriptors.vertex, descriptors.pixel, rasterFlags, descriptors.pass, VertexLayoutOf(tables.geometries[r.witness.geometrySlot].vertexDesc) },
			descriptors.rawVertex, descriptors.rawPixel & ~descriptors.pixel };
		// In an interior, external emittance needs an emittance source on the object's reference.
		const bool suppress = frameInterior && (a_property.flags & static_cast<std::uint64_t>(PropertyFlag::kExternalEmittance)) && !r.leaf.node->emittance;
		r.binding.staticFlags = (alphaTest ? kObjectAlphaTest : 0u) | (twoSided ? kObjectTwoSided : 0u) |
		                        (suppress ? kObjectSuppressExternalEmittance : 0u) |
		                        TechniqueFlags(descriptors.technique) |
		                        // A Blood effect keeps its threshold too, tested or not.
		                        ((alphaTest || (alpha && (descriptors.pass & family.records.alphaRefPassBits))) ?
										static_cast<std::uint32_t>(alpha->threshold) << kObjectAlphaThresholdShift :
										0u) |
		                        (alphaTest && alphaBlending ? kObjectAlphaBlended : 0u) |
		                        (descriptors.decalGroup ? kObjectDecal | (descriptors.decalGroup << kObjectDecalGroupShift) : 0u) |
		                        (descriptors.terrainGroup << kObjectTerrainGroupShift) |
		                        (descriptors.forward ? kObjectForward : 0u) |
		                        (!descriptors.port && (a_property.flags & Api::LandscapeLightFlags()) ? kObjectLandscapeLights : 0u) |
		                        (!descriptors.port ? Api::LightingObjectFlagsOf(view) : 0u);  // Integrations/SubsurfaceScattering's kObjectBeastRace
		r.binding.featureBits = Extensions::FeatureObjectBitsOf(view, descriptors.port != 0);
	}

	Coordinator::Tracked::JoinWitness Coordinator::WitnessOf(const SceneCapture::LeafView& a_leaf, bool a_layer, std::uint32_t a_geometrySlot) const
	{
		const auto& record = *(a_layer ? a_leaf.layer : a_leaf.property);
		Tracked::JoinWitness witness;
		witness.generation = tablesGeneration;
		witness.geometrySlot = a_geometrySlot;
		witness.property = static_cast<const RE::BSShaderProperty*>(record.key);       // lifetime-ok: a key, only compared
		witness.material = static_cast<const RE::BSShaderMaterial*>(record.material);  // lifetime-ok: a key: the join looks up its capture by it
		witness.flags = record.flags;
		// A flora's harvest raises the threshold in place.
		witness.alphaState = a_layer ? 0u : a_leaf.AlphaState();
		witness.biasWitness = DecalBiasWitness();
		witness.interior = frameInterior;
		witness.alphaBelowOne = record.materialAlpha < 1.0f;  // 1 without a material, or for a port without an alpha
		return witness;
	}

	bool Coordinator::MemberBindingStands(std::uint32_t a_slot, const Tracked& a_entry) const
	{
		const bool layer = tables.IsLayer(a_slot);
		const auto& object = tables.objects[a_slot];
		const auto& derived = layer ? a_entry.layerDerived : a_entry.derived;
		const auto leaf = mirror.Leaf(a_entry.geometry.get());
		const auto* record = layer ? leaf.layer : leaf.property;
		if (!derived.valid || !record || derived.binding.pipelineSlot != object.pipelineIndex || derived.binding.materialSlot != object.materialIndex)
			return false;
		auto witness = WitnessOf(leaf, layer, object.geometryIndex);
		witness.technique = derived.witness.technique;
		witness.subPass = derived.witness.subPass;
		witness.blendFade = derived.witness.blendFade;
		// A fade starting or ending changes the synthetic pass, so the binding goes with it.
		witness.fading = !layer && (BlendFading(leaf, record) || DecalFading(leaf, record));
		if (!(object.flags & kDecalBindings))
			witness.biasWitness = derived.witness.biasWitness;
		return witness == derived.witness;
	}

	void Coordinator::ResetAccumulatedHalf(std::uint32_t a_slot)
	{
		if (a_slot >= tables.objects.size() || (tables.objects[a_slot].flags & kObjectFree))
			return;
		const auto columnsBefore = tables.ColumnsOf(a_slot);
		auto& object = tables.objects[a_slot];
		object.flags = tables.sceneFlags[a_slot];
		object.materialIndex = 0;
		object.pipelineIndex = 0;
		tables.draws[a_slot].pipelineIndex = 0;
		tables.ancestorValue[a_slot] = ObjectAncestorValue{};
		tables.FreeExtras(a_slot);
		tables.fadeDistance[a_slot] = 0.0f;
		tables.featureBits[a_slot] = 0;
		tables.NoteWrite(a_slot, columnsBefore);
	}

	void Coordinator::RefreshShadowSets()
	{
		DCLF_ZONE("CS.DCLF.Capture.ShadowSets");
		std::vector<std::uint32_t> changed = std::exchange(shadowDirtySlots, {});
		// Every input write journals its slot, and invalidations with no slot set shadowIndexNeedsRebuild.
		if (std::exchange(shadowIndexNeedsRebuild, false))
			ResetShadowIndex(changed);
		shadowIndexedInputs.resize(tables.objects.size());
		SortUnique(changed);
		for (const auto slot : changed) {
			if (slot >= tables.objects.size())
				continue;
			const auto inputs = ShadowInputsOf(slot);
			if (shadowIndexedInputs[slot] == inputs)
				continue;
			ApplyShadowInputs(shadowIndexedInputs[slot], false);
			ApplyShadowInputs(inputs, true);
			shadowIndexedInputs[slot] = inputs;
		}
		shadowTextures.Take([&](auto* a_view, bool a_present) { tables.shadowTextureChanges.emplace_back(a_view, a_present); });
		const auto list = [](ShadowKeySet& a_set, std::vector<ShadowPipelineKey>& a_used) {
			if (!a_set.Take([](const ShadowPipelineKey&, bool) {}))
				return;
			a_used.clear();
			a_set.ForEach([&](const ShadowPipelineKey& a_key) { a_used.push_back(a_key); });
		};
		list(shadowKeys, tables.shadowKeysUsed);
		for (std::uint32_t v = 0; v < kOcclusionViews; ++v)
			list(occlusionKeys[v], tables.occlusionKeysUsed[v]);
	}

	void Coordinator::ResetShadowIndex(std::vector<std::uint32_t>& a_changed)
	{
		shadowIndexedInputs.clear();
		shadowTextures.ReleaseAll();
		shadowKeys.ReleaseAll();
		for (auto& keys : occlusionKeys)
			keys.ReleaseAll();
		a_changed.resize(tables.objects.size());
		std::iota(a_changed.begin(), a_changed.end(), 0u);
	}

	void Coordinator::ApplyShadowInputs(const ShadowInputs& a_inputs, bool a_add)
	{
		const auto count = [a_add](auto& a_set, const auto& a_key) { a_add ? a_set.Add(a_key) : a_set.Release(a_key); };
		const bool caster = !(a_inputs.flags & kObjectNoShadow);
		const bool occluder = std::any_of(a_inputs.occlusionTechnique.begin(), a_inputs.occlusionTechnique.end(), [](std::uint32_t a_t) { return a_t != 0; });
		if (a_inputs.diffuse && (caster || occluder))
			count(shadowTextures, a_inputs.diffuse);
		const auto raster = (a_inputs.flags & kObjectTwoSided) ? kRasterTwoSided : 0u;
		const auto vertex = VertexLayoutOf(a_inputs.vertexDesc);
		for (std::uint32_t v = 0; v < kOcclusionViews; ++v)
			if (a_inputs.occlusionTechnique[v])
				count(occlusionKeys[v], ShadowPipelineKey{ a_inputs.occlusionTechnique[v], raster, vertex });
		if (caster)
			count(shadowKeys, ShadowPipelineKey{ a_inputs.technique, raster, vertex });
	}
}
