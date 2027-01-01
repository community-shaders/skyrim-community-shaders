// The main pass's captured targets and the frame constants buffer's views.
#include "Deferred.h"
#include "EnginePorts/Tripwire/Tripwire.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Native/WorldPass.h"
#include "RenderGraph/Relocation/Holders.h"
#include "SceneRenderer/Extensions/Registry.h"
#include "SceneRenderer/Render/Internal.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/FrameCamera.h"

#include <OpenRenderGraph/Host/HostAccess.h>
#include <OpenRenderGraph/Host/HostOptions.h>
#include <Render/RenderGraph/RenderGraph.h>
#include <Render/Runtime/IDescriptorService.h>

namespace SceneRenderer::Draws
{
	std::shared_ptr<const FrameBlockViews> FrameBlockViews::Create(rhi::Device a_device, const std::shared_ptr<org::Buffer>& a_frameConstants,
		const std::shared_ptr<org::Buffer>& a_faceBlocks, std::uint32_t a_faceStride, std::uint32_t a_faces,
		std::shared_ptr<FrameTextureTables> a_textures)
	{
		auto* host = RenderGraphRuntime::Get().Host();
		auto service = host && org::host::Graph(*host) ? org::host::Graph(*host)->RetainDescriptorService() : nullptr;
		const std::uint32_t faces = a_faceBlocks ? std::max(a_faces, 1u) : 1u;
		if (!service || !a_frameConstants) {
			logger::error("[DCLF] frame block views: no descriptor service");
			return nullptr;
		}
		// One range, since a PushIndex range binds a face's kFrameTableSlots from its first.
		auto range = service->AllocateDescriptorSlotRange(rhi::DescriptorHeapType::CbvSrvUav, true, faces * kFrameTableSlots);
		if (range.size() != faces * kFrameTableSlots) {
			for (const auto& slot : range)
				service->RetireDescriptorSlot(slot);
			logger::error("[DCLF] frame block views: the descriptor service gave no range of {} slots", faces * kFrameTableSlots);
			return nullptr;
		}
		auto views = std::make_shared<FrameBlockViews>();
		if (::RenderGraph::Backend::IsD3D12())
			views->textures = a_textures ? std::move(a_textures) : FrameTextureTables::Create(a_device);
		views->service = std::move(service);
		views->slots = std::move(range);
		views->owner = std::make_shared<std::pair<std::shared_ptr<org::Buffer>, std::shared_ptr<org::Buffer>>>(a_frameConstants, a_faceBlocks);
		views->faces = faces;
		// The views name native resources, so the buffers never move.
		const auto constants = ::RenderGraph::Relocation::PinnedResource(*a_frameConstants).GetHandle();
		const auto faceBlocks = a_faceBlocks ? ::RenderGraph::Relocation::PinnedResource(*a_faceBlocks).GetHandle() : constants;
		bool made = true;
		for (std::uint32_t f = 0; f < faces && made; ++f)
			ForEachFrameBlock([&](bool a_pixel, std::uint32_t a_register, std::uint32_t a_block) {
				if (!made)
					return;
				const rhi::DescriptorSlot& slot = views->slots[f * kFrameTableSlots + a_block];
				const bool face = a_faceBlocks && a_register == kPerFrameVertexRegister;
				// The shared light block is half a slot.
				const std::uint64_t bytes = face ? a_faceStride : a_pixel && a_register == 3 ? kSharedLightBlockBytes :
				                                                                               kFrameSlotBytes;
				const std::uint64_t offset = face ? std::uint64_t(f) * a_faceStride : FrameBlockOffset(a_pixel, a_register);
				const rhi::CbvDesc desc{ .byteOffset = offset, .byteSize = static_cast<std::uint32_t>(bytes) };
				if (a_device.CreateConstantBufferView(slot, face ? faceBlocks : constants, desc) != rhi::Result::Ok) {
					logger::error("[DCLF] frame block views: face {} block {} ({} bytes at {}) could not be made", f, a_block, bytes, offset);
					made = false;
				}
			});
		// ViewEpoch's push words name the same record.
		for (std::uint32_t f = 0; f < faces && made; ++f) {
			const rhi::CbvDesc desc{ .byteOffset = std::uint64_t(kFrameSlotRecord) * kFrameSlotBytes + std::uint64_t(f) * sizeof(DrawBindings),
				.byteSize = static_cast<std::uint32_t>(sizeof(DrawBindings)) };
			if (a_device.CreateConstantBufferView(views->slots[f * kFrameTableSlots + kFrameTableRecord], constants, desc) != rhi::Result::Ok) {
				logger::error("[DCLF] frame block views: face {}'s record ({} bytes at {}) could not be made", f, desc.byteSize, desc.byteOffset);
				made = false;
			}
		}
		if (!made || (::RenderGraph::Backend::IsD3D12() && !views->textures))
			return nullptr;
		views->indices = views->FaceIndices(0);
		return views;
	}

