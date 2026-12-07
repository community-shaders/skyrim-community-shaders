// The engine draw families' shared pieces.

// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "Features/DrawcallLimitFix/Diagnostics/Zones.h"
#include "Features/DrawcallLimitFix/Core/Engine/Family/EngineDrawFamily.h"
#include "Snapshot/EngineReads.h"

#include "Features/DrawcallLimitFix/Core/Engine/HookSites.h"
#include "Features/DrawcallLimitFix/Core/Extensions/FrameBindings.h"
#include "Features/DrawcallLimitFix/Core/Extensions/Registry.h"
#include "Features/DrawcallLimitFix/Core/Gpu/GpuResources.h"
#include "Features/DrawcallLimitFix/Core/Gpu/GpuTextures.h"

#include "Globals.h"
#include "RenderGraph/Engine/MainTick.h"
#include "RenderGraph/FrameClock.h"
#include "RenderGraph/Engine/Native/Native.h"
#include "Utils/Switches.h"
#include "RenderGraph/PublishedResources.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "RenderGraph/Engine/Tripwire/Tripwire.h"
#include "RenderGraph/Engine/Native/WorldPass.h"
#include "RenderGraph/Engine/Targets/TargetRef.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/Frame/Variables.h"
#include "Snapshot/FrameCamera.h"
#include "Utils/Logging.h"

#include <Render/PassBuilders.h>

#include <algorithm>
#include <cstring>
#include <format>

namespace DCLF::Family
{
	namespace
	{
		struct Taker
		{
			std::string family;
			DrawTaker take = nullptr;
		};

		// Filled at install on the main thread and never changed while the game draws.
		std::vector<Taker>& Takers()
		{
			static std::vector<Taker> takers;
			return takers;
		}

		/**
		 * @brief Sets the VertexDesc and triangle list topology the engine's draw function sets before SetDirtyStates (DrawTriShape SE
		 * 0x140d6bfe0, AE 0x140e464d0). So a taker reads the state the engine's draw would apply, not the previous draw's.
		 */
		void SetDrawState(std::uint64_t a_vertexDesc)
		{
			using Flags = RE::BSGraphics::ShaderFlags;
			auto& shadow = CS_ENGINE_READ(ShadowState, RecordTime, RE::BSGraphics::RendererShadowState::GetSingleton())->GetRuntimeData();
			if (shadow.vertexDesc != a_vertexDesc) {
				shadow.vertexDesc = a_vertexDesc;
				shadow.stateUpdateFlags.set(Flags::DIRTY_VERTEX_DESC);
			}
			if (shadow.topology != D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST) {
				shadow.topology = D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
				shadow.stateUpdateFlags.set(Flags::DIRTY_PRIMITIVE_TOPO);
			}
		}

