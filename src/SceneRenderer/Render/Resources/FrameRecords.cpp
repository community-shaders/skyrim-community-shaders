// Render thread.
#include "SceneRenderer/Render/Resources/FrameRecords.h"
#include "RenderGraph/BufferRefs.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/PublishedResources.h"
#include "SceneRenderer/Render/Internal.h"
#include "Utils/Zones.h"

#include "SceneRenderer/Api/LightVolumes.h"
#include "SceneRenderer/Extensions/Commits.h"
#include "SceneRenderer/Extensions/Registry.h"
#include "SceneRenderer/Shading/FrameGlobals.h"
#include "SceneRenderer/Shading/LightingDescriptors.h"

#include <algorithm>
#include <cstring>

namespace SceneRenderer::Draws
{
	namespace
	{
		// The frame's point lights at PS b3 without Light Limit Fix.
		struct GpuPointLight
		{
			float positionRadius[4];
			float color[3];
			std::uint32_t flags;  // shadow mask channel + 1 under kPointLightShadowChannel, plus kPointLightAffectsLand
		};
		struct GpuPointLightTable
		{
			std::uint32_t counts[4];
			GpuPointLight lights[kPointLightTableLights];
		};
		static_assert(sizeof(GpuPointLight) == 32 && sizeof(GpuPointLightTable) == 16 + 32 * kPointLightTableLights);
		static_assert(sizeof(GpuPointLightTable) <= kSharedLightBlockBytes);
		constexpr std::uint32_t kPointLightShadowChannel = 0xFFu;
		constexpr std::uint32_t kPointLightAffectsLand = 0x100u;

		/** @brief Render thread. The selectable shadow lights first: the shader counts a draw's first ShadowCount lights as shadow lights. */
		const GpuPointLightTable& SamplePointLightTable()
		{
			static GpuPointLightTable table{};
			static std::array<Api::PointLight, kPointLightTableLights> lights{};
			const std::uint32_t count = Api::SamplePointLights(lights.data(), kPointLightTableLights);
			const auto shadowChannel = [](const Api::PointLight& a_light) { return a_light.shadowMaskIndex < 4 ? a_light.shadowMaskIndex + 1 : 0u; };
			std::stable_partition(lights.begin(), lights.begin() + count, [&](const Api::PointLight& a_light) { return shadowChannel(a_light) != 0; });
			table = {};
			table.counts[0] = count;
			for (std::uint32_t i = 0; i < count; ++i) {
				const auto& light = lights[i];
				auto& row = table.lights[i];
				std::memcpy(row.positionRadius, light.position, sizeof(light.position));
				row.positionRadius[3] = light.radius;
				std::memcpy(row.color, light.color, sizeof(light.color));
				row.flags = (shadowChannel(light) & kPointLightShadowChannel) | (light.affectsLand ? kPointLightAffectsLand : 0u);
			}
			return table;
		}
	}

	void WriteRecordBuffers(DrawBindings& a_record, const PayloadVersions& a_parts, const FrameValueIndices& a_values, const NamedVersions& a_adopted,
		const SceneBuffers& a_scene, std::uint32_t a_frame)
	{
		a_record.textures[kObjectBufferRegister] = a_parts[PayloadPart::Objects].srvIndex;
		a_record.textures[kExtrasBufferRegister] = a_parts[PayloadPart::Extras].srvIndex;
		a_record.textures[kPlacementBufferRegister] = a_values.placements;
		a_record.textures[kPaletteBufferRegister] = a_values.palettes;
		a_record.textures[kShadingBufferRegister] = a_values.shading;
		Extensions::FrameBindingValues bindings;
		Extensions::FrameBindingValuesOf(a_adopted, a_scene, a_frame, bindings, true);
		// With the fade root states and rows that every draw's alpha reads.
		Extensions::WriteFrameBindings(bindings, a_record.textures);
	}

	std::uint32_t FrameNullIndex(std::uint32_t a_register)
	{
		return DCLF::GpuTextures::Get().NullIndex(Extensions::FrameNullKind(a_register));
	}

	void FillEmptyRegisters(std::span<std::uint32_t, kTextureRegisters> a_textures)
	{
		for (std::uint32_t t = 0; t < kTextureRegisters; ++t)
			if (a_textures[t] == kInvalidIndex)
				a_textures[t] = FrameNullIndex(t);
	}