	std::array<std::uint32_t, kFrameBlocks> FrameBlockViews::FaceIndices(std::uint32_t a_face) const
	{
		std::array<std::uint32_t, kFrameBlocks> out{};
		const std::uint32_t first = std::min(a_face, faces - 1) * kFrameTableSlots;
		for (std::uint32_t b = 0; b < kFrameBlocks && first + b < slots.size(); ++b)
			out[b] = slots[first + b].index;
		return out;
	}

	std::shared_ptr<const FrameBlockViews> FrameBlockViews::CreateFor(rhi::Device a_device, const std::shared_ptr<org::Buffer>& a_buffer, std::span<const Block> a_blocks,
		const char* a_what)
	{
		auto* host = RenderGraphRuntime::Get().Host();
		auto service = host && org::host::Graph(*host) ? org::host::Graph(*host)->RetainDescriptorService() : nullptr;
		if (!service || !a_buffer || a_blocks.size() > kFrameBlocks) {
			logger::error("[DCLF] {} views: no descriptor service", a_what);
			return nullptr;
		}
		auto views = std::make_shared<FrameBlockViews>();
		views->service = std::move(service);
		views->owner = a_buffer;
		// The views name the native resource, so the buffer never moves.
		const auto resource = ::RenderGraph::Relocation::PinnedResource(*a_buffer).GetHandle();
		for (std::uint32_t b = 0; b < a_blocks.size(); ++b) {
			const rhi::DescriptorSlot slot = views->service->AllocateDescriptorSlot(rhi::DescriptorHeapType::CbvSrvUav, true);
			views->slots.push_back(slot);
			const rhi::CbvDesc desc{ .byteOffset = a_blocks[b].offset, .byteSize = a_blocks[b].bytes };
			if (!slot.heap.valid() || a_device.CreateConstantBufferView(slot, resource, desc) != rhi::Result::Ok) {
				logger::error("[DCLF] {} views: the view of block {} ({} bytes at {}) could not be made", a_what, b, a_blocks[b].bytes, a_blocks[b].offset);
				return nullptr;
			}
			views->indices[b] = slot.index;
		}
		return views;
	}

	FrameBlockViews::~FrameBlockViews()
	{
		for (const auto& slot : slots)
			if (slot.heap.valid())
				service->RetireDescriptorSlotWithOwner(slot, owner);
	}

	namespace
	{
		template <class View>
		winrt::com_ptr<ID3D11Texture2D> TextureOf(View* a_view)
		{
			auto* view = RenderGraph::Engine::Tripwire::Unwrap(a_view);
			if (!view)
				return nullptr;
			winrt::com_ptr<ID3D11Resource> resource;
			view->GetResource(resource.put());
			return resource.try_as<ID3D11Texture2D>();
		}
	}

