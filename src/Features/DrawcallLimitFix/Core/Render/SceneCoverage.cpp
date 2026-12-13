#include "Features/DrawcallLimitFix/Core/Render/SceneCoverage.h"

#include "Features/DrawcallLimitFix/Core/Gpu/SceneTreeLane.h"
#include "Features/DrawcallLimitFix/Diagnostics/Zones.h"

#include <atomic>
#include <utility>

namespace DCLF::SceneCoverage
{
	namespace
	{
		std::atomic<bool> wanted{ false };
		std::atomic<std::shared_ptr<const std::vector<const void*>>> categories;
	}

	void Want(bool a_wanted) { wanted.store(a_wanted, std::memory_order_release); }

	bool Wanted() { return wanted.load(std::memory_order_acquire); }

	void SetCategories(std::vector<const void*> a_keys)
	{
		categories.store(std::make_shared<const std::vector<const void*>>(std::move(a_keys)), std::memory_order_release);
	}

	Result Compare(const Tracked& a_tracked, std::uint64_t a_before, std::size_t a_samples)
	{
		DCLF_ZONE("CS.DCLF.SceneCoverage.Compare");
		Result result;
		const auto roots = categories.load(std::memory_order_acquire);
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
				if (a_tracked.contains(entry.key)) {
				} else if (entry.link >= a_before) {
					++result.later;
				} else if (result.missing++ < a_samples) {
					result.first.push_back({ entry.key, tree->OwnerOf(entry).formID, entry.link });
				}
			}
			// A category can hang under another one.
			for (auto at = entry.child; at != kNoEntry; at = tree->entries[at].next)
				if (!starts.contains(at))
					toVisit.push_back(at);
		}
		return result;
	}
}
