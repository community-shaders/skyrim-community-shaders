// Made on the render thread, except the display-sized parts (FollowDisplaySize), which the build executor makes.
#include "EnginePorts/Pipeline/Descriptions.h"
#include "EnginePorts/Targets/EngineTargetSet.h"
#include "RenderGraph/Backend.h"
#include "RenderGraph/BufferRefs.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/Variables.h"
#include "RenderGraph/Native/Native.h"
#include "RenderGraph/Relocation/Holders.h"
#include "SceneRenderer/Render/Internal.h"
#include "Snapshot/EngineReads.h"

#include "SceneRenderer/Api/LatePoses.h"
#include "SceneRenderer/Api/VertexStreams.h"
#include "SceneRenderer/Extensions/DepthPyramid.h"
#include "SceneRenderer/Extensions/MainRanges.h"
#include "SceneRenderer/Extensions/SceneResources.h"
#include "SceneRenderer/Render/Epochs/ScheduleExecutor.h"
#include "SceneRenderer/Render/Readback/CountReadback.h"
#include "SceneRenderer/Render/Resources/DepthPyramids.h"

#include "SceneRenderer/Gpu/BuildExecutor.h"
#include "SceneRenderer/Gpu/FrameValueStaging.h"
#include "SceneRenderer/Gpu/FrameValues.h"
#include "SceneRenderer/Gpu/Pipelines/FoliageVisibility.h"
#include "SceneRenderer/Gpu/PooledBackings.h"
#include "SceneRenderer/Gpu/SetupPrograms.h"
#include "SceneRenderer/Render/Dropped.h"
#include "SceneRenderer/Shading/LightingConstants.h"

#include <OpenRenderGraph/Host/GraphHostClass.h>
#include <OpenRenderGraph/Host/HostOptions.h>
#include <Render/RenderGraph/RenderGraphExtension.h>
#include <cassert>
#include <cstddef>

namespace SceneRenderer::Draws
{
	namespace
	{
		// Built at CS's setup (SetupPrograms), since the setups here run in frames. DCLF_BOUND_ROWS: the sequences hold each draw's row
		// addresses before its arguments (kSequenceBoundRowsOffset).
		std::vector<std::pair<std::wstring, std::wstring>> SequenceDefines()
		{
			if (!::RenderGraph::Backend::BoundDrawRows())
				return {};
			return { { L"DCLF_BOUND_ROWS", L"1" } };
		}
		ComputeProgram::Desc BuildDrawsDesc(const wchar_t* a_entry = L"main")
		{
			return { .source = kBuildDrawsShader, .entry = a_entry, .constantWords = kBuildDrawsConstantWords, .defines = SequenceDefines() };
		}
		const SetupPrograms::Compute kBuildDraws{ "DCLF BuildDraws", [] { return BuildDrawsDesc(); } };
		const SetupPrograms::Compute kClearPortalQueries{ "DCLF clear portal queries", [] { return BuildDrawsDesc(L"ClearPortalQueries"); } };
		const SetupPrograms::Compute kPreparePortalQueries{ "DCLF prepare portal queries", [] { return BuildDrawsDesc(L"PreparePortalQueries"); } };
		const SetupPrograms::Compute kShadowCasterRows{ "DCLF shadow caster rows", [] { return BuildDrawsDesc(L"ShadowCasterRows"); } };
		const SetupPrograms::Compute kViewFaces{ "DCLF view faces", [] { return BuildDrawsDesc(L"ViewFaces"); } };
		const SetupPrograms::Compute kShadowViews{ "DCLF shadow views", [] { return BuildDrawsDesc(L"ShadowViews"); } };
		const SetupPrograms::Compute kDecalSort{ "DCLF decal sort",
			[] { return ComputeProgram::Desc{ .source = kDecalSortShader, .constantWords = kDecalSortConstantWords, .defines = SequenceDefines() }; } };
		const SetupPrograms::Compute kVisibilityEvents{ "DCLF visibility events",
			[] { return ComputeProgram::Desc{ .source = kVisibilityEventsShader, .constantWords = kVisibilityEventsConstantWords }; } };

		std::shared_ptr<org::Buffer> DeviceBuffer(std::uint64_t a_bytes, const char* a_name)
		{
			auto created = org::Buffer::CreateShared(rhi::ContentLifetime::Persistent, rhi::HeapType::DeviceLocal, a_bytes, false);
			created->SetName(a_name);
			return created;
		}

		/** @brief For constants written every frame. ORG's per-frame blocks keep it apart from long-lived buffers, since it can never move. */
		std::shared_ptr<org::Buffer> FrameDeviceBuffer(std::uint64_t a_bytes, const char* a_name)
		{
			auto created = org::Buffer::CreateSharedUnmaterialized(rhi::ContentLifetime::Persistent, rhi::HeapType::DeviceLocal, a_bytes, false);
			created->SetName(a_name);
			created->SetMemoryGroup(org::MemoryGroup::PerFrame);
			created->Materialize();
			return created;
		}

		/** @brief Read through its SRV. Readers take its index when they bind it, never from here. */
		std::shared_ptr<org::Buffer> StructuredBuffer(std::uint32_t a_elements, std::uint32_t a_stride, const char* a_name, bool a_unorderedAccess = false)
		{
			auto created = org::Buffer::CreateUnmaterializedStructuredBuffer(rhi::ContentLifetime::Persistent, a_elements, a_stride, a_unorderedAccess);
			created->SetName(a_name);
			created->Materialize();
			return created;
		}

		/** @brief Gives a view with its own frame constants copies of the main frame buffers. */
		void MatchViewFrameBuffers(ViewResources& a_view, const std::vector<FrameBuffer>& a_main)
		{
			if (!a_view.frameConstants)
				return;
			const auto held = a_view.frameBuffers.Load();
			if (held && held->size() == a_main.size() &&
				std::equal(a_main.begin(), a_main.end(), held->begin(), [](const auto& a, const auto& b) { return a.SameShape(b); }))
				return;
			auto copies = std::make_shared<std::vector<FrameBuffer>>(a_main);
			for (auto& frameBuffer : *copies)
				frameBuffer.copy = StructuredBuffer(frameBuffer.elements, frameBuffer.stride,
					fmt::format("{}.frame-buffer.t{}", a_view.traits->prefix, frameBuffer.textureRegister).c_str());
			a_view.frameBuffers.Publish(std::move(copies));
		}

		/** @brief A table per face with the face's camera block at b12. A view without its own frame constants reads a_main's. */
		bool MakeViewFrameBlocks(ViewResources& a_view, const Resources& a_main, rhi::Device a_device)
		{
			const bool own = a_view.frameConstants != nullptr;
			a_view.frameBlocks = FrameBlockViews::Create(a_device, own ? a_view.frameConstants : a_main.frameConstants, a_view.blocks, kViewBlockBytes, a_view.traits->faces,
				own ? nullptr : a_main.frameBlocks->textures);
			return a_view.frameBlocks != nullptr;
		}

		/** @brief A persistent colour image that can be drawn into. */
		org::TextureDescription ColourTarget(DXGI_FORMAT a_format)
		{
			org::TextureDescription desc{};
			desc.contentLifetime = rhi::ContentLifetime::Persistent;
			desc.format = desc.rtvFormat = rhi::helpers::ToRHI(a_format);
			desc.channels = 4;
			desc.hasRTV = true;
			return desc;
		}
		org::TextureDescription DepthTarget(DXGI_FORMAT a_format)
		{
			org::TextureDescription desc{};
			desc.contentLifetime = rhi::ContentLifetime::Persistent;
			desc.format = desc.dsvFormat = rhi::helpers::ToRHI(a_format);
			desc.channels = 1;
			desc.hasDSV = true;
			return desc;
		}

