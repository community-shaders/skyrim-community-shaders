#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "Features/DrawcallLimitFix/Features/Portals/PortalViews.h"

#include "RE/N/NiFrustum.h"
#include "RE/N/NiTransform.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

namespace RE
{
	class BSShadowLight;
}

namespace DCLF
{
	/**
	 * @brief Which shadow lights draw, in place of CalculateActiveShadowCasterLights (0x1414cc570). Game half.
	 * The engine keeps at most four lights, the sun first, each visible and sharing a room with the camera.
	 *
	 * DCLF does the room test on its own portal walk of this frame. The engine instead tests each light's rooms as its
	 * last walk left them, so the two can differ for a light that moved.
	 * The focus-shadow flag (+0x558) persists across frames, so DCLF keeps its own copy per light.
	 *
	 * The lights are not tested against the game half's camera. The render side draws with its own camera (late look, the
	 * presentation blend), so the selection keeps candidates instead: every light that passes its own tests and the room test, up to
	 * kMaxCandidates. The lights the game camera sees come first, then the rest by how near they are to its view. Each render then
	 * keeps the candidates its drawn camera sees, at most four lights with the sun, in the engine's order (LightSet.cpp, PickLights).
	 *
	 * While Light Limit Fix's local shadow cache is on, its caster rotation orders both halves instead, so that over a few frames
	 * every light's map reaches the cache: the candidates are taken in the rotation's last published order, ahead of the lights it
	 * left out, and each render keeps the ones the rotation picks.
	 */
	class LightSelection
	{
	public:
		struct Selected
		{
			const RE::BSShadowLight* light = nullptr;
			std::uint32_t slot = 0;                  // shadowLightsAccum slot.
			std::uint32_t maskIndex = 0;             // +0x520
			Portals::ContextHold portalContext;      // An owned snapshot, never the walk's scratch.
			std::uint32_t portalContextIndex = ~0u;  // Entry in Frame::portalContexts, or ~0u without a strict context.
			std::uint32_t portalWalk = 0;            // PortalViews::LightWalk
			std::uint32_t order = 0;                 // The light's index in activeShadowLights.
			bool seen = true;                        // The game camera sees it (a candidate may be kept unseen).
		};
		/**
		 * @brief A light kept by any selection of the scene frame. When a frame selects more than once the atlas holds the contexts of
		 * every selection.
		 */
		struct FrameLight
		{
			const RE::BSShadowLight* light = nullptr;
			Portals::ContextHold portalContext;
			std::uint32_t portalContextIndex = ~0u;
			std::uint32_t portalWalk = 0;
		};
		struct Frame
		{
			std::uint32_t sceneFrame = ~0u;
			std::uint32_t selections = 0;         // Selections this frame. locals holds the last one's.
			std::vector<FrameLight> frameLights;  // In first-kept order.
			const FrameLight* LightOf(const RE::BSShadowLight* a_light) const
			{
				for (const auto& entry : frameLights)
					if (entry.light == a_light)
						return &entry;
				return nullptr;
			}
			const RE::BSShadowLight* sun = nullptr;  // Null when the sun does not draw.
			std::uint32_t sunSlots = 0;
			std::vector<Selected> locals;                 // The candidates after the sun.
			std::vector<const RE::BSShadowLight*> slots;  // shadowLightsAccum. Null marks a slot a light took but did not fill.
			std::vector<const RE::BSShadowLight*> focusHosts;
			std::uint32_t focusCount = 0;               // At most 4.
			std::vector<std::uint32_t> portalContexts;  // The camera's context, then frameLights' strict contexts.
			// CS_DCLF_STATS: the spot lights left out by the candidates' cap, with their cameras. The render side counts
			// the renders whose drawn view meets one.
			struct MissedSpot
			{
				const RE::BSShadowLight* light = nullptr;  // a key
				RE::NiTransform world;
				RE::NiFrustum frustum;
			};
			std::vector<MissedSpot> missedSpots;
			// The lights that failed their own tests or shared no room with the camera. Light Limit Fix's rotation leaves them out.
			std::vector<const RE::BSShadowLight*> refused;
			bool valid = false;
		};

		/** @brief The most lights a render keeps, with the sun: the shadow mask's four channels. */
		static constexpr std::uint32_t kMaxLights = 4;
		/** @brief The most lights a selection keeps as candidates, with the sun. */
		static constexpr std::uint32_t kMaxCandidates = 8;

		static LightSelection& Get();
		/**
		 * @brief Selects the frame's candidates. The camera updates, focus cameras, keeps and bookkeeping the engine's selection does are
		 * Features/Shadows/Native's, and lights not kept are released.
		 */
		void Select();

		/**
		 * @brief This frame's selection, or null before Select ran this frame. The render side reads
		 * the copy its light set carries (the selection its game half made), whatever a_sceneFrame.
		 */
		const Frame* Current(std::uint32_t a_sceneFrame) const;
		/** @brief At the light set: a copy of the selection's frame for the render side, or null. */
		std::shared_ptr<const Frame> CopyFrame() const { return frame.valid ? std::make_shared<const Frame>(frame) : nullptr; }

	private:
		LightSelection() = default;
		bool SharesRoomWithCamera(const RE::BSShadowLight* a_light);
		static void TellKeptLights(const Frame& a_frame);
		/** @brief The light rooms probe (CS_DCLF_PORTAL_DUMP): the engine's light rooms against DCLF's walk, logged periodically. */
		void ProbeLightRooms();
		/**
		 * @brief A shadow light the selection weighed, for the capture's portal history. The verdict is why it was
		 * kept as a candidate (seen or not by the game camera), or why not.
		 */
		struct Candidate
		{
			const RE::BSShadowLight* light = nullptr;
			const char* verdict = "";
			bool walked = false;  // the room test walked it this selection
			bool kept = false;
			std::uint32_t slot = 0;
			std::uint32_t order = 0;  // its index in activeShadowLights
		};
		/** @brief The capture's portal history: every candidate's row, and the plain strict lights whose rooms changed. */
		void NoteHistory(const std::vector<Candidate>& a_candidates);
		/** @brief The graph timeline: each shadow light's first selection in a graph. A set lookup per candidate. */
		void NoteFirstSeen(const RE::BSTArray<RE::NiPointer<RE::BSShadowLight>>& a_lights);
		struct FirstSeen
		{
			const void* graph = nullptr;
			std::unordered_set<const void*> lights;
		};
		FirstSeen firstSeen;

		Frame frame;
		// A light not walked this frame keeps its last entry.
		std::unordered_map<const RE::BSShadowLight*, PortalViews::LightRooms> lightRooms;
		std::unordered_map<const RE::BSShadowLight*, bool> roomVerdicts;
		// DCLF's copy of +0x558 per light, and last frame's focus host (0x1433dcfb8).
		std::unordered_map<const RE::BSShadowLight*, bool> focusFlags;
		const RE::BSShadowLight* lastFocusHost = nullptr;
	};
}
