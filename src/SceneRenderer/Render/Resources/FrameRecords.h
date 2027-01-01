#pragma once

// Writes the frame record and the frame-wide rows (Resources/FrameSlots.h). Every commit that draws with frame constants writes through
// here, on the render thread.

#include "EnginePorts/Textures/GpuTextures.h"
#include "RenderGraph/BufferRef.h"
#include "SceneRenderer/Api/FrameBindings.h"
#include "SceneRenderer/Gpu/Pipelines/DrawPipelines.h"
#include "SceneRenderer/Render/Main/Resources.h"
#include "SceneRenderer/Render/Payload/Uploads.h"
#include "SceneRenderer/Render/Payload/Versioned.h"

#include <Resources/Buffers/Buffer.h>

#include <d3d11.h>
#include <winrt/base.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

struct ID3D11ShaderResourceView;

namespace SceneRenderer::Draws
{
	struct PayloadVersions;
	struct SceneBuffers;

	struct FrameValueIndices
	{
		std::uint32_t placements = 0, palettes = 0, shading = 0;
	};

	/** @brief Writes only the buffer registers. */
	void WriteRecordBuffers(DrawBindings& a_record, const PayloadVersions& a_parts, const FrameValueIndices& a_values, const NamedVersions& a_adopted,
		const SceneBuffers& a_scene, std::uint32_t a_frame);

	/** @brief The null descriptor of the dimension the draws declare a_register with. */
	std::uint32_t FrameNullIndex(std::uint32_t a_register);

	/** @brief Gives each register still kInvalidIndex its FrameNullIndex. */
	void FillEmptyRegisters(std::span<std::uint32_t, kTextureRegisters> a_textures);

	DrawBindings FrameRecordOf(std::uint64_t a_frameConstants, RenderGraph::BufferRef a_frameConstantsRef, const FrameBlockViews& a_blocks, std::uint32_t a_vsMask, std::uint32_t a_psMask, std::span<const std::uint32_t, kTextureRegisters> a_frameTextures,
		const PayloadVersions& a_parts, const FrameValueIndices& a_values, const NamedVersions& a_adopted, const SceneBuffers& a_scene,
		std::uint32_t a_frame);

	/** @brief Writes the backings the stages use to turn device addresses into refs. */
	void WriteRecordBackings(DrawBindings& a_record, RenderGraph::BufferRef a_constantsRef, std::uint64_t a_constants, std::uint64_t a_constantsBytes,
		const PayloadVersions& a_parts);

	/** @brief Stages the zero block and the zeroed Light Limit Fix light block once. */
	void ZeroSharedLightOnce(CommitUploads& a_uploads, const std::shared_ptr<org::Buffer>& a_target, bool& a_zeroed);

	/** @brief Latches this frame's frame-wide rows, in ascending row order. a_viewBits: 0 for the main view. */
	void LatchFrameRows(LatchedUploads& a_latched, const std::shared_ptr<org::Buffer>& a_target, std::uint32_t a_viewBits = 0);
	/** @brief Calls a_add for each write LatchFrameRows makes, in its order. */
	void FrameRowWrites(void (*a_add)(void* a_context, std::size_t a_bytes, std::uint64_t a_offset), void* a_context);

	/** @brief Fatal when the registration's contents are not of the registered size. */
	void LatchFrameBuffer(LatchedUploads& a_latched, const FrameBuffer& a_frameBuffer);

	/** @brief CS's SharedData (PS b5) and FeatureData (PS b6) as last uploaded, or empty. */
	std::span<const std::byte> SharedDataBlock();
	std::span<const std::byte> FeatureDataBlock();

	/**
	 * @brief Render thread. What the main view's draws, or the reflection faces', read at a_register from t16 up: the registered a_texture's
	 * graph resource, or a null view. a_texture may be null. kInvalidIndex when the main view's texture is published and can't be read.
	 */
	std::uint32_t FrameTextureAt(const Api::FrameTexture* a_texture, std::uint32_t a_register, bool a_faces);
}
