#pragma once

#include "SceneRenderer/Extensions/ShadowViews.h"
#include "SceneRenderer/Handoff/ShadowViews.h"
#include "SceneRenderer/Render/Payload/MainBuild.h"
#include "SceneRenderer/Render/Resources/GpuLayouts.h"
#include "SceneRenderer/Render/Shadow/ShadowPayload.h"

#include <set>

// Types and helpers for the shadow build, which runs on DCLF's pool. Included by Internal.h, in its order.

namespace SceneRenderer::Draws
{
	/** @brief The technique bits a mode adds. Occlusion techniques are already complete. */
	inline std::uint32_t ModeBitsOf(std::uint32_t a_mode)
	{
		return IsOcclusionMode(a_mode) ? 0u : ShadowModeBits(kFirstShadowMode + a_mode);
	}

	/** @brief The canonical technique a mode's merged view pipeline draws a key with. EnumerateDerivedUtilityTechniques enumerates the same set. */
	inline std::uint32_t ViewPipelineTechnique(std::uint32_t a_keyTechnique, std::uint32_t a_mode)
	{
		if (!IsOcclusionMode(a_mode))
			a_keyTechnique &= ~kShadowKeepsCulling;
		return CanonicalShadowTechnique(a_keyTechnique | ModeBitsOf(a_mode));
	}

	/** @brief The technique the object's key slot names, without mode bits so all caster modes share one slot. 0 for none. */
	inline std::uint32_t BaseTechnique(const SceneTables& a_tables, std::uint32_t a_mode, std::size_t a_object)
	{
		if (IsOcclusionMode(a_mode)) {
			const auto& column = a_tables.occlusionTechnique[OcclusionOfMode(a_mode)];
			return a_object < column.size() ? column[a_object] : 0u;
		}
		return (a_tables.objects[a_object].flags & kObjectNoShadow) ? 0u : a_tables.shadowTechnique[a_object];
	}

	/** @brief The technique the object draws with in this mode, 0 for none. */
	inline std::uint32_t ModeTechnique(const SceneTables& a_tables, std::uint32_t a_mode, std::size_t a_object)
	{
		const bool draws = IsOcclusionMode(a_mode) || !(a_tables.objects[a_object].flags & kObjectNoShadow);
		return draws ? BaseTechnique(a_tables, a_mode, a_object) | ModeBitsOf(a_mode) : 0u;
	}

	/** @brief The kView* bits of every view that draws the phases. */
	inline std::uint32_t ViewBitsOf(std::uint8_t a_phases)
	{
		return Extensions::ResolvedViewBits().viewBitsOfPhases[a_phases];
	}
	/** @brief A main input's view mask. kViewMain is set only for members, so the colour segment draws whatever the depth segment does. */
	inline std::uint32_t MainMaskOf(const SceneTables& a_tables, std::size_t a_object)
	{
		const std::uint8_t phases = a_object < a_tables.setPhases.size() ? a_tables.setPhases[a_object] : std::uint8_t{ 0 };
		// Root-view members such as first-person arms must stay out of the world's depth segment and the HZB.
		if (const auto root = static_cast<std::uint8_t>(phases & Extensions::Views().rootPhases))
			return ViewBitsOf(root);
		const auto& object = a_tables.objects[a_object];
		const std::uint32_t flags = object.flags;
		const auto* pipeline = !(flags & kObjectNoBindings) && object.pipelineIndex < a_tables.pipelines.size() ? &a_tables.pipelines[object.pipelineIndex] : nullptr;
		// Water is culled once in the colour segment, never in the depth segment.
		if (pipeline && Extensions::FamilyRules(pipeline->rasterFlags).deferredRanges)
			return kViewWater;
		if (ObjectDecalGroup(flags))
			return kViewDecal;
		// Forward objects never feed the depth segment, since the engine's blended draws write no depth.
		if (flags & kObjectForward)
			return pipeline && RasterRefraction(pipeline->rasterFlags) ? kViewRefraction : kViewForward;
		// The shadow build writes the shadow view bits.
		return ((ViewBitsOf(phases) | kViewMainCull) & MainSideBits() & ~kViewMain) | ((flags & kObjectMember) ? kViewMain : 0u);
	}
	/** @brief The view bits a shadow or occlusion view draws. */
	inline std::uint32_t ShadowViewBits(std::uint32_t a_mode, bool a_sun)
	{
		if (IsOcclusionMode(a_mode))
			return Extensions::OcclusionMapOf(OcclusionOfMode(a_mode)).viewBit;
		if (a_mode == kParabolicShadowMode)
			return kViewPointCaster;
		return a_sun ? kViewSunCaster : kViewSpotCaster;
	}
	inline std::uint32_t ModeViewBits(std::uint32_t a_mode) { return ShadowViewBits(a_mode, true) | ShadowViewBits(a_mode, false); }
	/** @brief The key word a mode's views read, shifted by kCullKeyShift. */
	inline std::uint32_t KeyWordOf(std::uint32_t a_mode)
	{
		return (IsOcclusionMode(a_mode) ? 2u + OcclusionOfMode(a_mode) : 1u) << kCullKeyShift;
	}

