// Interior Sun's window entry maps on the render graph. See WindowEntries.h.

// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "Features/DrawcallLimitFix/Integrations/InteriorSun/InteriorSun.h"
#include "Features/DrawcallLimitFix/Integrations/InteriorSun/Openings.h"
#include "Features/DrawcallLimitFix/Integrations/InteriorSun/WindowEntries.h"

#include "SceneRenderer/Extensions/Commits.h"
#include "SceneRenderer/Extensions/FrameBindings.h"
#include "SceneRenderer/Extensions/ObjectContributors.h"
#include "SceneRenderer/Extensions/PassContext.h"
#include "SceneRenderer/Gpu/FrameValues.h"
#include "SceneRenderer/Gpu/WriterPublish.h"
#include "SceneRenderer/Render/Epochs/BuildState.h"
#include "SceneRenderer/Render/Passes/DrawHelpers.h"
#include "SceneRenderer/Render/Resources/GpuLayouts.h"
#include "SceneRenderer/Render/Shadow/ShadowFrame.h"
#include "SceneRenderer/Scene/Model/Records.h"
#include "SceneRenderer/Scene/Model/Tables.h"
#include "SceneRenderer/Shading/ConstantEvaluator.h"
#include "SceneRenderer/Shading/FrameGlobals.h"

#include "EnginePorts/Textures/GpuTextures.h"
#include "Features/InteriorSun.h"
#include "Features/InteriorSunWindows.h"
#include "Globals.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/Frame/Variables.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/ProgramService.h"
#include "RenderGraph/PublishedResources.h"
#include "RenderGraph/RasterProgram.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "RenderGraph/ShaderBindings.h"
#include "RenderGraph/Testing/GraphFrames.h"
#include "Snapshot/Holders.h"
#include "Snapshot/Publication.h"

#include <OpenRenderGraph/Host/HostAccess.h>
#include <Render/PassBuilders.h>
#include <Render/RunSlots.h>
#include <RenderPasses/Base/TypedRenderGraphPass.h>

#include <atomic>
#include <cstring>
#include <memory>
#include <vector>

namespace DCLF::Integrations::InteriorSun::WindowEntries
{
	namespace
	{
		namespace Vars = RenderGraph::Frame::Vars;

		constexpr const char* kShader = "InteriorSun/WindowEntriesOrg.hlsl";
		constexpr std::string_view kOwner = "Interior Sun";
		constexpr std::string_view kVarWriter = "interior sun windows";

		// The maps' format and the cascade texels a side to one of theirs (Common/WindowShadow.hlsli packs and reads them).
		constexpr DXGI_FORMAT kEntryFormat = DXGI_FORMAT_R16_UNORM;
		constexpr std::uint32_t kEntryBytes = 2;
		constexpr std::uint32_t kEntryStep = 2;
		constexpr std::uint32_t EntrySize(std::uint32_t a_cascade) { return std::max((a_cascade + kEntryStep - 1) / kEntryStep, 1u); }

		/** @brief Must match WindowPane in WindowEntriesOrg.hlsl. */
		struct PaneBlock
		{
			std::uint32_t viewFrame[2]{};
			std::uint32_t placements = 0;
			std::uint32_t objectIndex = 0;
			std::uint32_t vertexAddress[2]{};
			std::uint32_t indexAddress[2]{};
			std::uint32_t vertexLayout[2]{};
			std::uint32_t vertexStride = 0;
			std::uint32_t firstIndex = 0;
			std::uint32_t mask = 0;
			std::uint32_t sampler = 0;
			float alphaReference = 0.5f;
			std::uint32_t transmitOnly = 0;
			float uvTransform[4]{ 1.0f, 1.0f, 0.0f, 0.0f };
		};
		static_assert(sizeof(PaneBlock) == 20 * 4, "WindowEntriesOrg.hlsl's WindowPane is 20 words");

		/** @brief Must match WindowEntryInit in WindowEntriesOrg.hlsl. */
		struct InitBlock
		{
			std::uint32_t entries = 0;
			std::uint32_t padding[3]{};
		};

		struct Pane
		{
			PaneBlock block;
			std::uint32_t indexCount = 0;
		};

		/** @brief A sun cascade's view in the shadow commit. */
		struct Cascade
		{
			bool valid = false;
			std::uint32_t slot = 0, slice = 0;
			std::uint32_t x = 0, y = 0, width = 0, height = 0;
			DXGI_FORMAT dsvFormat = DXGI_FORMAT_UNKNOWN;
		};

		/** @brief What a run draws: the frame's panes and its sun cascades. Owners keep the panes' textures until the run retires. */
		struct RunData
		{
			std::vector<Pane> panes;
			std::vector<Openings::Draw> openings;
			bool detected = false;  // the cell detects openings, whether it has any
			std::array<Cascade, kCascades> cascades{};
			// The maps' size.
			std::uint32_t width = 0;
			std::uint32_t height = 0;
			std::uint32_t maps = 0;
			std::uint64_t frame = 0;
		};