	Capture CaptureTargets()
	{
		Capture capture;
		// Never from what is bound.
		if (RenderGraph::Engine::Native::WorldPass::InRenderWorld()) {
			// The deferred pass's set and the main depth.
			auto* renderer = CS_ENGINE_READ(Renderer, globals::game::renderer);
			const auto& set = Deferred::kTargets;
			for (std::uint32_t i = 0; i < set.size() && i < kColorTargets; ++i) {
				capture.targets[i] = TextureOf(renderer->GetRuntimeData().renderTargets[set[i]].RTV);
				if (capture.targets[i])
					capture.targetCount = i + 1;
			}
			capture.depth = TextureOf(renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN].views[0]);
		} else if (RenderGraph::Engine::Native::WorldPass::InRenderDepth()) {
			auto* renderer = CS_ENGINE_READ(Renderer, globals::game::renderer);
			capture.depth = TextureOf(renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN].views[0]);
		} else {
			RenderGraph::Fatal("DCLF capture", "the targets were read outside the depth pass and the world pass");
		}
		// Rows are stored relative to the camera b12 draws with. The previous one is the camera this render side drew last.
		const auto eyes = Snapshot::FrameCamera::EyesOf(Snapshot::FrameCamera::Main());
		capture.eye = eyes.eye;
		capture.previousEye = eyes.previous;
		// The revision gives the size (PostRevisionInputs). The main pass draws inside the pre-resolve's first depth shift window, and the
		// Z-prepass takes the same range so both rasterise alike.
		const auto range = RenderGraph::Engine::Native::WorldPass::DepthRange(true);
		capture.minDepth = range[0];
		capture.maxDepth = range[1];
		return capture;
	}

	std::vector<FrameBuffer> FrameBuffersOf()
	{
		std::vector<FrameBuffer> result;
		for (const auto& data : Extensions::RegisteredFrameData())
			result.push_back({ .textureRegister = data.textureRegister, .stride = data.stride, .elements = data.elements, .contents = data.contents });
		return result;
	}

	std::array<std::uint32_t, kFramePushWords> MainFramePushWords(std::uint64_t a_frameConstants, RenderGraph::BufferRef a_frameConstantsRef, const FrameBlockViews* a_blocks)
	{
		return FramePushWords(a_frameConstants, a_frameConstantsRef, a_blocks ? a_blocks->TableBase(0) : 0u);
	}

	void MainShadowLayoutPush(std::uint64_t a_frameConstants, RenderGraph::BufferRef a_frameConstantsRef, std::uint32_t (&a_out)[kShadowPushWords])
	{
		auto split = [](std::uint32_t* a_words, std::uint64_t a_value) {
			a_words[0] = static_cast<std::uint32_t>(a_value);
			a_words[1] = static_cast<std::uint32_t>(a_value >> 32);
		};
		split(a_out + kShadowPushFrameRecord, a_frameConstants + std::uint64_t(kFrameSlotRecord) * kFrameSlotBytes);
		const RenderGraph::BufferRef recordRef = a_frameConstantsRef + std::uint64_t(kFrameSlotRecord) * kFrameSlotBytes;
		a_out[kShadowPushFrameRecordRef] = recordRef.viewSlot;
		a_out[kShadowPushFrameRecordRef + 1] = recordRef.byteOffset;
		split(a_out + kShadowPushViewBlock, a_frameConstants + FrameSlotOffset(false, 0));
		split(a_out + kShadowPushPerFrame, a_frameConstants + FrameSlotOffset(false, kPerFrameVertexRegister));
		split(a_out + kShadowPushZeros, a_frameConstants + std::uint64_t(kFrameSlotSharedLight) * kFrameSlotBytes);
		split(a_out + kShadowPushSharedData, a_frameConstants + FrameSlotOffset(false, kSharedDataRegister));
		split(a_out + kShadowPushFeatureData, a_frameConstants + FrameSlotOffset(false, kFeatureDataRegister));
	}

	void MainShadowLayoutViews(RenderGraph::BufferRef a_frameConstantsRef, const FrameBlockViews& a_blocks, std::uint32_t (&a_out)[kShadowPushWords])
	{
		auto ref = [&](std::uint32_t a_word, RenderGraph::BufferRef a_ref) {
			a_out[a_word] = a_ref.viewSlot;
			a_out[a_word + 1] = a_ref.byteOffset;
		};
		ref(kShadowPushViewBlock, a_frameConstantsRef + FrameSlotOffset(false, 0));
		ref(kShadowPushPerFrame, a_frameConstantsRef + FrameSlotOffset(false, kPerFrameVertexRegister));
		ref(kShadowPushZeros, a_frameConstantsRef + std::uint64_t(kFrameSlotSharedLight) * kFrameSlotBytes);
		auto view = [&](std::uint32_t a_word, std::uint32_t a_register) {
			a_out[a_word] = a_blocks.indices[FrameBlockOrdinal(false, a_register)];
			a_out[a_word + 1] = 0;
		};
		view(kShadowPushSharedData, kSharedDataRegister);
		view(kShadowPushFeatureData, kFeatureDataRegister);
		a_out[kShadowPushRecordView] = a_blocks.TableBase(0) + kFrameTableRecord;
	}

	std::uint64_t LodFadeFrameAddress(std::uint64_t a_frameConstants)
	{
		return a_frameConstants + std::uint64_t(kFrameSlotLighting) * kFrameSlotBytes + sizeof(FrameLighting);
	}
}
