#include "Features/PhysicalSky.h"

#include "Features/PhysicalSky/CloudPlacement.h"
#include "RenderGraph/Fatal.h"

namespace
{
	template <class Set>
	const Set* Pick(const Set& a_newest, std::uint64_t a_newestMaps, std::map<std::uint64_t, Set>& a_kept, std::uint64_t a_adopted)
	{
		// Adopted registrations only get newer.
		a_kept.erase(a_kept.begin(), a_kept.lower_bound(a_adopted));
		if (a_adopted == a_newestMaps || a_newest.Empty())
			return &a_newest;
		const auto found = a_kept.find(a_adopted);
		if (found == a_kept.end())
			RenderGraph::Fatal("Physical Sky clouds", "the adopted maps have no placements");
		return &found->second;
	}
}

void CloudPlacement::Bind(const LocalNdfManager& a_local, const CloudStormManager& a_storms, const VoxelCloudManager& a_voxels,
	const CloudMapSets* a_adopted, const std::string& a_worldspace)
{
	if (worldspace != a_worldspace) {
		worldspace = a_worldspace;
		for (auto& [_, set] : keptLocal)
			set = {};
		for (auto& [_, set] : keptStorms)
			set = {};
		for (auto& [_, set] : keptVoxels)
			set = {};
	}
	drawable = a_adopted != nullptr;
	if (!a_adopted) {
		// A coming revision may still hold older maps, so nothing is dropped.
		local = &a_local.Placement();
		storms = &a_storms.Storms();
		voxels = &a_voxels.Clouds();
		return;
	}
	local = Pick(a_local.Placement(), a_local.MapSet(), keptLocal, a_adopted->local);
	storms = Pick(a_storms.Storms(), a_storms.MapSet(), keptStorms, a_adopted->storms);
	voxels = Pick(a_voxels.Clouds(), a_voxels.MapSet(), keptVoxels, a_adopted->voxels);
}

void CloudPlacement::Keep(const LocalNdfManager& a_local, const CloudStormManager& a_storms, const VoxelCloudManager& a_voxels, const CloudMapSets& a_sets)
{
	keptLocal[a_sets.local] = a_local.Placement();
	keptStorms[a_sets.storms] = a_storms.Storms();
	keptVoxels[a_sets.voxels] = a_voxels.Clouds();
}

void CloudPlacement::UpdateLighting(float a_dropletDiameter)
{
	for (auto& [_, set] : keptStorms)
		set.UpdateLighting(a_dropletDiameter);
}

void CloudPlacement::UpdateMotion(double a_time, double a_previousTime, float2 a_lowWind, float2 a_highWind, float a_lowWindAltitude, float a_highWindAltitude)
{
	for (auto& [_, set] : keptStorms)
		set.UpdateMotion(a_time, a_previousTime, a_lowWind, a_highWind, a_lowWindAltitude, a_highWindAltitude);
}

void CloudPlacement::CommitMotion()
{
	for (auto& [_, set] : keptStorms)
		set.CommitMotion();
}