		/** @brief Made at setup, read by the passes and the commit. */
		struct Resources
		{
			std::array<RenderGraph::Frame::DeclaredTexture2D, kCascades> entries;
			RenderGraph::Programs::Fixed<RasterProgram> pane;
			RenderGraph::Programs::Fixed<RasterProgram> paneErase;
			RenderGraph::Programs::Fixed<RasterProgram> opening;
			RenderGraph::Programs::Fixed<RasterProgram> initD24;
			RenderGraph::Programs::Fixed<RasterProgram> initD32;
			org::RunSlots<RunData> runs;
			// The last frame whose entries were recorded. Written where the pass records, read by the next commit.
			mutable std::atomic<std::uint64_t> drawnFrame{ 0 };
		};
		std::shared_ptr<Resources> resources;

		// Render thread. Whether the last shadow commit wrote entries, which the colour commit binds; and the cell's state.
		bool entriesThisFrame = false;
		bool windowsSet = false;
		std::uint32_t panesSeen = 0;
		std::array<std::uint32_t, 3> drawnSeen{};  // panes drawn, panes, cascades
		const char* skippedSeen = nullptr;         // a literal

		/** @brief How many of the entry maps a cascade can use: one per slice of the engine's cascade maps, which are two without the distant one. */
		std::uint32_t MapsOf(const RenderGraph::Frame::Vars::ShadowMapShape& a_shape) { return std::min(a_shape.slices, kCascades); }

		bool Active()
		{
			const auto& sun = globals::features::interiorSun;
			const auto* block = Snapshot::CurrentBlock<::InteriorSun::Block>();
			return sun.loaded && sun.IsActiveInteriorSun() && block && block->windows;
		}

		/** @brief Render thread. The window variable, which makes the maps and passes exist; a change is a frame revision. */
		void SetWindows(bool a_on)
		{
			if (windowsSet == a_on)
				return;
			windowsSet = a_on;
			Vars::Set(Vars::InteriorSunWindows(), a_on, kVarWriter);
			if (a_on) {
				const auto shape = Vars::Adopted(Vars::ShadowCascades());
				const auto size = shape.size;
				logger::info("[DCLF] interior sun: window entry maps made for this cell, {} of {}x{}, {:.1f} MB", MapsOf(shape), EntrySize(size.width), EntrySize(size.height),
					static_cast<double>(MapsOf(shape)) * EntrySize(size.width) * EntrySize(size.height) * kEntryBytes / (1024.0 * 1024.0));
			} else {
				logger::info("[DCLF] interior sun: window entry maps released");
			}
		}

		// Render thread. The panes' texcoords by material (a key) as the last commit drew them, and as this one does.
		ankerl::unordered_dense::map<const RE::BSShaderMaterial*, std::array<float, 4>> lastTexcoords, texcoords;

		/**
		 * @brief a_material's texcoords (offset in xy, scale in zw) for this commit: the last commit's while a writer holds the record.
		 * Null when it has them, else why not.
		 */
		const char* TexcoordsOf(const RE::BSShaderMaterial* a_material, std::array<float, 4>& a_out)
		{
			// Texcoord buffer 0, which InteriorSunWindows.cpp reads too: its panes do not follow the engine's flips.
			const auto read = WriterPublish::TryTexcoordsAt(a_material, 0, FrameGlobals::Current().material.vanilla.textureFlips, a_out);
			if (read == WriterPublish::TexcoordRead::NotHeld)
				return "its material has no texcoord record";
			if (read == WriterPublish::TexcoordRead::Busy) {
				const auto last = lastTexcoords.find(a_material);
				if (last == lastTexcoords.end())
					return "its material's first texcoords are being written";
				a_out = last->second;
			}
			texcoords.insert_or_assign(a_material, a_out);
			return nullptr;
		}

