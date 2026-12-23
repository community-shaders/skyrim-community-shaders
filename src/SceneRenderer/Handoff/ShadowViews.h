#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include <ankerl/unordered_dense.h>

namespace RE
{
	class BSGeometry;
	class BSShaderProperty;
	class BSShadowLight;
	class BSShaderAccumulator;
}

namespace SceneRenderer::SceneCapture
{
	struct LeafView;
}

namespace SceneRenderer
{
	/**
	 * @brief Why the engine would draw no shadow-map pass for an object, from GetRenderPasses_ShadowMapOrMask. None means a caster.
	 * It must never reject a caster the engine registers.
	 */
	enum class ShadowReject : std::uint8_t
	{
		None,
		NotLighting,  // the rule is that property's
		DeclZero,
		Faded,  // material->materialAlpha < 1. The fade node's share is the GPU's
		Refraction,  // kTempRefraction (2) or kRefraction (15)
		AlphaBlended,  // outside the decal exception
		// A decal (kDecal 26, kDynamicDecal 27) outside the one exception: kZBufferWrite (32), bit 18 and alpha blending.
		// The sun's and spot lights' accumulators drop it in FUN_1414b2a60 before asking for a pass.
		DecalNoZWrite,
		NoCastShadows,  // kCastShadows clear. ShadowCasterFlagFix keeps it out of every shadow map
		// A caster drawn only in the volumetric lighting copy. ShadowCasterReject no longer returns it, since ShadowCasterFlagFix drops non-casters.
		VolumetricOnly,
		// A DecalNoZWrite decal without bit 18. By FUN_1414b2a60 a paraboloid light would cast it, but it was never seen to.
		// Features/Shadows/Local reports one if a scene ever registers it.
		DecalPointLight,
		// A multi-index shape's layer. The shadow modes register the main property's passes alone (FUN_1414b2a60).
		Layer,
		// Object and terrain LOD. No shadow cull reaches the LOD root, and no shadow mode registers either.
		Lod,
		Count
	};
	const char* ShadowRejectName(ShadowReject a_reason);

	/** @brief Object LOD: a BSSubIndexTriShape whose Lighting property has the LOD object flags. */
	inline bool IsLodObject(std::uint64_t a_flags, std::uint8_t a_type)
	{
		using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
		return a_type == static_cast<std::uint8_t>(RE::BSGeometry::Type::kSubIndexTriShape) &&
		       (a_flags & (static_cast<std::uint64_t>(Flag::kLODObjects) | static_cast<std::uint64_t>(Flag::kHDLODObjects)));
	}
	inline bool IsLodObject(const RE::BSLightingShaderProperty& a_property, const RE::BSGeometry& a_geometry)
	{
		return IsLodObject(a_property.flags.underlying(), static_cast<std::uint8_t>(const_cast<RE::BSGeometry&>(a_geometry).GetType().get()));
	}

	/**
	 * @brief The previous transform BSLightingShader::SetupGeometry (0x1414dd040) draws with. LOD techniques use the current one with
	 * the previous posAdjust. A placed terrain LOD chunk keeps the previousWorld it was loaded with, the origin, for good.
	 */
	inline const RE::NiTransform& DrawnPreviousWorld(const RE::BSGeometry& a_geometry);

	/** @brief Terrain LOD: a BSTriShape whose Lighting property has the LOD landscape flag. */
	inline bool IsLodLand(std::uint64_t a_flags, std::uint8_t a_type)
	{
		using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
		return a_type == static_cast<std::uint8_t>(RE::BSGeometry::Type::kTriShape) && (a_flags & static_cast<std::uint64_t>(Flag::kLODLandscape));
	}
	inline bool IsLodLand(const RE::BSLightingShaderProperty& a_property, const RE::BSGeometry& a_geometry)
	{
		return IsLodLand(a_property.flags.underlying(), static_cast<std::uint8_t>(const_cast<RE::BSGeometry&>(a_geometry).GetType().get()));
	}

	inline const RE::NiTransform& DrawnPreviousWorld(const RE::BSGeometry& a_geometry)
	{
		const auto* lighting = netimmerse_cast<const RE::BSLightingShaderProperty*>(a_geometry.GetGeometryRuntimeData().shaderProperty.get());
		return lighting && (IsLodObject(*lighting, a_geometry) || IsLodLand(*lighting, a_geometry)) ? a_geometry.world : a_geometry.previousWorld;
	}

