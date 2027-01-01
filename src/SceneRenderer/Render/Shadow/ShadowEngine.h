#pragma once

#include "EnginePorts/Tripwire/ForeignDraws.h"
#include "SceneRenderer/Render/Resources/SceneBuffers.h"
#include "SceneRenderer/Render/Shadow/ShadowBuild.h"
#include "SceneRenderer/Render/Shadow/ShadowFrame.h"
#include "SceneRenderer/Render/Shadow/ShadowPayload.h"

// Draws every shadow view of a frame in one epoch: sun cascades, spot, point and focus lights, the sky occlusion map and the
// precipitation mask. It shares the cull shader and the scene list with the main view, but its list of views changes every frame.
//
// It holds all state of those views and is the shadow revision participant (ShadowRevision.cpp). It reaches the rest of the
// implementation only through ShadowHost or parameters. Members say which thread uses them. Included by Impl.h, before the struct.

namespace SceneRenderer
{
	/** @brief Render thread. Lets slots whose views never draw in the same frame share draw arguments. */
	void ShareDrawArgs(ShadowResources& a_state, std::span<const ShadowViewLayout> a_placements);

	/** @brief What the shadow engine needs from the rest of the implementation. */
	struct ShadowHost
	{
		virtual void PostRevisionInputs() = 0;
		/** @brief Render thread. Makes the scene's tables on the first call. */
		virtual std::shared_ptr<SceneBuffers> ShadowSceneBuffers(rhi::Device a_device) = 0;
		/** @brief Render thread. The main resources can sample the shadow maps from now on. */
		virtual void ShadowResourcesMade(const std::shared_ptr<ShadowResources>& a_shadow) = 0;

	protected:
		~ShadowHost() = default;
	};

	struct ShadowEngine final : RevisionParticipant
	{
		explicit ShadowEngine(ShadowHost& a_host) :
			shadowHost(a_host)
		{}
		ShadowEngine(const ShadowEngine&) = delete;
		ShadowEngine& operator=(const ShadowEngine&) = delete;

		ShadowHost& shadowHost;

		// Revision participant steps, in call order.
		void RequireSequences(RevisionMake& a_make, GrowthBuild& a_build) override;
		void RequireLatched(RevisionMake& a_make, GrowthBuild& a_build) override;
		void NoteSealed(RevisionMake& a_make) override;
		void MixShapesKey(const RevisionMake& a_make, Draws::ShapesKeyMixer& a_mixer) const override;
		void MakeShapes(RevisionMake& a_make, const NamedVersions& a_sealed, const MainLayout& a_layout) override;
		void PostInputs(RevisionInputs& a_next) override;
		void UpdateAheadInputs(AheadInputs& a_inputs) override;
		/** @brief Render thread, frame start. Posts the frame's TexcoordOffset buffer for the next builds, which make no draws again for it alone. */
		void PostTextureFlip();
		std::atomic<std::uint64_t> postedTextureFlip{ 0 };  // the flip count, then the buffer in bit 0
		/** @brief The payload's half that needs no region, so it can run beside the main build. */
		void BuildPayloadShared(const AheadBuild& a_build) override;
		/** @brief Builds the shadow payload and its exclusions, after BuildPayloadShared if that has not run for this build. */
		void BuildPayload(const AheadBuild& a_build) override;
		/** @brief Snapshot builder only. The shadow payload between its two halves. */
		struct AheadShadow
		{
			std::shared_ptr<ShadowPayload> payload;
			ShadowInputs in;
			ShadowBuildSplit split;
			const void* publication = nullptr;  // the build whose shared half ran
			std::uint32_t frame = 0;
		} aheadShadow;
		/** @brief Snapshot builder only, per make. */
		struct RevisionScratch
		{
			ShadowIndirectState indirect;
			std::vector<LatchedCopy> latched;
		} revisionScratch;
		std::shared_ptr<const ShadowSlotBuffers> postedShadowSlots;  // render thread
		/** @brief Render thread. The slots' current buffers and shadow maps, or null without shadows. */
		std::shared_ptr<const ShadowSlotBuffers> SlotBuffers();

