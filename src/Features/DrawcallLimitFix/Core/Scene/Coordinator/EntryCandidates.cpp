// The coordinator's entry candidates. Dirty entries are judged across the preparation pool, written into
// their EntrySpaceTable, and published when an entry moved.

#include "Internal.h"
#include "Features/DrawcallLimitFix/Diagnostics/Zones.h"

#include "Features/DrawcallLimitFix/Core/Extensions/ObjectContributors.h"
#include "Features/DrawcallLimitFix/Core/Render/Dropped.h"
#include "Features/DrawcallLimitFix/Core/Runtime/SceneScheduler.h"

#include <array>
#include <atomic>
#include <map>
#include <numeric>

namespace DCLF::Scene
{
	namespace
	{
		/** @brief Runs across the pool from the scene task, since nothing writes the coordinator's state meanwhile. */
		template <class Scope, class Verdict>
		void DirtyVerdicts(bool a_parallel, std::size_t a_count, std::vector<std::pair<bool, std::uint64_t>>& a_out, Scope&& a_scope, Verdict&& a_verdict)
		{
			a_out.resize(a_count);
			auto run = [&](std::size_t a_begin, std::size_t a_end) {
				DCLF_ZONE("CS.DCLF.Scene.EntryCandidates.Verdicts");
				const auto scope = a_scope();
				for (std::size_t i = a_begin; i < a_end; ++i)
					a_out[i] = a_verdict(i);
			};
			if (a_parallel)
				::RenderGraph::Frame::SharedExecutor().ParallelFor("CS.DCLF.Scene.EntryCandidates.Verdicts", a_count, 128, run);
			else
				run(0, a_count);
		}

		/** @brief Gives a released geometry a row again in the entry that holds its root. Repeats until none is left. */
		template <class RootOf, class Write>
		void WriteReleasedRoots(EntrySpaceTable& a_table, RootOf&& a_rootOf, Write&& a_write)
		{
			for (auto released = a_table.TakeReleased(); !released.empty(); released = a_table.TakeReleased()) {
				std::vector<const RE::NiAVObject*> roots;
				for (const auto* geometry : released)
					if (const auto* root = a_rootOf(geometry); root && a_table.index.contains(root))
						roots.push_back(root);
				std::sort(roots.begin(), roots.end());
				roots.erase(std::unique(roots.begin(), roots.end()), roots.end());
				a_table.rowsTakenBack += roots.size();
				for (const auto* root : roots)
					a_write(root);
			}
		}
	}

	void Coordinator::DropEntryCandidates()
	{
		entryCandidateSet.clear();
		ownSignature.clear();
		entriesDirty.clear();
		entryTable.Reset(candidateVersions);
		entryCandidates.reset();
		++entryCandidatesGeneration;
	}

	std::uint8_t Coordinator::OwnVerdictOf(RE::BSGeometry* a_geometry) const
	{
		const auto entry = tracked.find(a_geometry);
		return entry != tracked.end() ? Eligibility::OwnVerdict(VerdictOf(entry->second), [&] { return mirror.Leaf(a_geometry); }) : Eligibility::kEntryNotOurs;
	}

	bool Coordinator::UnclaimedShader(RE::BSGeometry* a_geometry, const SceneCapture::LeafView& a_leaf) const
	{
		if (!a_leaf.property || !a_leaf.property->rtti)
			return false;
		const char* rootName = "";
		if (const auto entry = tracked.find(a_geometry); entry != tracked.end() && entry->second.categoryNode)
			if (const auto* record = mirror.Node(entry->second.categoryNode); record && record->name)
				rootName = record->name;
		return Extensions::ClaimedBy({ .propertyRtti = a_leaf.property->rtti, .geometryType = a_leaf.Type(), .rootName = rootName }).empty();
	}

	void Coordinator::NoteRefused(RE::BSGeometry* a_geometry, Ineligible a_reason, bool a_shadowOnly)
	{
		// Another shader's object is its family's to draw. One with a property that no family claims is missing from the picture.
		const bool otherShader = a_reason == Ineligible::NotLightingShader || a_reason == Ineligible::WaterVariant;
		if (!Eligibility::LastingReason(a_reason) && !otherShader)
			return;
		const bool dropsNoted = DropsNoted();
		if (refusedNames.Full(a_reason) && !dropsNoted)
			return;
		const auto leaf = mirror.Leaf(a_geometry);
		if (!leaf)
			return;
		if (otherShader && !UnclaimedShader(a_geometry, leaf))
			return;
		// Hidden objects are named apart. A refusal of the shape itself is found before the hidden flags are read, and an object nobody
		// wants to see must not use up the names of those missing from the picture.
		bool hidden = false;
		const void* key = a_geometry;
		for (const auto* record = mirror.Node(key); record && !hidden; key = record->parent, record = key ? mirror.Node(key) : nullptr)
			hidden = HiddenForWalk(key, *record);
		const char* name = leaf.node->name ? leaf.node->name : "";
		const char* parent = leaf.parent && leaf.parent->name ? leaf.parent->name : "";
		if (dropsNoted && !hidden) {
			const auto reason = kIneligibleNames[static_cast<std::size_t>(a_reason)];
			NoteDropped(a_shadowOnly ? "shadows" : "scene", otherShader ? "no family draws its shader" : reason, fmt::format("{}' under '{}", name, parent));
		}
		if (refusedNames.Full(a_reason))
			return;
		const auto claim = refusedNames.Take(a_reason, hidden, name, parent);
		if (claim == RefusedNames::Claim::Skipped)
			return;
		const auto reject = ShadowCasterReject(leaf);
		const bool caster = reject == ShadowReject::None || reject == ShadowReject::VolumetricOnly;
		const char* shadow = caster ? "nor is its shadow" : "it casts no shadow";
		if (a_shadowOnly)
			shadow = "its shadow is";
		logger::info("[DCLF] '{}' under '{}' {}: {}; {}{}", name, parent, hidden ? "is hidden now and would not be drawn" : "is not drawn",
			kIneligibleNames[static_cast<std::size_t>(a_reason)], shadow, claim == RefusedNames::Claim::Last ? " (further ones of this reason are not named)" : "");
	}

