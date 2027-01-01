#pragma once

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

#include "RenderGraph/Backend.h"
#include "SceneRenderer/Api/DeferredRanges.h"
#include "SceneRenderer/Gpu/Pipelines/DrawPipelines.h"
#include "SceneRenderer/Gpu/Pipelines/FrameSource.h"
#include "SceneRenderer/Gpu/ShapeFields.h"

namespace SceneRenderer
{
	/** @brief What DCLF's draws bind. Invalid until the first pipeline is in the set. */
	struct IndirectState
	{
		rhi::PipelineLayoutHandle layout{};
		// Z-prepass groups by set index. The vectors named z* are by group, the others by set index.
		std::vector<std::uint32_t> zGroups;
		std::vector<rhi::PipelineHandle> zPipelines;
		std::vector<std::uint8_t> zAlphaTested;
		// For the focus marks: LessEqual, no depth write, stencil replaced by the reference.
		std::vector<rhi::PipelineHandle> zMarkPipelines;
		// The foliage's ID, pose and lighting pipelines (FoliageVisibility.h), null where it is not drawn as IDs.
		std::vector<rhi::PipelineHandle> zFoliageIds, foliagePose, foliageLight;
		rhi::PipelineLayoutHandle foliagePoseLayout{}, foliageLightLayout{};
		bool foliageFrontCCW = false;  // for the side of a pixel in the foliage lighting
		// Null for a deferred family key.
		std::vector<rhi::PipelineHandle> plainColour;
		// For the CPU pipeline's pushed colour draws.
		std::vector<rhi::PipelineHandle> colour;
		std::vector<rhi::PipelineHandle> depth;
		// For the decal depth pass.
		std::vector<rhi::PipelineHandle> plainDepth;
		// A deferred family key's per range, and null for every other key.
		std::array<std::vector<rhi::PipelineHandle>, Api::kDeferredRanges> deferred;
		// The same in the frames that draw the range's alternate programs. A key with one program repeats it here.
		std::array<std::vector<rhi::PipelineHandle>, Api::kDeferredRanges> deferredAlternate;
		std::array<std::vector<std::uint8_t>, Api::kDeferredRanges> deferredStencil;
		rhi::PipelineLayoutHandle zLayout{};
		rhi::CommandSignatureHandle zDrawSignature{};
		// For plainColour and plainDepth. With bound rows it also binds each draw's rows, else it is zDrawSignature.
		rhi::CommandSignatureHandle colourDrawSignature{};
		// Null while it waits or once it failed.
		rhi::PipelineHandle refraction{};
		rhi::PipelineHandle refractionLines{};  // for line lists
		DXGI_FORMAT refractionFormat = DXGI_FORMAT_UNKNOWN;
		rhi::PipelineLayoutHandle refractionLayout{};
		rhi::CommandSignatureHandle refractionDrawSignature{};
		// Keeps the pipelines. Hold it for as long as the handles are recorded with.
		std::shared_ptr<const void> version;
		bool valid = false;

		/** @brief What a recording is made with. A handle by set index can appear, or go null, so those are compared too. */
		auto Fields() const
		{
			using enum FieldUse;
			const auto& [layout_, zGroups_, zPipelines_, zAlphaTested_, zMarkPipelines_, zFoliageIds_, foliagePose_, foliageLight_,
				foliagePoseLayout_, foliageLightLayout_, foliageFrontCCW_, plainColour_, colour_, depth_, plainDepth_, deferred_,
				deferredAlternate_, deferredStencil_, zLayout_, zDrawSignature_, colourDrawSignature_, refraction_, refractionLines_, refractionFormat_, refractionLayout_, refractionDrawSignature_, version_, valid_] = *this;
			return std::make_tuple(FieldOf("indirect.valid", valid_), FieldOf<Versioned>("indirect.layout", layout_),
				FieldOf<Versioned>("indirect.zGroups", zGroups_), FieldOf<Versioned>("indirect.zPipelines", zPipelines_),
				FieldOf<Versioned>("indirect.zAlphaTested", zAlphaTested_), FieldOf<Versioned>("indirect.zMarkPipelines", zMarkPipelines_),
				FieldOf<Versioned>("indirect.zFoliageIds", zFoliageIds_), FieldOf<Versioned>("indirect.foliagePose", foliagePose_),
				FieldOf<Versioned>("indirect.foliageLight", foliageLight_), FieldOf<Versioned>("indirect.foliagePoseLayout", foliagePoseLayout_),
				FieldOf<Versioned>("indirect.foliageLightLayout", foliageLightLayout_), FieldOf("indirect.foliageFrontCCW", foliageFrontCCW_),
				FieldOf<Versioned>("indirect.plainColour", plainColour_), FieldOf<Versioned>("indirect.colour", colour_), FieldOf<Versioned>("indirect.depth", depth_),
				FieldOf<Versioned>("indirect.plainDepth", plainDepth_), FieldOf<Versioned>("indirect.deferred", deferred_),
				FieldOf<Versioned>("indirect.deferredAlternate", deferredAlternate_),
				FieldOf<Versioned>("indirect.deferredStencil", deferredStencil_), FieldOf<Versioned>("indirect.zLayout", zLayout_),
				FieldOf<Versioned>("indirect.zDrawSignature", zDrawSignature_), FieldOf<Versioned>("indirect.colourDrawSignature", colourDrawSignature_),
				// The refraction pipelines are the catalog's own, not part of the set version.
				FieldOf("indirect.refraction", refraction_), FieldOf("indirect.refractionLines", refractionLines_), FieldOf("indirect.refractionFormat", refractionFormat_), FieldOf("indirect.refractionLayout", refractionLayout_),
				FieldOf("indirect.refractionDrawSignature", refractionDrawSignature_), FieldOf<KeyOnly>("indirect.version", version_));
		}
	};

