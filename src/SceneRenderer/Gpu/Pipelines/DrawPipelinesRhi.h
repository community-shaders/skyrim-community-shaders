#pragma once

// BasicRHI view of DrawPipelines for the graph pass. Include after rhi_interop_vulkan.h.

#include <array>
#include <cstddef>
#include <memory>
#include <rhi.h>
#include <span>
#include <string>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include "SceneRenderer/Api/DeferredRanges.h"
#include "SceneRenderer/Gpu/Pipelines/DrawPipelines.h"
#include "SceneRenderer/Gpu/ShapeFields.h"

namespace SceneRenderer
{
	/** @brief What an ExecuteIndirect of DCLF's draws binds. Invalid until the first pipeline is in the set. */
	struct IndirectState
	{
		rhi::PipelineLayoutHandle layout{};
		/**
		 * @brief A state class's execution set and signature per variant. Each device-generated call draws one class's sub-range,
		 * naming pipelines by their index in that class.
		 */
		struct Class
		{
			std::array<rhi::IndirectPipelineSetHandle, kVariantCount> sets{};
			std::array<rhi::CommandSignatureHandle, kVariantCount> signatures{};
			std::uint32_t pipelines = 0;
			bool operator==(const Class&) const = default;
		};
		std::vector<Class> classes;  // in creation order, which is the calls' order within a range
		// By set index: class << kSetClassShift | index in the class. BuildDraws routes colour draws by it.
		std::vector<std::uint32_t> classOf;
		// Z-prepass groups by set index, each group's pulled depth pipeline, and the plain draw layout and signature.
		std::vector<std::uint32_t> zGroups;
		std::vector<rhi::PipelineHandle> zPipelines;
		// By Z-prepass group, whether its depth pipeline has the alpha test's pixel stage.
		std::vector<std::uint8_t> zAlphaTested;
		// By Z-prepass group, the focus mark variant of its depth pipeline: LessEqual, no depth write, stencil replaced by the reference.
		std::vector<rhi::PipelineHandle> zMarkPipelines;
		// By set index, a forward key's plain colour pipeline. Null when the pulled stages would not build.
		std::vector<rhi::PipelineHandle> plainColour;
		// By set index, the colour pipeline for the CPU pipeline's pushed colour draws.
		std::vector<rhi::PipelineHandle> colour;
		std::vector<rhi::PipelineHandle> depth;
		// By set index, the plain depth pipeline for the decal depth pass.
		std::vector<rhi::PipelineHandle> plainDepth;
		// Per deferred range and by set index, a deferred family key's plain pipeline there. Null for every other key.
		std::array<std::vector<rhi::PipelineHandle>, Api::kDeferredRanges> deferred;
		// The same keys' pipelines in the frames that draw the range's alternate programs: the pipeline above for a key with one program.
		std::array<std::vector<rhi::PipelineHandle>, Api::kDeferredRanges> deferredAlternate;
		// The same keys' stencil references there (DeferredDrawsOf), for the CPU pipeline's water sites.
		std::array<std::vector<std::uint8_t>, Api::kDeferredRanges> deferredStencil;
		rhi::PipelineLayoutHandle zLayout{};
		rhi::CommandSignatureHandle zDrawSignature{};
		// Null while it waits or once it failed.
		rhi::PipelineHandle refraction{};
		DXGI_FORMAT refractionFormat = DXGI_FORMAT_UNKNOWN;
		rhi::PipelineLayoutHandle refractionLayout{};
		rhi::CommandSignatureHandle refractionDrawSignature{};
		// While any copy of this state lives, the version's sets are not written. Hold it for as long as the handles are recorded with.
		std::shared_ptr<const void> version;
		bool valid = false;

		/**
		 * @brief What a recording is made with (ShapeFields.h). The handles by set index are compared too: one can appear, or go
		 * null, without any class changing.
		 */
		auto Fields() const
		{
			using enum FieldUse;
			const auto& [layout_, classes_, classOf_, zGroups_, zPipelines_, zAlphaTested_, zMarkPipelines_, plainColour_, colour_, depth_, plainDepth_, deferred_,
				deferredAlternate_, deferredStencil_, zLayout_, zDrawSignature_, refraction_, refractionFormat_, refractionLayout_, refractionDrawSignature_, version_, valid_] = *this;
			return std::make_tuple(FieldOf("indirect.valid", valid_), FieldOf<Versioned>("indirect.layout", layout_), FieldOf<Versioned>("indirect.classes", classes_),
				FieldOf<Versioned>("indirect.classOf", classOf_), FieldOf<Versioned>("indirect.zGroups", zGroups_), FieldOf<Versioned>("indirect.zPipelines", zPipelines_),
				FieldOf<Versioned>("indirect.zAlphaTested", zAlphaTested_), FieldOf<Versioned>("indirect.zMarkPipelines", zMarkPipelines_),
				FieldOf<Versioned>("indirect.plainColour", plainColour_), FieldOf<Versioned>("indirect.colour", colour_), FieldOf<Versioned>("indirect.depth", depth_),
				FieldOf<Versioned>("indirect.plainDepth", plainDepth_), FieldOf<Versioned>("indirect.deferred", deferred_),
				FieldOf<Versioned>("indirect.deferredAlternate", deferredAlternate_),
				FieldOf<Versioned>("indirect.deferredStencil", deferredStencil_), FieldOf<Versioned>("indirect.zLayout", zLayout_),
				FieldOf<Versioned>("indirect.zDrawSignature", zDrawSignature_),
				// The refraction pipeline is the catalog's own, not part of the set version.
				FieldOf("indirect.refraction", refraction_), FieldOf("indirect.refractionFormat", refractionFormat_), FieldOf("indirect.refractionLayout", refractionLayout_),
				FieldOf("indirect.refractionDrawSignature", refractionDrawSignature_), FieldOf<KeyOnly>("indirect.version", version_));
		}
	};