	void Coordinator::UpdateEntryCandidates(bool a_full)
	{
		// A written candidate's plan, from the mirror. Structural events under an entry write it again (ApplyEvents).
		const auto geometryOf = [this](const RE::BSGeometry* a_geometry) {
			return std::pair{ FindObject(a_geometry), OwnVerdictOf(const_cast<RE::BSGeometry*>(a_geometry)) };
		};
		const auto planOf = [&](const RE::NiAVObject* a_root) { return EntryOwnership::Get().PlanFromMirror(mirror, a_root, geometryOf); };
		if (a_full) {
			entryTable.Reset(candidateVersions);
			entryCandidateSet.clear();
			ownSignature.clear();
			entriesDirty.clear();
			for (const auto& [root, dependents] : rootDependents)
				entriesDirty.push_back(root);
		}
		if (!entriesDirty.empty()) {
			std::sort(entriesDirty.begin(), entriesDirty.end());
			entriesDirty.erase(std::unique(entriesDirty.begin(), entriesDirty.end()), entriesDirty.end());
			const bool switchNodes = Extensions::ParentAdmits(Api::EngineParent::Switch, Api::ParentLeaves::SelectedLeaves);
			std::vector<std::pair<bool, std::uint64_t>> verdicts;
			DirtyVerdicts(inSceneTask, entriesDirty.size(), verdicts, [this] { return ShardScope(*this, true); }, [&](std::size_t a_index) {
				bool candidate = false;
				// A sum of hashes, so a geometry listed again at the end changes nothing.
				std::uint64_t signature = 0;
				if (const auto it = rootDependents.find(entriesDirty[a_index]); it != rootDependents.end() && !it->second.empty()) {
					candidate = true;
					for (auto* geometry : it->second) {
						const auto entry = tracked.find(geometry);
						if (entry == tracked.end() || !Eligibility::Candidate(VerdictOf(entry->second), switchNodes, [&] { return mirror.Leaf(geometry); })) {
							candidate = false;
							break;
						}
						const std::uint64_t allows = Eligibility::OwnVerdict(VerdictOf(entry->second), [&] { return mirror.Leaf(geometry); });
						Util::Fnv1a member;
						member.Mix(reinterpret_cast<std::uintptr_t>(geometry) * 4 + allows);
						member.Mix(entry->second.slot);
						signature += member.value;
					}
				}
				return std::pair{ candidate, signature };
			});
			for (std::size_t i = 0; i < entriesDirty.size(); ++i) {
				const auto* root = entriesDirty[i];
				const auto [candidate, signature] = verdicts[i];
				bool written = false;
				if (candidate ? entryCandidateSet.insert(root).second : entryCandidateSet.erase(root) != 0) {
					written = true;
				}
				if (candidate) {
					const auto [slot, inserted] = ownSignature.try_emplace(root, signature);
					if (!inserted && slot->second != signature) {
						slot->second = signature;
						written = true;
					}
				} else {
					ownSignature.erase(root);
				}
				written = written || (candidate && entriesForced.contains(root));
				if (written) {
					const auto dependents = candidate ? rootDependents.find(root) : rootDependents.end();
					const bool listed = dependents != rootDependents.end();
					entryTable.Set(root, listed ? &dependents->second : nullptr, candidateVersions, [&](RE::BSGeometry* a_geometry) { return std::pair{ FindObject(a_geometry), OwnVerdictOf(a_geometry) }; },
						listed ? planOf(root) : nullptr);
				}
			}
			entriesDirty.clear();
			entriesForced.clear();
		}
		WriteReleasedRoots(
			entryTable, [this](const RE::BSGeometry* a_geometry) {
				const auto it = tracked.find(const_cast<RE::BSGeometry*>(a_geometry));
				return it != tracked.end() ? it->second.listedRoot : nullptr;
			},
			[&](const RE::NiAVObject* a_root) {
				const auto dependents = rootDependents.find(a_root);
				const bool listed = dependents != rootDependents.end();
				entryTable.Set(a_root, listed ? &dependents->second : nullptr, candidateVersions, [&](RE::BSGeometry* a_geometry) { return std::pair{ FindObject(a_geometry), OwnVerdictOf(a_geometry) }; },
					listed ? planOf(a_root) : nullptr);
			});
		if (entryTable.changed || !entryCandidates)
			entryCandidates = entryTable.Publish(entryCandidatesGeneration, publicationSequence + 1, [this](const RE::NiAVObject* a_root) { return OwnedRoot(a_root); });
		for (auto& root : entryTable.TakeRetiredRoots())
			HandBack(std::move(root));
	}
}
