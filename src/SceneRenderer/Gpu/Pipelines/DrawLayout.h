#pragma once

// What a draw's shaders read, as the shaders lay it out: push words, pipeline and material rows, texture registers and the frame record.

#include <bit>
#include <cstddef>
#include <cstdint>

#include "RenderGraph/BufferRef.h"
#include "SceneRenderer/Extensions/Materials.h"
#include "SceneRenderer/Gpu/Pipelines/FramePush.h"
#include "SceneRenderer/Scene/Model/Records.h"
#include "SceneRenderer/Shading/ConstantEvaluator.h"

namespace SceneRenderer
{
	inline constexpr std::uint32_t kConstantBufferRegisters = 14;
	// The frame push words: the frame record's address and its ref (Common/DCLFFrameRecord.hlsli), then the first heap slots of the pass-wide
	// blocks' table (FrameBlockViews::TableBase) and, on D3D12, the frame textures' table (FrameTextureTables).
	inline constexpr std::uint32_t kFramePushRecord = 0;
	inline constexpr std::uint32_t kFramePushRecordRef = 2;
	inline constexpr std::uint32_t kFramePushBlocks = 4;
	inline constexpr std::uint32_t kFramePushTextures = 5;
	inline constexpr std::uint32_t kFramePushWords = 6;
	// Pass-wide blocks, in the frame push words' order. Read through uniform buffer descriptors, because blocks read by
	// address cost the colour pixel stage about 40 registers on NVIDIA.
	inline constexpr std::uint32_t kFrameBlocks = std::popcount(kFramePushVS) + std::popcount(kFramePushPS);
	// A block table ends with the frame record as a uniform buffer.
	inline constexpr std::uint32_t kFrameTableRecord = kFrameBlocks;
	inline constexpr std::uint32_t kFrameTableSlots = kFrameBlocks + 1;
	// A draw's push words. They must match DCLFPushData in DCLFObjects.hlsli. BasicRHI needs pushed addresses at even words, hence the
	// unused word 13.
	inline constexpr std::uint32_t kDrawPushPipelineRow = 0, kDrawPushMaterialRow = 2, kDrawPushObject = 4, kDrawPushVertexBuffer = 5, kDrawPushStreamBuffer = 9,
								   kDrawPushPermutation = 14, kDrawPushMaterialPS = 16, kDrawPushArgumentWords = 18;
	// The push range's size. Pulled draws use the words past the sequence's.
	inline constexpr std::uint32_t kDrawPushWords = 24;
	static_assert(kDrawPushWords % 2 == 0 && kDrawPushArgumentWords <= kDrawPushWords);
	static_assert(kDrawPushPipelineRow % 2 == 0 && kDrawPushMaterialRow % 2 == 0 && kDrawPushPermutation % 2 == 0 && kDrawPushMaterialPS % 2 == 0);
	// Push word w is sequence byte 4 + 4w.
	static_assert(offsetof(DrawSequence, pipelineRowAddress) == 4 + 4 * kDrawPushPipelineRow && offsetof(DrawSequence, materialRowAddress) == 4 + 4 * kDrawPushMaterialRow &&
				  offsetof(DrawSequence, objectIndex) == 4 + 4 * kDrawPushObject && offsetof(DrawSequence, vertexBufferRef) == 4 + 4 * kDrawPushVertexBuffer &&
				  offsetof(DrawSequence, streamBufferRef) == 4 + 4 * kDrawPushStreamBuffer &&
				  offsetof(DrawSequence, permutationAddress) == 4 + 4 * kDrawPushPermutation &&
				  offsetof(DrawSequence, psMaterialAddress) == 4 + 4 * kDrawPushMaterialPS &&
				  offsetof(DrawSequence, indexBufferAddress) == 4 + 4 * kDrawPushArgumentWords);
	// D3D12's SV_InstanceID does not count the first instance, so below Shader Model 6.8 plain draws push it (DCLFInstanceWord).
	inline constexpr std::uint32_t kDrawPushInstance = 23;
	static_assert(kDrawPushInstance < kDrawPushWords);
	// Z-prepass plain draws share a call per depth pipeline, so rows are read per draw through the sequence.
	inline constexpr std::uint32_t kZDrawPushSequences = 0;
	// Terrain Blending's depth offset (Utility.hlsl OFFSET_DEPTH), 1 for a terrain twin bucket's call.
	inline constexpr std::uint32_t kZDrawPushOffsetDepth = 4;
	// A shadow draw's vertex layout is in its caster's row, so its pushed one stays 0.
	inline constexpr std::uint32_t kShadowDrawPushSequences = 0, kShadowDrawPushMaterialRows = 2, kShadowDrawPushVertexLayout = 4;
	// CPU-driven direct draws push the per-frame object word, which the resident sequence does not hold. The GPU path pushes 0 for both.
	inline constexpr std::uint32_t kDirectDrawPushObjectWord = 6, kDirectDrawPushFlags = 7;
	inline constexpr std::uint32_t kDirectFlagObjectWord = 1;
	// The sequence holds rows as offsets from bases pushed once per list.
	inline constexpr std::uint32_t kDirectFlagRelativeRows = 2;
	inline constexpr std::uint32_t kDirectDrawPushRowBases = 8;
	static_assert(kDirectDrawPushObjectWord > kZDrawPushOffsetDepth && kDirectDrawPushObjectWord >= kShadowDrawPushVertexLayout + 2 && kDirectDrawPushFlags < kDrawPushWords);
	static_assert(kDirectDrawPushRowBases > kDirectDrawPushFlags && kDirectDrawPushRowBases + 4 <= kDrawPushWords);
	// The draw's instance names its record in the frame slot's draw buffer.
	inline constexpr std::uint32_t kDirectFlagDrawRecords = 4;
	inline constexpr std::uint32_t kDirectDrawPushDrawRecords = kDirectDrawPushRowBases + 4;
	static_assert(kDirectDrawPushDrawRecords + 2 <= kDrawPushWords && kDirectDrawPushDrawRecords % 2 == 0);
	// With bound rows (Backend::BoundDrawRows), the addresses the layout binds as constant buffers. Only direct draws push them.
	inline constexpr std::uint32_t kDrawPushBoundRows = kDirectDrawPushDrawRecords + 2;
	inline constexpr std::uint32_t kDrawPushBoundRowWords = 4;
	static_assert(kDrawPushBoundRows % 2 == 0 && kDrawPushBoundRows + kDrawPushBoundRowWords <= kDrawPushInstance);
	/** @brief sizeof(IndirectDraw) (Direct/Recorder.h). */
	inline constexpr std::uint32_t kIndirectDrawBytes = 28;
	inline constexpr std::uint32_t kSequenceDrawOffset = 92;
	static_assert(offsetof(DrawSequence, indexCount) == kSequenceDrawOffset);
	/** @brief With bound rows, a plain draw's arguments start with its rows' addresses, in place of the index buffer view it does not read. */
	inline constexpr std::uint32_t kSequenceBoundRowsOffset = kSequenceDrawOffset - 16;
	static_assert(offsetof(DrawSequence, indexBufferAddress) == kSequenceBoundRowsOffset);
	// The shadow views' layout. A draw pushes its material row address and object word. The rest is pushed once per view.
	inline constexpr std::uint32_t kShadowPushWords = 14;
	inline constexpr std::uint32_t kShadowPushFrameRecord = 0, kShadowPushFrameRecordRef = 2, kShadowPushViewBlock = 4, kShadowPushPerFrame = 6, kShadowPushZeros = 8,
								   kShadowPushSharedData = 10, kShadowPushFeatureData = 12;
	// D3D12 only: the frame record's constant buffer view. SharedData's word is a view index there and leaves this one free.
	inline constexpr std::uint32_t kShadowPushRecordView = kShadowPushSharedData + 1;
	static_assert(kShadowPushFrameRecordRef == kFramePushRecordRef, "Common/DCLFFrameRecord.hlsli reads both at one word");
	inline constexpr std::uint32_t kPerFrameVertexRegister = 12;  // ViewProj at c8
	inline constexpr std::uint32_t kSharedDataRegister = 5;
	inline constexpr std::uint32_t kFeatureDataRegister = 6;
	inline constexpr std::uint32_t kShadowRowDiffuseOffset = 16;