	DrawBindings FrameRecordOf(std::uint64_t a_frameConstants, RenderGraph::BufferRef a_frameConstantsRef, const FrameBlockViews& a_blocks, std::uint32_t a_vsMask, std::uint32_t a_psMask, std::span<const std::uint32_t, kTextureRegisters> a_frameTextures,
		const PayloadVersions& a_parts, const FrameValueIndices& a_values, const NamedVersions& a_adopted, const SceneBuffers& a_scene,
		std::uint32_t a_frame)
	{
		DrawBindings record{};
		for (std::uint32_t r = 0; r < kConstantBufferRegisters; ++r) {
			record.vertexConstants[r] = ((a_vsMask >> r) & 1) ? a_frameConstants + FrameSlotOffset(false, r) : 0;
			record.pixelConstants[r] = ((a_psMask >> r) & 1) ? a_frameConstants + FrameSlotOffset(true, r) : 0;
		}
		record.pixelConstants[3] = a_frameConstants + kSharedLightBlockOffset;
		record.pixelConstants[kFrameLightingRegister] = a_frameConstants + std::uint64_t(kFrameSlotLighting) * kFrameSlotBytes;
		std::ranges::copy(a_blocks.indices, record.frameBlocks);
		std::ranges::copy(a_frameTextures, record.textures);
		WriteRecordBuffers(record, a_parts, a_values, a_adopted, a_scene, a_frame);
		FillEmptyRegisters(record.textures);
		WriteRecordBackings(record, a_frameConstantsRef, a_frameConstants, kFrameConstantBytes, a_parts);
		return record;
	}

	void WriteRecordBackings(DrawBindings& a_record, RenderGraph::BufferRef a_constantsRef, std::uint64_t a_constants, std::uint64_t a_constantsBytes,
		const PayloadVersions& a_parts)
	{
		auto backing = [&](RecordBackingIndex a_index, RenderGraph::BufferRef a_ref, std::uint64_t a_address, std::uint64_t a_bytes) {
			auto& entry = a_record.backings[a_index];
			entry.ref = a_ref;
			entry.address = a_ref ? a_address : 0;
			entry.bytes = a_ref ? static_cast<std::uint32_t>(std::min<std::uint64_t>(a_bytes, UINT32_MAX)) : 0u;
		};
		backing(kBackingFrameConstants, a_constantsRef, a_constants, a_constantsBytes);
		const auto& pipelineRows = a_parts[PayloadPart::PipelineRows];
		const auto& materialRows = a_parts[PayloadPart::MaterialRows];
		const auto& shadowRows = a_parts[PayloadPart::ShadowRows];
		backing(kBackingPipelineRows, pipelineRows.ref, pipelineRows.address, pipelineRows.units * kPipelineRowBytes);
		backing(kBackingMaterialRows, materialRows.ref, materialRows.address, materialRows.units * kMaterialRowBytes);
		backing(kBackingShadowRows, shadowRows.ref, shadowRows.address, shadowRows.units * sizeof(ShadowMaterialRow));
	}

	void ZeroSharedLightOnce(CommitUploads& a_uploads, const std::shared_ptr<org::Buffer>& a_target, bool& a_zeroed)
	{
		if (a_zeroed)
			return;
		static const std::array<std::uint32_t, kZeroBlockBytes / 4> zeroLight{};
		// The zero block, and Light Limit Fix's StrictLightData at PS b3.
		a_uploads(a_target, zeroLight.data(), sizeof(zeroLight), std::uint64_t(kFrameSlotSharedLight) * kFrameSlotBytes);
		if (!Api::PointLightsActive())
			a_uploads(a_target, zeroLight.data(), sizeof(zeroLight), kSharedLightBlockOffset);
		a_zeroed = true;
	}

	void LatchFrameRows(LatchedUploads& a_latched, const std::shared_ptr<org::Buffer>& a_target, std::uint32_t a_viewBits)
	{
		// Every commit, since latching only on change would change the frame's shape.
		const auto& frameCapture = Scene::FrameView::Get().GetFrameCapture();
		a_latched(a_target, frameCapture.lighting.data(), sizeof(frameCapture.lighting), std::uint64_t(kFrameSlotLighting) * kFrameSlotBytes);
		const LodFadeFrame lodFadeFrame = SampleLodFadeFrame();
		a_latched(a_target, &lodFadeFrame, sizeof(lodFadeFrame), std::uint64_t(kFrameSlotLighting) * kFrameSlotBytes + sizeof(FrameLighting));
		// A reflection face's draws are reflection draws (the shaders' InReflection).
		const std::uint32_t viewBits[4]{ a_viewBits, 0, 0, 0 };
		a_latched(a_target, viewBits, sizeof(viewBits), kViewBitsPixelFrameOffset);
		const DecalFadeFrame decalFade = SampleDecalFadeFrame();
		a_latched(a_target, &decalFade, sizeof(decalFade), kDecalFadePixelFrameOffset);
		a_latched(a_target, frameCapture.fog.data(), sizeof(FrameFog), FrameSlotOffset(false, kFrameFogRegister));
		const ExtrasFrame extrasFrame = SampleExtrasFrame();
		a_latched(a_target, &extrasFrame, kExtrasFrameVertexBytes, FrameSlotOffset(false, kFrameFogRegister) + sizeof(FrameFog));
		const auto lightingVertex = SampleLightingFrameVertex(Scene::FrameView::Get().GetTables().techniqueFrame.highDetailRange);
		a_latched(a_target, &lightingVertex, sizeof(lightingVertex), kLightingFrameVertexOffset);
		a_latched(a_target, extrasFrame.projectedGlobals, sizeof(extrasFrame.projectedGlobals), kExtrasPixelFrameOffset);
		// In ascending order, as FrameRowWrites lays them out.
		for (const auto& row : Extensions::RegisteredFrameConstantRows()) {
			float value[4]{};
			if (row.capture)
				std::memcpy(value, &FrameGlobals::Current().features[row.first], sizeof(value));
			else
				row.sample(value);
			a_latched(a_target, value, sizeof(value), FrameConstantRowOffset(row.row));
		}
		const auto lightingPixel = SampleLightingFramePixel(frameCapture.fog);
		a_latched(a_target, &lightingPixel, sizeof(lightingPixel), kLightingFramePixelOffset);
		if (Api::PointLightsActive()) {
			const auto& table = SamplePointLightTable();
			a_latched(a_target, &table, sizeof(table), kSharedLightBlockOffset);
		}
	}

