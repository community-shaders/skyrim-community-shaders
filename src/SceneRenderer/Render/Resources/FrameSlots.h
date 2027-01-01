#pragma once
#include "RenderGraph/BufferRef.h"
#include "RenderGraph/BufferRefs.h"
#include "SceneRenderer/Extensions/Commits.h"
#include "SceneRenderer/Render/Main/FrameLayout.h"
#include "SceneRenderer/Render/Resources/FrameTextureTables.h"
#include "SceneRenderer/Render/Resources/GpuLayouts.h"
#include "SceneRenderer/Shading/LightingConstants.h"
#include "SceneRenderer/Shading/LightingDescriptors.h"

// The main pass's capture, and the per-frame constant blocks' slots with the push words that name them.

namespace SceneRenderer::Draws
{
	/** @brief The targets and camera where the main pass's opaque batches or the depth pass start. */
	struct Capture
	{
		winrt::com_ptr<ID3D11Texture2D> depth;
		std::array<winrt::com_ptr<ID3D11Texture2D>, kColorTargets> targets;
		std::uint32_t targetCount = 0;
		float minDepth = 0.0f, maxDepth = 1.0f;
		// World transforms are relative to this camera. The engine has moved on by the time the epoch packs the constants.
		RE::NiPoint3 eye, previousEye;
	};

	Capture CaptureTargets();

	/** @brief The registered frame data's shapes and sources. The caller makes their copies. */
	std::vector<FrameBuffer> FrameBuffersOf();

	// The blocks sit at fixed slots so a record can name one before its contents exist. A slot is D3D11's constant buffer maximum.
	constexpr std::uint64_t kFrameSlotBytes = 65536;
	constexpr std::uint32_t kFrameSlotSharedLight = 2 * kConstantBufferRegisters;
	constexpr std::uint32_t kFrameSlotLighting = kFrameSlotSharedLight + 1;
	// The shared light slot starts with the zero block the main shadow layout reads. Its second half is every bindless draw's PS b3: Light
	// Limit Fix's zeroed StrictLightData or DCLF's own point light table.
	constexpr std::uint64_t kSharedLightBlockBytes = kFrameSlotBytes / 2;
	constexpr std::uint64_t kSharedLightBlockOffset = std::uint64_t(kFrameSlotSharedLight) * kFrameSlotBytes + kSharedLightBlockBytes;
	// Every register a draw's rows do not give. Each commit writes it.
	constexpr std::uint32_t kFrameSlotRecord = kFrameSlotLighting + 1;
	constexpr std::uint32_t kFrameSlotCount = kFrameSlotRecord + 1;
	constexpr std::uint64_t kFrameConstantBytes = std::uint64_t(kFrameSlotCount) * kFrameSlotBytes;

	// CS's shared and feature data are the same for both stages, so the vertex stage reads the pixel stage's slots.
	constexpr std::uint32_t kStageSharedBlocks = (1u << kSharedDataRegister) | (1u << kFeatureDataRegister);

	constexpr std::uint64_t FrameSlotOffset(bool a_pixelStage, std::uint32_t a_register)
	{
		const bool pixelSlot = a_pixelStage || ((kStageSharedBlocks >> a_register) & 1);
		return (std::uint64_t(pixelSlot ? kConstantBufferRegisters : 0u) + a_register) * kFrameSlotBytes;
	}
	// The lighting slot's rows (PS b13): frame lighting c0-c5, LOD fades c6-c13, the view's bits c14 (kViewBitsPixelFrameOffset),
	// the decal fade c15 (kDecalFadePixelFrameOffset), extras c16.
	constexpr std::uint64_t kExtrasPixelFrameOffset = std::uint64_t(kFrameSlotLighting) * kFrameSlotBytes + sizeof(FrameLighting) + sizeof(LodFadeFrame) + 32;
	static_assert(sizeof(FrameLighting) + sizeof(LodFadeFrame) + 32 == 16 * 16);
	// c14.x: the viewBits of the view the constants are for, 0 for the main view.
	constexpr std::uint64_t kViewBitsPixelFrameOffset = std::uint64_t(kFrameSlotLighting) * kFrameSlotBytes + sizeof(FrameLighting) + sizeof(LodFadeFrame);
	constexpr std::uint64_t kDecalFadePixelFrameOffset = kViewBitsPixelFrameOffset + 16;
	static_assert(kDecalFadePixelFrameOffset + sizeof(DecalFadeFrame) == kExtrasPixelFrameOffset);
	// Read through 16-byte-aligned pointers on Vulkan's descriptor-buffer model.
	static_assert(kFrameSlotBytes % 256 == 0 && sizeof(FrameLighting) % 16 == 0);
	// Core's frame constant rows, 16 bytes each, follow from c17.
	constexpr std::uint64_t FrameConstantRowOffset(std::uint32_t a_row) { return std::uint64_t(kFrameSlotLighting) * kFrameSlotBytes + std::uint64_t(a_row) * 16; }
	static_assert(sizeof(FrameFog) == 3 * 16);
	// Lighting's frame rows: VS b13 c8 and PS b13 c22 (Lighting.hlsl).
	constexpr std::uint64_t kLightingFrameVertexOffset = FrameSlotOffset(false, kFrameFogRegister) + sizeof(FrameFog) + kExtrasFrameVertexBytes;
	constexpr std::uint64_t kLightingFramePixelOffset = FrameConstantRowOffset(Extensions::kFrameConstantRowsEnd);
	static_assert(kLightingFrameVertexOffset % kFrameSlotBytes == 8 * 16 && kLightingFramePixelOffset % kFrameSlotBytes == 22 * 16);