	/** @brief The ORed techniques of the used occlusion views the object draws into. */
	inline std::uint32_t OcclusionTechniques(const SceneTables& a_tables, const std::array<bool, kShadowModeCount>& a_modeUsed, std::size_t a_object)
	{
		std::uint32_t techniques = 0;
		for (std::uint32_t v = 0; v < kOcclusionViews; ++v)
			if (a_modeUsed[OcclusionModeOf(v)] && a_object < a_tables.occlusionTechnique[v].size())
				techniques |= a_tables.occlusionTechnique[v][a_object];
		return techniques;
	}

	/**
	 * @brief Shadow inputs and material rows kept across frames, updated from the change log and from waits that resolve. Each alpha-tested
	 * material holds a row slot. One past the table's capacity waits a frame for it to grow.
	 */
	struct ShadowKept
	{
		static constexpr std::uint32_t kNoRecord = ~0u;
		LogCursor cursor;
		const void* identity = nullptr;
		SceneFit fit;  // at the last build. Growth forces every object to be read again
		KeptArray<ShadowMaterialRow> rows;
		ankerl::unordered_dense::map<const RE::BSShaderMaterial*, std::uint32_t> slotOf;
		std::vector<const RE::BSShaderMaterial*> slotMaterial;
		// Keeps each slot's diffuse view, so the address the lookups are searched by can't name another view.
		std::vector<winrt::com_ptr<ID3D11ShaderResourceView>> slotDiffuse;
		std::vector<std::uint32_t> slotRefs;
		std::vector<std::uint8_t> slotReady;
		std::vector<std::shared_ptr<const void>> slotOwner;  // keeps the diffuse texture alive while the row names it
		std::set<std::uint32_t> freeSlots;                   // reused lowest first, so the table stays dense
		// Rows are rewritten only on events, and a moving texture transform's at every build until it rests.
		std::vector<std::uint32_t> rowDirty;
		std::vector<std::uint8_t> rowDirtyMark;
		std::uint64_t lookupsGeneration = ~0ull;
		std::shared_ptr<const std::vector<std::shared_ptr<const void>>> owners;
		bool ownersChanged = true;
		std::vector<std::uint32_t> objectRecord;  // material row, 0 for the plain row, or kNoRecord
		std::vector<const RE::BSShaderMaterial*> objectMaterial;
		struct Mode
		{
			bool active = false;
			ModeRasterStates rasterStates;
			std::vector<std::uint32_t> waiting;  // objects waiting for a pipeline or a texture
			std::vector<std::uint8_t> waitingMark;
			std::vector<std::uint32_t> faces;  // objects the per-frame list writes
			std::vector<std::uint8_t> faceMark;
			/** @brief Every object is then read again. */
			void Reset() { *this = Mode{}; }
		};
		std::array<Mode, kShadowModeCount> modes;
		std::vector<std::uint8_t> heldModes;                      // bit m set when mode m holds the object
		std::array<std::uint32_t, kShadowModeCount> heldCount{};  // for the report
		std::vector<std::uint8_t> touchedMark;
		std::uint64_t sceneResets = ~0ull;
		std::uint32_t AddSlot()
		{
			slotMaterial.push_back(nullptr);
			slotDiffuse.emplace_back();
			slotRefs.push_back(0);
			slotReady.push_back(0);
			slotOwner.emplace_back();
			return static_cast<std::uint32_t>(slotMaterial.size() - 1);
		}
		bool Holds(std::uint32_t a_mode, std::uint32_t a_object) const { return a_object < heldModes.size() && ((heldModes[a_object] >> a_mode) & 1); }
		/** @brief Every object is then read again. The journal carries on. */
		void Reset()
		{
			auto keptRows = std::move(rows);
			*this = ShadowKept{};
			rows = std::move(keptRows);
			rows.Clear();
		}
	};

