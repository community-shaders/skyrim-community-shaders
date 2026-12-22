#pragma once

// The deformed objects of the ray scene: skins, faces whose positions DCLF uploads, trees and LOD land. Each has positions and a structure of its own.
// Every run writes the positions again and refits the structure, for the nearest objects within a run's limit. Render thread only.
//
// A rigid tree has one only while the wind reaches it. Beyond, the wind moves no vertex, and the tree's instance takes the mesh it shares
// with others. LOD land is posed again only when the loaded cells change, which lowers other vertices.

#include "Features/DrawcallLimitFix/Features/RayScene/RayArena.h"
#include "Features/DrawcallLimitFix/Features/RayScene/RayStructures.h"
#include "Features/DrawcallLimitFix/Features/TreeWind/TreeWindScene.h"

#include <array>
#include <cfloat>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <vector>

namespace DCLF::Features::RayScene
{
	/** @brief The most triangles of the structures one run refits or builds. */
	inline constexpr std::uint32_t kBodyTriangles = 4'000'000;

	/** @brief What Bodies::Plan reads of a depth commit. */
	struct BodyFrame
	{
		mutable rhi::Device device;
		const Resources& resources;
		const Api::CommitContext& commit;
		const Scene& scene;
		std::uint32_t completed = 0;  // the newest run the GPU is done with
		bool latePalettes = false;    // a test's: the bones of the last frame
		std::uint32_t dropEvery = 0;  // likewise: the address of every Nth geometry stays 0
		std::array<float, 3> eye{};
		TreeWind::Wind wind;
		bool lateSway = false;           // a test's: the wind of the last frame
		std::array<float, 4> lowered{};  // the loaded cells' centre and half extents, which LOD land is lowered in
	};

	/**
	 * @brief One world's deformed objects.
	 *
	 * A structure is refit in place, so it has to be whole before the first refit. Until the GPU finished a run that built it, every run
	 * builds it anew and sends its address again: any of them may be let go before it executes.
	 */
	class Bodies
	{
	public:
		/** @brief a_most: what the pages may ever take. */
		explicit Bodies(std::uint64_t a_most);

		/** @brief What new pages have to fit. Pages that are there stay. */
		void SetLimit(std::uint64_t a_limit) { limit = a_limit; }

		void Add(std::uint32_t a_index, std::shared_ptr<const Geometry> a_geometry);
		/** @brief Hands over what the object has, to free once the GPU is done with it. */
		void Remove(std::uint32_t a_index, std::vector<Structure>& a_structures, std::vector<Arena::Range>& a_positions);
		/** @brief How far a geometry's object is, as last measured. */
		void SetDistances(const std::function<float(std::uint32_t)>& a_distanceOf);

		/** @brief Takes the structures of the rigid trees farther than a_reach away. Hands them over like Remove. Whether there were any. */
		bool LetRest(const Scene& a_scene, float a_reach, std::vector<Structure>& a_structures, std::vector<Arena::Range>& a_positions, std::map<std::uint32_t, std::uint64_t>& a_addresses);

		/** @brief Gives a_run its dispatches and builds, those without a structure first, then the nearest, and a_addresses the new addresses. */
		void Plan(const BodyFrame& a_frame, const std::shared_ptr<Run>& a_run, std::map<std::uint32_t, std::uint64_t>& a_addresses);

		/**
		 * @brief Takes the farthest structures away for the nearest object that found no room in the last Plan. Hands them over like Remove. Only
		 * a nearer object replaces one, and none farther than the one that waits gets room before it, so this comes to an end.
		 */
		bool MakeRoom(std::vector<Structure>& a_structures, std::vector<Arena::Range>& a_positions, std::map<std::uint32_t, std::uint64_t>& a_addresses);

		/** @brief Whether the distances matter: there are rigid trees, or the last run left some in an older pose, or without a structure. */
		bool FollowDistances() const { return rigidTrees || census.late || census.noRoom; }
		std::uint64_t PageBytes() const { return structures.Bytes() + positions.Bytes(); }
		BodyCensus TakeCensus() const;

	private:
		struct Body
		{
			std::shared_ptr<const Geometry> geometry;
			std::shared_ptr<const Skin> skin;  // as the last Plan had it
			Arena::Range positions;
			Structure structure;
			RenderGraph::BufferRef positionsRef;
			std::uint64_t buildScratch = 0, updateScratch = 0;
			std::vector<PartRow> parts;           // as they were last sent
			std::shared_ptr<const Run> evidence;  // the run whose build is waited for
			bool proven = false;                  // one was finished
			bool refused = false;                 // the driver gives no size for it, or it does not fit the scratch memory or the pages
			std::uint32_t built = 0;              // the last run that built it anew
			float distance = FLT_MAX;
			bool resting = false;                   // a rigid tree the wind does not reach
			bool still = false;                     // LOD land that has the pose for lowered: a run that made it was finished
			std::array<float, 4> lowered{};         // what the newest runs pose LOD land for
			std::shared_ptr<const Run> stillAfter;  // the first of them
		};

		/** @brief Makes a body's positions and structure. False when there is no room. */
		bool Make(const BodyFrame& a_frame, Body& a_body);
		void SendParts(const BodyFrame& a_frame, Body& a_body);
		/** @brief What the GPU finished of a body's, and whether it has the pose LOD land needs now. */
		static void Follow(const BodyFrame& a_frame, Body& a_body);

		std::uint64_t most = 0, limit = 0;
		Arena structures, positions;
		std::map<std::uint32_t, Body> bodies;  // by geometry index
		bool rigidTrees = false;
		const Body* waiting = nullptr;         // the nearest one the last Plan found no room for
		BodyCensus census;                     // of the last Plan
	};
}
