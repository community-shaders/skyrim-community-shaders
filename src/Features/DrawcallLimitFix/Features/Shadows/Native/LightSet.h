#pragma once

// The shadow light set (render-thread roadmap, phase 7 item 2; notes in docs/development/plans/snap7-lights.md). What the shadow maps,
// the shadow masks and the lens flares read of the frame's kept shadow lights, as values. Native's caster selection makes it on the
// game side, right after it keeps the lights: it does the shadow maps' bookkeeping there (each descriptor's target, slice and light
// transform, which the light's Render did inside the shadow maps), copies what the render side needs, then gives the lights' maps back
// (the masks' loop did that after its draws). The render half adopts the set and reads only it: no shadow light, light camera or
// selection global is read while recording. The engine's shadow light objects stay the selection's working storage on the game side
// (its camera ports keep the sun's smoothing and the accumulators there). The set holds no references: a reference would change the
// engine's own lifetime tests (the queued lights' orphan sweep, the sun light's teardown at a cell change), so lights are keys only.

#include <array>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

#include "RE/N/NiFrustum.h"
#include "RE/N/NiPoint3.h"
#include "RE/N/NiTransform.h"

namespace RE
{
	class BSLensFlareRenderData;
	class BSShaderAccumulator;
	class BSShadowLight;
	class ShadowSceneNode;
}

namespace DCLF
{
	class ShadowViews;
}

namespace DCLF::Features::Shadows::Sun
{
	struct SunFrame;
}

namespace DCLF::Features::Shadows::Local
{
	struct LightFrame;
	struct FocusFrame;
}

namespace DCLF::Features::Shadows::Native
{
	enum class LightKind : std::uint8_t
	{
		Directional,
		Frustum,
		Parabolic,
	};

	/** @brief a_light's class: directional, paraboloid, else frustum. */
	LightKind LightKindOf(const RE::BSShadowLight& a_light);

	/** @brief A descriptor's values once the shadow maps' bookkeeping ran: its depth target (-1 for none), slice and light transform. */
	struct MapValues
	{
		std::int32_t target = -1;
		std::uint32_t slice = 0;
		std::array<float, 16> lightTransform{};
		bool culls = false;  // a culling process and the descriptor enabled: DCLF culls its casters into the view
	};

	/** @brief One RenderShadowmap call of the light's Render, in its order: the view DCLF draws, and where it draws it. */
	struct MapDraw
	{
		std::uint32_t view = ~0u;         // DCLF's shadow view (ShadowViews)
		std::uint32_t mode = 0;           // the accumulator's render mode
		std::array<float, 2> parabola{};  // a paraboloid's radius and side
		std::int32_t target = -1;         // the depth target and slice the draw clears when clear is set
		std::uint32_t slice = 0;
		bool clear = false;
	};

	/** @brief What the light's last draw leaves for the world's later passes: SetCameraData's inputs, the accumulator and render mode. */
	struct LeftState
	{
		RE::NiPoint3 eye;
		std::array<float, 3> dir{}, up{}, right{};
		RE::NiFrustum frustum;
		const RE::BSShaderAccumulator* accumulator = nullptr;  // written into the current accumulator global, never read
		std::uint32_t mode = 0;
	};