	/**
	 * @brief What a command signature may set before an IndirectDraw in the frame slot's draw buffer: the pipeline and material rows'
	 * addresses with bound rows, else the instance word. The shaders get the stride as DCLF_DRAW_RECORD_STRIDE.
	 */
	inline std::uint32_t IndirectDrawPrefix() { return ::RenderGraph::Backend::BoundDrawRows() ? 16u : 4u; }
	inline std::uint32_t IndirectDrawStride() { return IndirectDrawPrefix() + kIndirectDrawBytes; }

	/** @brief The pipeline row's address, the material row's, then the draw's own arguments. */
	inline std::array<rhi::IndirectArg, FrameSource::kBoundRows + 1> BoundRowsDrawArguments()
	{
		std::array<rhi::IndirectArg, FrameSource::kBoundRows + 1> arguments{};
		for (std::uint32_t row = 0; row < FrameSource::kBoundRows; ++row) {
			arguments[row].kind = rhi::IndirectArgKind::ConstantBuffer;
			arguments[row].u.constantBuffer = { FrameSource::kBoundRowSpace, row };
		}
		arguments.back().kind = rhi::IndirectArgKind::DrawIndexed;
		return arguments;
	}

	/** @brief Any thread. */
	IndirectState GetIndirectState(const PipelineCatalog& a_catalog);
	std::vector<std::uint32_t> ZGroupsOf(const PipelineCatalog& a_catalog);
	bool IndirectStateValid(const PipelineCatalog& a_catalog);
	bool ZGroupPipelineReady(const PipelineCatalog& a_catalog, std::uint32_t a_setIndex);

	/** @brief The Z-prepass pipelines, but testing EQUAL against the finished depth and writing one colour target. For the capture's object picture. */
	struct PicturePipelines
	{
		std::vector<std::pair<rhi::PipelineHandle, rhi::PipelinePtr>> pipelines;  // the Z-prepass pipeline, its variant
		std::shared_ptr<const void> version;                                      // keeps the Z-prepass pipelines
		std::uint32_t failed = 0;
		std::string error;
	};
	/** @brief Any thread. Builds every pipeline here, which takes a while. */
	PicturePipelines MakePicturePipelines(const PipelineCatalog& a_catalog, rhi::Device a_device, std::span<const std::byte> a_pixel, DXGI_FORMAT a_target);

	struct ShadowIndirectState
	{
		rhi::PipelineLayoutHandle layout{};
		// Discarding pipelines draw after the others.
		std::span<const rhi::PipelineHandle> pipelines;
		std::span<const std::uint8_t> discards;
		rhi::CommandSignatureHandle drawSignature{};
		std::shared_ptr<const void> version;
		bool valid = false;

		/** @brief What a recording is made with. The version covers the pipelines. */
		auto Fields() const
		{
			using enum FieldUse;
			const auto& [layout_, pipelines_, discards_, drawSignature_, version_, valid_] = *this;
			return std::make_tuple(FieldOf("indirect.valid", valid_), FieldOf("indirect.version", version_), FieldOf("indirect.layout", layout_),
				FieldOf<Implied>("indirect.pipelines", pipelines_),
				FieldOf<Implied>("indirect.discards", discards_), FieldOf<Implied>("indirect.drawSignature", drawSignature_));
		}
	};

	/** @brief Any thread. Invalid if the format is not the set's. */
	ShadowIndirectState GetShadowIndirectState(const PipelineCatalog& a_catalog, DXGI_FORMAT a_shadowFormat);

	/** @brief Render thread. */
	bool FrameIndirectStateValid();
	ShadowIndirectState FrameShadowIndirectState();

	/** @brief The layouts the plain draws bind, made once at setup. */
	struct DirectDrawLayouts
	{
		rhi::PipelineLayoutHandle main{}, shadow{};
	};
	/** @brief Render thread. Null handles before setup. */
	DirectDrawLayouts GetDirectDrawLayouts();

	/** @brief Null while it waits or after it failed. The catalog's set version keeps the pipeline (IndirectState::version). */
	rhi::PipelineHandle ForwardPipelineOf(const PipelineCatalog* a_catalog, const ForwardPipelineKey& a_key, const ForwardTargets& a_targets);

	inline constexpr DXGI_FORMAT kFamilyIdFormat = DXGI_FORMAT_R32G32_UINT;

	struct FamilyPipelines
	{
		rhi::PipelineHandle depth{}, colour{}, colour2{};
		// 16 bytes, or 20 with a first instance word before them (24 indexed).
		rhi::CommandSignatureHandle drawSignature{};
		// 4 where the signature skips the record's instance word, else 0.
		std::uint64_t argumentsOffset = 0;
		std::uint32_t frontCCW = 0;  // for a resolve (VisibilityThenResolve)
		std::uint32_t pad = 0;
		bool operator==(const FamilyPipelines&) const = default;
	};
	static_assert(std::has_unique_object_representations_v<FamilyPipelines>);

	/** @brief Any thread. False while waiting or after failure. */
	bool CatalogFamilyPipelines(const PipelineCatalog* a_catalog, Api::DrawFamily a_family, FamilyPipelines& a_out);
}