		/** @brief The pane's draw values from the adopted tables. Null when made, else why it cannot draw. */
		const char* MakePane(const SceneTables& a_tables, std::uint32_t a_object, std::uint32_t a_placements, Pane& a_out, std::vector<std::shared_ptr<const void>>& a_owners)
		{
			const auto& object = a_tables.objects[a_object];
			if (object.flags & (kObjectNoBindings | kObjectPaletteBlock) || object.geometryIndex >= a_tables.geometries.size() ||
				object.materialIndex >= a_tables.materials.size())
				return "its object has no bindings, geometry or material";
			const auto& geometry = a_tables.geometries[object.geometryIndex];
			const auto& material = a_tables.materials[object.materialIndex];
			auto* diffuse = material.textures[0];
			if (!geometry.vertexRef || !geometry.indexRef || !geometry.indexCount)
				return "its geometry has no buffers";
			if (!diffuse)
				return "its material has no diffuse";
			const auto* rule = InteriorSunWindows::PaneTextureOf(diffuse);
			auto* mask = rule ? rule->mask : diffuse;
			auto& textures = GpuTextures::Get();
			// A rule without a mask reads zero. A mask still loading gives no binding, and the window is taken up again.
			GpuTextures::Binding maskBinding;
			if (!mask)
				maskBinding = textures.NullBinding();
			else if (!textures.ResolveBinding(mask).Take(maskBinding).Ready())
				return "its mask has no descriptor";
			// A lighting material leaves its diffuse filter to the technique, which sets anisotropic.
			auto samplerBinding = textures.SamplerBinding(material.addressModes[0], static_cast<std::uint32_t>(RE::BSGraphics::TextureFilterMode::kAnisotropic));
			if (!maskBinding || !samplerBinding)
				return maskBinding ? "its sampler has no descriptor" : "its mask has no descriptor";
			a_owners.push_back(std::move(maskBinding.owner));
			a_owners.push_back(std::move(samplerBinding.owner));
			auto& block = a_out.block;
			block.placements = a_placements;
			block.objectIndex = a_object;
			block.vertexAddress[0] = geometry.vertexRef.viewSlot;
			block.vertexAddress[1] = geometry.vertexRef.byteOffset;
			block.indexAddress[0] = geometry.indexRef.viewSlot;
			block.indexAddress[1] = geometry.indexRef.byteOffset;
			block.vertexLayout[0] = static_cast<std::uint32_t>(geometry.vertexDesc);
			block.vertexLayout[1] = static_cast<std::uint32_t>(geometry.vertexDesc >> 32);
			block.vertexStride = geometry.vertexStride;
			block.firstIndex = geometry.firstIndex;
			block.mask = maskBinding.index;
			block.sampler = samplerBinding.index;
			// The engine's alpha test reference where the pane has one, else half way (WindowShadow.hlsl's PaneConstants).
			block.alphaReference = (object.flags & kObjectAlphaTest) ? static_cast<float>((object.flags >> kObjectAlphaThresholdShift) & 0xFFu) / 255.0f : 0.5f;
			block.transmitOnly = rule ? (rule->transmitOnly ? 1u : 0u) : 0u;
			std::array<float, 4> texcoord;
			if (const char* why = TexcoordsOf(a_tables.materialSlotKey[object.materialIndex].first, texcoord))
				return why;
			block.uvTransform[0] = texcoord[2];
			block.uvTransform[1] = texcoord[3];
			block.uvTransform[2] = texcoord[0];
			block.uvTransform[3] = texcoord[1];
			a_out.indexCount = geometry.indexCount;
			return nullptr;
		}

		/** @brief Logs what the entry maps draw, when it changes: a pane that is not drawn lets no sun in. */
		void NoteDrawn(std::uint32_t a_drawn, std::uint32_t a_panes, std::uint32_t a_cascades, const char* a_skipped)
		{
			const std::array now{ a_drawn, a_panes, a_cascades };
			if (now == drawnSeen && a_skipped == skippedSeen)
				return;
			drawnSeen = now;
			skippedSeen = a_skipped;
			logger::info("[DCLF] interior sun: window entries drawn for {} of {} panes in {} cascades{}{}", a_drawn, a_panes, a_cascades,
				a_skipped ? "; not all of it: " : "", a_skipped ? a_skipped : "");
		}

		/** @brief The way the sun's light goes, from its first cascade's view. False on a frame without one. */
		bool SunDirection(const Api::CommitContext& a_commit, std::array<float, 3>& a_out)
		{
			if (!a_commit.shadowViews)
				return false;
			for (const auto& view : *a_commit.shadowViews) {
				if (!view.sunView || view.casterClass || view.focus || !view.hasViewProj || view.targetIndex != 0)
					continue;
				// An orthographic view's depth grows along its light.
				a_out = { view.viewProj[2], view.viewProj[6], view.viewProj[10] };
				const float length = std::sqrt(a_out[0] * a_out[0] + a_out[1] * a_out[1] + a_out[2] * a_out[2]);
				return length > 0.0f && std::isfinite(length);
			}
			return false;
		}