	/**
	 * @brief Any thread. The main set version of a_catalog. The main targets' formats are fixed at setup, so a published set
	 * version is always for them.
	 */
	IndirectState GetIndirectState(const PipelineCatalog& a_catalog);
	/** @brief Whether GetIndirectState would be valid, without building it. */
	bool IndirectStateValid(const PipelineCatalog& a_catalog);
	/** @brief Whether a set index's Z-prepass group has a depth pipeline, without building the state. */
	bool ZGroupPipelineReady(const PipelineCatalog& a_catalog, std::uint32_t a_setIndex);

	/** @brief Variants of the Z-prepass pipelines that test EQUAL against the finished depth and write one colour target. */
	struct PicturePipelines
	{
		std::vector<std::pair<rhi::PipelineHandle, rhi::PipelinePtr>> pipelines;  // the Z-prepass pipeline, its variant
		std::shared_ptr<const void> version;                                      // keeps the Z-prepass pipelines
		std::uint32_t failed = 0;
		std::string error;             // the first failure
		std::uint64_t stageBytes = 0;  // the vertex stages kept for this, each once
	};
	/** @brief Any thread, and it takes a while: builds every pipeline here. For the capture's object picture. */
	PicturePipelines MakePicturePipelines(const PipelineCatalog& a_catalog, rhi::Device a_device, std::span<const std::byte> a_pixel, DXGI_FORMAT a_target);

	/** @brief The shadow views' pipelines from a catalog's shadow set version. */
	struct ShadowIndirectState
	{
		rhi::PipelineLayoutHandle layout{};
		// By index. Discarding pipelines draw after the other class.
		std::vector<rhi::PipelineHandle> pipelines;
		std::vector<std::uint64_t> vertexLayouts;
		std::vector<std::uint8_t> discards;
		rhi::CommandSignatureHandle drawSignature{};
		std::shared_ptr<const void> version;
		bool valid = false;

		/** @brief What a recording is made with (ShapeFields.h). The version covers the pipelines the buckets bind. */
		auto Fields() const
		{
			using enum FieldUse;
			const auto& [layout_, pipelines_, vertexLayouts_, discards_, drawSignature_, version_, valid_] = *this;
			return std::make_tuple(FieldOf("indirect.valid", valid_), FieldOf("indirect.version", version_), FieldOf("indirect.layout", layout_),
				FieldOf<Implied>("indirect.pipelines", pipelines_), FieldOf<Implied>("indirect.vertexLayouts", vertexLayouts_),
				FieldOf<Implied>("indirect.discards", discards_), FieldOf<Implied>("indirect.drawSignature", drawSignature_));
		}
	};

	/** @brief Any thread. The shadow set version of a_catalog. Invalid once the format differs from the set's. */
	ShadowIndirectState GetShadowIndirectState(const PipelineCatalog& a_catalog, DXGI_FORMAT a_shadowFormat);

	/** @brief Render thread. Whether the frame catalog's indirect state is valid, without building it. */
	bool FrameIndirectStateValid();
	ShadowIndirectState FrameShadowIndirectState();

	/** @brief The layouts the plain draws bind (IndirectState::zLayout; ShadowIndirectState::layout and refractionLayout), made once at setup. */
	struct DirectDrawLayouts
	{
		rhi::PipelineLayoutHandle main{}, shadow{};
	};
	/** @brief Render thread. Invalid handles before the pipelines are set up. */
	DirectDrawLayouts GetDirectDrawLayouts();

	/**
	 * @brief A forward view's pipeline for the given targets, or null while it waits or after it failed.
	 * Every forward build is kept for the process, so a handle stays valid.
	 */
	rhi::PipelineHandle ForwardPipelineOf(const PipelineCatalog* a_catalog, const ForwardPipelineKey& a_key, const ForwardTargets& a_targets);

	/** @brief The ID target of a draw family built VisibilityThenResolve. */
	inline constexpr DXGI_FORMAT kFamilyIdFormat = DXGI_FORMAT_R32G32_UINT;

	/** @brief A draw family's depth and colour pipelines and its draws' signature. */
	struct FamilyPipelines
	{
		rhi::PipelineHandle depth{}, colour{}, colour2{};
		// 16 bytes, or 20 with a first instance word before them (24 indexed).
		rhi::CommandSignatureHandle drawSignature{};
		// 4 for the instance word signatures past the word (Vulkan, and D3D12 with Shader Model 6.8), else 0.
		std::uint64_t argumentsOffset = 0;
		std::uint32_t frontCCW = 0;  // the depth pipeline's front faces, for a resolve (VisibilityThenResolve)
		std::uint32_t pad = 0;
		bool operator==(const FamilyPipelines&) const = default;
	};
	// The remake key hashes its bytes.
	static_assert(std::has_unique_object_representations_v<FamilyPipelines>);

	/** @brief a_family's pipelines in a_catalog. False while waiting or after failure. Any thread. */
	bool CatalogFamilyPipelines(const PipelineCatalog* a_catalog, Api::DrawFamily a_family, FamilyPipelines& a_out);
}