		/** @brief One depth for all of a view's faces. */
		void MakeViewDepth(ViewResources& a_view, DXGI_FORMAT a_format, std::uint32_t a_width, std::uint32_t a_height)
		{
			auto desc = DepthTarget(a_format);
			desc.imageDimensions.push_back({ a_width, a_height, 0, 0 });
			a_view.depth = org::PixelBuffer::CreateSharedUnmaterialized(desc);
			a_view.depth->SetName(fmt::format("{}.depth", a_view.traits->prefix));
			a_view.depthFormat = desc.format;
			a_view.width = a_width;
			a_view.height = a_height;
		}

		std::uint64_t AddressOf(rhi::Device a_device, org::Buffer& a_buffer)
		{
			// Nothing follows an address that shaders read from GPU data, so the buffer never moves again.
			const auto buffer = ::RenderGraph::Relocation::PinnedResource(a_buffer);
			// BasicRHI places whole buffers at 256 or more. The descriptor-buffer model's pointer loads assume at least 16.
			const auto address = a_device.GetBufferDeviceAddress({ buffer.GetHandle(), 0 });
			assert(address % 16 == 0);
			return address;
		}
	}

	ShadowLatchLayout InitialShadowLatchLayout()
	{
		return { kInitialShadowViewSlots, kInitialShadowKeySlots, kInitialShadowRasterStates, kInitialSunProcesses };
	}

	namespace
	{
		/** @brief The slot's share of the scene draw bound, and the pipeline whose Z-prepass bucket it counts toward (none for decals). */
		std::pair<std::uint32_t, std::uint32_t> DrawShareOf(const SceneTables& a_tables, std::size_t a_slot, bool a_ranged)
		{
			const auto& object = a_tables.objects[a_slot];
			if (object.flags & kObjectFree)
				return { 0u, DrawBoundStore::kNoPipeline };
			const std::uint32_t produced = RangeDraws(a_ranged ? a_tables.drawnRanges[a_slot] : 0u);
			return { produced, (object.flags & kObjectDecal) ? DrawBoundStore::kNoPipeline : object.pipelineIndex };
		}

		DrawBoundStore::ShadowShare ShadowShareOf(const SceneTables& a_tables, std::size_t a_slot, std::uint32_t a_produced)
		{
			DrawBoundStore::ShadowShare out;
			const auto& object = a_tables.objects[a_slot];
			if ((object.flags & kObjectFree) || !a_produced)
				return out;
			out.produced = a_produced;
			out.caster = !(object.flags & kObjectNoShadow);
			out.technique = a_slot < a_tables.shadowTechnique.size() ? a_tables.shadowTechnique[a_slot] : 0u;
			for (std::uint32_t v = 0; v < kOcclusionViews; ++v)
				out.occlusion[v] = a_slot < a_tables.occlusionTechnique[v].size() ? a_tables.occlusionTechnique[v][a_slot] : 0u;
			out.rasterFlags = (object.flags & kObjectTwoSided) ? kRasterTwoSided : 0u;
			out.vertexLayout = object.geometryIndex < a_tables.geometries.size() ? VertexLayoutOf(a_tables.geometries[object.geometryIndex].vertexDesc) : 0ull;
			return out;
		}

		/** @brief Its draws, once per view family it has a key in. */
		std::uint64_t CasterRowsOf(const DrawBoundStore::ShadowShare& a_share)
		{
			ShadowPipelineKey key;
			std::uint64_t families = 0;
			bool caster = false;
			for (std::uint32_t m = 0; m < kShadowModeCount; ++m) {
				if (!a_share.KeyOf(m, key))
					continue;
				if (IsOcclusionMode(m))
					++families;
				else
					caster = true;
			}
			return std::uint64_t(a_share.produced) * (families + (caster ? 1u : 0u));
		}

		void CountShadowShare(ModeKeyDraws& a_out, const DrawBoundStore::ShadowShare& a_share, bool a_add)
		{
			if (!a_share.produced)
				return;
			for (std::uint32_t m = 0; m < kShadowModeCount; ++m) {
				ShadowPipelineKey key;
				if (!a_share.KeyOf(m, key))
					continue;
				if (a_add) {
					a_out[m][key] += a_share.produced;
				} else if (const auto it = a_out[m].find(key); it != a_out[m].end() && (it->second -= a_share.produced) == 0) {
					a_out[m].erase(it);
				}
			}
		}

		/** @brief Render thread, since the passes declare them in a graph build. */
		void AddShadowViewSlots(ShadowResources& a_state, std::uint32_t a_slots, std::uint32_t a_draws, std::uint32_t a_words)
		{
			for (auto s = static_cast<std::uint32_t>(a_state.drawArgs.size()); s < a_slots; ++s) {
				// Every slot holds the scene's casting bound and an interior can use 32, so they grow a quarter past it, not to a power of two.
				static_assert(kShadowDrawBytes * 3 / 2 <= kShadowDrawUnitBytes && kShadowDrawUnitBytes % 4 == 0);
				if (s < a_state.drawArgsOwner.size() && a_state.drawArgsOwner[s] < s)
					a_state.drawArgs.push_back(a_state.drawArgs[a_state.drawArgsOwner[s]]);
				else
					a_state.drawArgs.push_back(MakeVersioned(CreateWords(std::uint64_t(a_draws) * kShadowDrawUnitBytes / 4, true,
																 fmt::format("cs.dclf.shadow.draw-args{}", s).c_str()),
						{ .extent = { 0, kShadowDrawUnitBytes, 4 }, .policy = org::services::GrowthPolicy::Headroom(25, 64) }));
				a_state.count.push_back(CreateWords(kCountWords, true, fmt::format("cs.dclf.shadow.draw-count{}", s).c_str()));
				a_state.bucketCounts.push_back(MakeVersioned(CreateWords(std::max(a_words, 64u), true, fmt::format("cs.dclf.shadow.bucket-counts{}", s).c_str()),
					{ .extent = { 0, 4, 4 }, .policy = org::services::GrowthPolicy::Headroom(0) }));
			}
		}

		/** @brief kREFRACTION_NORMALS, bound as RT0 for group 5 by AE 106599. Without them DCLF draws no refraction. */
		void ImportRefractionNormals(Resources& a_state)
		{
			if (auto* renderer = CS_ENGINE_READ(Renderer, globals::game::renderer)) {
				const auto& normals = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGET::kREFRACTION_NORMALS];
				NativeResourceInfo normalsInfo{};
				if (normals.texture && normals.RTV && ::RenderGraph::Engine::Native::DescribeResource(REX::W32::AsReal(normals.texture), normalsInfo) && normalsInfo.kind == NativeResourceKind::Image) {
					D3D11_RENDER_TARGET_VIEW_DESC rtvDesc{};
					REX::W32::AsReal(normals.RTV)->GetDesc(&rtvDesc);
					D3D11_TEXTURE2D_DESC textureDesc{};
					REX::W32::AsReal(normals.texture)->GetDesc(&textureDesc);
					auto normalsDesc = ColourTarget(rtvDesc.Format);
					normalsDesc.imageDimensions.push_back({ textureDesc.Width, textureDesc.Height, 0, 0 });
					a_state.refractionNormals = FrameAnchors::ShareImage(REX::W32::AsReal(normals.texture), normalsInfo.image, normalsDesc, "DCLF refraction normals");
					a_state.refractionFormat = a_state.refractionNormals ? rtvDesc.Format : DXGI_FORMAT_UNKNOWN;
				}
				if (a_state.refractionNormals) {
					// The engine's write mask for write mode 2 with blending off (AE 106599). Refraction is outside the deferred pass.
					D3D11_BLEND_DESC blend{};
					::RenderGraph::Engine::Pipeline::EngineBlendState(0, 0, 2, 0)->GetDesc(&blend);
					DrawPipelines::Get().SetRefractionInputs(a_state.refractionFormat, static_cast<std::uint8_t>(blend.RenderTarget[0].RenderTargetWriteMask & 0xF));
				} else
					logger::warn("[DCLF] the refraction normals (kREFRACTION_NORMALS) could not be imported; DCLF draws no refraction");
			}
		}