		void Commit(const Api::CommitContext& a_commit)
		{
			if (a_commit.kind != Api::CommitKind::Shadow || !resources)
				return;
			entriesThisFrame = false;
			// The run may be a kept copy's, which finds what an earlier frame stored for it.
			if (auto* host = RenderGraphRuntime::Get().Host()) {
				const auto run = org::host::CurrentRun(*host);
				resources->runs.DropRun(run);
				Openings::DropRun(run);
			}
			const auto& tables = a_commit.tables;
			std::uint32_t panes = 0;
			const bool active = Active();
			if (active && InteriorSunWindows::HasRules())
				for (std::size_t o = 0; o < tables.featureBits.size(); ++o)
					panes += (tables.featureBits[o] & kFeaturePane) ? 1u : 0u;
			std::array<float, 3> sunDirection{};
			const bool hasSun = active && SunDirection(a_commit, sunDirection);
			Openings::Frame openings;
			if (active)
				openings = Openings::Commit(a_commit, hasSun ? &sunDirection : nullptr);
			else
				Openings::Release();
			SetWindows(panes != 0 || openings.wanted);
			// The sun cascades draw with window-clip pipelines while the cell has panes, from the next frame's views. An opening has no
			// glass to cut its casters at.
			if (Extensions::SunWindowClip() != (panes != 0))
				Extensions::SetSunWindowClip(panes != 0);
			// Until the revision that makes the maps is adopted they are one texel, so nothing can draw and the sun is not shut in.
			const bool made = Vars::Adopted(Vars::InteriorSunWindows());
			Extensions::SetSunWindowMapsPending((panes != 0 && !made) || (openings.wanted && !openings.ready));
			// A test run's evidence that the window maps drew (expect.graph_frames).
			static auto* const counts = RenderGraph::TestSupport::GraphFrames::CountsOf("cs.interior-sun.window-entries");
			if (const auto drawn = resources->drawnFrame.load(std::memory_order_relaxed))
				RenderGraph::TestSupport::GraphFrames::NoteGraph(counts, drawn);
			if (panes != panesSeen) {
				panesSeen = panes;
				logger::info("[DCLF] interior sun: {} window panes in the scene", panes);
			}
			if ((!panes && !openings.ready) || !made || !a_commit.shadowViews)
				return;
			auto data = std::make_shared<RunData>();
			const auto shape = Vars::Adopted(Vars::ShadowCascades());
			data->maps = MapsOf(shape);
			std::uint32_t cascade = 0;
			std::array<std::array<float, 16>, kCascades> cascadeProj{};
			for (const auto& view : *a_commit.shadowViews) {
				if (!view.sunView || view.casterClass || view.focus || !view.hasViewProj || view.targetIndex != 0 || view.slice >= data->maps ||
					data->cascades[view.slice].valid)
					continue;
				// The receivers pick a map by cascade, which is the slice.
				++cascade;
				cascadeProj[view.slice] = view.viewProj;
				data->cascades[view.slice] = { true, view.slot, view.slice, view.x, view.y, view.width, view.height, view.dsvFormat };
			}
			if (!cascade) {
				NoteDrawn(0, panes, 0, "the frame has no sun cascade view");
				return;
			}
			data->detected = openings.ready;
			data->openings = std::move(openings.draws);
			data->width = EntrySize(shape.size.width);
			data->height = EntrySize(shape.size.height);
			data->frame = a_commit.frame;
			const std::uint32_t placements = FrameValues::Get().PlacementsIndex();
			data->panes.reserve(panes);
			const char* skipped = nullptr;
			for (std::uint32_t o = 0; o < tables.featureBits.size(); ++o) {
				if (!(tables.featureBits[o] & kFeaturePane))
					continue;
				Pane pane;
				if (const char* why = MakePane(tables, o, placements, pane, a_commit.executionOwners))
					skipped = why;
				else
					data->panes.push_back(pane);
			}
			lastTexcoords.swap(texcoords);
			texcoords.clear();
			const auto IsCopyOf = [&](const Draws::PendingView& a_view, std::uint32_t a_cascade) {
				return a_view.sunView && a_view.casterClass && data->cascades[a_cascade].valid && a_view.slice == a_cascade;
			};
			// The copy has its cascade's camera and a smaller map: its casters read the cascade's entries at their own pixel's centre.
			const auto SameFrame = [&](const Draws::PendingView& a_view, std::uint32_t a_cascade) {
				const auto& of = data->cascades[a_cascade];
				return a_view.width && !a_view.x && !a_view.y && !of.x && !of.y && a_view.width * of.height == a_view.height * of.width &&
				       a_view.viewProj == cascadeProj[a_cascade];
			};
			for (const auto& view : *a_commit.shadowViews)
				for (std::uint32_t c = 0; c < kCascades; ++c)
					if (!skipped && IsCopyOf(view, c) && !SameFrame(view, c))
						skipped = "a cascade's volumetric copy has another camera or shape, so its casters are not clipped";
			NoteDrawn(static_cast<std::uint32_t>(data->panes.size()), panes, cascade, skipped);
			if (data->panes.empty() && !data->detected)
				return;
			// The panes' own casters would cover the openings they let the sun through.
			if (!data->panes.empty())
				Extensions::ExcludeSunCasters(kFeaturePaneCaster);
			auto* host = RenderGraphRuntime::Get().Host();
			if (!host)
				return;
			// Each sun cascade's window-clip casters discard where they lie sunward of a pane in the cascade's own map.
			for (std::uint32_t c = 0; c < kCascades; ++c)
				if (std::uint32_t index = 0; !data->panes.empty() && data->cascades[c].valid && Extensions::PublishedIndex(kEntryIds[c], index)) {
					constexpr float kEntriesPerTexel = 1.0f / static_cast<float>(kEntryStep);
					Extensions::SetSunCasterClipTexture(data->cascades[c].slot, { index, kEntriesPerTexel });
					for (const auto& view : *a_commit.shadowViews)
						if (IsCopyOf(view, c) && SameFrame(view, c))
							Extensions::SetSunCasterClipTexture(view.slot, { index, kEntriesPerTexel * static_cast<float>(data->cascades[c].width) / static_cast<float>(view.width) });
				}
			resources->runs.Store(org::host::CurrentRun(*host), std::move(data));
			entriesThisFrame = true;
		}

