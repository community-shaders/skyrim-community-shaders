// The particle shader census: what the mirror holds under the particle shader root, and Core's verdict on each geometry.
// At the end of each walk the component reads the root's mirrored children, counts the attaches and detaches since the last walk,
// and logs each geometry once. A walk that saw attaches or detaches logs the counts with the snapshot counters, and a report line,
// at the report schedule, counts them too. Reads no engine memory.

#include "Features/DrawcallLimitFix/Features/ParticleShader/ParticleShader.h"
#include "Features/DrawcallLimitFix/Features/ParticleShader/ParticleShaderSnapshots.h"
#include "Features/DrawcallLimitFix/Core/Extensions/CoordinatorComponents.h"
#include "Features/DrawcallLimitFix/Core/Scene/Model/SceneMirror.h"
#include "Features/DrawcallLimitFix/Core/Shading/LightingDescriptors.h"
#include "Features/DrawcallLimitFix/Diagnostics/Reports/Schedule.h"

#include <array>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

namespace DCLF::Features::ParticleShader
{
	namespace
	{
		constexpr std::uint8_t kParticleShaderType = 11;  // BSGeometry::Type::kParticleShaderDynamicTriShape
		constexpr std::uint32_t kMaxLogged = 256;

		// The component writes on the scene lane, the report reads on the render thread.
		struct CensusState
		{
			std::mutex mutex;
			const void* root = nullptr;
			const void* rootParent = nullptr;
			bool rootMirrored = false;
			std::unordered_set<const void*> children;
			std::unordered_map<const void*, std::uint8_t> geometries;  // type-11 children and Core's verdict (Ineligible, 0xFF untracked)
			std::uint64_t attaches = 0, detaches = 0;  // since the last report
			std::uint64_t peakChildren = 0;
			std::unordered_set<const void*> logged;
		};

		void LogCounts(const CensusState& a_census, std::uint64_t a_attaches, std::uint64_t a_detaches)
		{
			const auto s = Snapshots::Get().TakeCounters();
			logger::info("[DCLF] particle shader census: {} attached, {} detached: {} children, {} particle shader geometries; snapshots since: {} thunk calls, "
						 "{} captures ({} contended), {} followed, peak {} quads, {} taken, {} without a snapshot, {} too big for their block, {} growths asked, {} property recaptures, {} leaf recaptures",
				a_attaches, a_detaches, a_census.children.size(), a_census.geometries.size(), s.thunks, s.captures, s.contended, s.followed, s.peakQuads, s.taken,
				s.withoutSnapshot, s.unfit, s.grown, s.recaptured, s.leafRecaptured);
		}

		CensusState& Census()
		{
			static CensusState census;
			return census;
		}

		std::shared_ptr<void> MakeCensusComponent() { return std::make_shared<int>(0); }

		void WalkEnded(const Api::CoordinatorComponentContext& a_context)
		{
			auto& census = Census();
			const void* root = ListedRoot();
			const auto& mirror = a_context.Mirror();
			const auto* node = root ? mirror.Node(root) : nullptr;
			std::lock_guard lock(census.mutex);
			census.root = root;
			census.rootMirrored = node != nullptr;
			census.rootParent = node ? node->parent : nullptr;
			std::unordered_set<const void*> now;
			if (node)
				for (const void* child : node->children)
					if (child)
						now.insert(child);
			std::uint64_t attached = 0, detached = 0;
			for (const void* child : now)
				attached += census.children.contains(child) ? 0u : 1u;
			for (const void* child : census.children)
				detached += now.contains(child) ? 0u : 1u;
			census.attaches += attached;
			census.detaches += detached;
			census.children = std::move(now);
			census.peakChildren = std::max<std::uint64_t>(census.peakChildren, census.children.size());
			census.geometries.clear();
			for (const void* child : census.children) {
				const auto* geometry = mirror.Geometry(child);
				if (!geometry || geometry->type != kParticleShaderType)
					continue;
				const auto state = a_context.TrackedStateOf(child);
				const std::uint8_t verdict = state.tracked ? state.reason : 0xFF;
				census.geometries[child] = verdict;
				if (census.logged.size() < kMaxLogged && census.logged.insert(child).second) {
					logger::info("[DCLF] particle shader census: geometry {:x} under the root, vertices {}, palette units {}, {}",
						reinterpret_cast<std::uintptr_t>(child), geometry->vertexCount, geometry->particles.capacity,
						state.tracked ? fmt::format("tracked, verdict {}", verdict < kIneligibleNames.size() ? kIneligibleNames[verdict] : "?") : std::string("untracked"));
				}
			}
			if (attached || detached)
				LogCounts(census, attached, detached);
		}

		void Lines(std::uint32_t a_frame)
		{
			if (!Reports::Due(a_frame))
				return;
			auto& census = Census();
			std::lock_guard lock(census.mutex);
			std::array<std::uint32_t, static_cast<std::size_t>(Ineligible::Count)> reasons{};
			std::uint32_t untracked = 0;
			for (const auto& [geometry, verdict] : census.geometries) {
				if (verdict < reasons.size())
					++reasons[verdict];
				else
					++untracked;
			}
			std::string verdicts;
			for (std::size_t r = 0; r < reasons.size(); ++r)
				if (reasons[r])
					verdicts += fmt::format("{}{} {}", verdicts.empty() ? "" : ", ", kIneligibleNames[r], reasons[r]);
			logger::info("[DCLF] particle shader census: root {:x} ({}, parent {:x}), {} children (peak {}), {} particle shader geometries ({} untracked; "
						 "verdicts: {}), {} attaches and {} detaches since the last report",
				reinterpret_cast<std::uintptr_t>(census.root), census.rootMirrored ? "mirrored" : "not mirrored", reinterpret_cast<std::uintptr_t>(census.rootParent),
				census.children.size(), census.peakChildren, census.geometries.size(), untracked, verdicts.empty() ? "none" : verdicts, census.attaches,
				census.detaches);
			census.attaches = census.detaches = 0;
			const auto s = Snapshots::Get().TakeCounters();
			logger::info("[DCLF] particle shader snapshots: {} thunk calls, {} captures ({} contended), {} followed, peak {} quads; {} taken, {} without a "
						 "snapshot, {} too big for their block, {} block growths asked, {} property recaptures, {} leaf recaptures; {} tables published, {} records pruned",
				s.thunks, s.captures, s.contended, s.followed, s.peakQuads, s.taken, s.withoutSnapshot, s.unfit, s.grown, s.recaptured, s.leafRecaptured, s.published, s.pruned);
		}
	}

	void RegisterCensus(Api::InstallContext& a_context)
	{
		a_context.RegisterCoordinatorComponent({ .name = "particle-shader-census", .make = &MakeCensusComponent, .walk = { .ended = &WalkEnded } });
		a_context.RegisterReportLines({ .name = "particle shader", .point = Api::ReportPoint::RenderThread, .lines = &Lines });
	}
}