		/** @brief kSHADOW_MASK, which the colour draws read as t14. */
		void ImportShadowMask(Resources& a_state)
		{
			auto* renderer = CS_ENGINE_READ(Renderer, globals::game::renderer);
			if (!renderer)
				return;
			const auto& mask = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGET::kSHADOW_MASK];
			NativeResourceInfo info{};
			D3D11_TEXTURE2D_DESC textureDesc{};
			if (mask.texture)
				REX::W32::AsReal(mask.texture)->GetDesc(&textureDesc);
			if (!mask.texture || textureDesc.Format != DXGI_FORMAT_R8G8B8A8_UNORM || !::RenderGraph::Engine::Native::DescribeResource(REX::W32::AsReal(mask.texture), info) ||
				info.kind != NativeResourceKind::Image) {
				logger::warn("[DCLF] the shadow mask (kSHADOW_MASK) is not an RGBA8 image (format {}); the colour pass does not declare it", static_cast<int>(textureDesc.Format));
				return;
			}
			org::TextureDescription maskDesc{};
			maskDesc.contentLifetime = rhi::ContentLifetime::Persistent;
			maskDesc.imageDimensions.push_back({ textureDesc.Width, textureDesc.Height, 0, 0 });
			maskDesc.format = rhi::Format::R8G8B8A8_UNorm;
			maskDesc.channels = 4;
			// Declared for the barrier after the engine's mask draws.
			maskDesc.hasSRV = true;
			maskDesc.srvFormat = maskDesc.format;
			a_state.shadowMask = FrameAnchors::ShareImage(REX::W32::AsReal(mask.texture), info.image, maskDesc, "DCLF shadow mask");
		}

		/** @brief The main HZB. */
		void SetUpHzb(Resources& a_state)
		{
			a_state.hzbState = Api::SetUpDepthPyramid();
			a_state.hzbPyramid = MakeDepthPyramid(Extensions::kDepthPyramid, org::services::PlanHzbLayout(a_state.width, a_state.height));
			if (!a_state.hzbPyramid)
				return;
			const auto& layout = a_state.hzbPyramid->layout;
			a_state.hzb = a_state.hzbPyramid->texture;
			a_state.hzbWidth = layout.width;
			a_state.hzbHeight = layout.height;
			a_state.hzbMips = layout.mips;
			a_state.hzbScratch = a_state.hzbPyramid->counter;
		}
	}
}

namespace SceneRenderer
{
	namespace
	{
		/** @brief Builds the main epochs' graphs again with the build state's main resources. */
		void AskMainBuilds(org::GraphHost& a_host)
		{
			a_host.AddExtension(kExtensionId, [] { return MakeMainOpaqueExtension(BuildingState(kExtensionId)); }, ExtensionEpochs(Api::EpochShape::Main));
		}
		void AskShadowBuilds(org::GraphHost& a_host)
		{
			a_host.AddExtension(kShadowExtensionId, [] { return MakeShadowExtension(BuildingState(kShadowExtensionId)); }, ExtensionEpochs(Api::EpochShape::Shadow));
		}
		void AskViewBuild(org::GraphHost& a_host, ViewKind a_kind)
		{
			const auto id = ViewSlotOf(a_kind).extensionId;
			a_host.AddExtension(id, [a_kind, id] { return MakeViewExtension(BuildingState(id), a_kind); }, ExtensionEpochs(Api::EpochShape::View, a_kind));
		}
	}

	bool IndirectDraws::Impl::Setup(const Capture& a_capture, bool a_depthOnly)
	{
		auto* host = RenderGraphRuntime::Get().Host();
		if (!host)
			return NotReady(0, "no render graph");
		if (a_depthOnly) {
			// The native depth pass binds no colour targets.
			return resources != nullptr;
		}
		if (a_capture.targetCount == 0)
			return NotReady(1, "no render targets bound");
		D3D11_TEXTURE2D_DESC target{};
		a_capture.targets[0]->GetDesc(&target);
		const auto& targets = DrawPipelines::Get().Targets();
		const bool sameShape = resources && targets == formats;
		if (sameShape && target.Width == width && target.Height == height)
			return true;
		// Resources for the new display size are on their way (FollowDisplaySize). The frame runs these until it adopts a scene made for them.
		const auto followed = [&](std::uint32_t a_width, std::uint32_t a_height) { return target.Width == a_width && target.Height == a_height; };
		if (sameShape && Scene::FrameView::Get().EverDrew() &&
			((pendingResources && followed(pendingResources->width, pendingResources->height)) || (sizing && followed(sizing->width, sizing->height))))
			return true;
		// Once DCLF draws, its graphs and snapshot hold these resources, and only a display size change carries new ones.
		if (resources && Scene::FrameView::Get().EverDrew()) {
			std::string what;
			if (!(targets == formats))
				what += "the target formats, ";
			if (target.Width != width || target.Height != height)
				what += fmt::format("the size {}x{} -> {}x{}, ", width, height, target.Width, target.Height);
			IndirectDraws::NoteInputChanged(fmt::format("the main-pass graph resources would be made again after DCLF drew; changed: {}", what.substr(0, what.size() - 2)));
			return false;
		}
		pendingResources.reset();
		sizing.reset();

		auto device = host->Device();
		auto state = std::make_shared<Resources>();
		// First, so a setup retried each frame until they import does not make the rest again.
		if (!ImportMainTargets(*state, a_capture, target, targets))
			return false;
		EnsureSceneBuffers(device);
		state->scene = scene;
		if (!CreateMainBuffers(*state, device))
			return false;

		state->width = target.Width;
		state->height = target.Height;

		ImportRefractionNormals(*state);
		ImportShadowMask(*state);
		state->shadow = shadowEngine->shadow;

		SetUpHzb(*state);

		state->frameBuffers = FrameBuffersOf();
		for (auto& frameBuffer : state->frameBuffers) {
			frameBuffer.copy = org::Buffer::CreateUnmaterializedStructuredBuffer(rhi::ContentLifetime::Persistent, frameBuffer.elements, frameBuffer.stride, false);
			frameBuffer.copy->SetName(fmt::format("cs.dclf.frame-buffer.t{}", frameBuffer.textureRegister));
			frameBuffer.copy->Materialize();
		}

		// First person's tables name the main resources' own constants and textures.
		for (const auto& slot : ViewSlots())
			if (const auto& view = View(slot.view).resources; view && !view->frameConstants && !MakeViewFrameBlocks(*view, *state, device)) {
				logger::error("[DCLF] the {} view's frame blocks could not be made", view->traits->name);
				return false;
			}

		resources = state;
		formats = targets;
		width = target.Width;
		height = target.Height;
		// A main view's set gets its graph again at its next import.
		for (const auto& slot : ViewSlots())
			if (const auto& view = View(slot.view).resources) {
				view->main = state;
				view->rebuildPending = Extensions::ViewEntryOf(slot.view).shape.OverMainView();
				MatchViewFrameBuffers(*view, state->frameBuffers);
				state->views[ViewIndex(slot.view)] = view;
			}
		PostRevisionInputs();
		AskMainBuilds(*host);
		logger::info("[DCLF] Main-pass graph resources: {} targets {}x{}, depth format {}", targets.colorCount, width, height, static_cast<int>(targets.depth));
		return true;
	}