	/**
	 * @brief The engine's verdict on whether an object casts into a shadow map. Faded reads the material's alpha alone, since the
	 * fade node's share is FadeStateCS's.
	 */
	ShadowReject ShadowCasterReject(const SceneCapture::LeafView& a_leaf);
	/**
	 * @brief ShadowCasterReject from the inputs it reads: the Lighting property's flags, the geometry type, whether it alpha blends,
	 * and the material's alpha. Never NotLighting.
	 */
	ShadowReject ShadowCasterReject(std::uint64_t a_flags, std::uint8_t a_type, bool a_blended, float a_materialAlpha);
	/**
	 * @brief Whether a Lighting property's own flags give it no shadow pass in any view, whatever the frame.
	 * Its entry can leave every shadow cull, since DCLF writes the activeLightMask bits it still needs.
	 */
	bool CastsNoShadow(const SceneCapture::LeafView& a_leaf);

	/** @brief BSLightingShaderProperty::DetermineUtilityShaderDecl (vtable 0x3D, AE 0x1414adf00): a Lighting property's Utility declaration. */
	std::uint32_t UtilityShaderDecl(std::uint64_t a_flags);
	/** @brief The Utility technique the engine derives for a caster, without the view's mode bits. The registered pass is this plus 0x2B. */
	std::uint32_t ShadowUtilityTechnique(const SceneCapture::LeafView& a_leaf);
	/** @brief ShadowUtilityTechnique from a Lighting property's flags and whether its geometry alpha tests. */
	std::uint32_t ShadowUtilityTechnique(std::uint64_t a_flags, bool a_alphaTesting);
	/** @brief Every value ShadowUtilityTechnique can return for a caster ShadowCasterReject lets through, each once. */
	std::vector<std::uint32_t> AllShadowUtilityTechniques();

	/** @brief The technique bits one accumulator render mode contributes, 0xC RenderDepth to 0xF Pb. */
	std::uint32_t ShadowModeBits(std::uint32_t a_renderMode);
	/** @brief The shadow views' render modes: 0xD plain, 0xE clamped, 0xF paraboloid. */
	inline constexpr std::uint32_t kFirstShadowMode = 0xD, kShadowModes = 3;

	/**
	 * @brief The shadow light selection's slots, as the array GetShadowCasterLightArrayEntry indexes, plus the focus shadow hosts.
	 * Render thread. Invalidated at the selection's start and published at its end, so an early return leaves it invalid.
	 * The spans stay valid until the next selection.
	 */
	struct LightSlotFrame
	{
		std::uint32_t sceneFrame = ~0u;
		std::span<const RE::BSShadowLight* const> slots;
		std::span<const RE::BSShadowLight* const> focusHosts;
		std::uint32_t focusCount = 0;  // at most 4
		bool valid = false;

		void Invalidate()
		{
			valid = false;
			slots = {};
			focusHosts = {};
			focusCount = 0;
		}
		void Publish(std::uint32_t a_sceneFrame, std::span<const RE::BSShadowLight* const> a_slots, std::span<const RE::BSShadowLight* const> a_focusHosts,
			std::uint32_t a_focusCount)
		{
			sceneFrame = a_sceneFrame;
			slots = a_slots;
			focusHosts = a_focusHosts;
			focusCount = a_focusCount;
			valid = true;
		}
		/** @brief This frame's slots, or null before the selection has run this frame. */
		const LightSlotFrame* Current(std::uint32_t a_sceneFrame) const { return valid && sceneFrame == a_sceneFrame ? this : nullptr; }
	};

	/**
	 * @brief The frame's shadow views, one per ShadowmapDescriptor: a sun cascade, a spot light frustum, a paraboloid hemisphere or a
	 * focus shadow. Downstream a view is identified by its accumulator.
	 *
	 * There are two instances. The game half lists the views once CS has selected the casters (Rebuild), and the light set carries a
	 * copy. The render half adopts that copy at the shadow maps and decides which views it draws (AdoptList, CoverAdopted).
	 */
	class ShadowViews
	{
	public:
		enum class Kind : std::uint8_t
		{
			Directional,
			Frustum,
			Parabolic,  // point lights, two hemispheres in one slice
			Other,
			Count
		};
		static constexpr std::uint32_t kKindCount = static_cast<std::uint32_t>(Kind::Count);
		static const char* KindName(Kind a_kind);

		/** @brief A rectangle of an array slice, as NiRect holds it (left, right, top, bottom, y up). */
		struct Port
		{
			std::int32_t left = 0, right = 0, top = 0, bottom = 0;
		};