		std::shared_ptr<ShadowResources> shadow;
		bool shadowSetupFailed = false;
		std::vector<PendingView> pendingViews;
		// Bits by index into the shape's views, placements first (slot - kFirstShadowViewSlot). The revisions record a variant for each recent
		// set, and an epoch uses the narrowest that covers it.
		std::uint64_t lastActiveViews = 0;
		std::uint32_t wantedViews = 0;               // this render's shadow views, drawn or not (DecideShadowCoverage)
		bool drawsViews = false;                     // DCLF draws them
		std::array<std::uint64_t, 2> drawnSlices{};  // the slices this render's submitted epochs draw into, a bit each, by target index
		struct OcclusionState
		{
			PendingView view;
			std::uint32_t capturedFrame = ~0u;
			DXGI_FORMAT dsvFormat = DXGI_FORMAT_UNKNOWN;
		};
		std::array<OcclusionState, kOcclusionViews> occlusion;
		/** @brief The maps in a_maps whose view was set up for a_frame. */
		std::uint32_t OcclusionSetUp(std::uint32_t a_maps, std::uint32_t a_frame) const
		{
			std::uint32_t out = 0;
			for (std::uint32_t v = 0; v < kOcclusionViews; ++v)
				out |= ((a_maps >> v) & 1) && occlusion[v].capturedFrame == a_frame ? 1u << v : 0u;
			return out;
		}
		std::array<DXGI_FORMAT, kOcclusionViews> OcclusionFormats() const
		{
			std::array<DXGI_FORMAT, kOcclusionViews> viewFormats{};
			for (std::uint32_t v = 0; v < kOcclusionViews; ++v)
				viewFormats[v] = occlusion[v].dsvFormat;
			return viewFormats;
		}
		// Render thread. The states a mode's views can draw with now, so the casters' pipelines are made for them. Empty for a mode without a
		// placed view.
		std::array<ModeRasterStates, kShadowModeCount> readyStates{};
		std::atomic<std::uint8_t> shadowCapability{ 0 };
		DXGI_FORMAT shadowTargetFormat = DXGI_FORMAT_UNKNOWN;
		// The shadow pipelines' depth format, from the engine's shadow map before DCLF draws, then fixed.
		DXGI_FORMAT pipelineShadowFormat = DXGI_FORMAT_UNKNOWN;
		std::vector<std::shared_ptr<ShadowPayload>> shadowPayloadPool;  // snapshot builder only
		std::shared_ptr<ShadowPayload> AcquireShadowPayload();
		/** @brief Snapshot builder. An idle payload's stream views would keep a publication's tables. */
		void ResetIdleShadowPayloads();
		/** @brief What the builds ahead and the shadow lookups were made for. */
		struct LastShadow
		{
			std::array<bool, kShadowModeCount> modes{};
			std::array<ModeRasterStates, kShadowModeCount> rasterStates{};
			DXGI_FORMAT dsvFormat = DXGI_FORMAT_UNKNOWN;
			bool known = false;
		} lastShadow;
		// Inputs for the scene lane's shadow pipelines, and the render thread's copy.
		org::async::PublishedValue<const ShadowLookupInputs> shadowLookupInputs;
		ShadowLookupInputs postedShadowLookups;
		/** @brief Every place the engine's shadow maps can put a view, built at setup. A view that matches none is a defect. */
		std::vector<ShadowViewLayout> shadowPlacements;
		bool BuildShadowPlacements();
		/**
		 * @brief A placement's plain state and its twins: with window clipping (DrawPipelines::ShadowWindowClipTwin), without culling
		 * (ShadowTwoSidedTwin), and with both. A twin is 0 without a feature that asks for it.
		 */
		struct PlacementStates
		{
			std::uint32_t plain = 0, clip = 0, unculled = 0, clipUnculled = 0;
		};
		std::vector<PlacementStates> placementStates;                         // by placement
		std::vector<std::pair<std::uint32_t, std::uint32_t>> twoSidedStates;  // each unculled twin and the state it is of
		/** @brief The twins the shadow views draw their casters with. */
		struct CasterStates
		{
			bool windowClip = false;     // the sun's views, at Interior Sun's windows
			bool unculledReady = false;  // the unculled twins' pipelines are made
			bool unculled = false;       // every view draws with its unculled twin
			bool operator==(const CasterStates&) const = default;
		} casterStates;
		/** @brief Render thread, before the frame's views are captured. Puts the placements on a_states' twins. */
		void ApplyCasterStates(const CasterStates& a_states);
		/** @brief Gives the placements the states of casterStates, and readyStates what they can draw with. */
		void TakeCasterStates();
		// See IndirectDraws::SunWindowCastersWaiting. These cast no shadow until their pipelines are built.
		std::uint32_t sunWindowWaits = 0;
		bool sunWindowReadyLogged = false;
		/** @brief The placement a captured view drew at, or SIZE_MAX. */
		std::size_t PlacementOf(const PendingView& a_view) const;
		/**
		 * @brief Places occlusion map a_view over its whole target, so the shadow shape holds the view before the map first draws. False while
		 * the target or the rasterizer state does not exist.
		 */
		bool PlaceOcclusion(std::uint32_t a_view);
		/** @brief Places every map DCLF draws, in the maps' import order. Repeated until each is placed. */
		void PlaceOcclusionMaps();
		bool occlusionPlaced = false;
		std::vector<ShadowViewLayout> OcclusionLayouts() const;
		// How many recent sets of drawn views get their own variant.
		static constexpr std::size_t kRecentActiveViews = 4;
		static const RowBuckets& ShadowRowBuckets(RowBucketsCache& a_cache, std::uint32_t a_mode, std::uint32_t a_state, const Lookups& a_lookups,
			const ShadowIndirectState& a_indirect);
		// Revision producer steps, on the snapshot builder.
		/** @brief Makes every shadow view slot's sequences hold the scene's draw bound. */
		static void RequireShadowSequences(ImplProducer& a_producer, GrowthBuild& a_build);
		/** @brief Grows view slots and map rows. More slots rebuild the graph, and any growth means a new latch layout. */
		static void ReserveShadowLatch(ImplProducer& a_producer, GrowthBuild& a_build, ShadowResources& a_shadow, std::uint32_t a_views, std::uint32_t a_keys,
			std::uint32_t a_rasterStates, std::uint32_t a_sunProcesses);
		/** @brief Makes the shadow shape and its variants, placements first, then the occlusion map views. */
		static void MakeShadowShapes(ImplProducer& a_producer, const NamedVersions& a_sealed, const ShadowIndirectState& a_indirect, const Lookups& a_lookups,
			const std::vector<LatchedCopy>& a_latched);
		/** @brief Whether the last shadow shapes hold these bounds. Capacities only grow, so remade shapes would then be the same. */
		static bool ShadowShapesHold(const ImplProducer& a_producer, const ShadowBounds& a_bounds);
		static ShadowCommitInputs PrepareShadowCommit();
		/** @brief The modes of the frame's views, and of every occlusion map, whose occluders stay in the payload on frames that do not draw it. */
		std::array<bool, kShadowModeCount> FrameModes() const;
		void NoteShadowEpochDrawn(const ShadowPayload& a_payload, const std::array<bool, kShadowModeCount>& a_modeUsed, IndirectDraws::ShadowStats& a_stats);
		/** @brief What the shadow views wait for. Each is logged once. */
		enum class ShadowWait : std::uint32_t
		{
			Graph,
			Signatures,  // the views' constant block views
			Addresses,   // a buffer's device address
			MapTexture,
			MapDescription,
			MapImport,
			Pipelines,
		};
		std::uint32_t shadowLoggedReasons = 0;
		/** @brief Render thread. Logs a_what the first time a_reason comes up. Always false. */
		bool ShadowNotReady(ShadowWait a_reason, const char* a_what)
		{
			const std::uint32_t bit = 1u << static_cast<std::uint32_t>(a_reason);
			if (!(shadowLoggedReasons & bit)) {
				shadowLoggedReasons |= bit;
				logger::info("[DCLF] shadow views not ready: {}", a_what);
			}
			return false;
		}
		bool SetupShadow();
		bool ImportShadowDepth(std::uint32_t a_index, std::uint32_t a_target);
		/**
		 * @brief Imports occlusion map a_view's target and gives its texture and depth view. An ImportedTexture map's comes from its
		 * importTarget, the engine's mask from depth target 10. False when it is missing.
		 */
		bool ImportOcclusionTarget(std::uint32_t a_view, ID3D11Texture2D*& a_texture, ID3D11DepthStencilView*& a_dsv);
		/** @brief Imports a texture as depth target a_index. Pass a_graph for a graph-owned target, so its image is not imported twice. */
		bool ImportDepthTexture(std::uint32_t a_index, ID3D11Texture2D* a_texture, ID3D11DepthStencilView* a_view, std::uint32_t a_label,
			std::shared_ptr<org::Resource> a_graph = nullptr);

		ShadowKept shadowKept;
	};
}