	void IndirectDraws::Impl::FollowDisplaySize()
	{
		// Before DCLF first draws, Setup sizes the resources. Frames without a world (a load) follow the size too.
		auto* host = RenderGraphRuntime::Get().Host();
		if (!host || !resources || !Scene::FrameView::Get().EverDrew())
			return;
		namespace Vars = RenderGraph::Frame::Vars;
		// kMAIN's size (Vars::WorldSize), as in the colour pass.
		const auto display = Vars::Adopted(Vars::RenderSize());
		if (!display.width || !display.height)
			return;
		const auto at = [&](const Resources& a_resources) { return a_resources.width == display.width && a_resources.height == display.height; };
		if (at(*AheadMain())) {
			sizing.reset();
			return;
		}
		if (!sizing || sizing->width != display.width || sizing->height != display.height) {
			auto job = std::make_shared<Sizing>();
			job->width = display.width;
			job->height = display.height;
			sizing = job;
			auto task = [job] {
				auto next = std::make_shared<Resources>();
				next->width = job->width;
				next->height = job->height;
				SetUpHzb(*next);
				job->failed = !next->hzbPyramid;
				job->made = std::move(next);
				job->done.store(true, std::memory_order_release);
			};
			if (!BuildSubmitter()(task)) {
				job->failed = true;
				job->done.store(true, std::memory_order_release);
			}
			logger::info("[DCLF] main resources for {}x{}: their display-sized parts are made on the build executor", display.width, display.height);
			return;
		}
		// One generation at a time, so no scene made for an older one is adopted after newer ones.
		if (!sizing->done.load(std::memory_order_acquire) || pendingResources)
			return;
		const auto job = std::move(sizing);
		if (job->failed)
			::RenderGraph::Fatal("Drawcall Limit Fix",
				fmt::format("the main resources for the display size {}x{} could not be made (no dispatch signature, no depth pyramid, or the build executor refused the job)", job->width, job->height));
		auto next = job->made;
		static_cast<SizelessResources&>(*next) = *resources;
		next->latchedTargets.store(resources->latchedTargets.load(std::memory_order_acquire), std::memory_order_release);
		pendingResources = std::move(next);
		// The frame takes them with the first scene made for them.
		PostRevisionInputs();
		AskMainBuilds(*host);
		logger::info("[DCLF] main resources for {}x{}: handed to the builds (HZB {}x{}, {} mips); the frame takes them with a scene made for them",
			pendingResources->width, pendingResources->height, pendingResources->hzbWidth, pendingResources->hzbHeight, pendingResources->hzbMips);
	}

	void IndirectDraws::Impl::AdoptPendingMain()
	{
		if (!pendingResources)
			return;
		auto previous = std::exchange(resources, std::move(pendingResources));
		pendingResources.reset();
		width = resources->width;
		height = resources->height;
		// A view set up after the hand-over joined the old ones only.
		for (const auto& slot : ViewSlots())
			if (const auto& view = View(slot.view).resources; view && view->main == previous) {
				view->main = resources;
				resources->views[ViewIndex(slot.view)] = view;
			}
		logger::info("[DCLF] main resources for {}x{}: adopted with a scene made for them (were {}x{})", width, height, previous->width, previous->height);
	}

	bool IndirectDraws::Impl::CreateMainBuffers(Resources& a_state, rhi::Device a_device)
	{
		a_state.buildDraws = kBuildDraws.Get();
		a_state.clearPortalQueries = kClearPortalQueries.Get();
		a_state.preparePortalQueries = kPreparePortalQueries.Get();
		a_state.decalSort = kDecalSort.Get();
		// RequireMain grows them to the scene's draw bound.
		const MainLayout firstLayout{};
		a_state.sequences = MakeVersioned(CreateWords(SequenceSlots(firstLayout.sequenceDraws, firstLayout.sequenceDecals, firstLayout.decalRanges) * sizeof(DrawSequence) / 4,
											  true, "cs.dclf.sequences"),
			{ .extent = { 0, sizeof(DrawSequence), 4 }, .policy = org::services::GrowthPolicy::Headroom(0) });
		a_state.count = CreateWords(kCountWords, true, "cs.dclf.draw-count");
		a_state.countReadback = std::make_shared<CountReadback>();
		a_state.plainCounts = MakeVersioned(CreateWords(64, true, "cs.dclf.plain-counts"), { .extent = { 0, 4, 4 }, .policy = org::services::GrowthPolicy::Doubling(64) });
		// The depth segment's verdict per object, so colour draws exactly the same set.
		const std::uint32_t objects = kInitialObjects;
		a_state.visibility = MakeVersioned(CreateWords(objects, true, "cs.dclf.visibility"), { .extent = { 0, 4, 4 } });
		a_state.frustum = MakeVersioned(CreateWords(objects, true, "cs.dclf.frustum"), { .extent = { 0, 4, 4 } });
		a_state.retests = MakeVersioned(CreateWords(objects, true, "cs.dclf.retests"), { .extent = { 0, 4, 4 } });
		a_state.retestDispatch = CreateWords(4, true, "cs.dclf.retest-dispatch");
		const GrowableSpec bucketWords{ .extent = { 0, 4, 4 }, .policy = org::services::GrowthPolicy::Doubling(64) };
		a_state.zBucketCounts[0] = MakeVersioned(CreateWords(64, true, "cs.dclf.z.bucket-counts"), bucketWords);
		a_state.zBucketCounts[1] = MakeVersioned(CreateWords(64, true, "cs.dclf.z.bucket-counts2"), bucketWords);
		a_state.pool = EnsureIndexPool(*scene);
		a_state.frameConstants = FrameDeviceBuffer(kFrameConstantBytes, "cs.dclf.frame-constants");
		a_state.frameConstantsAddress = AddressOf(a_device, *a_state.frameConstants);
		a_state.frameConstantsRef = RenderGraph::DeclaredRefOf(a_device, *a_state.frameConstants);

		if (!a_state.frameConstantsAddress || !a_state.frameConstantsRef) {
			logger::error("[DCLF] Draw data buffers have no device address or buffer view ref");
			return false;
		}
		a_state.frameBlocks = FrameBlockViews::Create(a_device, a_state.frameConstants);
		return a_state.frameBlocks != nullptr;
	}

