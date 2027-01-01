#pragma once

// DCLF's draw pipelines.

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <dxgiformat.h>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "RenderGraph/BufferRef.h"
#include "SceneRenderer/Api/PipelineProgress.h"
#include "SceneRenderer/Api/Views.h"
#include "SceneRenderer/Gpu/Pipelines/DrawLayout.h"
#include "SceneRenderer/Gpu/Pipelines/ShaderPrograms.h"
#include "SceneRenderer/Scene/Model/Records.h"
#include "SceneRenderer/Shading/ConstantEvaluator.h"

namespace SceneRenderer
{
	struct Lookups;

	/** @brief The main colour pass with depth EQUAL, and the Z-prepass with depth LESS and writes. */
	inline constexpr std::uint32_t kColorVariant = 0;
	inline constexpr std::uint32_t kDepthVariant = 1;
	inline constexpr std::uint32_t kVariantCount = 2;

	/** @brief What the rows of a pipeline need to know of its modules. A build makes one, which never changes, so its address tells whether two are the same. */
	struct PipelineReflection
	{
		std::array<std::uint64_t, kTextureRegisters / 64> textures{};  // a bit per register the colour stages read
	};

	/** @brief The refraction draw's Utility technique. The pulled build reads the engine's other options per draw. */
	inline constexpr std::uint32_t kRefractionTechnique = 0x20Au;

	/** @brief Depth is the DSV format, not typeless. */
	struct ForwardTargets
	{
		DXGI_FORMAT colour = DXGI_FORMAT_UNKNOWN;
		DXGI_FORMAT depth = DXGI_FORMAT_UNKNOWN;
		// For first-person motion vectors (AE 107129 slot 1), else unknown.
		DXGI_FORMAT colour2 = DXGI_FORMAT_UNKNOWN;

		bool operator==(const ForwardTargets&) const = default;
	};

	/** @brief Culls front faces unless two-sided, as the engine does for cube faces, whose projection mirrors the image. */
	struct ForwardPipelineKey
	{
		// Core's bits. A view's own bits sit above them.
		static constexpr std::uint32_t kForwardTwoSided = 1, kForwardTreeLod = 2, kForwardLines = 1u << 31;
		std::uint32_t vertexDescriptor = 0, pixelDescriptor = 0;
		std::uint32_t flags = 0;
		// As in a main PipelineKey. The pulled pixel stage is compiled for them.
		std::uint32_t runtimeVertex = 0, runtimePixel = 0;

		bool operator==(const ForwardPipelineKey&) const = default;
	};
	static_assert(std::has_unique_object_representations_v<ForwardPipelineKey>);
	static_assert(DrawFamilyLaneSlotOf(Api::DrawFamily::TreeInstances).forwardFlags == ForwardPipelineKey::kForwardTreeLod,
		"the TreeInstances family's lane slot is not ForwardPipelineKey::kForwardTreeLod");
	static_assert(DrawFamilyLaneSlotOf(Api::DrawFamily::Grass).forwardFlags == 0, "the Grass family has no faces, so no forward key flags");
	using ForwardPipelineKeyHash = BytesHash<ForwardPipelineKey>;

	struct TargetFormats
	{
		std::array<DXGI_FORMAT, 8> colors{};
		std::uint32_t colorCount = 0;
		DXGI_FORMAT depth = DXGI_FORMAT_UNKNOWN;

		bool operator==(const TargetFormats&) const = default;
	};

	/** @brief The pipeline lane's results, immutable. */
	struct PipelineCatalog
	{
		static constexpr std::uint32_t kNone = ~0u;
		struct Entry
		{
			std::uint32_t setIndex = kNone;  // kNone while pending, and for good once failed
			bool failed = false;
			std::shared_ptr<const PipelineReflection> reflection;  // null while setIndex is kNone
		};
		ankerl::unordered_dense::map<PipelineKey, Entry, PipelineKeyHash> entries;
		std::uint64_t revision = 0;
		std::shared_ptr<const void> setVersion;  // holds every pipeline of this catalog but the shadow views'

		struct ShadowEntry
		{
			std::uint32_t setIndex = kNone;  // as Entry's
			bool failed = false;
			bool Built() const { return setIndex != kNone; }
		};
		ankerl::unordered_dense::map<ShadowPipelineKey, ShadowEntry, ShadowPipelineKeyHash> shadowEntries;
		DXGI_FORMAT shadowFormat = DXGI_FORMAT_UNKNOWN, occlusionFormat = DXGI_FORMAT_UNKNOWN;
		std::shared_ptr<const void> shadowSetVersion;
		std::uint32_t shadowReleases = 0;  // moves when shadow pipelines left the set, whose indices others then take