	void FrameRowWrites(void (*a_add)(void* a_context, std::size_t a_bytes, std::uint64_t a_offset), void* a_context)
	{
		a_add(a_context, sizeof(Scene::FrameView::FrameCapture::lighting), std::uint64_t(kFrameSlotLighting) * kFrameSlotBytes);
		a_add(a_context, sizeof(LodFadeFrame), std::uint64_t(kFrameSlotLighting) * kFrameSlotBytes + sizeof(FrameLighting));
		a_add(a_context, sizeof(std::uint32_t[4]), kViewBitsPixelFrameOffset);
		a_add(a_context, sizeof(DecalFadeFrame), kDecalFadePixelFrameOffset);
		a_add(a_context, sizeof(FrameFog), FrameSlotOffset(false, kFrameFogRegister));
		a_add(a_context, kExtrasFrameVertexBytes, FrameSlotOffset(false, kFrameFogRegister) + sizeof(FrameFog));
		a_add(a_context, sizeof(LightingFrameVertex), kLightingFrameVertexOffset);
		a_add(a_context, sizeof(ExtrasFrame::projectedGlobals), kExtrasPixelFrameOffset);
		for (const auto& row : Extensions::RegisteredFrameConstantRows())
			a_add(a_context, sizeof(float[4]), FrameConstantRowOffset(row.row));
		a_add(a_context, sizeof(LightingFramePixel), kLightingFramePixelOffset);
		if (Api::PointLightsActive())
			a_add(a_context, sizeof(GpuPointLightTable), kSharedLightBlockOffset);
	}

	void LatchFrameBuffer(LatchedUploads& a_latched, const FrameBuffer& a_frameBuffer)
	{
		const auto contents = a_frameBuffer.contents();
		if (const std::size_t bytes = std::size_t(a_frameBuffer.elements) * a_frameBuffer.stride; contents.size() != bytes)
			::RenderGraph::Fatal("DCLF frame data", fmt::format("t{} was registered with {} bytes and gives {}", a_frameBuffer.textureRegister, bytes, contents.size()));
		a_latched(a_frameBuffer.copy, contents.data(), contents.size(), 0);
	}

	std::span<const std::byte> SharedDataBlock()
	{
		const auto* state = globals::state;
		return state ? std::as_bytes(std::span(&state->lastSharedData, 1)) : std::span<const std::byte>();
	}

	std::span<const std::byte> FeatureDataBlock()
	{
		const auto* state = globals::state;
		return state ? std::as_bytes(std::span(state->lastFeatureData)) : std::span<const std::byte>();
	}

	std::uint32_t FrameTextureAt(const Api::FrameTexture* a_texture, std::uint32_t a_register, bool a_faces)
	{
		std::uint32_t index = 0;
		// The faces read their own published ids, never the main view's texture.
		if (a_texture && a_faces && a_texture->FacesOwnIds())
			return Extensions::DeclaredTextureIndex(a_texture->facesGraphResources, index) ? index : FrameNullIndex(a_register);
		if (a_register == kCharacterLightRegister && Extensions::AdaptedLuminanceTextureIndex(index))
			return index;
		// The faces' graphs do not declare another view's registration.
		if (!a_texture || (a_faces && !a_texture->faces))
			return FrameNullIndex(a_register);
		if (Extensions::FrameTextureIndex(*a_texture, index, a_faces))
			return index;
		// A feature that is off may name an id nobody published. Every graph build declares the published ones a registration lists, so one that
		// can't be read is a fault.
		return !a_faces && PublishedResources::IsPublished(Extensions::MainGraphIdOf(*a_texture)) ? kInvalidIndex : FrameNullIndex(a_register);
	}
}
