#pragma once

// The frame's kept shadow lights as values, for the shadow maps, the shadow masks and the lens flares. The game side makes the set right
// after the caster selection. The render half adopts it and reads no shadow light, light camera or selection global. The set holds no
// references, since one would change the engine's own lifetime tests (the queued lights' orphan sweep, the sun light's teardown at a
// cell change), so its lights are keys only.

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <vector>

#include "EnginePorts/ImageSpace/LensFlareData.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "RE/N/NiFrustum.h"
#include "RE/N/NiPoint3.h"
#include "RE/N/NiTransform.h"
#include "SceneRenderer/Handoff/ShadowView.h"

namespace RE
{
	class BSShadowLight;
	class NiAVObject;
	class ShadowSceneNode;
}

namespace DCLF
{
	struct LightSelectionFrame;
}

namespace DCLF::Features::Shadows::Sun
{
	struct SunFrame;
}

namespace DCLF::Features::Shadows::Native
{
	using LightKind = SceneRenderer::ShadowView::Kind;

	LightKind LightKindOf(const RE::BSShadowLight& a_light);

	/** @brief A descriptor's values once the shadow maps' bookkeeping ran. A target of -1 is none. */
	struct MapValues
	{
		std::int32_t target = -1;
		std::uint32_t slice = 0;
		std::array<float, 16> lightTransform{};
		bool culls = false;  // a culling process and the descriptor enabled: DCLF culls its casters into the view
	};

	struct ShadowLight
	{
		const RE::BSShadowLight* light = nullptr;  // a key: the render side never reads through it
		LightKind kind = LightKind::Frustum;
		bool omni = false;
		std::uint32_t maps = 0;  // shadowMapCount
		std::uint32_t maskIndex = 0xFF;
		bool drawFocusShadows = false;
		bool farFlag = false;  // +0x63: the mask's ShadowLightParam.z takes the far value
		bool affectsLand = false;
		float biasScale = 0.0f;
		float spotFalloff = 0.0f;  // a frustum light's (+0x568)
		bool hasNiLight = false;
		bool hidden = false;
		std::array<float, 3> position{};
		std::array<float, 3> diffuse{};
		float radius = 0.0f;
		float fade = 0.0f;
		float lodDimmer = 0.0f;
		std::vector<MapValues> descriptors;  // shadowmapDescriptors, in order
		// focusShadowmapDescriptors, one per focus target, while the light draws focus shadows.
		std::vector<MapValues> focus;
		const char* missing = nullptr;                                            // what the light lacks for its maps, or null
		std::vector<SceneRenderer::ShadowView> views;                             // one per RenderShadowmap call of the light's Render, in its order
		std::optional<RenderGraph::Engine::ImageSpace::LensFlareData> lensFlare;  // set when the light has a lens flare and lens flares are on
		std::uint32_t portalContext = 0;                                          // the place in the selection's strictContexts + 1, or 0 without a portal-strict walk
		bool focusHost = false;                                                   // its views include the focus shadows
		// For the render side's pick (PickLights): the index in activeShadowLights, and a frustum light's camera.
		std::uint32_t order = 0;
		bool hasCamera = false;
		RE::NiTransform cameraWorld;
		RE::NiFrustum cameraFrustum;
	};

	struct MaskSettings
	{
		std::uint32_t filterMode = 0, filterBits = 0;
		bool sceneShadows = false;
		bool focusTargets = false;  // AE 107156: the scene's shadows on and a focus target listed
		// Each focus target's FocusShadowFadeParam (SetupTechnique, AE 107759): 1 near, 0 at the far distance and negative past it.
		std::uint32_t focusCount = 0;
		std::array<float, 4> focusFade{};
		float poisson = 0.0f, resolution = 1.0f, farParam = 0.0f, biasScale = 0.0f, sunBiasScale = 0.0f, secondBiasScale = 0.0f;
	};

	/** @brief The scene node's sun light (sunShadowDirLight): the cascades' count and split distances. */
	struct SunSplits
	{
		const RE::BSShadowLight* light = nullptr;  // a key
		std::uint32_t maps = 0;
		std::array<float, 3> start{}, end{};
		// After the maps' bookkeeping, kept or not (CaptureSet only), for Deferred's cascade record.
		std::vector<MapValues> descriptors;
	};

	/**
	 * @brief The frame's shadow lights, each once in slot order. The game half's set holds the selection's candidates, an adopted one those its
	 * drawn camera sees.
	 */
	struct LightSet
	{
		std::uint32_t sceneFrame = ~0u;
		std::vector<ShadowLight> lights;
		SunSplits sun;
		std::shared_ptr<const Sun::SunFrame> sunFit;  // an adopted set's is fitted to the drawn camera
		MaskSettings mask;
		std::shared_ptr<const LightSelectionFrame> selection;  // as the game half made it, or null without one
		std::uint32_t freeSlices = 0;                          // kSHADOWMAPS's slices free for the local lights, a bit each
		std::uint32_t focusTargetCount = 0;
		std::array<const RE::NiAVObject*, 4> focusTargets{};  // keys, by focus descriptor

		const ShadowLight* Find(const RE::BSShadowLight* a_light) const;
	};

	/** @brief a_light's values, read now. */
	ShadowLight ReadLight(const RE::BSShadowLight& a_light);

	std::vector<MapValues> ReadDescriptors(const RE::BSShadowLight& a_light);

	/** @brief The lights of a_node's shadowLightsAccum walk, read now. */
	std::vector<ShadowLight> ReadLights(const RE::ShadowSceneNode* a_node);

	MaskSettings ReadMaskSettings();

	/** @brief Null gives none. */
	SunSplits ReadSun(const RE::BSShadowLight* a_sun);

	/**
	 * @brief Game side, once the caster selection kept its lights: does each light's shadow map bookkeeping (ShadowMapsNative), makes the
	 * set, then gives each light's maps back.
	 */
	void CaptureSet();

	/** @brief Sets what LastSet returns. Game side. */
	void MadeSet(std::shared_ptr<const LightSet> a_set);

	/** @brief The set CaptureSet made last, or null. */
	std::shared_ptr<const LightSet> LastSet();

	/**
	 * @brief Takes the set this frame draws. Render side, at the render half's start. The sun's cascades are fitted to the render frame's
	 * camera (Snapshot::FrameCamera::View), and only the candidates it sees stay.
	 */
	void AdoptSet(std::shared_ptr<const LightSet> a_set);

	/** @brief While a capture records, notes this render's pick and which maps drew. Render side, after the shadow maps. */
	void NotePicks();

	/** @brief The adopted set, or null before the first world frame. Render side. */
	const LightSet* RenderSet();

	/**
	 * @brief Whether this frame's submitted shadow epoch draws the first map of a_light, a local light of the adopted set. That map is its
	 * descriptors[0]: the focus views come after a light's own. Until then the map's slice holds no depth of the light. Render side, after
	 * the shadow maps.
	 */
	bool DrewLocalMap(const ShadowLight& a_light);

	/** @brief Whether this frame's submitted shadow epoch drew the sun's cascades into kSHADOWMAPS_ESRAM. Render side, after the shadow maps. */
	bool DrewSunMaps();
}