		struct EntriesBindings
		{
			std::array<org::DeclaredViewToken, kCascades> targets{};
			org::ResourceBindingToken viewBlocks;
			org::DeclaredViewToken openings;
			org::ResourceBindingToken openingArguments;
		};

		struct Frame
		{
			std::shared_ptr<const Resources> resources;
			std::array<FrameAnchors::Texture::Size, kCascades> maps{};  // EntriesPass: the size of each map the preparation binds
		};

		/**
		 * @brief Draws the openings, then the panes, into each sun cascade's entry map with that cascade's view block. A texel keeps the
		 * nearest opening, since the casters behind it still draw, and the furthest pane, whose casters are cut. A pane replaces the
		 * openings it covers.
		 */
		class EntriesPass final : public org::TypedRenderGraphPass<EntriesPass, Frame, EntriesBindings>
		{
		public:
			static constexpr bool kRecordOnWorker = true;

			EntriesPass(std::shared_ptr<const Resources> a_resources, std::shared_ptr<Draws::ShadowResources> a_shadow) :
				resources(std::move(a_resources)), shadow(std::move(a_shadow)) {}

			EntriesBindings Declare(org::PassBuilder& a_builder)
			{
				a_builder.PreferQueue(org::QueueKind::Graphics);
				EntriesBindings bindings;
				for (std::uint32_t c = 0; c < kCascades; ++c)
					bindings.targets[c] = a_builder.RenderTarget(org::ResourceResolverAndRange(*resources->entries[c]->Versioned())).View();
				const std::span<const org::SrvView> noViews{};
				bindings.viewBlocks = a_builder.ShaderResource(*shadow->viewBlocks.buffer, noViews).Resource();
				const auto& kept = Openings::Buffers();
				bindings.openings = a_builder.ShaderResource(org::ResourceResolverAndRange(*kept.openings->BufferVersions())).View();
				bindings.openingArguments = a_builder.IndirectArguments(org::ResourceResolverAndRange(*kept.arguments->BufferVersions()));
				FrameValues::Get().DeclareReads(a_builder, FrameValues::kReadPlacements);
				return bindings;
			}

			void Revision(std::vector<std::uint64_t>&) const {}

			Frame Prepare(const EntriesBindings&, const org::PassPrepareContext& a_context) const
			{
				Frame frame{ .resources = resources };
				for (std::uint32_t c = 0; c < kCascades; ++c)
					frame.maps[c] = FrameAnchors::Texture(std::string(kEntryIds[c]), resources->entries[c]->Versioned()).PreparedSize(a_context);
				return frame;
			}

			static bool SkipsAtExecution(const EntriesBindings&, const Frame& a_frame, const org::PassRecordContext& a_recording)
			{
				return !a_frame.resources || !a_frame.resources->runs.Find(a_recording.Run());
			}

