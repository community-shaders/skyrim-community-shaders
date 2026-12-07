// The coordinator's sun and point-light candidate sets. Dirty entries are judged across the preparation pool, written into
// their EntrySpaceTable, and published when an entry moved.

#include "Internal.h"
#include "Features/DrawcallLimitFix/Diagnostics/Zones.h"

#include "Features/DrawcallLimitFix/Core/Extensions/ObjectContributors.h"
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
				DCLF_ZONE("CS.DCLF.Scene.SunCandidates.Verdicts");
				const auto scope = a_scope();
				for (std::size_t i = a_begin; i < a_end; ++i)
					a_out[i] = a_verdict(i);
			};
			if (a_parallel)
				::RenderGraph::Frame::SharedExecutor().ParallelFor("CS.DCLF.Scene.SunCandidates.Verdicts", a_count, 128, run);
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

	void Coordinator::DropSunCandidates()
	{
		sunCandidateSet.clear();
		primarySignature.clear();
		sunEntriesDirty.clear();
		sunTable.Reset(candidateVersions);
		sunCandidates.reset();
		++sunCandidatesGeneration;
		lightCandidateSet.clear();
		lightSignature.clear();
		lightEntriesDirty.clear();
		lightTable.Reset(candidateVersions);
		lightCandidates.reset();
		++lightCandidatesGeneration;
	}

	std::uint8_t Coordinator::PrimaryVerdictOf(RE::BSGeometry* a_geometry) const
	{
		const auto entry = tracked.find(a_geometry);
		return entry != tracked.end() ? Eligibility::PrimaryVerdict(VerdictOf(entry->second), [&] { return mirror.Leaf(a_geometry); }) : Eligibility::kPrimaryEngine;
	}

	const std::vector<RE::BSGeometry*>* Coordinator::LightDependentsOf(const RE::NiAVObject* a_root) const
	{
		const auto it = lightDependents.find(a_root);
		if (it == lightDependents.end() || it->second.empty() || CategoryNodeOwn(a_root))
			return nullptr;
		return &it->second;
	}

	void Coordinator::UpdateLightCandidates(bool a_full)
	{
		bool changed = a_full;
		if (a_full) {
			lightTable.Reset(candidateVersions);
			lightCandidateSet.clear();
			lightSignature.clear();
			lightEntriesDirty.clear();
			for (const auto& [root, dependents] : lightDependents)
				lightEntriesDirty.push_back(root);
		}
		if (!lightEntriesDirty.empty()) {
			std::sort(lightEntriesDirty.begin(), lightEntriesDirty.end());
			lightEntriesDirty.erase(std::unique(lightEntriesDirty.begin(), lightEntriesDirty.end()), lightEntriesDirty.end());
			const bool switchNodes = Extensions::ParentAdmits(Api::EngineParent::Switch, Api::ParentLeaves::SelectedLeaves);
			std::vector<std::pair<bool, std::uint64_t>> verdicts;
			DirtyVerdicts(inSceneTask, lightEntriesDirty.size(), verdicts, [this] { return ShardScope(*this, true); }, [&](std::size_t a_index) {
				const auto* dependents = LightDependentsOf(lightEntriesDirty[a_index]);
				bool candidate = dependents != nullptr;
				std::uint64_t signature = 0;
				if (dependents)
					for (auto* geometry : *dependents) {
						const auto entry = tracked.find(geometry);
						if (entry == tracked.end() || !Eligibility::Light(VerdictOf(entry->second), switchNodes, [&] { return mirror.Leaf(geometry); })) {
							candidate = false;
							break;
						}
						Util::Fnv1a member;
						member.Mix(reinterpret_cast<std::uintptr_t>(geometry));
						member.Mix(entry->second.slot);
						signature += member.value;
					}
				return std::pair{ candidate, signature };
			});
			for (std::size_t i = 0; i < lightEntriesDirty.size(); ++i) {
				const auto* root = lightEntriesDirty[i];
				const auto [candidate, signature] = verdicts[i];
				bool written = false;
				if (candidate ? lightCandidateSet.insert(root).second : lightCandidateSet.erase(root) != 0) {
					changed = true;
					written = true;
				}
				if (candidate) {
					const auto [slot, inserted] = lightSignature.try_emplace(root, signature);
					if (!inserted && slot->second != signature) {
						slot->second = signature;
						changed = true;
						written = true;
					}
				} else {
					lightSignature.erase(root);
				}
				if (written)
					lightTable.Set(root, candidate ? LightDependentsOf(root) : nullptr, candidateVersions, [&](RE::BSGeometry* a_geometry) { return std::pair{ FindObject(a_geometry), std::uint8_t{ 0 } }; });
			}
			lightEntriesDirty.clear();
		}
		// A geometry moved between entries, its new entry written before the old one let go of it.
		WriteReleasedRoots(
			lightTable, [this](const RE::BSGeometry* a_geometry) {
				const auto it = tracked.find(const_cast<RE::BSGeometry*>(a_geometry));
				return it != tracked.end() ? it->second.lightRoot : nullptr;
			},
			[this](const RE::NiAVObject* a_root) {
				lightTable.Set(a_root, LightDependentsOf(a_root), candidateVersions, [&](RE::BSGeometry* a_geometry) { return std::pair{ FindObject(a_geometry), std::uint8_t{ 0 } }; });
			});
		if (lightTable.changed || !lightCandidates)
			lightCandidates = lightTable.Publish(lightCandidatesGeneration, publicationSequence + 1, [this](const RE::NiAVObject* a_root) { return OwnedRoot(a_root); });
		for (auto& root : lightTable.TakeRetiredRoots())
			HandBack(std::move(root));
		(void)changed;
	}

	void Coordinator::NoteRefusedCaster(RE::BSGeometry* a_geometry, Ineligible a_reason)
	{
		if (!Eligibility::EngineCasterReason(a_reason))
			return;
		const auto leaf = mirror.Leaf(a_geometry);
		const auto reject = leaf ? ShadowCasterReject(leaf) : ShadowReject::None;
		if (!leaf || (reject != ShadowReject::None && reject != ShadowReject::VolumetricOnly))
			return;
		// The engine's draws are skipped in graph mode, so the refused caster casts no shadow. Logged at the first refusal of each reason.
		static std::array<std::atomic<bool>, static_cast<std::size_t>(Ineligible::Count)> logged{};
		if (const auto i = static_cast<std::size_t>(a_reason); i < logged.size() && !logged[i].exchange(true, std::memory_order_relaxed))
			logger::info("[DCLF] '{}' stays the engine's ({}, caster rule {}): it casts no shadow, since graph mode skips the engine's draws (logged once per reason)",
				a_geometry->name.c_str(), kIneligibleNames[i], ShadowRejectName(reject));
	}

	void Coordinator::UpdateSunCandidates(bool a_full)
	{
		// A written candidate's primary-cut plan, from the mirror. Structural events under an entry write it again (ApplyEvents).
		const auto geometryOf = [this](const RE::BSGeometry* a_geometry) {
			return std::pair{ FindObject(a_geometry), PrimaryVerdictOf(const_cast<RE::BSGeometry*>(a_geometry)) };
		};
		const auto planOf = [&](const RE::NiAVObject* a_root) { return PrimaryCull::Get().PlanFromMirror(mirror, a_root, geometryOf); };
		bool changed = a_full;
		if (a_full) {
			sunTable.Reset(candidateVersions);
			sunCandidateSet.clear();
			primarySignature.clear();
			sunEntriesDirty.clear();
			for (const auto& [root, dependents] : rootDependents)
				sunEntriesDirty.push_back(root);
		}
		if (!sunEntriesDirty.empty()) {
			std::sort(sunEntriesDirty.begin(), sunEntriesDirty.end());
			sunEntriesDirty.erase(std::unique(sunEntriesDirty.begin(), sunEntriesDirty.end()), sunEntriesDirty.end());
			const bool switchNodes = Extensions::ParentAdmits(Api::EngineParent::Switch, Api::ParentLeaves::SelectedLeaves);
			std::vector<std::pair<bool, std::uint64_t>> verdicts;
			DirtyVerdicts(inSceneTask, sunEntriesDirty.size(), verdicts, [this] { return ShardScope(*this, true); }, [&](std::size_t a_index) {
				bool candidate = false;
				// A sum of hashes, so a geometry listed again at the end changes nothing.
				std::uint64_t signature = 0;
				if (const auto it = rootDependents.find(sunEntriesDirty[a_index]); it != rootDependents.end() && !it->second.empty()) {
					candidate = true;
					for (auto* geometry : it->second) {
						const auto entry = tracked.find(geometry);
						if (entry == tracked.end() || !Eligibility::Sun(VerdictOf(entry->second), switchNodes, [&] { return mirror.Leaf(geometry); })) {
							candidate = false;
							break;
						}
						const std::uint64_t allows = Eligibility::PrimaryVerdict(VerdictOf(entry->second), [&] { return mirror.Leaf(geometry); });
						Util::Fnv1a member;
						member.Mix(reinterpret_cast<std::uintptr_t>(geometry) * 4 + allows);
						member.Mix(entry->second.slot);
						signature += member.value;
					}
				}
				return std::pair{ candidate, signature };
			});
			for (std::size_t i = 0; i < sunEntriesDirty.size(); ++i) {
				const auto* root = sunEntriesDirty[i];
				const auto [candidate, signature] = verdicts[i];
				bool written = false;
				if (candidate ? sunCandidateSet.insert(root).second : sunCandidateSet.erase(root) != 0) {
					changed = true;
					written = true;
				}
				if (candidate) {
					const auto [slot, inserted] = primarySignature.try_emplace(root, signature);
					if (!inserted && slot->second != signature) {
						slot->second = signature;
						changed = true;
						written = true;
					}
				} else {
					primarySignature.erase(root);
				}
				written = written || (candidate && sunEntriesForced.contains(root));
				if (written) {
					const auto dependents = candidate ? rootDependents.find(root) : rootDependents.end();
					const bool listed = dependents != rootDependents.end();
					sunTable.Set(root, listed ? &dependents->second : nullptr, candidateVersions, [&](RE::BSGeometry* a_geometry) { return std::pair{ FindObject(a_geometry), PrimaryVerdictOf(a_geometry) }; },
						listed ? planOf(root) : nullptr);
				}
			}
			sunEntriesDirty.clear();
			sunEntriesForced.clear();
		}
		WriteReleasedRoots(
			sunTable, [this](const RE::BSGeometry* a_geometry) {
				const auto it = tracked.find(const_cast<RE::BSGeometry*>(a_geometry));
				return it != tracked.end() ? it->second.listedRoot : nullptr;
			},
			[&](const RE::NiAVObject* a_root) {
				const auto dependents = rootDependents.find(a_root);
				const bool listed = dependents != rootDependents.end();
				sunTable.Set(a_root, listed ? &dependents->second : nullptr, candidateVersions, [&](RE::BSGeometry* a_geometry) { return std::pair{ FindObject(a_geometry), PrimaryVerdictOf(a_geometry) }; },
					listed ? planOf(a_root) : nullptr);
			});
		if (sunTable.changed || !sunCandidates)
			sunCandidates = sunTable.Publish(sunCandidatesGeneration, publicationSequence + 1, [this](const RE::NiAVObject* a_root) { return OwnedRoot(a_root); });
		for (auto& root : sunTable.TakeRetiredRoots())
			HandBack(std::move(root));
		(void)changed;
	}
}
