// The engine draw families' shared pieces.

#include "Snapshot/Holders.h"

#include "EnginePorts/Targets/EngineTargetSet.h"
#include "SceneRenderer/EngineAccess/Family/EngineDrawFamily.h"
#include "Utils/Zones.h"

#include "EnginePorts/Textures/GpuTextures.h"
#include "SceneRenderer/EngineAccess/Family/EngineDrawProgram.h"
#include "SceneRenderer/Extensions/FrameBindings.h"
#include "SceneRenderer/Extensions/Registry.h"
#include "SceneRenderer/Gpu/GpuResources.h"
#include "SceneRenderer/Render/LoadHold.h"

#include <Render/Runtime/NullViews.h>

#include "EnginePorts/Targets/TargetRef.h"
#include "EnginePorts/Tripwire/Tripwire.h"
#include "Globals.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/Frame/Variables.h"
#include "RenderGraph/FrameClock.h"
#include "RenderGraph/Native/Native.h"
#include "RenderGraph/Native/WorldPass.h"
#include "RenderGraph/PublishedResources.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "Snapshot/FrameCamera.h"
#include "Utils/Logging.h"

#include <Render/PassBuilders.h>

#include <algorithm>
#include <cstring>
#include <format>

namespace SceneRenderer::Family
{
	namespace
	{
		// CreateDepthBiasViewportOffsets' table (SE 288654, AE 238731). A bias mode takes its entry off the maximum depth.
		constexpr std::array<float, 12> kBiasViewportOffsets{ 0.0f, 1.5e-5f, 0.0f, 0.0f, 0.0f, 0.0f, 2.6e-5f, 1.5e-5f, 2.8e-5f, 1.7e-5f, 3e-5f, 1.9e-5f };

		struct Setup
		{
			std::string family;
			std::function<void()> run;
		};

		// Added at install and run on the main thread, never by two threads at once.
		std::vector<Setup>& Setups()
		{
			static std::vector<Setup> setups;
			return setups;
		}
	}

	void AddSetup(std::string_view a_family, std::function<void()> a_setup)
	{
		Setups().push_back({ std::string(a_family), std::move(a_setup) });
	}

	void RunSetups()
	{
		if (!RenderGraphRuntime::Get().Host() || !FrameAnchors::IsRenderOwner())
			::RenderGraph::Fatal("draw families", "CS's setup ran without the render graph, so no family could declare its clients");
		for (const auto& setup : Setups()) {
			setup.run();
			logger::info("[DCLF] {}: its clients are declared; they register with the next frame revision", setup.family);
		}
	}