			static void Record(const EntriesBindings& a_bindings, const Frame& a_frame, org::PassRecordContext& a_recording)
			{
				const auto run = a_frame.resources ? a_frame.resources->runs.Find(a_recording.Run()) : nullptr;
				if (!run)
					return;
				const auto program = a_frame.resources->pane.Get();
				const auto erase = a_frame.resources->paneErase.Get(), opening = a_frame.resources->opening.Get();
				if (!program || !erase || !opening)
					return;
				const RenderGraph::BufferRef viewBlocks = SceneRenderer::Draws::RecordingBufferRef(a_recording, a_bindings.viewBlocks);
				if (viewBlocks)
					a_frame.resources->drawnFrame.store(run->frame, std::memory_order_relaxed);
				RasterProgram::PassRun passes(a_recording);
				for (std::uint32_t c = 0; c < run->maps; ++c) {
					const auto& cascade = run->cascades[c];
					// Leaving a windowed cell makes the maps one texel, which a recording can bind while its run still has the cell's panes.
					// Nothing reads those maps.
					if (a_frame.maps[c].width != run->width || a_frame.maps[c].height != run->height)
						continue;
					// The whole map starts cleared: no pane anywhere, so every receiver of the cascade is shut in. The clear's render area is
					// the map, since a cascade's viewport can be a part of its slice. The openings are MIN-blended, so they start from the
					// deepest entry, a closed one.
					constexpr float kDeepestClosed = 65520.0f / 65535.0f;
					const float start = run->openings.empty() ? 0.0f : kDeepestClosed;
					const RasterProgram::Colour clear{ .view = &a_bindings.targets[c], .load = rhi::LoadOp::Clear, .clear = { start, start, start, start } };
					program->Draw(passes, { .colours = std::span(&clear, 1),
											 .viewport = { .width = run->width, .height = run->height },
											 .vertexCount = 0,
											 .debugName = "WindowEntries clear" });
					if (!cascade.valid || !viewBlocks)
						continue;
					const RasterProgram::Viewport viewport{ .x = cascade.x / kEntryStep, .y = cascade.y / kEntryStep, .width = EntrySize(cascade.width), .height = EntrySize(cascade.height) };
					const RenderGraph::BufferRef frame = viewBlocks + std::uint64_t(cascade.slot) * SceneRenderer::Draws::kShadowViewSlotBytes +
					                                     SceneRenderer::Draws::kShadowPerFrameOffset;
					const RasterProgram::Colour target{ .view = &a_bindings.targets[c], .load = rhi::LoadOp::Load };
					for (const auto& draw : run->openings) {
						Openings::DrawBlock block = draw.block;
						block.viewFrame[0] = frame.viewSlot;
						block.viewFrame[1] = frame.byteOffset;
						block.openings = a_recording.Index(a_bindings.openings);
						opening->Draw(passes, { .colours = std::span(&target, 1),
												  .viewport = viewport,
												  .constants = ShaderBindings::Data(block),
												  .debugName = "WindowEntries openings",
												  .indirectBuffer = a_recording.Resolve(a_bindings.openingArguments).GetHandle(),
												  .indirectBufferOffset = draw.argumentsOffset });
					}
					const auto drawPanes = [&](const RasterProgram& a_program, const char* a_name) {
						for (const auto& pane : run->panes) {
							PaneBlock block = pane.block;
							block.viewFrame[0] = frame.viewSlot;
							block.viewFrame[1] = frame.byteOffset;
							a_program.Draw(passes, { .colours = std::span(&target, 1),
													   .viewport = viewport,
													   .constants = ShaderBindings::Data(block),
													   .vertexCount = pane.indexCount,
													   .debugName = a_name });
						}
					};
					if (!run->openings.empty())
						drawPanes(*erase, "WindowEntries pane footprint");
					drawPanes(*program, "WindowEntries pane");
				}
			}

		private:
			std::shared_ptr<const Resources> resources;
			std::shared_ptr<Draws::ShadowResources> shadow;
		};

		struct DepthBindings
		{
			std::array<org::DeclaredViewToken, kCascades> entries{};
			std::vector<org::DeclaredViewToken> slices;
		};

		/** @brief Sets each sun cascade's depth from its entry map before its casters: far where a window is open, near elsewhere. */
		class DepthPass final : public org::TypedRenderGraphPass<DepthPass, Frame, DepthBindings>
		{
		public:
			static constexpr bool kRecordOnWorker = true;

			DepthPass(std::shared_ptr<const Resources> a_resources, std::shared_ptr<const Draws::ShadowSlotBuffers> a_slots) :
				resources(std::move(a_resources)), slots(std::move(a_slots)) {}

			DepthBindings Declare(org::PassBuilder& a_builder)
			{
				a_builder.PreferQueue(org::QueueKind::Graphics);
				DepthBindings bindings;
				const std::span<const org::SrvView> noViews{};
				for (std::uint32_t c = 0; c < kCascades; ++c)
					bindings.entries[c] = a_builder.ShaderResource(org::ResourceResolverAndRange(*resources->entries[c]->Versioned())).View();
				(void)noViews;
				if (slots->depth[0])
					for (std::uint32_t slice = 0; slice < slots->depthLayers[0]; ++slice)
						bindings.slices.push_back(a_builder.DepthReadWrite(slots->depth[0], org::DsvView{ UINT32_MAX, 0, slice }).View());
				return bindings;
			}

			void Revision(std::vector<std::uint64_t>&) const {}

			Frame Prepare(const DepthBindings&, const org::PassPrepareContext&) const { return { resources }; }

			static bool SkipsAtExecution(const DepthBindings&, const Frame& a_frame, const org::PassRecordContext& a_recording)
			{
				return !a_frame.resources || !a_frame.resources->runs.Find(a_recording.Run());
			}

