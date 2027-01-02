#pragma once

// The deformed objects of the ray scene: skins, faces whose positions DCLF uploads, trees and LOD land. A run poses and refits the nearest
// ones that changed (RayPoses.h). Render thread only, but for the choice of the poses.
// A rigid tree is one only while the wind reaches it. Beyond, its instance takes the mesh it shares with others.

#include "Features/DrawcallLimitFix/Features/RayScene/RayArena.h"
#include "Features/DrawcallLimitFix/Features/RayScene/RayPoses.h"
#include "Features/DrawcallLimitFix/Features/RayScene/RayStructures.h"
#include "Features/DrawcallLimitFix/Features/TreeWind/TreeWindScene.h"

#include <array>
#include <cfloat>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <vector>

namespace DCLF::Features::RayScene
{
	struct BodyFrame
	{
		mutable rhi::Device device;
		const Resources& resources;
		const Api::CommitContext& commit;
		const Scene& scene;
		std::uint32_t completed = 0;  // the newest run the GPU is done with
		std::array<float, 3> eye{};
		TreeWind::Wind wind;
		std::array<float, 4> lowered{};  // the loaded cells' centre and half extents, which LOD land is lowered in
	};

	/**
	 * @brief One world's deformed objects. A structure is refit in place, so it has to be whole first: until the GPU finished a run that
	 * built it, every run builds it anew, since any of them may be let go before it executes.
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
		void Remove(std::uint32_t a_index, Leaving& a_leaving);
		void SetDistances(const std::function<float(std::uint32_t)>& a_distanceOf);

		/** @brief Takes the structures of the rigid trees farther than a_reach away, and hands them over like Remove. */
		void LetRest(const Scene& a_scene, float a_reach, Leaving& a_leaving, std::map<std::uint32_t, std::uint64_t>& a_addresses);

		/**
		 * @brief Makes what is missing and lists a_run's candidates, those without a structure first, then the nearest. Without room for all, the
		 * farthest go, handed over like Remove. a_addresses gets the addresses that change.
		 */
		void Plan(const BodyFrame& a_frame, const std::shared_ptr<Run>& a_run, Leaving& a_leaving, std::map<std::uint32_t, std::uint64_t>& a_addresses);

		/** @brief True with rigid trees, or when the last run left objects without a structure or their rows. */
		bool FollowDistances() const { return rigidTrees || waits; }
		std::uint64_t UsedBytes() const { return structures.Used() + positions.Used(); }
		std::uint64_t PageBytes() const { return structures.Bytes() + positions.Bytes(); }

	private:
		struct Body
		{
			std::shared_ptr<const Geometry> geometry;
			std::shared_ptr<const Skin> skin;  // as the last Plan had it
			Arena::Range positions;
			Structure structure;
			RenderGraph::BufferRef positionsRef;
			std::uint64_t buildScratch = 0, updateScratch = 0;
			std::uint64_t bytes = 0;                // of both, once known
			std::vector<PartRow> parts;             // as they were last sent
			std::shared_ptr<const Skin> partsSkin;  // what they were made from, and where its positions were
			RenderGraph::BufferRef partsPositions;
			std::shared_ptr<const Run> evidence;  // the run whose build is waited for
			bool proven = false;                  // one was finished
			bool hidden = false;                  // its address was taken back while no run built it
			std::shared_ptr<BodyPose> pose;       // made with the structure
			bool refused = false;                 // the driver gives no size for it, or it does not fit the scratch memory or the pages
			float distance = FLT_MAX;
			bool resting = false;  // a rigid tree the wind does not reach
		};

		/** @brief What the structures and positions of all may take together. */
		std::uint64_t RoomFor() const;
		/** @brief False when there is no room. */
		bool Make(const BodyFrame& a_frame, Body& a_body);
		void SendParts(const BodyFrame& a_frame, Body& a_body);
		static void Follow(const BodyFrame& a_frame, Body& a_body);
		/** @brief Hands over a body's structure and positions, to free once the GPU is done with them. */
		static void Release(Body& a_body, Leaving& a_leaving);
		static PoseCandidate CandidateOf(const BodyFrame& a_frame, const Body& a_body, const Run& a_run, RenderGraph::BufferRef a_stream);
		/** @brief Has a_run weigh the skins among its candidates that no run did yet, and takes earlier results. */
		void Weigh(const BodyFrame& a_frame, const std::shared_ptr<Run>& a_run);

		std::uint64_t most = 0, limit = 0;
		Arena structures, positions;
		std::map<std::uint32_t, Body> bodies;  // by geometry index
		bool rigidTrees = false;
		bool waits = false;                               // the last Plan left some without a structure or their rows
		std::deque<std::shared_ptr<const Run>> weighing;  // the runs that weigh skins, oldest first
	};
}
