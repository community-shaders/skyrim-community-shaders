#pragma once

// The engine's portal and occluder walk (AE 13408, Traverse AE 106378) on a copy of the graph, for the main camera or a shadow light.

#include "Features/DrawcallLimitFix/Features/Portals/PortalContext.h"
#include "Features/DrawcallLimitFix/Features/Portals/PortalGraph.h"
#include "Features/DrawcallLimitFix/Features/Portals/PortalProgramModel.h"
#include "Features/DrawcallLimitFix/Features/Portals/PortalShapes.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <format>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>

namespace DCLF
{
	/**
	 * @brief One walk's state, with DCLF's own copy of the engine's shape scratch. One compound-frustum program per visible room, one for
	 * unbound space, and one per portal shared node after the rooms' (EncodeMain). It depends only on the graph's copy, its edge flags and the
	 * camera, and reads no engine object. One thread at a time.
	 */
	class PortalWalk
	{
	public:
		using PlaneSet = PortalModel::PlaneSet;
		using Program = PortalModel::Program;
		using EdgeFlags = Portals::GraphCopy::EdgeFlags;

		struct Frame
		{
			bool visibleUnbound = false;                        // a walk reached unbound space
			Program unbound;                                    // the portal-graph entry's own (+0x68): unbound space
			std::vector<const void*> roomKeys;                  // the visibility map's rooms, as inserted
			std::vector<Program> rooms;                         // by roomKeys
			std::vector<const void*> accumulated;               // rooms the walk popped (multiBoundRoomAccumList), in order
			ankerl::unordered_dense::set<const void*> crossed;  // the crossed portals' shared nodes
			std::array<float, 3> nearPoint{};                   // the main walk's: the camera's near-plane centre
			const void* cameraRoom = nullptr;                   // the camera's room, or the light's (RunMain, RunLight), null in unbound space
			// By the graph's shared nodes: each frustum, and whether a popped room has the node's portal. EncodeMain's.
			std::vector<Program> shared;
			std::vector<std::uint8_t> sharedReached;
		};
		/** @brief A light's view, BSParabolicCullingProcess's test (TestBaseVisibility3, AE 108606). */
		struct Sphere
		{
			PortalShapes::V centre;
			float radius = 0.0f;
			std::array<float, 4> plane{};  // through the light, along its camera's forward (AE 108602)
			bool bothSides = false;        // +0x30200 set
		};

		PortalWalk() = default;
		PortalWalk(const PortalWalk&) = delete;
		PortalWalk& operator=(const PortalWalk&) = delete;

		/**
		 * @brief The main walk on a_graph, which must outlive the walk's use, from an NiCamera's bytes and the copy's edge flags. a_cameraRoom is
		 * the camera's room so far, or null: as the engine's (AE 13408), the walk starts there alone while that room holds the near-plane centre.
		 */
		void RunMain(const Portals::GraphCopy& a_graph, const std::byte* a_camera, const void* a_cameraRoom);
		/**
		 * @brief A portal-strict light's walk on RunMain's graph, from its camera's bytes and a_edgeFlags. After RunMain. a_lightRoom is the light's
		 * room so far, or null: where rooms overlap, the walk starts there before the others.
		 */
		void RunLight(const std::byte* a_camera, const Sphere& a_sphere, const EdgeFlags& a_edgeFlags, const void* a_lightRoom);
		/** @brief The last run's. */
		const Frame& Current() const { return frame; }
		/** @brief The edge flags as the last run left them. The walk no longer has them. */
		EdgeFlags TakeEdgeFlags() { return std::move(edgeFlags); }
		/**
		 * @brief The main walk's programs as PortalPrograms.h lays them out, with the shared nodes' and the always-render program after the rooms'.
		 * a_shared is the context's sharedPrograms.
		 */
		void EncodeMain(const Portals::RoomIndex& a_shared, std::vector<std::uint32_t>& a_words);
		/** @brief A light's walk's programs: unbound space's and the rooms'. */
		void EncodeLight(std::vector<std::uint32_t>& a_words) const { Encode(a_words, false); }
		/**
		 * @brief The main walk of a_context's copy written out, step by step, with the graph and every program (Diagnostics/PortalWalkText.cpp).
		 * a_drawn is the words a frame drew with, to compare. Any thread.
		 */
		static std::string Text(const Portals::Context& a_context, const std::byte* a_camera, std::span<const std::uint32_t> a_drawn, std::span<const std::string> a_roomNames);

	private:
		using Vec3 = PortalShapes::V;
		using Quad = std::array<Vec3, 4>;
		using Flags = std::array<std::uint8_t, 4>;
		/** @brief The engine's scratch on an occlusion box while its state is 1. */
		struct BoxScratch
		{
			PlaneSet set[2];
			std::array<std::uint32_t, 8> hull{};
			std::uint32_t hullCount = 0;
			std::array<std::int32_t, 6> face{ -1, -1, -1, -1, -1, -1 };
		};
		struct Camera
		{
			const std::byte* camera = nullptr;  // the NiCamera
			Vec3 eye;
			PlaneSet view;      // NiCullingProcess::SetFrustum's planes
			PlaneSet relative;  // AE 76165's camera-relative copy (box refinement)
		};