		struct View
		{
			const RE::BSShadowLight* light = nullptr;
			std::uint32_t lightIndex = 0;
			Kind kind = Kind::Other;
			std::uint32_t descriptor = 0;  // index in the light's descriptor array
			bool focus = false;
			const RE::BSShaderAccumulator* accumulator = nullptr;
			std::uint32_t renderTarget = 0;  // ~0u until the draw assigns one
			std::uint32_t slice = 0;
			Port port;
			bool clear = false;
			bool enabled = false;
			/**
			 * @brief The render mode the view was drawn with last frame (0xD plain, 0xE clamped, 0xF paraboloid), stable per descriptor.
			 * 0 before its first draw.
			 */
			std::uint32_t renderMode = 0;
			/** @brief Whether DCLF draws this view this frame. Only covered views are captured. */
			bool covered = false;
			/** @brief The shadow epoch that draws this view was submitted this render. A covered view whose epoch was not ready stays false. */
			bool drawn = false;
			/**
			 * @brief DCLF's prediction of the depth target and slice. A sun cascade with volumetricCopy is drawn twice, the copy first.
			 */
			std::uint32_t drawTarget = ~0u;
			std::uint32_t drawSlice = 0;
			bool volumetricCopy = false;
			bool dropped = false;  // native's render side: its light is not drawn this render, so it is never covered
		};

		/** @brief In the game half: its list. Anywhere else: the render side's. */
		static ShadowViews& Get();
		/** @brief The render side's list, from any thread (the revision inputs read its candidate count). */
		static const ShadowViews& Rendered();
		/** @brief Render thread. The selection's slots the list is rebuilt from. */
		static LightSlotFrame& LightSlots();

		/** @brief How many shadow views DCLF's buffers can hold this frame. Call before CoverAdopted. */
		void SetViewCapacity(std::uint32_t a_views) { viewCapacity = a_views; }
		/** @brief The frame's shadow-mode views DCLF would draw given enough slots. Its slots grow to this. */
		std::uint32_t Candidates() const { return candidates; }

		/** @brief After AdoptList. Whether DCLF draws the frame's views. When not, none is drawn. */
		void SetDrawable(bool a_drawable) { drawable = a_drawable; }
		/** @brief Whether DCLF draws this frame's shadow views. */
		bool DclfDraws() const { return drawable && viewCapacity != 0; }
		/** @brief Game half. Rebuilds the list from this frame's selection. */
		void Rebuild();
		/** @brief Drops the list. */
		void Clear();
		/** @brief Render side: this render's list, a copy of the game half's (no coverage yet). Call SetViewCapacity next. */
		void AdoptList(const ShadowViews& a_list);
		/** @brief Render side, after AdoptList, the capacity and the drawable decision: covers the views. */
		void CoverAdopted();
		/** @brief Render side: the shadow epoch that draws view a_id was submitted. */
		void NoteDrawn(std::uint32_t a_id);
		/** @brief Native's render side, on a copy of the game half's list: a_light's views are not drawn this render. */
		void DropLight(const RE::BSShadowLight* a_light);
		/** @brief Native's render side, on a copy: a_light's views that draw into kSHADOWMAPS slice a_from draw into a_to instead. */
		void MoveSlice(const RE::BSShadowLight* a_light, std::uint32_t a_from, std::uint32_t a_to);
		/** @brief The list has views DCLF would draw, but not this frame. */
		bool Unrecorded() const { return unrecorded; }

		std::span<const View> All() const { return views; }
		bool Valid() const { return valid; }

		/** @brief The view an accumulator belongs to, or ~0u. */
		std::uint32_t ViewOfAccumulator(const void* a_accumulator) const;

		const View* At(std::uint32_t a_id) const { return a_id < views.size() ? &views[a_id] : nullptr; }
		/** @brief The view's captures so far this frame, then counts this one. A cascade's first, with its copy, is the copy's. */
		std::uint32_t NextCapture(std::uint32_t a_id)
		{
			if (a_id >= captures.size())
				return 0;
			return captures[a_id]++;
		}

	private:
		std::vector<View> views;
		std::vector<std::uint32_t> captures;
		void PredictTargets();
		/** @brief Appends a light's descriptor views, then its focus views. */
		void AddLightViews(RE::BSShadowLight& a_light, std::uint32_t a_lightIndex, std::uint32_t a_focusCount);
		ankerl::unordered_dense::map<const void*, std::uint32_t> accumulatorToView;
		bool valid = false;
		std::uint32_t viewCapacity = UINT32_MAX;
		std::uint32_t candidates = 0;
		bool drawable = true;
		bool unrecorded = false;  // a view would be covered but the frame's shadow epoch is not recorded
	};
}