		struct FamilyEntry
		{
			std::shared_ptr<const void> pipelines;
			bool failed = false;
		};
		std::array<FamilyEntry, kDrawFamilyLanes> families{};
		struct RefractionEntry
		{
			std::shared_ptr<const void> pipeline;
			DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
			bool failed = false;
		};
		RefractionEntry refraction, refractionLines;
		const RefractionEntry& RefractionOf(std::uint32_t a_rasterFlags) const { return RasterRefractionLines(a_rasterFlags) ? refractionLines : refraction; }
		struct ForwardEntry
		{
			std::shared_ptr<const void> pipeline;  // an rhi::PipelinePtr
			bool failed = false;                   // for good
		};
		ankerl::unordered_dense::map<ForwardPipelineKey, ForwardEntry, ForwardPipelineKeyHash> forwardEntries;  // the keys whose programs are made, and the failed ones
		std::array<ForwardTargets, Api::kMaxViewSets> viewTargets{};

		const Entry* Find(const PipelineKey& a_key) const
		{
			const auto it = entries.find(a_key);
			return it == entries.end() ? nullptr : &it->second;
		}
		const ShadowEntry* FindShadow(const ShadowPipelineKey& a_key) const
		{
			const auto it = shadowEntries.find(a_key);
			return it == shadowEntries.end() ? nullptr : &it->second;
		}
		const ForwardEntry* FindForward(const ForwardPipelineKey& a_key) const
		{
			const auto it = forwardEntries.find(a_key);
			return it == forwardEntries.end() ? nullptr : &it->second;
		}
	};

	/**
	 * @brief The graphics pipelines for DCLF's indirect draws, owned by the pipeline lane.
	 *
	 * The render thread only posts requests and inputs and reads its frame's catalog. A program that needs a register or attribute the
	 * layout cannot supply fails, and its objects are not drawn.
	 */
	class DrawPipelines
	{
	public:
		static constexpr std::uint32_t kMaxPipelines = 4096;

		struct Stats
		{
			struct Kind
			{
				std::uint32_t ready = 0, failed = 0;  // since the start
			};
			Kind main, shadow, forward;
			std::array<Kind, kDrawFamilyLanes> drawFamilies{};
			std::array<Kind, Extensions::kProgramFamilies> families{};  // also in main
			std::uint32_t resident = 0;                                 // main pipelines the scene holds
			// Without the builds that only warm the caches.
			std::uint32_t buildsInFlight = 0;
			std::uint32_t playBuildsFinished = 0;
			// Keys the scene waited for during play.
			std::uint32_t waits = 0;
			double waitLongestMs = 0.0;
		};

		static DrawPipelines& Get();

		bool Enabled() const;
		/** @brief Whether the device has the counted indirect draws the GPU path needs. Otherwise every cell is CPU-driven. */
		bool GpuDriven() const;

		/** @brief Render thread, once at setup. Other formats in a second call are fatal. a_taaMask: the forward pass's second target. */
		void InitTargetFormats(const TargetFormats& a_formats, DXGI_FORMAT a_taaMask);
		bool HasTargetFormats() const { return targets.colorCount != 0; }
		const TargetFormats& Targets() const { return targets; }

		// The keys the scene uses, latest wins. A key's pipelines are built when a posted set first names it and kept only while one does.
		/** @brief Scene lane. A refraction key also uses the refraction's own pipelines. */
		void PostUsedKeys(std::vector<PipelineKey> a_keys);
		/** @brief Scene lane. */
		void PostUsedShadowKeys(std::vector<ShadowPipelineKey> a_keys);
		/** @brief Render thread. A view posts the keys of its slots and those of the draw families' faces apart. */
		void PostUsedForwardKeys(Api::ViewSetId a_view, bool a_faces, std::vector<ForwardPipelineKey> a_keys);
		/** @brief Any thread. Whether the scene uses a draw family's Z-prepass and colour pipelines. */
		void UseFamily(Api::DrawFamily a_family, bool a_used);
		/** @brief Any thread. Builds a key ahead of its use, only to warm the driver's caches. */
		void WarmLighting(const PipelineKey& a_key);
		/** @brief Scene lane. Null if there is none newer than the last call's. */
		std::shared_ptr<const PipelineCatalog> TakeCatalog();
		/** @brief Frame start. Holds the catalog the frame's publication was resolved from, for the game half or the render side. */
		void HoldCatalog(std::shared_ptr<const PipelineCatalog> a_catalog, bool a_gameHalf) { (a_gameHalf ? gameCatalog : heldCatalog) = std::move(a_catalog); }
		/** @brief Null before the first. */
		const std::shared_ptr<const PipelineCatalog>& HeldCatalog(bool a_gameHalf) const { return a_gameHalf ? gameCatalog : heldCatalog; }