	/** @brief Calls a_visit(pixel, register, block) for each pass-wide block, in ordinal order. */
	template <class F>
	void ForEachFrameBlock(F&& a_visit)
	{
		std::uint32_t block = 0;
		for (const bool pixel : { false, true }) {
			const std::uint32_t mask = pixel ? kFramePushPS : kFramePushVS;
			for (std::uint32_t r = 0; r < kConstantBufferRegisters; ++r)
				if ((mask >> r) & 1)
					a_visit(pixel, r, block++);
		}
	}

	/** @brief A register's block ordinal (FrameBlockViews::indices), or ~0u when it is not pass-wide. */
	inline std::uint32_t FrameBlockOrdinal(bool a_pixel, std::uint32_t a_register)
	{
		std::uint32_t ordinal = ~0u;
		ForEachFrameBlock([&](bool a_blockPixel, std::uint32_t a_blockRegister, std::uint32_t a_block) {
			if (a_blockPixel == a_pixel && a_blockRegister == a_register)
				ordinal = a_block;
		});
		return ordinal;
	}

	constexpr std::uint64_t FrameBlockOffset(bool a_pixel, std::uint32_t a_register)
	{
		if (a_pixel && a_register == 3)
			return kSharedLightBlockOffset;
		if (a_pixel && a_register == kFrameLightingRegister)
			return std::uint64_t(kFrameSlotLighting) * kFrameSlotBytes;
		return FrameSlotOffset(a_pixel, a_register);
	}

	/** @brief A pass's frame push words. The texture table's word is left 0 for PushFrameWords or HeldFrameWords. */
	inline std::array<std::uint32_t, kFramePushWords> FramePushWords(std::uint64_t a_frameConstants, RenderGraph::BufferRef a_frameConstantsRef, std::uint32_t a_blockTable)
	{
		std::array<std::uint32_t, kFramePushWords> words{};
		words[kFramePushBlocks] = a_blockTable;
		const std::uint64_t record = a_frameConstants + std::uint64_t(kFrameSlotRecord) * kFrameSlotBytes;
		words[kFramePushRecord] = static_cast<std::uint32_t>(record);
		words[kFramePushRecord + 1] = static_cast<std::uint32_t>(record >> 32);
		const RenderGraph::BufferRef recordRef = a_frameConstantsRef + std::uint64_t(kFrameSlotRecord) * kFrameSlotBytes;
		words[kFramePushRecordRef] = recordRef.viewSlot;
		words[kFramePushRecordRef + 1] = recordRef.byteOffset;
		return words;
	}