	/** @brief A kept shadow light, as values. */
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
		// The NiLight's values.
		bool hasNiLight = false;
		bool hidden = false;
		std::array<float, 3> position{};
		std::array<float, 3> diffuse{};
		float radius = 0.0f;
		float fade = 0.0f;
		float lodDimmer = 0.0f;
		std::vector<MapValues> descriptors;  // shadowmapDescriptors, in order
		// focusShadowmapDescriptors, one per focus target, while the light draws focus shadows. The masks project with their transforms.
		std::vector<MapValues> focus;
		// The shadow maps: whether DCLF draws the light (0) or why not (ShadowMapsNative's reasons), its draws and the state they leave.
		std::uint8_t verdict = 0;
		bool coverageLeft = false;  // the game half's verdict: the render side still checks its views' coverage
		std::vector<MapDraw> draws;
		LeftState left;
		const RE::BSLensFlareRenderData* lensFlare = nullptr;  // set when the light has a lens flare and lens flares are on
		// Native's game half, for the render side's pick (LightSet::candidates): the light's index in activeShadowLights, and a frustum
		// light's camera, which the drawn camera's frustum is tested against.
		std::uint32_t order = 0;
		bool hasCamera = false;
		RE::NiTransform cameraWorld;
		RE::NiFrustum cameraFrustum;
	};

	/** @brief The shadow settings the masks read. */
	struct MaskSettings
	{
		std::uint32_t filterMode = 0, filterBits = 0;
		bool sceneShadows = false;
		bool focusTargets = false;  // FUN_1414cec50: the scene's shadows on and a focus target listed
		// The focus targets' count and each one's FocusShadowFadeParam (SetupTechnique, AE 0x1414fa160): 1 near, fading to 0 by distance.
		std::uint32_t focusCount = 0;
		std::array<float, 4> focusFade{};
		float poisson = 0.0f, resolution = 1.0f, farParam = 0.0f, biasScale = 0.0f, sunBiasScale = 0.0f, secondBiasScale = 0.0f;
	};

	/** @brief The scene node's sun light (sunShadowDirLight): the cascades' count and split distances the cascaded mask reads. */
	struct SunSplits
	{
		const RE::BSShadowLight* light = nullptr;  // a key
		std::uint32_t maps = 0;
		std::array<float, 3> start{}, end{};
		// The sun's descriptors after the maps' bookkeeping, kept or not (CaptureSet only): Deferred's cascade record reads them.
		std::vector<MapValues> descriptors;
		// Native's render side: which cascades' boxes the refit to the drawn camera moved, and their light transforms as the game
		// half made them (the sun trace's reference).
		std::array<bool, 3> refit{};
		std::array<std::array<float, 16>, 3> fitted{};
	};

	/**
	 * @brief What the sun's camera update was given and what it left, read on the game side right after it (the sun trace's record;
	 * SunWatch.cpp). The cascades are fitted to this view camera; the frame is drawn with the render side's.
	 */
	struct SunFit
	{
		bool valid = false;
		std::uint64_t serial = 0;  // counts the game half's sun updates
		// The view camera the cascades cover: its place, its axes (forward, up, right) and its frustum.
		std::array<float, 3> eye{}, lastEye{}, dir{}, up{}, right{};
		RE::NiFrustum frustum{};
		// The light's direction, the smoothed direction the cameras took, and the smoothing's state.
		std::array<float, 3> lightDir{}, sunDir{};
		float sunUpdate = 0.0f;
		std::uint32_t sunUpdateMode = 0;
		float viewShadowDistance = 0.0f;
		struct Cascade
		{
			std::array<float, 3> eye{};  // the cascade camera's place
			RE::NiFrustum frustum{};
			std::array<std::int32_t, 4> port{};  // the descriptor's: left, right, top, bottom
			float unitsPerTexel = 0.0f;
		};
		std::array<Cascade, 3> cascades{};
	};

	/**
	 * @brief What the caster selection left for the render side, as copies made at the end of the game half: DCLF's shadow view
	 * list (no coverage), the selection's frame, and the shadow cameras' boards. The render half reads these instead of the
	 * selection's working storage, which the next game half rewrites.
	 */
	struct CasterBoards
	{
		std::shared_ptr<const ShadowViews> views;
		std::shared_ptr<const void> selection;  // LightSelection::Frame
		std::shared_ptr<const Sun::SunFrame> sun;
		std::shared_ptr<const Local::LightFrame> lights;
		std::shared_ptr<const Local::FocusFrame> focus;
	};

	/** @brief The frame's kept shadow lights, in shadowLightsAccum's walk (each light once, in slot order), with the masks' settings. */
	struct LightSet
	{
		std::vector<ShadowLight> lights;
		SunSplits sun;
		MaskSettings mask;
		CasterBoards boards;  // native's game half only
		SunFit fit;           // native's game half, while the sun trace is on
		// Native's game half: lights holds the selection's candidates, and each render keeps those its drawn camera sees (AdoptSet).
		bool candidates = false;
		std::uint32_t freeSlices = 0;  // kSHADOWMAPS's slices free for the local lights, a bit each

		/** @brief The light a_light keys, or null. */
		const ShadowLight* Find(const RE::BSShadowLight* a_light) const;
	};

	/** @brief Whether the sun trace runs (a capture's session or CS_DCLF_SHADOW_TRACE=1; SunWatch.cpp). Any thread. */
	bool SunTraceActive();

	/**
	 * @brief The sun trace, render side at the end of the shadow maps: keeps the values of the views the frame captured, for the
	 * row the world masks write.
	 */
	void TraceSunMaps();

	/** @brief a_light's values (no maps' bookkeeping): for a scene drawn where it is read (a menu scene, guest). */
	ShadowLight ReadLight(const RE::BSShadowLight& a_light);

	/** @brief a_light's shadowmapDescriptors' values, in order, read now (ReadLight's descriptors). */
	std::vector<MapValues> ReadDescriptors(const RE::BSShadowLight& a_light);

	/** @brief The lights of a_node's shadowLightsAccum walk, read where they are drawn (ReadLight). */
	std::vector<ShadowLight> ReadLights(const RE::ShadowSceneNode* a_node);

	/** @brief The masks' settings, read now. */
	MaskSettings ReadMaskSettings();

	/** @brief a_sun's cascade values, read now. Null gives none. */
	SunSplits ReadSun(const RE::BSShadowLight* a_sun);

	/**
	 * @brief Game side, native, once the caster selection kept its lights and DCLF listed their views: each light's shadow maps'
	 * bookkeeping (ShadowMapsNative), the set, then each light's maps given back (CS's port of ReturnShadowmaps, which the masks' loop
	 * ran after its draws). The render half reads the set with LastSet.
	 */
	void CaptureSet();

	/** @brief Game side: CaptureSet's result, which LastSet hands out until the next. */
	void MadeSet(std::shared_ptr<const LightSet> a_set);

	/** @brief The set CaptureSet made last, for the render half. Null before any. */
	std::shared_ptr<const LightSet> LastSet();

	/**
	 * @brief Render side, at the render half's start: the set this frame draws. With the game half's boards it is drawn with the render
	 * frame's camera (Snapshot::FrameCamera::View): the sun's cascades refitted to it, and of a set of candidates the lights it sees.
	 */
	void AdoptSet(std::shared_ptr<const LightSet> a_set);

	/**
	 * @brief Render side, after the shadow maps drew, while a capture records: the render pick's candidates (PickLights), each picked
	 * or not with its reason and whether its maps drew, to the portal history as "render pick". Nothing when this render did not pick.
	 */
	void NotePicks();

	/** @brief Render side: the adopted set, or null (guest; before the first native world frame). */
	const LightSet* RenderSet();

	/**
	 * @brief The adopted set's boards when the calling thread owns rendering and is not inside native's game half (which writes the
	 * working storage), and the set has them. Null otherwise: the caller reads the working storage, as guest does.
	 */
	const CasterBoards* AdoptedBoards();
}
