#pragma once

#include "LocalNdf.h"
#include "Storm.h"
#include "VoxelCloud.h"

#include <cstdint>
#include <map>
#include <string>

/**
* @brief The set of maps each placement manager uses. Placements name slices of their maps, so a manager makes new maps and counts its
* number up when a slice gets another source. The same sources with other values are written over, which needs no registration.
*/
struct CloudMapSets
{
	std::uint64_t local = 0, storms = 0, voxels = 0;

	bool operator==(const CloudMapSets&) const = default;
};

/**
* @brief The frame's local clouds, storms and voxel clouds.
*
* The cloud passes read the old maps until the registration with a manager's new ones is adopted. Until then each kind keeps the
* placements its adopted maps were made for. Wind still moves them. When a kind's last placement goes away, it does so at once. One of several
* stays with the others until the maps without it are ready. Render thread.
*/
class CloudPlacement
{
public:
	/**
	* @brief Picks the frame's placements, after the managers' updates and after each adoption.
	* @param a_adopted The adopted registration's map sets. Null without one: nothing is drawn then, and the newest are used.
	* @param a_worldspace The managers' worldspace. Waiting placements of another one are dropped.
	*/
	void Bind(const LocalNdfManager& a_local, const CloudStormManager& a_storms, const VoxelCloudManager& a_voxels,
		const CloudMapSets* a_adopted, const std::string& a_worldspace);

	/** @brief Keeps the managers' placements for a_sets, which a registration can hold from now on. */
	void Keep(const LocalNdfManager& a_local, const CloudStormManager& a_storms, const VoxelCloudManager& a_voxels, const CloudMapSets& a_sets);

	/** @brief Lights the kept storms like the current ones. */
	void UpdateLighting(float a_dropletDiameter);

	/** @brief Moves the kept storms like the current ones. */
	void UpdateMotion(double a_time, double a_previousTime, float2 a_lowWind, float2 a_highWind, float a_lowWindAltitude, float a_highWindAltitude);
	void CommitMotion();

	// Valid from the first Bind until the next.
	const LocalNdfPlacement& Local() const { return *local; }
	const CloudStormSet& Storms() const { return *storms; }
	const VoxelCloudSet& Voxels() const { return *voxels; }

	/** @brief What the drawn storms hide. Null while no storm can be drawn, so nothing is hidden before its replacement is there. */
	std::shared_ptr<const CloudStormReplacement> Replacement() const { return drawable ? storms->replacement : nullptr; }

private:
	const LocalNdfPlacement* local = nullptr;
	const CloudStormSet* storms = nullptr;
	const VoxelCloudSet* voxels = nullptr;
	bool drawable = false;  // a registration is adopted
	// By map set, from the adopted one on.
	std::map<std::uint64_t, LocalNdfPlacement> keptLocal;
	std::map<std::uint64_t, CloudStormSet> keptStorms;
	std::map<std::uint64_t, VoxelCloudSet> keptVoxels;
	std::string worldspace;
};