	std::uint32_t RenderFrame()
	{
		// Not gFrameCounter: that moves once per game update, and a repeated render must still start a new frame.
		return static_cast<std::uint32_t>(::RenderGraph::FrameClock::BeginFrame());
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

	std::uint64_t VertexDescOf(const RE::BSShader& a_shader, std::uint32_t a_descriptor)
	{
		for (const auto& entry : a_shader.vertexShaders)
			if (entry && entry->id == a_descriptor)
				return entry->vertexDesc;
		return 0;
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
		auto vertices = GpuResources::AcquireForDraw(a_shape->vertexBuffer);
		auto indices = GpuResources::AcquireForDraw(a_shape->indexBuffer);
		if (!vertices || !indices || !vertices->buffer.ref || !indices->buffer.ref) {
			// A buffer without a ref imported but got no view ref pair: the shader-visible heap is full or the device has none.
			const auto describe = [](const auto& a_lease) { return !a_lease ? "not imported" : a_lease->buffer.ref ? "ok" :
				                                                                                                     "no view ref"; };
			if (a_detail)
				*a_detail = std::format("vertex buffer {}, index buffer {}", describe(vertices), describe(indices));
			return GeometryResult::Buffers;
		}
		// The index stage loads the 4-byte word holding each index, so an odd range reads 2 bytes past the end. The geometry
		// pool rounds each range up to whole words, so check to the last byte, not word. Cloud layers have odd index counts.
		const std::uint32_t stride = static_cast<std::uint32_t>(a_shape->vertexDesc & 0xF) * 4;
		const std::uint64_t endIndexByte = (std::uint64_t(a_start) + std::uint64_t(a_triangles) * 3) * 2;
		if (!a_triangles || stride < 16 || endIndexByte > indices->buffer.size || vertices->buffer.size < stride) {
			if (a_detail)
				*a_detail = std::format(
					"first index {}, {} indices ({} bytes to its end) of a {}-byte index buffer; stride {} (VertexDesc {:#x}) in a {}-byte "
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

	namespace
	{
		/** @brief The shape of engine target a_colour, or with none of depth target a_depth, in the adopted revision. */
		::RenderGraph::Engine::Targets::Shape AdoptedShape(std::int32_t a_colour, std::int32_t a_depth)
		{
			namespace Targets = ::RenderGraph::Engine::Targets;
			namespace Vars = ::RenderGraph::Frame::Vars;
			const auto shapes = Vars::Adopted(Vars::EngineTargetShapes());
			if (a_colour >= 0 && static_cast<std::uint32_t>(a_colour) < Targets::kColourSlots)
				return shapes.colours[a_colour];
			if (a_depth >= 0 && static_cast<std::uint32_t>(a_depth) < Targets::kDepthSlots)
				return shapes.depths[a_depth];
			return {};
		}
	}

	Viewport MenuViewport(std::int32_t a_colour, std::int32_t a_depth, std::uint32_t a_depthBias)
	{
		namespace Vars = ::RenderGraph::Frame::Vars;
		auto shape = AdoptedShape(a_colour, a_depth);
		// kMAIN and main depth stand for the display pair after the upscale (Targets::DisplayTwinOf), which is display-sized.
		const bool main = a_colour >= 0 ? a_colour == static_cast<std::int32_t>(RE::RENDER_TARGETS::kMAIN) :
		                                  a_depth == static_cast<std::int32_t>(RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN);
		if (main) {
			const auto display = Vars::Adopted(Vars::DisplaySize());
			shape.width = display.width;
			shape.height = display.height;
		}
		Viewport viewport;
		viewport.rect = { 0, 0, static_cast<std::uint32_t>(shape.width), static_cast<std::uint32_t>(shape.height) };
		viewport.depthRange[0] = 0.0f;
		viewport.depthRange[1] = 1.0f - DepthBiasViewportOffset(a_depthBias);
		return viewport;
	}

	Viewport FrameViewport(std::int32_t a_colour, std::int32_t a_depth, std::uint32_t a_depthBias, bool a_shifted)
	{
		const auto shape = AdoptedShape(a_colour, a_depth);
		Viewport viewport;
		viewport.rect = { 0, 0, static_cast<std::uint32_t>(shape.width), static_cast<std::uint32_t>(shape.height) };
		const auto range = ::RenderGraph::Engine::Native::WorldPass::DepthRange(a_shifted);
		viewport.depthRange[0] = range[0];
		viewport.depthRange[1] = range[1] - DepthBiasViewportOffset(a_depthBias);
		return viewport;
	}

	float DepthBiasViewportOffset(std::uint32_t a_depthBias)
	{
		return kBiasViewportOffsets[(std::min)(a_depthBias, 11u)];
	}

	Viewport LatchViewport(std::uint32_t a_depthBias)
	{
		const auto* world = ::RenderGraph::Engine::Native::WorldPass::Current();
		if (!world)
			::RenderGraph::Fatal("Drawcall Limit Fix", "a family's viewport was taken outside the frame's world points");
		return FrameViewport(world->colours[0], world->depth, a_depthBias, world->shifted);
	}

	SlotResult SlotTexture(ID3D11ShaderResourceView* a_view, DCLF::GpuTextures::ViewKind a_kind, std::uint32_t a_tag, std::uint32_t& a_index, Owners& a_owners,
		Util::Outcome* a_failure, SlotWindow a_window)
	{
		DCLF_ZONE("CS.DCLF.Family.SlotTexture");
		auto& textures = DCLF::GpuTextures::Get();
		// An export is read by its graph id, never imported. The answers are kept for the frame (PublishedResources).
		if (a_view && PublishedResources::IsExport(a_view))
			return SlotResult::Published;
		// A ready binding is kept for the rest of the frame (GpuTextures::ResolveBinding), so a shared texture resolves once.
		DCLF::GpuTextures::Binding binding;
		if (!a_view) {
			binding.index = textures.NullIndex(a_kind);
		} else {
			auto resolved = a_window == SlotWindow::Current ? textures.ResolveFollowingWindow(a_view, a_tag) : textures.ResolveBinding(a_view, a_tag);
			const auto outcome = resolved.Take(binding);
			if (a_failure)
				*a_failure = outcome;
			// The engine's own default cube map is a flat picture. A cube slot then gets the null descriptor, whose size is zero: the shader
			// takes a real cube of one texel for a request of a dynamic cubemap.
			if (a_kind == DCLF::GpuTextures::ViewKind::Cube && binding.owner && DCLF::GpuTextures::KindOf(binding.owner.get()) != a_kind)
				binding = { .index = textures.NullIndex(a_kind) };
			else
				binding = textures.OfKind(std::move(binding), a_kind);
		}
		if (binding.index == DCLF::GpuTextures::kInvalid)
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
		return ids;
	}

	PassResult ResultOf(const Util::Outcome& a_failure)
	{
		return DCLF::GpuTextures::OnItsWay(a_failure) ? PassResult::LeftOut : PassResult::Failed;
	}

	void RefusalLog::Report(PassResult a_result, std::string_view a_reason, std::string_view a_detail)
	{
		if (a_result == PassResult::LeftOut) {
			(void)later.Report(a_reason, a_detail);
			LoadHold::NoteLag();
			return;
		}
		::RenderGraph::Frame::Driver::NoteTapError(::RenderGraph::Frame::Driver::TapError::Refused, ::RenderGraph::Frame::SegmentId::Count,
			a_detail.empty() ? fmt::format("{}: {}", prefix, a_reason) : fmt::format("{}: {}, {}", prefix, a_reason, a_detail));
	}

	const char* ReasonOf(InputResult a_result)
	{
		switch (a_result) {
		case InputResult::NotListed:
			return "it is not among the view's published inputs";
		case InputResult::NotPublished:
			return "no loaded feature publishes it";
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

	void PublishedInputs::AddAlias(std::string_view a_id, std::string_view a_target)
	{
		Add(a_target);
		if (std::ranges::find(aliases, a_id, &std::pair<std::string, std::string>::first) == aliases.end())
			aliases.emplace_back(a_id, a_target);
	}

	void PublishedInputs::AddEngineAfterUpscale(RE::RENDER_TARGET_DEPTHSTENCIL a_target)
	{
		const auto display = ::RenderGraph::Engine::Targets::DisplayTwinOf(FrameAnchors::Depth(static_cast<std::uint32_t>(a_target)));
		if (!display) {
			AddEngine(a_target);
			return;
		}
		AddAlias(EngineTargetId(a_target), display.Id());
	}

	void PublishedInputs::Declare(org::RenderPassBuilder& a_builder)
	{
		const auto known = declared.Load();
		std::vector<std::string_view> added;
		for (const auto& id : ids) {
			// A feature that is not loaded publishes none, and declaring an id no graph registers fails the build.
			if (!PublishedResources::IsRegistered(id))
				continue;
			Extensions::DeclarePublishedRead(a_builder, id);
			if (!known || !known->contains(id))
				added.push_back(id);
		}
		if (added.empty())
			return;
		auto next = known ? std::make_shared<PublishedIds>(*known) : std::make_shared<PublishedIds>();
		for (const auto id : added)
			next->emplace(id);
		declared.Publish(std::move(next));
		declaredSerial.fetch_add(1, std::memory_order_release);
	}

	InputResult PublishedInputs::Resolve(std::string_view a_id, std::uint32_t& a_index) const
	{
		if (a_id.empty())
			return InputResult::NotListed;
		if (const auto alias = std::ranges::find(aliases, a_id, &std::pair<std::string, std::string>::first); alias != aliases.end())
			a_id = alias->second;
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
			const auto known = declared.Load();
			answers.assign(ids.size(), {});
			for (std::size_t i = 0; i < ids.size(); ++i)
				answers[i].declared = known && known->contains(ids[i]);
			answersSerial = serial;
		}
		auto& answer = answers[found->second];
		if (const std::uint64_t frame = ::RenderGraph::Frame::Driver::Current().frame; answer.frame != frame) {
			answer.frame = frame;
			if (!answer.declared)
				answer.result = InputResult::NotPublished;
			else
				answer.result = Extensions::PublishedIndex(a_id, answer.index) ? InputResult::Graph : InputResult::NoView;
		}
		if (answer.result == InputResult::Graph)
			a_index = answer.index;
		return answer.result;
	}

	std::string PublishedInputs::Describe() const
	{
		std::string listed, late;
		for (const auto& id : ids) {
			listed += std::format("{}{}", listed.empty() ? "" : ", ", id);
			if (!PublishedResources::IsRegistered(id))
				late += std::format("{}{}", late.empty() ? "" : ", ", id);
		}
		if (listed.empty())
			return "none";
		return late.empty() ? listed : std::format("{}; not published yet: {}", listed, late);
	}

	std::uint32_t SlotSampler(std::uint32_t a_addressMode, std::uint32_t a_filterMode, Owners& a_owners)
	{
		auto sampler = DCLF::GpuTextures::Get().SamplerBinding(a_addressMode, a_filterMode);
		if (sampler.owner)
			a_owners.push_back(std::move(sampler.owner));
		return sampler.index;
	}

	std::string_view HeaderId(std::uint32_t a_register)
	{
		const auto at = Extensions::FrameTextureIndices()[a_register];
		if (at == Extensions::kNoFrameTexture)
			Extensions::UnprovidedFrameRegister("a header", a_register);
		return Extensions::MainGraphIdOf(Extensions::RegisteredFrameTextures()[at]);
	}

	bool ResolveHeaders(std::span<const std::uint32_t> a_registers, std::span<const DCLF::GpuTextures::ViewKind> a_kinds, std::span<std::uint32_t> a_indices,
		const PublishedReader& a_read, RefusalLog& a_refusals, std::string_view a_batch)
	{
		for (std::size_t h = 0; h < a_registers.size(); ++h) {
			const auto id = HeaderId(a_registers[h]);
			std::string why;
			if (id.empty()) {
				a_indices[h] = DCLF::GpuTextures::Get().NullIndex(a_kinds[h]);
			} else if (!a_read(id, a_indices[h], why)) {
				a_refusals.Report(std::format("{} whose t{} holds '{}'", a_batch, a_registers[h], id), why);
				return false;
			}
		}
		return true;
	}

	bool RunClient(std::string_view a_family, std::string_view a_client)
	{
		const auto result = FrameAnchors::Tap(a_client);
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
		::RenderGraph::Frame::Driver::NoteTapError(::RenderGraph::Frame::Driver::TapError::Refused, ::RenderGraph::Frame::SegmentId::Count,
			std::format("the {} batch of {} is not drawn: {}", a_family, a_client, why));
		return false;
	}

	bool HeldForBatch(std::string_view a_family, std::string_view a_client, bool a_registered, std::uint32_t a_segment, FrameAnchors::Anchor a_anchor)
	{
		namespace Driver = ::RenderGraph::Frame::Driver;
		const auto refuse = [&](Driver::TapError a_error, std::string_view a_why) {
			Driver::NoteTapError(a_error, static_cast<::RenderGraph::Frame::SegmentId>(a_segment),
				std::format("the {} batch of {} is not drawn: {}", a_family, a_client, a_why));
			return false;
		};
		if (!a_registered)
			return refuse(Driver::TapError::NotDeclared, "no frame revision has registered the client");
		const auto hold = FrameAnchors::Place(a_client, a_anchor);
		if (!hold.InStage())
			return refuse(Driver::TapError::NotDeclared, "no open stage holds the client");
		if (!hold.draws)
			return refuse(Driver::TapError::NotInDescription, "its stage's schedule does not have the client on");
		return true;
	}

	namespace
	{
		// Render thread only.
		struct RecentLists
		{
			std::vector<std::shared_ptr<const Owners>> current, previous;
		};
		RecentLists& Recent()
		{
			static RecentLists lists;
			return lists;
		}

		// The owners of the last two render frames' batches, menu frames' too. The world's end lets go of the world's at once.
		[[maybe_unused]] const bool g_recentOwnerHolders = Snapshot::Holders::Register({ .name = "DCLF.Family.RecentOwners", .bound = Snapshot::Holders::Bound::Frame, .side = Snapshot::Holders::Side::Render, .count = [] { return Snapshot::Holders::Count{ .items = RecentOwners::Held() }; }, .holds = "a family's kept owner list (the scene objects its batches drew in the last two render frames)" });
	}

	void RecentOwners::Add(std::shared_ptr<const Owners> a_owners)
	{
		if (a_owners && !a_owners->empty())
			Recent().current.push_back(std::move(a_owners));
	}

	void RecentOwners::EndFrame()
	{
		auto& recent = Recent();
		recent.previous.clear();
		recent.previous.swap(recent.current);
	}

	void RecentOwners::ReleaseAll()
	{
		auto& recent = Recent();
		recent.current.clear();
		recent.previous.clear();
	}

	std::size_t RecentOwners::Held()
	{
		return Recent().current.size() + Recent().previous.size();
	}
}