	// The main pass's rows. A draw names one material row and one pipeline row. They hold no addresses, so their bytes are the same in any backing.
	inline constexpr std::uint32_t kMaterialRowBytes = 1024;
	inline constexpr std::uint32_t kMaterialRowVS = 0, kMaterialRowPS = 256, kMaterialRowHeader = 768;
	inline constexpr std::uint32_t kMaterialRowVSBytes = 256, kMaterialRowPSBytes = 512;
	struct MaterialRowHeader
	{
		// The stages read these fields at fixed offsets.
		std::uint32_t feedbackTenancy = 0;  // SceneTables::materialTenancy
		// The row's index: the material's in the frame's material rows and in texture streaming's feedback.
		std::uint32_t slot = 0;
		RenderGraph::BufferRef feedbackRef;
		std::uint32_t textures[kPixelTextureSlots]{};
		std::uint32_t samplers[16]{};
		std::uint32_t features[Extensions::kFeatureTextureSlots]{};
		std::uint32_t featureFlags = 0;
		std::uint32_t reserved = 0;
		RenderGraph::BufferRef heightBounds;  // DCLF::HeightBounds of the height texture, or null
	};
	static_assert(kMaterialRowHeader + sizeof(MaterialRowHeader) <= kMaterialRowBytes);
	// Must match DCLFMaterialTextureIndex in DCLFObjects.hlsli and DCLFTextureFeedback in Lighting.hlsl.
	static_assert(offsetof(MaterialRowHeader, feedbackTenancy) == 0 && offsetof(MaterialRowHeader, slot) == 4 && offsetof(MaterialRowHeader, feedbackRef) == 8 && offsetof(MaterialRowHeader, textures) == 16 && offsetof(MaterialRowHeader, samplers) == 80 && offsetof(MaterialRowHeader, features) == 16 + 4 * 32 &&
				  offsetof(MaterialRowHeader, featureFlags) == 216 && offsetof(MaterialRowHeader, heightBounds) == 224);
	inline constexpr std::uint32_t kPipelineRowBytes = 1024;
	// Zero up to the permutation block. A stage's technique and geometry blocks (b0, b2) both start at the row, because a scene build takes
	// their values from the frame and the object.
	inline constexpr std::uint32_t kPipelineRowPermutation = 512, kPipelineRowHeader = 768;
	struct PipelineRowHeader
	{
		std::uint64_t reserved[6]{};
		std::uint32_t shadowMask = 0;         // t14
		std::uint32_t shadowMaskSampler = 0;  // s14
		std::uint64_t vertexLayout = 0;       // decoded by a pulled vertex stage
	};
	static_assert(kPipelineRowHeader + sizeof(PipelineRowHeader) <= kPipelineRowBytes);
	static_assert(offsetof(PipelineRowHeader, shadowMask) == 48 && offsetof(PipelineRowHeader, vertexLayout) == 56);  // DCLFPipeline*Index
	// Vulkan's PhysicalStorageBuffer loads assume 16-byte alignment, and D3D12's constant buffer views need 256.
	static_assert(kPipelineRowBytes % 256 == 0 && kMaterialRowBytes % 256 == 0);
	static_assert(kPipelineRowPermutation % 256 == 0 && kMaterialRowVS % 256 == 0 && kMaterialRowPS % 256 == 0);
	/** @brief The block addresses, as BuildDrawsCS writes them. */
	inline void SetSequenceBlocks(DrawSequence& a_sequence)
	{
		a_sequence.permutationAddress = a_sequence.pipelineRowAddress + kPipelineRowPermutation;
		a_sequence.psMaterialAddress = a_sequence.materialRowAddress + kMaterialRowPS;
	}
	inline constexpr std::uint32_t kTextureRegisters = 128;
	inline constexpr std::uint32_t kSamplerRegisters = 16;
	/** @brief The per-object record buffer. At the top of the range because the engine binds nothing there. */
	inline constexpr std::uint32_t kObjectBufferRegister = kTextureRegisters - 1;
	/** @brief The objects' extras rows. */
	inline constexpr std::uint32_t kExtrasBufferRegister = kTextureRegisters - 2;
	/** @brief The character light's noise, which the engine binds at t11. It alternates every frame, so the frame record supplies it. */
	inline constexpr std::uint32_t kCharacterLightRegister = kTextureRegisters - 3;
	// t124 is a feature's frame binding.
	/** @brief The objects' placement rows. */
	inline constexpr std::uint32_t kPlacementBufferRegister = kTextureRegisters - 5;
	/** @brief The frame's bone palettes. */
	inline constexpr std::uint32_t kPaletteBufferRegister = kTextureRegisters - 6;
	/** @brief The objects' shading rows by slot. */
	inline constexpr std::uint32_t kShadingBufferRegister = kTextureRegisters - 7;
	/** @brief Fade states and fade root rows. Unbound reads generation 0, no fade. */
	inline constexpr std::uint32_t kFadeStatesRegister = kTextureRegisters - 8;
	inline constexpr std::uint32_t kFadeRootsRegister = kTextureRegisters - 9;
	/** @brief The fade roots' seeds: a root's state until FadeStateCS first updates its generation. */
	inline constexpr std::uint32_t kFadeSeedsRegister = kTextureRegisters - 11;
	/** @brief The frame's per-object pixel rows, from PixelRowsCS. */
	inline constexpr std::uint32_t kPixelObjectsRegister = kTextureRegisters - 12;
	/** @brief The lowest register a vertex stage reads: Tree Wind's object LOD wind buffer (Features/TreeWind/TreeLodWind.h). */
	inline constexpr std::uint32_t kVertexTextureFirst = 99;

