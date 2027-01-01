#include "SceneRenderer/Render/SceneCoverage.h"

#include "SceneRenderer/Gpu/SceneTreeLane.h"
#include "Snapshot/EngineReads.h"
#include "Utils/Zones.h"

#include <ORGModuleServices/Async/PublishedValue.h>
#include <utility>

namespace SceneRenderer::SceneCoverage
{
	namespace
	{
		org::async::PublishedValue<const std::vector<const void*>> categories;

		/** @brief The name of a geometry in the tree version being read, whose reader keeps the object alive. */
		std::string NameOf(const void* a_geometry)
		{
			const Snapshot::EngineReads::CaptureScope capture;
			const char* name = static_cast<const RE::NiAVObject*>(a_geometry)->name.c_str();  // lifetime-ok: the tree version being read holds it
			return name ? name : "";
		}
	}

	void SetCategories(std::vector<const void*> a_keys)
	{
		categories.Publish(std::make_shared<const std::vector<const void*>>(std::move(a_keys)));
	}

	Result Compare(const Tracked& a_tracked, std::uint64_t a_before, std::size_t a_samples)
	{
		DCLF_ZONE("CS.DCLF.SceneCoverage.Compare");
		Result result;
		const auto roots = categories.Load();
		const auto tree = ScenePublish::TreeLane::Read();
		if (!roots || !tree)
			return result;
		using ScenePublish::kNoEntry;
		std::vector<std::uint32_t> toVisit;
		ankerl::unordered_dense::set<std::uint32_t> starts;
		for (const void* key : *roots)
			if (const auto at = tree->entries.Find(key); at != kNoEntry && tree->InWorld(tree->entries[at]) && starts.insert(at).second)
				toVisit.push_back(at);
		while (!toVisit.empty()) {
			const auto& entry = tree->entries[toVisit.back()];
			toVisit.pop_back();
			if (entry.Geometry()) {
				++result.world;
				if (entry.link < a_before && !a_tracked.contains(entry.key) && result.missing++ < a_samples)
					result.first.push_back({ tree->OwnerOf(entry).formID, NameOf(entry.key) });
			}
			// A category can hang under another one.
			for (auto at = entry.child; at != kNoEntry; at = tree->entries[at].next)
				if (!starts.contains(at))
					toVisit.push_back(at);
		}
		return result;
	}
}