	/**
	 * @brief The uniform buffer views of a frame constants buffer's pass-wide blocks and record: a table of kFrameTableSlots views per face
	 * in one contiguous descriptor range, so a layout's PushIndex range binds a face's table from its first slot (TableBase).
	 */
	class FrameBlockViews
	{
	public:
		/**
		 * @brief Render thread. One table, or one per face with a_faceBlocks: face f's VS and PS b12 then view a_faceStride bytes of it at
		 * f * a_faceStride. Null, and logged, when a slot, view or needed contiguous range cannot be had. a_textures: the frame textures'
		 * tables of the record in a_frameConstants, null to make them.
		 */
		static std::shared_ptr<const FrameBlockViews> Create(rhi::Device a_device, const std::shared_ptr<org::Buffer>& a_frameConstants,
			const std::shared_ptr<org::Buffer>& a_faceBlocks = nullptr, std::uint32_t a_faceStride = 0, std::uint32_t a_faces = 1,
			std::shared_ptr<FrameTextureTables> a_textures = nullptr);
		/** @brief The offset is 256-aligned and the size a multiple of 256. */
		struct Block
		{
			std::uint64_t offset = 0;
			std::uint32_t bytes = 0;
		};
		/** @brief Views of other blocks, such as the D3D12 shadow views' SharedData and FeatureData. Null when one cannot be made. */
		static std::shared_ptr<const FrameBlockViews> CreateFor(rhi::Device a_device, const std::shared_ptr<org::Buffer>& a_buffer, std::span<const Block> a_blocks,
			const char* a_what);
		FrameBlockViews() = default;
		FrameBlockViews(const FrameBlockViews&) = delete;
		FrameBlockViews& operator=(const FrameBlockViews&) = delete;
		~FrameBlockViews();

		/** @brief A face's view indices, in ordinal order (a frame record's frameBlocks). */
		std::array<std::uint32_t, kFrameBlocks> FaceIndices(std::uint32_t a_face) const;
		/** @brief The first slot of a face's table (kFramePushBlocks). Not for CreateFor's views. */
		std::uint32_t TableBase(std::uint32_t a_face) const { return indices[0] + a_face * kFrameTableSlots; }

		std::array<std::uint32_t, kFrameBlocks> indices{};  // face 0's, or CreateFor's blocks'
		std::uint32_t faces = 1;
		// D3D12: the record's textures as tables, shared by all views that draw with the record. Null on Vulkan.
		std::shared_ptr<FrameTextureTables> textures;

	private:
		std::vector<rhi::DescriptorSlot> slots;
		std::shared_ptr<org::runtime::IDescriptorService> service;
		std::shared_ptr<const void> owner;  // the viewed buffers
	};

	/** @brief a_tables: the words' FrameBlockViews::textures. */
	inline void PushFrameWords(rhi::CommandList& a_list, std::array<std::uint32_t, kFramePushWords> a_words, FrameTextureTables* a_tables, const org::RunRef& a_run)
	{
		if (a_tables)
			a_words[kFramePushTextures] = a_tables->First(a_run);
		a_list.PushConstants(rhi::ShaderStage::AllGraphics, 0, kFramePushBinding, 0, kFramePushWords, a_words.data());
	}
	/** @brief Render thread, for a recording submitted once: names the last written record's texture table. Keep a_hold until the GPU is done. */
	inline void HeldFrameWords(std::array<std::uint32_t, kFramePushWords>& a_words, const FrameBlockViews* a_blocks, std::shared_ptr<const void>& a_hold)
	{
		if (!a_blocks || !a_blocks->textures)
			return;
		auto table = a_blocks->textures->Hold();
		a_words[kFramePushTextures] = table->first;
		a_hold = std::move(table);
	}

	/** @brief The main frame constants' push words, for draw passes outside IndirectDraws. */
	std::array<std::uint32_t, kFramePushWords> MainFramePushWords(std::uint64_t a_frameConstants, RenderGraph::BufferRef a_frameConstantsRef, const FrameBlockViews* a_blocks);
	/** @brief The main camera's frame push block in the shadow views' layout, with the zeroed shared light block as the zero block. */
	void MainShadowLayoutPush(std::uint64_t a_frameConstants, RenderGraph::BufferRef a_frameConstantsRef, std::uint32_t (&a_out)[kShadowPushWords]);
	/** @brief D3D12's form of MainShadowLayoutPush's words 4-13, read by ref and by view. Leaves words 0-3. */
	void MainShadowLayoutViews(RenderGraph::BufferRef a_frameConstantsRef, const FrameBlockViews& a_blocks, std::uint32_t (&a_out)[kShadowPushWords]);
	std::uint64_t LodFadeFrameAddress(std::uint64_t a_frameConstants);

	/** @brief The blocks packed into the frame slots for one epoch. */
	struct FrameBlocks
	{
		std::array<std::vector<std::byte>, kConstantBufferRegisters> vs, ps;
		std::uint32_t vsMask = 0, psMask = 0;  // the slots supplied
	};
}