			static void Record(const DepthBindings& a_bindings, const Frame& a_frame, org::PassRecordContext& a_recording)
			{
				const auto run = a_frame.resources ? a_frame.resources->runs.Find(a_recording.Run()) : nullptr;
				if (!run)
					return;
				RasterProgram::PassRun passes(a_recording);
				for (std::uint32_t c = 0; c < kCascades; ++c) {
					const auto& cascade = run->cascades[c];
					if (!cascade.valid || cascade.slice >= a_bindings.slices.size())
						continue;
					const auto program = cascade.dsvFormat == DXGI_FORMAT_D32_FLOAT || cascade.dsvFormat == DXGI_FORMAT_R32_TYPELESS ? a_frame.resources->initD32.Get() :
					                                                                                                                   a_frame.resources->initD24.Get();
					if (!program)
						continue;
					const InitBlock block{ .entries = a_recording.Index(a_bindings.entries[c]) };
					const RasterProgram::Depth depth{ .view = &a_bindings.slices[cascade.slice], .readOnly = false };
					program->Draw(passes, { .depth = &depth,
											  .viewport = { .x = cascade.x, .y = cascade.y, .width = cascade.width, .height = cascade.height },
											  .constants = ShaderBindings::Data(block),
											  .debugName = "WindowEntries depth" });
				}
			}

		private:
			std::shared_ptr<const Resources> resources;
			std::shared_ptr<const Draws::ShadowSlotBuffers> slots;
		};

		// Every interior build has the passes: a cell's windows are only known once its scene is, and finding some rebuilds no epoch.
		// A frame that stored no entries skips them.
		bool PassesWanted(const Api::PassContext& a_context)
		{
			return resources && a_context.Interior();
		}

		std::shared_ptr<org::RenderPass> MakeEntries(const Api::PassContext& a_context)
		{
			if (!PassesWanted(a_context))
				return nullptr;
			return std::make_shared<EntriesPass>(resources, a_context.Shadow());
		}

		std::shared_ptr<org::RenderPass> MakeDepth(const Api::PassContext& a_context)
		{
			if (!PassesWanted(a_context) || !a_context.Build().shadowSlots)
				return nullptr;
			return std::make_shared<DepthPass>(resources, a_context.Build().shadowSlots);
		}

		void* NoView() { return nullptr; }

		template <std::uint32_t Cascade>
		std::string_view EntriesId()
		{
			return entriesThisFrame ? kEntryIds[Cascade] : std::string_view{};
		}

		RasterProgram::Desc InitDesc(rhi::Format a_format)
		{
			return { .pixelSource = kShader,
				.pixelEntry = L"InitializeDepthPS",
				.constantWords = ShaderBindings::Words<InitBlock>(),
				.defines = { { L"WINDOW_ENTRY_INIT", L"1" } },
				.depthFormat = a_format,
				.depth = { .depthEnable = true, .depthWrite = true, .depthFunc = rhi::CompareOp::Always } };
		}

		namespace H = ::Snapshot::Holders;
		// The entry maps exist while the cell is a windowed interior: leaving the world sets the variable off, and the next
		// revision makes them one texel again.
		[[maybe_unused]] const bool g_entryHolders = H::Register({ .name = "InteriorSun.WindowEntries", .bound = H::Bound::World, .side = H::Side::Render, .count = [] { return H::Count{ .items = windowsSet ? kCascades : 0u }; }, .holds = "the sun cascades' window entry maps (R16_UNORM, half the cascade's size each)", .end = [] { SetWindows(false); Extensions::SetSunWindowClip(false); Extensions::SetSunWindowMapsPending(false); }, .endSide = H::Side::Render });
	}