	bool IndirectDraws::Impl::ImportMainTargets(Resources& a_state, const Capture& a_capture, const D3D11_TEXTURE2D_DESC& a_target,
		const TargetFormats& a_targets)
	{
		a_state.targetCount = a_targets.colorCount;
		for (std::uint32_t i = 0; i < a_targets.colorCount; ++i) {
			NativeResourceInfo info{};
			if (!a_capture.targets[i] || !::RenderGraph::Engine::Native::DescribeResource(a_capture.targets[i].get(), info) || info.kind != NativeResourceKind::Image)
				return NotReady(5, "a main-pass target cannot be described");
			a_state.native[i] = FrameAnchors::ShareImage(a_capture.targets[i].get(), info.image, ColourTarget(a_targets.colors[i]), "DCLF native target");
			if (!a_state.native[i])
				return NotReady(6, "a main-pass target could not be imported");
		}
		a_state.taaMask = FrameAnchors::EngineTexture(FrameAnchors::Colour(RE::RENDER_TARGET::kTEMPORAL_AA_MASK));
		if (!a_state.taaMask)
			return NotReady(12, "the TAA mask could not be imported");
		NativeResourceInfo info{};
		if (!a_capture.depth || !::RenderGraph::Engine::Native::DescribeResource(a_capture.depth.get(), info) || info.kind != NativeResourceKind::Image)
			return NotReady(10, "the main-pass depth cannot be described");
		// One import, both attachable and readable: with two the graph would put no barrier between the depth draws and the HZB read.
		auto depthDesc = DepthTarget(a_targets.depth);
		depthDesc.imageDimensions.push_back({ a_target.Width, a_target.Height, 0, 0 });
		depthDesc.hasSRV = true;
		depthDesc.srvFormat = rhi::helpers::DepthReadFormat(depthDesc.format);
		a_state.nativeDepth = FrameAnchors::ShareImage(a_capture.depth.get(), info.image, depthDesc, "DCLF native depth");
		if (!a_state.nativeDepth)
			return NotReady(11, "the main-pass depth could not be imported");
		// Terrain Blending's terrain depth, declared so its clear and the blend are ordered with these draws.
		if (auto owned = Api::NearTwinDepth())
			a_state.terrainDepth = std::move(owned);
		return true;
	}

	void Draws::UpdateDrawBound(DrawBoundStore& a_store, const SceneTables& a_tables, std::uint32_t a_generation)
	{
		auto& s = a_store;
		const std::size_t count = a_tables.objects.size();
		const bool ranged = a_tables.drawnRanges.size() >= count;
		constexpr auto kNoPipeline = DrawBoundStore::kNoPipeline;
		auto set = [&](std::size_t a_slot) {
			const auto [produced, pipeline] = DrawShareOf(a_tables, a_slot, ranged);
			// Most logged changes (placement, shading) leave the casting share as it was.
			if (auto share = ShadowShareOf(a_tables, a_slot, produced); !(share == s.shadow[a_slot])) {
				CountShadowShare(s.modeKeyDraws, s.shadow[a_slot], false);
				CountShadowShare(s.modeKeyDraws, share, true);
				s.casterRows += CasterRowsOf(share) - CasterRowsOf(s.shadow[a_slot]);
				s.shadow[a_slot] = share;
				++s.shadowVersion;
			}
			s.draws -= s.produced[a_slot];
			if (s.pipeline[a_slot] != kNoPipeline)
				s.perPipeline[s.pipeline[a_slot]] -= s.produced[a_slot];
			s.produced[a_slot] = produced;
			s.pipeline[a_slot] = pipeline;
			s.draws += produced;
			if (pipeline != kNoPipeline) {
				if (pipeline >= s.perPipeline.size())
					s.perPipeline.resize(std::size_t(pipeline) + 1, 0u);
				s.perPipeline[pipeline] += produced;
			}
		};
		// The ranges column coming or going is not logged.
		if (!s.cursor.Continues(a_tables.changeLog, a_generation) || s.produced.size() > count || s.ranged != ranged) {
			s.produced.assign(count, 0u);
			s.pipeline.assign(count, kNoPipeline);
			s.perPipeline.clear();
			s.shadow.assign(count, {});
			for (auto& keys : s.modeKeyDraws)
				keys.clear();
			s.casterRows = 0;
			s.draws = 0;
			s.ranged = ranged;
			for (std::size_t o = 0; o < count; ++o)
				set(o);
			s.cursor.Restart(a_generation);
			++s.shadowVersion;
		} else {
			if (const std::size_t first = s.produced.size(); first < count) {
				s.produced.resize(count, 0u);
				s.pipeline.resize(count, kNoPipeline);
				s.shadow.resize(count);
				for (std::size_t o = first; o < count; ++o)
					set(o);
			}
			for (const auto& change : s.cursor.Unread(a_tables.changeLog)) {
				if (change.slot < count)
					set(change.slot);
			}
		}
		s.cursor.Advance(a_tables.changeLog);
	}

	void IndirectDraws::Impl::EnsureSceneBuffers(rhi::Device a_device)
	{
		if (scene)
			return;
		auto buffers = std::make_shared<SceneBuffers>();
		using org::services::GrowableContents;
		const std::uint32_t objects = kInitialObjects;
		buffers->drawIds = DeclareDrawIds();
		buffers->foliage = MakeFoliageBuffers(objects);
		// The vertex stream comes first, since the sealed set owns its address and capacity.
		buffers->sceneResources = Extensions::SetUpSceneResources(a_device);
		buffers->vertexStream = Api::VertexStreamOf(*buffers);
		// The visibility readback reads the root states' rows.
		if (Extensions::CullBindingBuffer(Api::CullBindingSlot::RootRows, *buffers)) {
			const std::uint32_t roots = kInitialVisibilityRoots;
			if (RenderGraphRuntime::Get().Host()) {
				buffers->visibilityEventsProgram = kVisibilityEvents.Get();
				const std::uint32_t events = kInitialVisibilityEvents;
				buffers->visibilityEvents = MakeVersioned(CreateWords(VisibilityEventBytes(events) / 4, true, "cs.dclf.visibility-events"),
					{ .extent = { kVisibilityEventHeaderWords * 4, 16, 4 } });
				// Per root: its listing's generation, the visibility bits, the fade track's word and the reset epoch last reported.
				buffers->visibilityRootReported = MakeVersioned(StructuredBuffer(roots, 4 * sizeof(std::uint32_t), "cs.dclf.visibility-root-reported", true),
					{ .extent = { 0, 16, 16 }, .contents = GrowableContents::Zero });
				buffers->visibilityObjectReported = MakeVersioned(StructuredBuffer(objects, sizeof(std::uint32_t), "cs.dclf.visibility-object-reported", true),
					{ .extent = { 0, 4, 4 }, .contents = GrowableContents::Zero });
				auto readback = std::make_shared<VisibilityReadback>();
				readback->list = MakeEventList("cs.dclf.visibility-events-readback", sizeof(VisibilityEvent), events);
				readback->armed.Resize(readback->list->Regions());
				AdoptVisibilityReadback(readback);
				buffers->visibilityReadback = std::move(readback);
			}
		}
		// The producer writes every new version whole once, then in place. They grow a quarter past the need, since palettes reach tens of MB.
		{
			constexpr auto kRowGrowth = org::services::GrowthPolicy::Headroom(25, 1024);
			const std::uint32_t paletteRows = 2 * 65536u;
			const auto make = [&](std::uint32_t a_rows, std::uint32_t a_stride, const char* a_name) {
				return MakeVersioned(StructuredBuffer(a_rows, a_stride, a_name, true), { .extent = { 0, a_stride, a_stride }, .policy = kRowGrowth });
			};
			auto& fv = buffers->frameValues;
			fv[std::size_t(FrameValueBuffer::Placements)] = make(objects, sizeof(BindlessPlacement), "cs.dclf.frame-values.placements");
			fv[std::size_t(FrameValueBuffer::Palettes)] = make(paletteRows, sizeof(FrameValues::PaletteRow), "cs.dclf.frame-values.palettes");
			fv[std::size_t(FrameValueBuffer::Shading)] = make(objects, sizeof(BindlessShading), "cs.dclf.frame-values.shading");
			if (Api::UsesLatePoses()) {
				fv[std::size_t(FrameValueBuffer::PlacementsLate)] = make(objects, sizeof(BindlessPlacement), "cs.dclf.frame-values.placements.late");
				fv[std::size_t(FrameValueBuffer::PalettesLate)] = make(paletteRows, sizeof(FrameValues::PaletteRow), "cs.dclf.frame-values.palettes.late");
			}
			// Sized at the first seal.
			const auto pools = Extensions::RegisteredRowSets();
			buffers->framePools.clear();
			for (const auto& pool : pools)
				buffers->framePools.push_back(make(64u, pool.stride, fmt::format("cs.dclf.frame-values.{}", pool.name).c_str()));
			// Sized at the first seal, too, for the row buffers' own sizes. Those have the headroom.
			buffers->frameStaging = MakeVersioned(FrameValueStaging::MakeFirst(256, "cs.dclf.frame-values.staging"),
				{ .extent = FrameValueStaging::kExtent, .policy = org::services::GrowthPolicy::Headroom(0, 256) });
			FrameValueBuffers set(fv.begin(), fv.end());
			set.insert(set.end(), buffers->framePools.begin(), buffers->framePools.end());
			FrameValues::Get().SetBuffers(std::move(set));
		}
		// After every table, since a pass may take its feature's scene resources.
		buffers->passStates = Draws::SetUpPassStates(a_device, *buffers);
		scene = std::move(buffers);
	}

