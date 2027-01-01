#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <vector>

#include "Features/DrawcallLimitFix/Features/Portals/PortalViews.h"

#include "Features/DrawcallLimitFix/SceneRendererNames.h"

namespace RE
{
	class BSLight;
	class BSShadowLight;
}

namespace DCLF
{
	/** @brief What a selection kept. */
	struct LightSelectionFrame
	{
		struct Selected
		{
			const RE::BSShadowLight* light = nullptr;
			std::uint32_t slot = 0;           // shadowLightsAccum slot.
			std::uint32_t maskIndex = 0;      // +0x520
			std::uint32_t portalContext = 0;  // The place in strictContexts + 1, or 0 without a portal-strict walk.
			std::uint32_t portalWalk = 0;     // PortalViews::LightWalk
			std::uint32_t order = 0;          // The light's index in activeShadowLights.
		};

		std::uint32_t sceneFrame = ~0u;
		std::uint64_t serial = 0;                // Another for every selection: a frame can have more than one.
		const RE::BSShadowLight* sun = nullptr;  // Null when the sun does not draw.
		std::uint32_t sunSlots = 0;
		std::vector<Selected> locals;                 // The candidates after the sun.
		std::vector<const RE::BSShadowLight*> slots;  // shadowLightsAccum. Null marks a slot a light took but did not fill.
		std::vector<const RE::BSShadowLight*> focusHosts;
		std::vector<Portals::ContextHold> strictContexts;  // The candidates' portal-strict walks.
		// Failed their own tests or share no room with the camera. Light Limit Fix's rotation leaves them out.
		std::vector<const RE::BSShadowLight*> refused;
		bool valid = false;
	};

	/**
	 * @brief Which shadow lights draw, in place of CalculateActiveShadowCasterLights (AE 107137). Game half.
	 *
	 * The engine keeps at most four lights, the sun first, each visible and sharing a room with the camera by its last portal walk. This
	 * walks the portals itself, and doesn't test against the game half's camera, because a render draws with its own (late look, the
	 * presentation blend). It keeps up to LocalShadowCandidates::kMax lights that pass their own tests and the room test: the ones the
	 * game camera sees first, then the rest by how near they are to its view. Each render then picks from them (LightSet.cpp, PickLights).
	 *
	 * While Light Limit Fix's local shadow cache is on, its caster rotation orders both steps, so that every light's map reaches the cache
	 * over a few frames.
	 */
	class LightSelection
	{
	public:
		using Frame = LightSelectionFrame;
		using Selected = Frame::Selected;

		/** @brief The most lights a render keeps, with the sun: the shadow mask's four channels. */
		static constexpr std::uint32_t kMaxLights = 4;

		static LightSelection& Get();
		/** @brief Selects the frame's candidates and releases the other lights. The engine's per-light bookkeeping is in Features/Shadows/Native. */
		void Select();

		/** @brief This frame's selection, or null before Select ran. The render side reads its light set's copy. */
		const Frame* Current(std::uint32_t a_sceneFrame) const;
		/** @brief A copy of the selection's frame for the render side, or null. */
		std::shared_ptr<const Frame> CopyFrame() const { return frame.valid ? std::make_shared<const Frame>(frame) : nullptr; }

		/**
		 * @brief After Select: the rooms the walk of a kept portal-strict light reached, empty for any other light. They can be more than the
		 * engine's list (BSLight::rooms), which follows the light's radius of the moment.
		 */
		std::span<const void* const> StrictRooms(const RE::BSLight* a_light) const;

	private:
		LightSelection() = default;
		bool SharesRoomWithCamera(const RE::BSShadowLight* a_light);
		/** @brief A shadow light the selection weighed, for a capture. The verdict says why it was kept or not. */
		struct Candidate
		{
			const RE::BSShadowLight* light = nullptr;
			const char* verdict = "";
			bool walked = false;  // the room test walked it this selection
			bool kept = false;
			std::uint32_t slot = 0;
			std::uint32_t order = 0;  // its index in activeShadowLights
		};
		/** @brief Notes every candidate and the plain strict lights whose rooms changed, for a capture (LightSelectionNotes.cpp). */
		void NoteHistory(const std::vector<Candidate>& a_candidates);

		Frame frame;
		// A light not walked this frame keeps its last entry.
		std::unordered_map<const RE::BSShadowLight*, PortalViews::LightRooms> lightRooms;
		// DCLF's copy of +0x558 per light, and last frame's focus host (AE 415267).
		std::unordered_map<const RE::BSShadowLight*, bool> focusFlags;
		const RE::BSShadowLight* lastFocusHost = nullptr;
	};
}