		/** @brief Render thread, once at setup. Other formats in a second call are fatal. */
		void InitShadowInputs(DXGI_FORMAT a_format, DXGI_FORMAT a_occlusionFormat, RE::BSShader& a_utility);

		/** @brief Render thread. An id for a rasterizer state and the depth format of a_renderMode's map, or 0 if a pipeline cannot express it. */
		std::uint32_t ShadowRasterStateId(const D3D11_RASTERIZER_DESC& a_desc, std::uint32_t a_renderMode);

		/** @brief Render thread. The id of the same state with pipelines that clip casters sunward of an Interior Sun window pane. 0 for an unknown id. */
		std::uint32_t ShadowWindowClipTwin(std::uint32_t a_state);

		/** @brief Render thread. The id for views that draw most casters without culling (Extensions::CasterCulling). It has no pipelines of its own:
		 *  the lookups choose a_state's one- or two-sided ones by caster (ShadowLookupInputs::twoSidedStates). 0 for an unknown id. */
		std::uint32_t ShadowTwoSidedTwin(std::uint32_t a_state);

		/** @brief The registered ids are 1 to this. */
		std::uint32_t ShadowRasterStateCount() const;

		/** @brief Render thread. The engine shader a draw family's programs come from. */
		void SetFamilyInputs(Api::DrawFamily a_family, RE::BSShader& a_shader);
		/** @brief Render thread, when the refraction normals are imported. */
		void SetRefractionInputs(DXGI_FORMAT a_format, std::uint8_t a_writeMask);
		/** @brief Render thread. The formats are fixed for the session once they are known: others in a later call are fatal. */
		void SetViewForwardTargets(Api::ViewSetId a_view, const ForwardTargets& a_targets);

		/** @brief Render thread, once a frame. Posts the engine's shaders and the deferred ranges' targets when they are first known. */
		void CaptureInputs();

		DXGI_FORMAT ShadowFormat() const;

		/** @brief Any thread. */
		Stats GetStats() const;

		/**
		 * @brief Any thread, when a batch of CS's startup compile ends. Requests the shader stages of the listed pipelines on a background
		 * job, so StartPrecompile finds them ready. The startup compile cannot ask for all of them: a pulled pixel stage depends on its
		 * pipeline's runtime descriptors, which only the lists know. Does nothing before the engine has loaded its shaders.
		 */
		void PrepareStages();
		/** @brief Main thread, at kDataLoaded. Queues the listed keys (PipelineKeySource.h) as background builds. Off with CS_DCLF_PIPELINE_PRECOMPILE=0. */
		void StartPrecompile();
		/** @brief Any thread. */
		Api::PrecompileProgress GetPrecompileProgress() const;
		/** @brief Any thread. The unfinished startup keys, which a load waits for. 0 after the skip key. */
		std::uint32_t PrecompileKeysHoldingLoads() const;

	private:
		DrawPipelines();
		~DrawPipelines();

		struct Impl;
		std::unique_ptr<Impl> impl;
		TargetFormats targets;
		std::shared_ptr<const PipelineCatalog> heldCatalog;
		std::shared_ptr<const PipelineCatalog> gameCatalog;

		friend struct IndirectState GetIndirectState(const PipelineCatalog&);
		friend std::vector<std::uint32_t> ZGroupsOf(const PipelineCatalog&);
		friend bool IndirectStateValid(const PipelineCatalog&);
		friend bool ZGroupPipelineReady(const PipelineCatalog&, std::uint32_t);
		friend struct ForwardPipelineAccess;
		friend struct PicturePipelineAccess;
		friend struct DirectDrawLayouts GetDirectDrawLayouts();
		friend struct ShadowIndirectState GetShadowIndirectState(const PipelineCatalog&, DXGI_FORMAT);
	};

	bool InNativeGameHalf();

	/** @brief The asking half's catalog of the frame. */
	inline const PipelineCatalog* FrameCatalog()
	{
		return DrawPipelines::Get().HeldCatalog(InNativeGameHalf()).get();
	}
}