	/** @brief A buffer that device addresses point into. Stages turn it into a ref with DCLFRefFromBacking. */
	struct RecordBacking
	{
		RenderGraph::BufferRef ref;
		std::uint64_t address = 0;
		std::uint32_t bytes = 0;
		std::uint32_t pad[3]{};
	};
	static_assert(sizeof(RecordBacking) == 32);
	/** @brief Must match kDCLFBacking* in Common/DCLFFrameRecord.hlsli. */
	enum RecordBackingIndex : std::uint32_t
	{
		kBackingFrameConstants,
		kBackingPipelineRows,
		kBackingMaterialRows,
		kBackingShadowRows,
		kRecordBackings
	};

	struct DrawBindings
	{
		std::uint64_t vertexConstants[kConstantBufferRegisters];  // device addresses
		std::uint64_t pixelConstants[kConstantBufferRegisters];
		std::uint32_t textures[kTextureRegisters];  // descriptor heap indices
		std::uint32_t samplers[kSamplerRegisters];  // descriptor heap indices
		std::uint32_t frameBlocks[kFrameBlocks];    // uniform buffer heap indices of face 0's table
		RecordBacking backings[kRecordBackings];
		std::uint32_t padding[8];
	};
	static_assert(offsetof(DrawBindings, vertexConstants) == 0 && offsetof(DrawBindings, pixelConstants) == 112 && offsetof(DrawBindings, textures) == 224 &&
				  offsetof(DrawBindings, samplers) == 736 && offsetof(DrawBindings, backings) == 864);
	static_assert(sizeof(DrawBindings) % 256 == 0, "a uniform buffer view of a face's record starts and ends on 256 bytes");
}