		void Walk(const void* a_startRoom, bool a_isFirst);
		/** @brief Forgets the last run's rooms and crossed portals. */
		void Clear();
		/** @brief Copies an NiCamera's bytes. Returns the near plane's centre, where a walk starts. */
		std::array<float, 3> SetCamera(const std::byte* a_camera);
		/** @brief The shared nodes' frustums for the popped rooms' portals. After the walks. */
		void BuildShared(const Portals::RoomIndex& a_programs);
		void BuildRoom(const void* a_room, std::uint32_t a_parent, bool a_parentUnbound, const void* a_portal);
		void BuildUnbound(std::uint32_t a_parent, bool a_parentUnbound, const void* a_portal);
		Program& ProgramAt(std::uint32_t a_index, bool a_unbound) { return a_unbound ? frame.unbound : frame.rooms[a_index]; }
		/** @brief Null when the walk did not reach a_room. */
		const Program* RoomProgram(const void* a_room) const;
		std::int32_t FindRoom(const void* a_room) const;
		std::uint32_t AddRoom(const void* a_room);
		void Encode(std::vector<std::uint32_t>& a_words, bool a_main) const;

		void Reset(Program& a_program) const;
		void CopyMasked(Program& a_out, const Program& a_parent, const void* a_portal);
		void AddPortal(Program& a_program, const void* a_portal);
		void AddOccluderTop(Program& a_program, const void* a_occluder, bool& a_needOpen);
		void AddOccluderRoom(Program& a_program, const void* a_occluder, const Program* a_parent);
		/** @brief AddOccluderRoom for each occluder of a room, or of the graph for unbound space. */
		void AddOccluders(Program& a_program, const void* a_owner, std::size_t a_head, const Program* a_parent);
		/** @brief Another path to a space already reached: its whole parent (no operator limit, no masking), portal and occluders ORed in. */
		void OrPath(Program& a_program, const Program& a_parent, const void* a_owner, std::size_t a_occluders, const void* a_portal);
		bool AddBox(Program& a_program, const void* a_box);
		void AddPlane(Program& a_program, const void* a_plane);
		Quad Corners(const void* a_quad) const;

		// The graph's objects are keys. Their bytes and lists are the copy's.
		const Portals::GraphCopy* graph = nullptr;
		const std::byte* Obj(const void* a_object) const { return graph->Bytes(a_object); }
		template <class F>
		void Each(const void* a_owner, std::size_t a_head, F&& a_each) const
		{
			for (const void* item : graph->List(a_owner, a_head))
				a_each(item);
		}
		/** @brief A multibound shape's WithinFrustum (vfunc 0x29), or with a_completely its CompletelyWithinFrustum (0x2A). */
		bool ShapeWithin(const void* a_shape, const PlaneSet& a_set, bool a_completely) const;
		bool SphereSees(const Sphere& a_sphere, const void* a_portal) const;
		PlaneSet PortalPlanes(const void* a_quad, const Vec3& a_eye);
		bool TestQuadProgram(const Program& a_program, const void* a_quad);
		bool TestShapeProgram(const Program& a_program, const void* a_shape) const;
		static bool QuadVsSet(const PlaneSet& a_set, const Quad& a_quad, Flags& a_flags);
		static bool AllCornersInside(const Quad& a_quad, const PlaneSet& a_set);
		bool PortalVsSetEdges(const void* a_portal, const PlaneSet& a_set);
		bool WithinFrustumDistFirst(const void* a_quad, const PlaneSet& a_planes, const Vec3& a_eye);
		bool PlaneJudged(const void* a_plane);
		bool BoxInView(const void* a_box) const;
		bool BoxSilhouette(const void* a_box, BoxScratch& a_scratch);
		bool BoxRefine(const void* a_box, BoxScratch& a_scratch) const;

		// Text's steps, null in every other walk.
		std::vector<std::string>* notes = nullptr;
		template <class... A>
		void Note(std::format_string<A...> a_format, A&&... a_args)
		{
			if (notes)
				notes->push_back(std::format(a_format, std::forward<A>(a_args)...));
		}
		/** @brief "room i" (its index in the graph's list), or "unbound". */
		std::string SpaceName(const void* a_room) const;

		Frame frame;
		Camera camera;
		std::array<std::byte, 0x188> cameraBytes{};  // camera.camera
		const Sphere* sphere = nullptr;              // set during a light's walk
		// The engine's shape scratch. States are 0 untested, 1 accepted, 2 rejected, reset before each main walk (AE 13409).
		EdgeFlags edgeFlags;
		ankerl::unordered_dense::map<const void*, std::uint32_t> states;
		ankerl::unordered_dense::map<const void*, BoxScratch> boxes;
		Program temp;  // the engine's temp frustum (AE 414665)
	};
}