	void IndirectDraws::Impl::ReserveMainLatch(std::uint32_t a_cascades, std::uint32_t a_shadowVolumes, std::uint32_t a_buckets, std::uint32_t a_plainMapWords)
	{
		auto& layout = producer.latches.main;
		GrowTo(layout.plainMapWords, a_plainMapWords, "words in the main latch's bucket map", 256);
		GrowTo(layout.buckets, a_buckets, "Z-prepass buckets in the main latch", 64);
		GrowTo(layout.cascades, a_cascades, "sun cascades in the main latch");
		GrowTo(layout.shadowVolumes, a_shadowVolumes, "local shadow light volumes in the main latch");
	}

	void ShareDrawArgs(ShadowResources& a_state, std::span<const ShadowViewLayout> a_placements)
	{
		// A light's map slice holds one light a frame, so its views can share draw arguments, except for a pair of paraboloid halves, which
		// draws together. So do cascades and the occlusion maps, which keep their own.
		std::map<std::tuple<std::uint32_t, std::uint32_t, std::uint32_t>, std::uint32_t> owners;
		for (const auto& placement : a_placements) {
			if (a_state.drawArgsOwner.size() <= placement.slot) {
				const auto first = static_cast<std::uint32_t>(a_state.drawArgsOwner.size());
				a_state.drawArgsOwner.resize(placement.slot + 1);
				std::iota(a_state.drawArgsOwner.begin() + first, a_state.drawArgsOwner.end(), first);
			}
			if (placement.target != kShadowLightTarget)
				continue;
			const auto owner = owners.try_emplace({ placement.target, placement.slice, placement.y }, placement.slot).first->second;
			a_state.drawArgsOwner[placement.slot] = owner;
			// The slot may have been made before the placements were known.
			if (placement.slot < a_state.drawArgs.size() && owner != placement.slot)
				a_state.drawArgs[placement.slot] = a_state.drawArgs[owner];
		}
	}

	bool ShadowEngine::SetupShadow()
	{
		if (shadow)
			return true;
		if (shadowSetupFailed)
			return false;
		auto* host = RenderGraphRuntime::Get().Host();
		if (!host)
			return ShadowNotReady(ShadowWait::Graph, "no render graph");
		const auto fail = [&](ShadowWait a_reason, const char* a_what) {
			shadowSetupFailed = true;
			return ShadowNotReady(a_reason, a_what);
		};
		auto device = host->Device();
		auto state = std::make_shared<ShadowResources>();
		state->assignCasterRows = kShadowCasterRows.Get();
		state->buildDraws = kShadowViews.Get();
		state->constants = FrameDeviceBuffer(kShadowConstantBytes, "cs.dclf.shadow.constants");
		// Known before any graph declares the pass.
		state->latchedTargets.store(std::make_shared<const std::vector<const void*>>(1, state->constants.get()), std::memory_order_release);
		state->scene = shadowHost.ShadowSceneBuffers(device);
		const auto firstLayout = InitialShadowLatchLayout();
		AddShadowViewSlots(*state, firstLayout.viewSlots, 64u, 64u);
		constexpr auto viewBlockStride = static_cast<std::uint32_t>(kShadowViewSlotBytes);
		state->viewBlocks.buffer = MakeVersioned(DeviceBuffer(std::uint64_t(firstLayout.viewSlots) * viewBlockStride, "cs.dclf.shadow.view-blocks"),
			{ .extent = { 0, viewBlockStride, 0 }, .policy = org::services::GrowthPolicy::Headroom(0) });
		// Readers take the address from the sealed set.
		if (!PooledBackings::DeviceAddressOf(*state->viewBlocks.buffer->Get()))
			return fail(ShadowWait::Addresses, "no device address for the shadow view blocks");
		const std::uint32_t objects = kInitialObjects;
		state->casterRows = MakeVersioned(CreateWords(64u * sizeof(DrawSequence) / 4, true, "cs.dclf.shadow.caster-rows"),
			{ .extent = { 0, sizeof(DrawSequence), 4 }, .policy = org::services::GrowthPolicy::Headroom(25, 64) });
		state->casterFirsts = MakeVersioned(CreateWords(objects, true, "cs.dclf.shadow.caster-firsts"), { .extent = { 0, 4, 4 } });
		state->casterRowsUsed = CreateWords(4u, true, "cs.dclf.shadow.caster-rows-used");
		state->pool = EnsureIndexPool(*state->scene);
		state->constantsAddress = AddressOf(device, *state->constants);
		state->constantsRef = RenderGraph::DeclaredRefOf(device, *state->constants);
		if (!state->constantsAddress || !state->constantsRef)
			return fail(ShadowWait::Addresses, "no device address or buffer view ref for the shadow buffers");
		// D3D12 reads these through constant buffer views, which cover whole 256-byte rows, at most 64 KiB.
		if (::RenderGraph::Backend::IsD3D12()) {
			const auto arena = ShadowArenaBlocksOf();
			const auto rows = [](std::uint32_t a_bytes) {
				return static_cast<std::uint32_t>(std::min<std::uint64_t>((std::max<std::uint64_t>(a_bytes, 1) + kConstantAlignment - 1) & ~(kConstantAlignment - 1), 65536));
			};
			const std::array<FrameBlockViews::Block, 3> blocks{ { { arena.sharedData, rows(arena.sharedBytes ? arena.sharedBytes : static_cast<std::uint32_t>(kShadowZeroBlockBytes)) },
				{ arena.featureData, rows(arena.featureBytes ? arena.featureBytes : static_cast<std::uint32_t>(kShadowZeroBlockBytes)) },
				{ kShadowFrameRecordOffset, rows(sizeof(DrawBindings)) } } };
			state->blockViews = FrameBlockViews::CreateFor(device, state->constants, blocks, "shadow block");
			if (!state->blockViews)
				return fail(ShadowWait::Signatures, "the shadow views' SharedData, FeatureData and frame record views could not be made");
			state->blockViewIndices = { state->blockViews->indices[0], state->blockViews->indices[1], state->blockViews->indices[2] };
		}
		shadow = state;
		shadowHost.ShadowResourcesMade(state);
		AskShadowBuilds(*host);
		logger::info("[DCLF] shadow view graph resources created");
		shadowHost.PostRevisionInputs();
		return true;
	}