	void Setup()
	{
		resources.reset();
		if (!RenderGraph::Engine::GraphMode())
			return;
		Openings::Setup();
		auto made = std::make_shared<Resources>();
		using namespace RenderGraph::Frame;
		const auto descOf = [](const Inputs& a_in, std::uint32_t a_map) {
			const auto shape = a_in.Get(Vars::ShadowCascades());
			const bool used = a_map < MapsOf(shape);
			D3D11_TEXTURE2D_DESC d{};
			d.Width = used ? EntrySize(shape.size.width) : 1u;
			d.Height = used ? EntrySize(shape.size.height) : 1u;
			d.MipLevels = 1;
			d.ArraySize = 1;
			d.Format = kEntryFormat;
			d.SampleDesc.Count = 1;
			d.Usage = D3D11_USAGE_DEFAULT;
			d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
			return d;
		};
		// Only graph readers: DCLF's colour commit, the sun's mask and the sun's window-clip casters read the published ids. The shadow
		// draws declare them in every graph, also on frames that draw no entries, so they are born zero: no pane, every receiver shut in.
		// Outside a windowed interior each is one texel.
		const GraphResources::Options options{ .lifetime = GraphResources::Lifetime::Persistent, .versioned = true, .birth = Birth::Zero() };
		for (std::uint32_t c = 0; c < kCascades; ++c) {
			made->entries[c] = DeclareTexture2D(std::string(kEntryIds[c]), DependsOn(Vars::ShadowCascades()), [descOf, c](const Inputs& a_in) { return descOf(a_in, c); }, options, ExistsWhen(Vars::InteriorSunWindows()));
			PublishedResources::Publish(*made->entries[c]);
		}
		const auto entryTarget = [](std::optional<rhi::BlendOp> a_blend) {
			RasterProgram::Target target{ .format = rhi::Format::R16_UNorm };
			if (a_blend)
				target.blend = { .enable = true, .srcColor = rhi::BlendFactor::One, .dstColor = rhi::BlendFactor::One, .colorOp = *a_blend, .srcAlpha = rhi::BlendFactor::One, .dstAlpha = rhi::BlendFactor::One, .alphaOp = *a_blend };
			return target;
		};
		const auto paneDesc = [&](std::optional<rhi::BlendOp> a_blend, std::vector<std::pair<std::wstring, std::wstring>> a_defines) {
			return RasterProgram::Desc{ .pixelSource = kShader,
				.pixelEntry = L"PanePS",
				.vertexSource = kShader,
				.vertexEntry = L"PaneVS",
				.constantWords = ShaderBindings::Words<PaneBlock>(),
				.defines = std::move(a_defines),
				.targets = { entryTarget(a_blend) },
				.raster = { .cull = rhi::CullMode::Back } };
		};
		made->pane = RenderGraph::Programs::Queue(kOwner, paneDesc(rhi::BlendOp::Max, {}));
		made->paneErase = RenderGraph::Programs::Queue(kOwner, paneDesc({}, { { L"WINDOW_ENTRY_ERASE", L"1" } }));
		constexpr const char* kOpeningShader = "InteriorSun/OpeningsOrg.hlsl";
		made->opening = RenderGraph::Programs::Queue(kOwner, RasterProgram::Desc{ .pixelSource = kOpeningShader,
																 .pixelEntry = L"OpeningPS",
																 .vertexSource = kOpeningShader,
																 .vertexEntry = L"OpeningVS",
																 .constantWords = ShaderBindings::Words<Openings::DrawBlock>(),
																 .defines = { { L"OPENING_DRAW", L"1" } },
																 .targets = { entryTarget(rhi::BlendOp::Min) } });
		made->initD24 = RenderGraph::Programs::Queue(kOwner, InitDesc(rhi::Format::D24_UNorm_S8_UInt));
		made->initD32 = RenderGraph::Programs::Queue(kOwner, InitDesc(rhi::Format::D32_Float));
		resources = std::move(made);
		logger::info("[DCLF] interior sun: window entry maps declared, one per sun cascade");
	}

	bool DrewThisFrame() { return entriesThisFrame; }
	bool Declared() { return resources != nullptr; }

	void RegisterPasses(Api::InstallContext& a_context)
	{
		Openings::RegisterPasses(a_context, &InteriorSunWindows::Wanted);
		a_context.RegisterPass({ .key = "interior-sun.window-entries", .passName = "cs.dclf.shadow.window-entries", .kind = Api::PassKind::Render,
			.make = &MakeEntries, .cpuPipeline = true, .recordAtExecution = true, .gpuLate = true, .present = &InteriorSunWindows::Wanted });
		a_context.RegisterPass({ .key = "interior-sun.window-depth", .passName = "cs.dclf.shadow.window-depth", .kind = Api::PassKind::Render,
			.make = &MakeDepth, .cpuPipeline = true, .recordAtExecution = true, .gpuLate = true, .present = &InteriorSunWindows::Wanted });
	}

	void Install(Api::InstallContext& a_context)
	{
		a_context.RegisterCommitHook({ .name = "interior sun window entries", .commit = &Commit });
		Extensions::SetSunCasterClipIds(kEntryIds);
		a_context.RegisterFrameTexture({ .name = "window entries near", .textureRegister = kEntryRegisters[0], .view = &NoView, .graphResources = { kEntryIds[0] }, .graphId = &EntriesId<0> });
		a_context.RegisterFrameTexture({ .name = "window entries far", .textureRegister = kEntryRegisters[1], .view = &NoView, .graphResources = { kEntryIds[1] }, .graphId = &EntriesId<1> });
		a_context.RegisterFrameTexture({ .name = "window entries distant", .textureRegister = kEntryRegisters[2], .view = &NoView, .graphResources = { kEntryIds[2] }, .graphId = &EntriesId<2> });
	}
}