	/** @brief What the shared half passes to the region half. Reused across builds. */
	struct ShadowBuildSplit
	{
		std::vector<std::uint32_t> changed;
		std::vector<std::uint32_t> touched;  // in touch order, which sets the region's entry order
		std::uint32_t transformBuffer = 0;
		bool resync = false;   // the kept state was emptied, so the region half clears the shadow words first
		bool pending = false;  // the shared half ran and the region half has not
	};

	/**
	 * @brief Builds the shadow payload in two halves. The shared half never touches the main build's region, so it can run beside the main
	 * build. The region half then writes the shadow words into it. Per-view blocks are written at commit, because the engine captures the
	 * views after the build may have started.
	 */
	void BuildShadowPayloadShared(const ShadowInputs& a_in, const SceneTables& a_tables, const Lookups& a_lookups, ShadowPayload& a_out,
		std::shared_ptr<const StreamViews> a_streams, ShadowKept& a_kept, ShadowBuildSplit& a_split);
	void BuildShadowPayloadRegion(const ShadowInputs& a_in, const SceneTables& a_tables, const Lookups& a_lookups, ShadowPayload& a_out, ShadowKept& a_kept,
		ResidentRegion& a_scene, ShadowBuildSplit& a_split);

	/** @brief The frame-side inputs of the shadow pipelines, for the scene lane. While `enabled` is false the pipelines are left as they are. */
	struct ShadowLookupInputs
	{
		bool enabled = false;
		std::array<bool, kShadowModeCount> modes{};
		std::array<ModeRasterStates, kShadowModeCount> rasterStates{};
		DXGI_FORMAT dsvFormat = DXGI_FORMAT_UNKNOWN;
		std::array<DXGI_FORMAT, kOcclusionViews> occlusionFormats{};
		// Each unculled state (DrawPipelines::ShadowTwoSidedTwin) and the state whose pipelines it draws with.
		std::vector<std::pair<std::uint32_t, std::uint32_t>> twoSidedStates;

		/** @brief The state a_state is the unculled twin of, or 0. */
		std::uint32_t CulledStateOf(std::uint32_t a_state) const
		{
			for (const auto& [twin, culled] : twoSidedStates)
				if (twin == a_state)
					return culled;
			return 0;
		}

		bool operator==(const ShadowLookupInputs&) const = default;
	};

	/** @brief Resolves the shadow pipelines of the modes in use, from this catalog only. */
	void ResolveShadowLookups(const SceneTables& a_tables, const PipelineCatalog* a_catalog, const ShadowLookupInputs& a_inputs, LookupsResolveState& a_state,
		Lookups& a_lookups);

	// Resync reasons for the resident region, in order: log, shrunk, fit.
	constexpr std::size_t kResyncReasons = 3;
	constexpr std::size_t kAsyncColour = 0;
	constexpr std::size_t kAsyncZPrepass = 1;
}