	void IndirectDraws::Impl::ServeRevisionRequests()
	{
		// The revision code waits for the slots.
		auto* host = RenderGraphRuntime::Get().Host();
		auto& shadow = shadowEngine->shadow;
		if (const auto request = shadowSlotsSlot.Take(); request && host && shadow && request->slots > shadow->drawArgs.size()) {
			AddShadowViewSlots(*shadow, request->slots, request->sequenceDraws, request->bucketCountWords);
			AskShadowBuilds(*host);
			PostRevisionInputs();
		}
	}

	bool IndirectDraws::Impl::SetupView(ViewKind a_kind)
	{
		auto& v = View(a_kind);
		if (v.resources)
			return true;
		if (v.setupFailed || !resources || !scene || !scene->pool)
			return false;
		auto* host = RenderGraphRuntime::Get().Host();
		if (!host)
			return false;
		const auto& traits = TraitsOf(a_kind);
		auto device = host->Device();
		const auto name = [&](std::string_view a_name) { return fmt::format("{}.{}", traits.prefix, a_name); };
		auto fail = [&](const char* a_what) {
			v.setupFailed = true;
			logger::warn("[DCLF] the {} view's {}; what it draws {}", traits.name, a_what, LeftOutPhrase(false));
			NoteDropped("views", a_what, traits.name);
			return false;
		};
		auto state = std::make_shared<ViewResources>();
		state->traits = &traits;
		state->main = resources;
		state->buildDraws = kViewFaces.Get();
		state->count = CreateWords(kCountWords, true, name("draw-count").c_str());
		// RequireView grows them.
		const std::uint32_t buckets = org::services::GrowthPolicy::Doubling(16).NextAs(0u, ViewLatchLayout::Initial(traits).buckets);
		state->bucketCounts = MakeVersioned(CreateWords(std::uint64_t(buckets) * traits.faces, true, name("bucket-counts").c_str()),
			{ .extent = { 0, 4, 4 }, .policy = org::services::GrowthPolicy::Headroom(0) });
		state->sequences = MakeVersioned(CreateWords(std::uint64_t(traits.faces) * 64u * sizeof(DrawSequence) / 4, true, name("sequences").c_str()),
			{ .extent = { 0, traits.faces * sizeof(DrawSequence), 4 }, .policy = org::services::GrowthPolicy::Doubling(64) });
		for (std::size_t d = 0; d < Extensions::kDrawFamilies && traits.trees; ++d) {
			const auto family = static_cast<Api::DrawFamily>(d);
			if (!Extensions::DrawFamilyHasFaces(family))
				continue;
			const auto& entry = Extensions::DrawFamilyOf(family);
			const auto& faces = entry.faces;
			const std::uint32_t headerWords = faces.headerBytes / 4;
			for (std::uint32_t f = 0; f < traits.faces; ++f) {
				state->faceRows[d][f] = CreateWords(faces.rowBytes / 4, false, name(fmt::format("{}{}", faces.rowName, f)).c_str());
				state->faceRowsRef[d][f] = RenderGraph::DeclaredRefOf(device, *state->faceRows[d][f]);
				if (!state->faceRowsRef[d][f])
					return fail(fmt::format("{} rows have no buffer view ref", entry.program.label).c_str());
				if (faces.lists && FamilySetUp(*scene, family)) {
					Api::DrawFamilyLists lists{ *scene };
					faces.lists(lists);
					const std::uint32_t words = headerWords + lists.current * faces.unitWords;
					state->faceLists[d][f] = MakeVersioned(CreateWords(words, true, name(fmt::format("{}{}", faces.listName, f)).c_str()),
						{ .extent = { faces.headerBytes, faces.unitWords * 4, 4 } });
				}
			}
		}
		state->blocks = FrameDeviceBuffer(std::uint64_t(traits.faces) * kViewBlockBytes, name(traits.blocks).c_str());
		state->blocksAddress = AddressOf(device, *state->blocks);
		if (!state->blocksAddress)
			return fail("blocks have no device address");
		if (OwnsFrameConstants(traits)) {
			state->frameConstants = FrameDeviceBuffer(kFrameConstantBytes, name("frame-constants").c_str());
			state->frameConstantsAddress = AddressOf(device, *state->frameConstants);
			state->frameConstantsRef = RenderGraph::DeclaredRefOf(device, *state->frameConstants);
			if (!state->frameConstantsAddress || !state->frameConstantsRef)
				return fail("frame constants have no device address or buffer view ref");
			MatchViewFrameBuffers(*state, resources->frameBuffers);
		}
		if (!MakeViewFrameBlocks(*state, *resources, device))
			return fail("the frame blocks' views could not be made");
		resources->views[ViewIndex(a_kind)] = state;
		if (pendingResources)
			pendingResources->views[ViewIndex(a_kind)] = state;
		v.resources = std::move(state);
		logger::info("[DCLF] {} graph resources created", traits.name);
		PostRevisionInputs();
		return true;
	}

	bool IndirectDraws::Impl::ImportViewColourTarget(ViewKind a_kind, ID3D11Texture2D* a_texture)
	{
		// For a ColourWithOwnDepth view, such as the reflection's cube.
		auto* host = RenderGraphRuntime::Get().Host();
		auto& view = View(a_kind);
		if (!view.resources || !host || !a_texture)
			return false;
		const auto& traits = TraitsOf(a_kind);
		auto& r = *view.resources;
		if (r.target && r.targetTexture == a_texture)
			return true;
		NativeResourceInfo info{};
		if (!::RenderGraph::Engine::Native::DescribeResource(a_texture, info) || info.kind != NativeResourceKind::Image)
			return false;
		auto cube = FrameAnchors::ShareImage(a_texture, info.image, ColourTarget(view.targets.colour), fmt::format("DCLF {} {}", traits.name, traits.target));
		if (!cube) {
			static std::uint32_t logged = 0;
			if (logged++ < 4)
				logger::warn("[DCLF] the {} {} could not be imported (not in the general layout?); the faces {}", traits.name, traits.target, LeftOutPhrase(true));
			return false;
		}
		// Cleared per face, at the precision of the engine's (target 6, R24G8).
		MakeViewDepth(r, view.targets.depth, info.image.extent.width, info.image.extent.height);
		r.target = std::move(cube);
		r.targetTexture = a_texture;
		AskViewBuild(*host, a_kind);
		logger::info("[DCLF] {} {} imported: {}x{}, {} faces, format {}", traits.name, traits.target, r.width, r.height, info.image.arrayLayers, static_cast<int>(view.targets.colour));
		PostRevisionInputs();
		return true;
	}