		/** @brief BSGraphics::Renderer::DrawTriShape (SE 75477, AE 77263). A family's open batch takes the draw instead. */
		struct DrawTriShape
		{
			static void thunk(void* a_renderer, TriShape* a_shape, std::uint32_t a_start, std::uint32_t a_triangles)
			{
				DCLF_ZONE("CS.DCLF.Family.DrawTriShape");
				if (a_shape)
					SetDrawState(a_shape->vertexDesc);
				for (const auto& taker : Takers())
					if (taker.take(a_shape, a_start, a_triangles)) {
						ZoneText(taker.family.data(), taker.family.size());
						return;
					}
				ZoneText("engine", 6);
				func(a_renderer, a_shape, a_start, a_triangles);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct DynamicTaker
		{
			std::string family;
			DynamicDrawTaker take = nullptr;
		};

		// Filled at install and never changed while the game draws.
		std::vector<DynamicTaker>& DynamicTakers()
		{
			static std::vector<DynamicTaker> takers;
			return takers;
		}

		/** @brief DrawDynamicTriShape's DrawData copy (SE 75488, AE 77275). A family's open batch takes the draw instead. */
		struct DrawDynamicDrawData
		{
			static void thunk(void* a_renderer, DynamicDrawData* a_data, void* a_arg3, std::uint32_t a_start, std::uint32_t a_triangles)
			{
				DCLF_ZONE("CS.DCLF.Family.DrawDynamic");
				if (a_data) {
					SetDrawState(a_data->vertexDesc);
					for (const auto& taker : DynamicTakers())
						if (taker.take(a_data, a_start, a_triangles)) {
							ZoneText(taker.family.data(), taker.family.size());
							return;
						}
				}
				func(a_renderer, a_data, a_arg3, a_start, a_triangles);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		// CreateDepthBiasViewportOffsets' table (SE 0x141794530, AE 0x1419db270). A bias mode takes its entry off the maximum depth.
		constexpr std::array<float, 12> kBiasViewportOffsets{ 0.0f, 1.5e-5f, 0.0f, 0.0f, 0.0f, 0.0f, 2.6e-5f, 1.5e-5f, 2.8e-5f, 1.7e-5f, 3e-5f, 1.9e-5f };

		bool IsBufferView(ID3D11ShaderResourceView* a_view)
		{
			D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
			a_view->GetDesc(&desc);
			return desc.ViewDimension == D3D11_SRV_DIMENSION_BUFFER || desc.ViewDimension == D3D11_SRV_DIMENSION_BUFFEREX;
		}
	}

	bool AddDrawTaker(std::string_view a_family, DrawTaker a_taker)
	{
		if (!Address::kDrawTriShape.Known()) {
			logger::warn("[DCLF] {}: this runtime has no address for DrawTriShape; its draws stay the engine's", a_family);
			return false;
		}
		auto& takers = Takers();
		if (takers.empty()) {
			stl::detour_thunk<DrawTriShape>(REL::Offset(Address::kDrawTriShape).address());
			HookSites::NoteDetour("BSGraphics::Renderer::DrawTriShape (the engine draw families)", DrawTriShape::func.address());
		}
		takers.push_back({ std::string(a_family), a_taker });
		logger::info("[DCLF] {}: takes its draws at the engine draw families' DrawTriShape detour ({} families)", a_family, takers.size());
		return true;
	}

	bool AddDynamicDrawTaker(std::string_view a_family, DynamicDrawTaker a_taker)
	{
		if (!Address::kDrawDynamicDrawData.Known() || !Address::kDynamicRing.Known() || !Address::kDynamicRingCurrent.Known()) {
			logger::warn("[DCLF] {}: this runtime has no address for DrawDynamicTriShape's DrawData copy or the dynamic ring; its dynamic draws stay the engine's",
				a_family);
			return false;
		}
		auto& takers = DynamicTakers();
		if (takers.empty()) {
			stl::detour_thunk<DrawDynamicDrawData>(REL::Offset(Address::kDrawDynamicDrawData).address());
			HookSites::NoteDetour("BSGraphics::Renderer::DrawDynamicTriShape (DrawData copy, the engine draw families)", DrawDynamicDrawData::func.address());
		}
		takers.push_back({ std::string(a_family), a_taker });
		logger::info("[DCLF] {}: takes its dynamic draws at the DrawDynamicTriShape (DrawData copy) detour ({} families)", a_family, takers.size());
		return true;
	}

	bool DrawTakersInstalled()
	{
		return !Takers().empty();
	}

	namespace
	{
		struct Setup
		{
			std::string family;
			std::function<bool()> run;
			bool done = false;
		};

		// Added at install and run on the main thread, never by two threads at once.
		std::vector<std::shared_ptr<Setup>>& Setups()
		{
			static std::vector<std::shared_ptr<Setup>> setups;
			return setups;
		}
	}

	bool AddSetup(std::string_view a_family, std::function<bool()> a_setup)
	{
		auto setup = std::make_shared<Setup>(Setup{ std::string(a_family), std::move(a_setup) });
		Setups().push_back(setup);
		const bool added = ::RenderGraph::Engine::MainTick::AddIdle(std::format("the {} family's setup", a_family), [setup] {
			if (!setup->done)
				setup->done = setup->run();
		});
		if (!added)
			logger::error("[DCLF] {}: the main-thread tick could not be installed; the family's setup runs only at CS's setup", a_family);
		return added;
	}

	void RunSetups()
	{
		for (const auto& setup : Setups()) {
			if (setup->done)
				continue;
			setup->done = setup->run();
			if (!setup->done)
				logger::warn("[DCLF] {}: the render graph was not ready at CS's setup; the family's clients are made at the first main-thread tick that has it, "
							 "and join at that frame's build point",
					setup->family);
		}
	}

	void BeginBatch()
	{
		static std::uint32_t last = ~0u;
		const std::uint32_t frame = RenderFrame();
		if (frame == last)
			return;
		last = frame;
		GpuResources::Frame().BeginFrame();
	}

	std::uint32_t RenderFrame()
	{
		// Not gFrameCounter: in native that moves once per game update, and a repeated render must still start a new frame.
		return static_cast<std::uint32_t>(::RenderGraph::FrameClock::BeginFrame());
	}

	bool Passes::OnSetup(const RE::BSRenderPass* a_pass)
	{
		++passes;
		if (pendingType != kNone)
			otherTypes |= 1u << (pendingType & 31);
		pendingType = a_pass && a_pass->geometry ? static_cast<std::uint32_t>(a_pass->geometry->GetType().underlying()) : 0xFE;
		if (dynamicDraws && pendingType == static_cast<std::uint32_t>(RE::BSGeometry::Type::kParticles))
			return true;
		return DrawsThroughTriShape(a_pass);
	}

	bool DrawsThroughTriShape(const RE::BSRenderPass* a_pass)
	{
		if (!a_pass || !a_pass->geometry)
			return false;
		// The engine's geometry-type dispatcher (AE 107637, SE 100847). Types 3, 5, 8 and 9 draw through DrawTriShape. Types 6 and 7 do too,
		// except with accumulation hint 12, which uses the alternate index buffer's draw (AE 77264). Every other type uses another function.
		using Type = RE::BSGeometry::Type;
		const auto type = a_pass->geometry->GetType().get();
		const auto hint = *reinterpret_cast<const std::uint8_t*>(reinterpret_cast<const std::byte*>(a_pass) + 0x1C);
		switch (type) {
		case Type::kTriShape:
		case Type::kMeshLODTriShape:
		case Type::kSubIndexTriShape:
		case Type::kSubIndexLandTriShape:
			return true;
		case Type::kLODMultiIndexTriShape:
		case Type::kMultiIndexTriShape:
			return hint != 12;
		default:
			return false;
		}
	}

	bool Passes::End()
	{
		if (pendingType != kNone)
			otherTypes |= 1u << (pendingType & 31);
		pendingType = kNone;
		return drawn >= passes && !otherTypes;
	}

	std::string Passes::Describe(std::string_view a_what) const
	{
		return std::format("{} of {} {} passes drew without DrawTriShape (geometry types {:#x}, R1's dispatcher)", passes > drawn ? passes - drawn : 0, passes,
			a_what, otherTypes);
	}

	const char* ReasonOf(GeometryResult a_result)
	{
		switch (a_result) {
		case GeometryResult::Missing:
			return "no TriShape buffers";
		case GeometryResult::Topology:
			return "its topology is not a triangle list";
		case GeometryResult::Buffers:
			return "its vertex or index buffer could not be imported";
		case GeometryResult::Bounds:
			return "its index range or vertex stride is out of its buffers' bounds";
		default:
			return "none";
		}
	}

	GeometryResult LatchGeometry(const TriShape* a_shape, std::uint32_t a_start, std::uint32_t a_triangles, std::uint64_t a_shaderVertexDesc,
		std::uint32_t a_topology, Geometry& a_out, Owners& a_owners, std::string* a_detail)
	{
		DCLF_ZONE("CS.DCLF.Family.LatchGeometry");
		if (!a_shape || !a_shape->vertexBuffer || !a_shape->indexBuffer)
			return GeometryResult::Missing;
		if (a_topology != D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST) {
			if (a_detail)
				*a_detail = std::format("topology {}", a_topology);
			return GeometryResult::Topology;
		}
		auto& buffers = GpuResources::Frame();
		auto vertices = buffers.Acquire(a_shape->vertexBuffer);
		auto indices = buffers.Acquire(a_shape->indexBuffer);
		if (!vertices || !indices || !vertices->buffer.ref || !indices->buffer.ref) {
			// A buffer without a ref imported but got no view ref pair: the shader-visible heap is full or the device has none.
			const auto describe = [](const auto& a_lease) { return !a_lease ? "not imported" : a_lease->buffer.ref ? "ok" : "no view ref"; };
			if (a_detail)
				*a_detail = std::format("vertex buffer {}, index buffer {}", describe(vertices), describe(indices));
			return GeometryResult::Buffers;
		}
		// The index stage loads the 4-byte word holding each index, so an odd range reads 2 bytes past the end. DXVK pads buffers to at
		// least 4 bytes, so check to the last byte, not word. Cloud layers have odd index counts.
		const std::uint32_t stride = static_cast<std::uint32_t>(a_shape->vertexDesc & 0xF) * 4;
		const std::uint64_t endIndexByte = (std::uint64_t(a_start) + std::uint64_t(a_triangles) * 3) * 2;
		if (!a_triangles || stride < 16 || endIndexByte > indices->buffer.size || vertices->buffer.size < stride) {
			if (a_detail)
				*a_detail = std::format("first index {}, {} indices ({} bytes to its end) of a {}-byte index buffer; stride {} (VertexDesc {:#x}) in a {}-byte "
										"vertex buffer ({} vertices)",
					a_start, std::uint64_t(a_triangles) * 3, endIndexByte, indices->buffer.size, stride, a_shape->vertexDesc, vertices->buffer.size,
					stride ? vertices->buffer.size / stride : 0);
			return GeometryResult::Bounds;
		}
		a_out.vertexRef = vertices->buffer.ref;
		a_out.indexRef = indices->buffer.ref;
		a_out.layout = a_shaderVertexDesc & a_shape->vertexDesc;
		a_out.stride = stride;
		a_out.firstIndex = a_start;
		a_out.indexCount = a_triangles * 3;
		a_owners.push_back(std::move(vertices->owner));
		a_owners.push_back(std::move(indices->owner));
		return GeometryResult::Ok;
	}

	GeometryResult LatchDynamicGeometry(const DynamicDrawData* a_data, std::uint32_t a_start, std::uint32_t a_triangles, std::uint64_t a_shaderVertexDesc,
		std::uint32_t a_topology, Geometry& a_out, Owners& a_owners, std::string* a_detail)
	{
		if (!a_data || !a_data->indexBuffer)
			return GeometryResult::Missing;
		if (a_topology != D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST) {
			if (a_detail)
				*a_detail = std::format("topology {}", a_topology);
			return GeometryResult::Topology;
		}
		// The ring's current buffer, as the engine binds it for this draw.
		auto* const* ring = reinterpret_cast<ID3D11Buffer* const*>(REL::Offset(Address::kDynamicRing).address());
		const auto current = *reinterpret_cast<const std::uint32_t*>(REL::Offset(Address::kDynamicRingCurrent).address());
		ID3D11Buffer* streamBuffer = current < 3 ? ring[current] : nullptr;
		if (!streamBuffer)
			return GeometryResult::Missing;
		// Stream 0's stride from the VertexDesc's low nibble, stream 1's from the next, as the engine sets them.
		const std::uint32_t stride = static_cast<std::uint32_t>(a_data->vertexDesc * 4) & 0x3C;
		const std::uint32_t streamStride = static_cast<std::uint32_t>(a_data->vertexDesc >> 2) & 0x3C;
		auto& buffers = GpuResources::Frame();
		auto indices = buffers.Acquire(a_data->indexBuffer);
		auto stream = buffers.Acquire(streamBuffer);
		std::optional<GpuResources::LeasedBuffer> vertices;
		if (stride && a_data->vertexBuffer)
			vertices = buffers.Acquire(a_data->vertexBuffer);
		if (!indices || !stream || !indices->buffer.ref || !stream->buffer.ref || (stride && a_data->vertexBuffer && (!vertices || !vertices->buffer.ref)))
			return GeometryResult::Buffers;
		// The four-float position must fit in a stream-1 vertex at the offset.
		const std::uint64_t endIndexByte = (std::uint64_t(a_start) + std::uint64_t(a_triangles) * 3) * 2;
		if (!a_triangles || streamStride < 16 || endIndexByte > indices->buffer.size || std::uint64_t(a_data->streamOffset) + streamStride > stream->buffer.size) {
			if (a_detail)
				*a_detail = std::format("first index {}, {} indices ({} bytes to its end) of a {}-byte index buffer; stream 1 stride {} at offset {} of a {}-byte ring "
										"buffer (VertexDesc {:#x})",
					a_start, std::uint64_t(a_triangles) * 3, endIndexByte, indices->buffer.size, streamStride, a_data->streamOffset, stream->buffer.size,
					a_data->vertexDesc);
			return GeometryResult::Bounds;
		}
		a_out.vertexRef = vertices ? vertices->buffer.ref : RenderGraph::BufferRef{};
		a_out.indexRef = indices->buffer.ref;
		// Stream 1's attributes (VertexDesc bits 54 and up) are kept whatever the shader's mask.
		constexpr std::uint64_t kStreamOneBits = ~((std::uint64_t{ 1 } << 54) - 1);
		a_out.layout = (a_shaderVertexDesc & a_data->vertexDesc) | (a_data->vertexDesc & kStreamOneBits);
		a_out.stride = vertices ? stride : 0;
		a_out.firstIndex = a_start;
		a_out.indexCount = a_triangles * 3;
		a_out.streamRef = stream->buffer.ref + a_data->streamOffset;
		a_out.streamStride = streamStride;
		if (vertices)
			a_owners.push_back(std::move(vertices->owner));
		a_owners.push_back(std::move(indices->owner));
		a_owners.push_back(std::move(stream->owner));
		return GeometryResult::Ok;
	}

	Viewport FrameViewport(std::int32_t a_colour, std::int32_t a_depth, std::uint32_t a_depthBias, bool a_shifted)
	{
		namespace Targets = ::RenderGraph::Engine::Targets;
		namespace Vars = ::RenderGraph::Frame::Vars;
		const auto shapes = Vars::Adopted(Vars::EngineTargetShapes());
		Targets::Shape shape{};
		if (a_colour >= 0 && static_cast<std::uint32_t>(a_colour) < Targets::kColourSlots)
			shape = shapes.colours[a_colour];
		else if (a_depth >= 0 && static_cast<std::uint32_t>(a_depth) < Targets::kDepthSlots)
			shape = shapes.depths[a_depth];
		const auto ratios = Snapshot::FrameCamera::ViewportRatios();
		Viewport viewport;
		viewport.rect = { 0, 0, static_cast<std::uint32_t>(static_cast<float>(shape.width) * ratios[0]),
			static_cast<std::uint32_t>(static_cast<float>(shape.height) * ratios[1]) };
		const auto range = ::RenderGraph::Engine::Native::WorldPass::DepthRange(a_shifted);
		viewport.depthRange[0] = range[0];
		viewport.depthRange[1] = range[1] - kBiasViewportOffsets[(std::min)(a_depthBias, 11u)];
		return viewport;
	}

	float DepthBiasViewportOffset(std::uint32_t a_depthBias)
	{
		return kBiasViewportOffsets[(std::min)(a_depthBias, 11u)];
	}

	Viewport LatchViewport(std::uint32_t a_depthBias)
	{
		// Native's RenderWorld points draw into the adopted revision's targets: the viewport follows them, not the engine's.
		if (const auto* world = ::RenderGraph::Engine::Native::WorldPass::Current())
			return FrameViewport(world->colours[0], world->depth, a_depthBias, world->shifted);
		static REL::Relocation<const float*> cameraDepthRange{ REL::Offset(Engine::Address::kCameraDepthRange) };
		const auto& rss = CS_ENGINE_READ(ShadowState, CapturePoint, RE::BSGraphics::RendererShadowState::GetSingleton())->GetRuntimeData();
		Viewport viewport;
		viewport.rect = { static_cast<std::uint32_t>(rss.viewPort.TopLeftX), static_cast<std::uint32_t>(rss.viewPort.TopLeftY),
			static_cast<std::uint32_t>(rss.viewPort.Width), static_cast<std::uint32_t>(rss.viewPort.Height) };
		viewport.depthRange[0] = cameraDepthRange.get()[0];
		viewport.depthRange[1] = cameraDepthRange.get()[1] - kBiasViewportOffsets[(std::min)(a_depthBias, 11u)];
		return viewport;
	}

	Constants::UseId CaptureConstants()
	{
		return Constants::Active() ? Constants::Capture(Constants::kDrawStages) : Constants::UseId{};
	}

	std::uint32_t ConstantBytes(Constants::UseId a_use, Constants::Stage a_stage, std::uint32_t a_slot)
	{
		const auto* slot = a_use.Valid() ? Constants::Find(a_use, a_stage, a_slot) : nullptr;
		return slot ? slot->size : 0;
	}

	bool CopyConstants(Constants::UseId a_use, Constants::Stage a_stage, std::uint32_t a_slot, std::span<std::byte> a_out)
	{
		std::memset(a_out.data(), 0, a_out.size());
		if (!a_use.Valid())
			return false;
		const auto* slot = Constants::Find(a_use, a_stage, a_slot);
		if (!slot)
			return true;
		const auto bytes = Constants::Bytes(*slot);
		std::memcpy(a_out.data(), bytes.data(), (std::min)(bytes.size(), a_out.size()));
		return true;
	}

	SlotResult SlotTexture(ID3D11ShaderResourceView* a_view, GpuTextures::ViewKind a_kind, std::uint32_t a_tag, std::uint32_t& a_index, Owners& a_owners,
		GpuTextures::ResolveFailure* a_failure)
	{
		DCLF_ZONE("CS.DCLF.Family.SlotTexture");
		auto& textures = GpuTextures::Get();
		// An export is read by its graph id, never imported. The answers are kept for the frame (PublishedResources).
		if (a_view && PublishedResources::IsExport(a_view))
			return SlotResult::Published;
		// A ready binding is kept for the rest of the frame (GpuTextures::ResolveBinding), so a shared texture resolves once.
		auto binding = a_view ? textures.ResolveBinding(a_view, a_tag, a_failure) : textures.NullOf(a_kind);
		if (binding.index == GpuTextures::kInvalid)
			return SlotResult::Failed;
		a_index = binding.index;
		if (binding.owner)
			a_owners.push_back(std::move(binding.owner));
		return SlotResult::Ok;
	}

	std::string EngineTargetId(RE::RENDER_TARGET a_target)
	{
		return std::format("Engine::{}", magic_enum::enum_name(a_target));
	}

	std::string EngineTargetId(RE::RENDER_TARGET_DEPTHSTENCIL a_target)
	{
		return std::format("Engine::Depth::{}", magic_enum::enum_name(a_target));
	}

	std::string EngineTargetId(RE::RENDER_TARGET_CUBEMAP a_target)
	{
		return std::format("Engine::Cubemap::{}", magic_enum::enum_name(a_target));
	}

	std::vector<std::string> RegisteredIdsAt(std::span<const std::uint32_t> a_registers)
	{
		std::vector<std::string> ids;
		const auto add = [&](std::string_view a_id) {
			if (!a_id.empty() && std::ranges::find(ids, a_id) == ids.end())
				ids.emplace_back(a_id);
		};
		for (const auto& texture : Extensions::RegisteredFrameTextures())
			if (std::ranges::find(a_registers, texture.textureRegister) != a_registers.end())
				for (const auto id : texture.graphResources)
					add(id);
		for (const auto& buffers : Extensions::RegisteredFrameGraphBuffers())
			for (std::uint32_t i = 0; i < buffers.count; ++i)
				if (std::ranges::find(a_registers, buffers.firstRegister + i) != a_registers.end())
					add(buffers.resources[i]);
		return ids;
	}

	void RefusalLog::Report(std::string_view a_reason, std::string_view a_detail)
	{
		(void)log.Report(a_reason, a_detail);
		if (!::RenderGraph::Engine::GraphMode())
			return;
		// A texture still importing or streaming its window in is asked for, and a later frame takes it: that draw lags. The log
		// above names it once.
		if (a_detail.find(GpuTextures::kLaterBatch) != std::string_view::npos)
			return;
		// Routine refusals (the sun query's depth, menu views) have no classification rule yet. They are logged, and the engine's
		// call is left out as before, unless CS_ORG_ENGINE_DRAW_TAP=1 makes them tap errors.
		static const bool strict = ::Switches::On("CS_ORG_ENGINE_DRAW_TAP");
		if (!strict)
			return;
		::RenderGraph::Frame::Driver::NoteTapError(::RenderGraph::Frame::Driver::TapError::Refused, ::RenderGraph::Frame::SegmentId::Count,
			a_detail.empty() ? fmt::format("DCLF: {}", a_reason) : fmt::format("DCLF: {}, {}", a_reason, a_detail));
	}

	const char* ReasonOf(InputResult a_result)
	{
		switch (a_result) {
		case InputResult::NotListed:
			return "it is not among the view's published inputs";
		case InputResult::PublishedLate:
			return "it was first published after its client's graph was built (its producer publishes during play)";
		case InputResult::NoView:
			return "it has no whole-resource shader resource view";
		default:
			return "none";
		}
	}

	void PublishedInputs::Add(std::string_view a_id)
	{
		if (!a_id.empty() && std::ranges::find(ids, a_id) == ids.end())
			ids.emplace_back(a_id);
	}

	void PublishedInputs::Add(std::span<const std::string> a_ids)
	{
		for (const auto& id : a_ids)
			Add(id);
	}

	void PublishedInputs::AddEngine(RE::RENDER_TARGET a_target)
	{
		FrameAnchors::EngineTexture(FrameAnchors::Colour(static_cast<std::uint32_t>(a_target)));
		Add(EngineTargetId(a_target));
	}

	void PublishedInputs::AddEngine(RE::RENDER_TARGET_DEPTHSTENCIL a_target)
	{
		FrameAnchors::EngineTexture(FrameAnchors::Depth(static_cast<std::uint32_t>(a_target)));
		Add(EngineTargetId(a_target));
	}

	void PublishedInputs::AddEngine(RE::RENDER_TARGET_CUBEMAP a_target)
	{
		FrameAnchors::EngineTexture(FrameAnchors::Cubemap(static_cast<std::uint32_t>(a_target)));
		Add(EngineTargetId(a_target));
	}

	void PublishedInputs::AddEngineCopy(RE::RENDER_TARGET a_target)
	{
		// The engine target set publishes the copy under its id at setup.
		Add(EngineTargetId(a_target) + " Copy");
	}

	Extensions::DeclaredReads PublishedInputs::Declare(org::RenderPassBuilder& a_builder)
	{
		Extensions::DeclaredReads reads;
		const auto known = declared.load(std::memory_order_acquire);
		std::vector<std::string_view> added;
		for (const auto& id : ids) {
			// Declaring an id not every graph registers would fail the build. A skipped one is built in once published.
			if (!PublishedResources::IsDeclarable(id))
				continue;
			Extensions::DeclarePublishedRead(a_builder, id, reads);
			if (!known || !known->contains(id))
				added.push_back(id);
		}
		if (added.empty())
			return reads;
		auto next = known ? std::make_shared<PublishedIds>(*known) : std::make_shared<PublishedIds>();
		for (const auto id : added)
			next->emplace(id);
		declared.store(std::move(next), std::memory_order_release);
		declaredSerial.fetch_add(1, std::memory_order_release);
		return reads;
	}

	InputResult PublishedInputs::Resolve(std::string_view a_id, std::uint32_t& a_index) const
	{
		if (a_id.empty())
			return InputResult::NotListed;
		// ids only grow, at setup. Growing may move its strings, so the map is made again whenever it grew.
		if (positionsOf != ids.size()) {
			positions.clear();
			for (std::uint32_t i = 0; i < ids.size(); ++i)
				positions.emplace(ids[i], i);
			positionsOf = ids.size();
		}
		const auto found = positions.find(a_id);
		if (found == positions.end())
			return InputResult::NotListed;
		const std::uint64_t serial = declaredSerial.load(std::memory_order_acquire);
		if (answersSerial != serial || answers.size() != ids.size()) {
			// An undeclared id must never be read, since nothing orders the read after its writes.
			const auto known = declared.load(std::memory_order_acquire);
			answers.assign(ids.size(), {});
			for (std::size_t i = 0; i < ids.size(); ++i)
				answers[i].declared = known && known->contains(ids[i]);
			answersSerial = serial;
		}
		auto& answer = answers[found->second];
		if (const std::uint64_t frame = ::RenderGraph::Frame::Driver::Current().frame; answer.frame != frame) {
			answer.frame = frame;
			if (!answer.declared)
				answer.result = InputResult::PublishedLate;
			else
				answer.result = Extensions::PublishedIndex(a_id, answer.index) ? InputResult::Graph : InputResult::NoView;
		}
		if (answer.result == InputResult::Graph)
			a_index = answer.index;
		return answer.result;
	}

	std::string PublishedInputs::Describe() const
	{
		std::string out;
		for (const auto& id : ids)
			out += std::format("{}{}", out.empty() ? "" : ", ", id);
		return out.empty() ? std::string("none") : out;
	}

	std::string PublishedInputs::Unregistered() const
	{
		std::string out;
		for (const auto& id : ids)
			if (!PublishedResources::IsRegistered(id))
				out += std::format("{}{}", out.empty() ? "" : ", ", id);
		return out;
	}

	std::uint32_t SlotSampler(std::uint32_t a_addressMode, std::uint32_t a_filterMode, Owners& a_owners)
	{
		auto sampler = GpuTextures::Get().SamplerBinding(a_addressMode, a_filterMode);
		if (sampler.owner)
			a_owners.push_back(std::move(sampler.owner));
		return sampler.index;
	}

	HeaderResult ResolveHeader(std::uint32_t a_register, GpuTextures::ViewKind a_kind, std::uint32_t a_tag, Header& a_out, Owners& a_owners,
		GpuTextures::ResolveFailure* a_failure, ID3D11ShaderResourceView** a_view)
	{
		CS_ENGINE_READ_MARK(BoundState, BoundState);
		a_out = {};
		// Only CS's registers. The engine's t0-t15 come from the shadow state.
		if (a_register < 16)
			return HeaderResult::Texture;
		ID3D11ShaderResourceView* view = nullptr;
		globals::d3d::context->PSGetShaderResources(a_register, 1, &view);
		if (a_view)
			*a_view = view;
		// The binding keeps the view alive for the batch, and the import keeps what the run reads.
		if (view)
			view->Release();
		return ResolveHeaderView(view, a_kind, a_tag, a_out, a_owners, a_failure);
	}

	HeaderResult ResolveHeaderView(ID3D11ShaderResourceView* a_view, GpuTextures::ViewKind a_kind, std::uint32_t a_tag, Header& a_out, Owners& a_owners,
		GpuTextures::ResolveFailure* a_failure)
	{
		a_out = {};
		if (!a_view) {
			a_out.index = GpuTextures::Get().NullOf(a_kind).index;
			return a_out.index != GpuTextures::kInvalid ? HeaderResult::Ok : HeaderResult::Texture;
		}
		a_out.publishedId = PublishedResources::ExportedId(a_view);
		if (!a_out.publishedId.empty())
			return HeaderResult::Ok;
		if (IsBufferView(a_view))
			return HeaderResult::Buffer;
		auto binding = GpuTextures::Get().ResolveBinding(a_view, a_tag, a_failure);
		if (binding.index == GpuTextures::kInvalid)
			return HeaderResult::Texture;
		a_out.index = binding.index;
		if (binding.owner)
			a_owners.push_back(std::move(binding.owner));
		return HeaderResult::Ok;
	}

	std::uint32_t KeptFrames()
	{
		return RenderGraphRuntime::kGameFramesInFlight + 2;
	}

	bool RunWithheld(std::string_view a_family, std::string_view a_client, FrameAnchors::Anchor a_anchor, bool& a_pending)
	{
		a_pending = true;
		const auto result = FrameAnchors::Run(a_anchor);
		a_pending = false;
		if (result)
			return true;
		const char* why = "ran";
		switch (result.status) {
		case FrameAnchors::RunStatus::Idle:
			why = "the anchor had nothing to run";
			break;
		case FrameAnchors::RunStatus::Refused:
			why = "the anchor refused the run (not the render owner, or no runtime)";
			break;
		case FrameAnchors::RunStatus::Failed:
			why = "the anchor's epoch failed";
			break;
		default:
			break;
		}
		static Util::ReasonLog log("[DCLF] engine draw families: latched draws were not drawn this frame (their anchor's run did not submit)", spdlog::level::err);
		log.Report(std::format("{} {}: {}", a_family, a_client, why));
		return false;
	}

	bool HeldForBatch(std::string_view a_family, std::string_view a_client, std::uint32_t a_segment, FrameAnchors::Anchor a_anchor)
	{
		namespace Driver = ::RenderGraph::Frame::Driver;
		if (FrameAnchors::NamedByStage(a_client)) {
			const auto hold = FrameAnchors::Place(a_client, a_anchor);
			if (!hold.InStage()) {
				Driver::NoteTapError(Driver::TapError::NotDeclared, static_cast<::RenderGraph::Frame::SegmentId>(a_segment),
					std::format("the {} batch of {} came while no open stage holds the client; it draws nothing", a_family, a_client));
				return false;
			}
			if (!hold.draws) {
				static Util::ReasonLog log("[DCLF] engine draw families: a batch lags (its stage's schedule does not hold its client yet); nothing is drawn");
				log.Report(std::format("{} {}", a_family, a_client));
				return false;
			}
			return true;
		}
		if (!FrameAnchors::Place(a_client, a_anchor).draws) {
			static Util::ReasonLog log("[DCLF] engine draw families: the engine draws a batch (the anchor's built graph does not hold its client yet)", spdlog::level::err);
			log.Report(std::format("{} {}", a_family, a_client));
			return false;
		}
		return true;
	}

	void KeptOwners::Keep(Owners&& a_owners)
	{
		const std::uint32_t frame = RenderFrame();
		while (!kept.empty() && frame - kept.front().first > KeptFrames())
			kept.pop_front();
		if (!a_owners.empty())
			kept.emplace_back(frame, std::move(a_owners));
	}
}