	bool IndirectDraws::Impl::ImportViewOwnedTarget(ViewKind a_kind)
	{
		auto* host = RenderGraphRuntime::Get().Host();
		auto& view = View(a_kind);
		if (!view.resources || !host)
			return false;
		auto& r = *view.resources;
		if (r.target)
			return true;
		const auto& traits = TraitsOf(a_kind);
		const auto& shape = Extensions::ViewEntryOf(a_kind).shape;
		if (!shape.width || !shape.height || view.targets.colour == DXGI_FORMAT_UNKNOWN || view.targets.depth == DXGI_FORMAT_UNKNOWN)
			return false;
		if (view.ownedTarget) {
			r.target = view.ownedTarget;
		} else {
			auto desc = ColourTarget(view.targets.colour);
			desc.imageDimensions.push_back({ shape.width, shape.height, 0, 0 });
			desc.arraySize = traits.faces;
			desc.isArray = traits.faces > 1;
			desc.hasSRV = true;
			desc.srvFormat = desc.format;
			r.target = org::PixelBuffer::CreateSharedUnmaterialized(desc);
			r.target->SetName(fmt::format("{}.{}", traits.prefix, traits.target));
		}
		MakeViewDepth(r, view.targets.depth, shape.width, shape.height);
		AskViewBuild(*host, a_kind);
		logger::info("[DCLF] {} {} made: {}x{}, {} faces, format {}", traits.name, traits.target, r.width, r.height, traits.faces,
			static_cast<int>(view.targets.colour));
		PostRevisionInputs();
		return true;
	}

	bool IndirectDraws::Impl::ImportViewDepthTarget(ViewKind a_kind)
	{
		// For a DepthTarget view, such as first person's kPOST_ZPREPASS_COPY (AE 107129). The declared slot follows the target's versions. The
		// renderer's table is not read, since a resize rewrites it.
		namespace Targets = RenderGraph::Engine::Targets;
		constexpr auto kDepth = Targets::Depth(RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY);
		auto* host = RenderGraphRuntime::Get().Host();
		auto& view = View(a_kind);
		if (!view.resources || !host)
			return false;
		auto& r = *view.resources;
		if (r.target && !r.rebuildPending)
			return true;
		if (!r.target) {
			auto slot = Targets::Slot(kDepth);
			if (!slot) {
				static std::uint32_t logged = 0;
				if (logged++ < 4)
					logger::warn("[DCLF] kPOST_ZPREPASS_COPY has no declared slot; {} {}", TraitsOf(a_kind).name, LeftOutPhrase(false));
				return false;
			}
			r.target = std::move(slot);
			const auto shape = Targets::AdoptedShape(kDepth);
			logger::info("[DCLF] {} depth imported: {}x{}, format {}", TraitsOf(a_kind).name, shape.width, shape.height,
				static_cast<int>(Targets::ViewFormat(Targets::Depth(RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY, Targets::View::Dsv))));
		}
		r.rebuildPending = false;
		AskViewBuild(*host, a_kind);
		PostRevisionInputs();
		return true;
	}

	bool ShadowEngine::ImportShadowDepth(std::uint32_t a_index, std::uint32_t a_target)
	{
		auto* renderer = CS_ENGINE_READ(Renderer, globals::game::renderer);
		if (!renderer)
			return false;
		const auto& data = renderer->GetDepthStencilData().depthStencils[a_target];
		return ImportDepthTexture(a_index, REX::W32::AsReal(data.texture), REX::W32::AsReal(data.views[0]), a_target);
	}

	bool ShadowEngine::ImportOcclusionTarget(std::uint32_t a_view, ID3D11Texture2D*& a_texture, ID3D11DepthStencilView*& a_dsv)
	{
		a_texture = nullptr;
		a_dsv = nullptr;
		constexpr auto target = static_cast<std::uint32_t>(RE::RENDER_TARGETS_DEPTHSTENCIL::kPRECIPITATION_OCCLUSION_MAP);
		const auto& map = Extensions::OcclusionMapOf(a_view);
		if (map.importTarget) {
			// Native lends the feature's own texture no slot of the engine's depth table, so target 10 holds the engine's mask there.
			Api::OcclusionTargetImport request;
			map.importTarget(request);
			if (!request.supplied)
				return false;
			a_texture = request.texture;
			a_dsv = request.view;
			return ImportDepthTexture(OcclusionDepthTarget(a_view), request.texture, request.view, target, std::move(request.graph));
		}
		auto* renderer = CS_ENGINE_READ(Renderer, globals::game::renderer);
		if (!renderer)
			return false;
		const auto& data = renderer->GetDepthStencilData().depthStencils[target];
		a_texture = REX::W32::AsReal(data.texture);
		a_dsv = REX::W32::AsReal(data.views[0]);
		return ImportDepthTexture(OcclusionDepthTarget(a_view), REX::W32::AsReal(data.texture), REX::W32::AsReal(data.views[0]), target);
	}

	bool ShadowEngine::ImportDepthTexture(std::uint32_t a_index, ID3D11Texture2D* a_texture, ID3D11DepthStencilView* a_view, std::uint32_t a_label,
		std::shared_ptr<org::Resource> a_graph)
	{
		auto* host = RenderGraphRuntime::Get().Host();
		if (!host || !shadow || a_index >= kShadowDepthTargets)
			return false;
		if (!a_texture || !a_view)
			return ShadowNotReady(ShadowWait::MapTexture, "the shadow map has no texture");
		if (shadow->depth[a_index] && shadow->depthTexture[a_index] == a_texture)
			return true;
		const auto adopt = [&](FrameAnchors::Texture a_resource, std::uint32_t a_layers) {
			shadow->depth[a_index] = std::move(a_resource);
			shadow->depthTexture[a_index] = a_texture;
			shadow->depthLayers[a_index] = a_layers;
			AskShadowBuilds(*host);
		};
		// An occlusion map's twin is one 2D slice.
		if (a_graph) {
			adopt(std::move(a_graph), 1);
			logger::info("[DCLF] shadow map {} is a graph texture: declared as itself, not imported", a_label);
			return true;
		}
		NativeResourceInfo info{};
		if (!::RenderGraph::Engine::Native::DescribeResource(a_texture, info) || info.kind != NativeResourceKind::Image)
			return ShadowNotReady(ShadowWait::MapDescription, "the shadow map cannot be described");
		D3D11_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
		a_view->GetDesc(&dsvDesc);
		auto desc = DepthTarget(dsvDesc.Format);
		// An occlusion map's readers sample it.
		desc.hasSRV = true;
		desc.srvFormat = rhi::helpers::DepthReadFormat(desc.format);
		static constexpr const char* kNames[kFirstOcclusionTarget] = { "DCLF shadow maps (ESRAM)", "DCLF shadow maps" };
		const char* name = IsOcclusionTarget(a_index) ? Extensions::OcclusionMapOf(a_index - kFirstOcclusionTarget).name.c_str() : kNames[a_index];
		auto imported = FrameAnchors::ShareImage(a_texture, info.image, desc, name);
		if (!imported)
			return ShadowNotReady(ShadowWait::MapImport, "the shadow map could not be imported (not in the general layout?)");
		adopt(std::move(imported), info.image.arrayLayers);
		logger::info("[DCLF] shadow map {} imported: {}x{}, {} slices, format {}", a_label, info.image.extent.width, info.image.extent.height,
			info.image.arrayLayers, static_cast<int>(dsvDesc.Format));
		return true;
	}
}
