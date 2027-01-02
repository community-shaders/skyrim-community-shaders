#include "Features/DrawcallLimitFix/Integrations/InteriorSun/WindowEntries.h"
#include "Features/DrawcallLimitFix/Integrations/InteriorSun/InteriorSun.h"
#include "Features/DrawcallLimitFix/Integrations/InteriorSun/Openings.h"
#include "Features/DrawcallLimitFix/Integrations/InteriorSun/PulledShape.h"

#include "SceneRenderer/Extensions/Commits.h"
#include "SceneRenderer/Extensions/FrameBindings.h"
#include "SceneRenderer/Extensions/ObjectContributors.h"
#include "SceneRenderer/Extensions/PassContext.h"
#include "SceneRenderer/Gpu/FrameValues.h"
#include "SceneRenderer/Gpu/Pipelines/DeclaredTargets.h"
#include "SceneRenderer/Gpu/TexcoordWrites.h"
#include "SceneRenderer/Render/Epochs/BuildState.h"
#include "SceneRenderer/Render/Passes/DrawHelpers.h"
#include "SceneRenderer/Render/Resources/GpuLayouts.h"
#include "SceneRenderer/Render/Shadow/ShadowFrame.h"
#include "SceneRenderer/Scene/Model/Records.h"
#include "SceneRenderer/Scene/Model/Tables.h"
#include "SceneRenderer/Shading/ConstantEvaluator.h"
#include "SceneRenderer/Shading/FrameGlobals.h"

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
#include "Snapshot/Holders.h"
#include "Snapshot/Publication.h"

#include <OpenRenderGraph/Host/HostAccess.h>
#include <Render/PassBuilders.h>
#include <Render/RunSlots.h>
#include <RenderPasses/Base/TypedRenderGraphPass.h>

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

		// Common/WindowShadow.hlsli packs and reads it.
		constexpr DXGI_FORMAT kEntryFormat = DXGI_FORMAT_R16_UNORM;
		constexpr std::uint32_t kEntryBytes = 2;
		// Up to this size a map is as large as its cascade, else half as large. The bars of a window are a few texels of such a cascade, and
		// half its size would blur them into one patch of light.
		constexpr std::uint32_t kFullSizeCascade = 2048;

		/** @brief The cascade texels a side to one of its map's. */
		constexpr std::uint32_t EntryStep(std::uint32_t a_width, std::uint32_t a_height) { return std::max(a_width, a_height) > kFullSizeCascade ? 2u : 1u; }
		constexpr std::uint32_t EntrySize(std::uint32_t a_cascade, std::uint32_t a_step) { return std::max((a_cascade + a_step - 1) / a_step, 1u); }

		/** @brief Must match WindowPane in WindowEntriesOrg.hlsl. */
		struct PaneBlock
		{
			RenderGraph::BufferRef viewFrame;
			std::uint32_t transmitOnly = 0;
			std::uint32_t padding = 0;
			PulledShape shape;  // its texture is the mask
		};
		static_assert(sizeof(PaneBlock) == 21 * 4, "WindowEntriesOrg.hlsl's WindowPane is 21 words");

		/** @brief Must match WindowEntryInit in WindowEntriesOrg.hlsl. */
		struct InitBlock
		{
			std::uint32_t entries = 0;
			std::uint32_t step = 1;  // EntryStep
			std::uint32_t padding[2]{};
		};

		/** @brief Must match WindowEntryClose in WindowEntriesOrg.hlsl. */
		struct CloseBlock
		{
			std::uint32_t shadowMaps = 0;
			std::uint32_t slice = 0;
			std::uint32_t step = 1;  // EntryStep
			std::uint32_t padding = 0;
		};

		struct Pane
		{
			PaneBlock block;
			std::uint32_t indexCount = 0;
		};

		struct Cascade
		{
			bool valid = false;
			std::uint32_t slot = 0, slice = 0;
			std::uint32_t x = 0, y = 0, width = 0, height = 0;
		};

		struct RunData
		{
			std::vector<Pane> panes;
			std::vector<Openings::Draw> openings;
			bool detected = false;  // the cell detects openings, whether it has any
			std::array<Cascade, kCascades> cascades{};
			std::uint32_t step = 1;   // EntryStep
			std::uint32_t width = 0;  // the maps' size
			std::uint32_t height = 0;
			std::uint32_t maps = 0;
		};

		struct Resources
		{
			std::array<RenderGraph::Frame::DeclaredTexture2D, kCascades> entries;
			RenderGraph::Programs::Fixed<RasterProgram> pane;
			RenderGraph::Programs::Fixed<RasterProgram> paneErase;
			RenderGraph::Programs::Fixed<RasterProgram> opening;
			RenderGraph::Programs::Fixed<RasterProgram> depth;
			RenderGraph::Programs::Fixed<RasterProgram> close;
			org::RunSlots<RunData> runs;
		};
		std::shared_ptr<Resources> resources;

		// Render thread.
		bool entriesThisFrame = false;  // the last shadow commit wrote entries, which the colour commit binds
		bool windowsSet = false;
		ShapeList paneShapes;
		std::array<std::uint32_t, 3> drawnSeen{};  // panes drawn, panes, cascades
		const char* skippedSeen = nullptr;         // a literal

		/** @brief How many entry maps are used: one per slice of the engine's cascade maps, which are two without the distant one. */
		std::uint32_t MapsOf(const RenderGraph::Frame::Vars::ShadowMapShape& a_shape) { return std::min(a_shape.slices, kCascades); }

		// While Settings::WindowShadows is off the passes draw and hold nothing.
		bool Loaded() { return globals::features::interiorSun.loaded; }

		bool Active()
		{
			const auto& sun = globals::features::interiorSun;
			const auto* block = Snapshot::CurrentBlock<::InteriorSun::Block>();
			return sun.loaded && sun.IsActiveInteriorSun() && block && block->windows;
		}

		/** @brief Render thread. Sets the variable that makes the maps and passes exist. A change is a frame revision. */
		void SetWindows(bool a_on)
		{
			if (windowsSet == a_on)
				return;
			windowsSet = a_on;
			Vars::Set(Vars::InteriorSunWindows(), a_on, kVarWriter);
			if (a_on) {
				const auto shape = Vars::Adopted(Vars::ShadowCascades());
				const std::uint32_t step = EntryStep(shape.size.width, shape.size.height);
				const std::uint32_t width = EntrySize(shape.size.width, step), height = EntrySize(shape.size.height, step);
				logger::info("[DCLF] interior sun: window entry maps made for this cell, {} of {}x{}, {:.1f} MB", MapsOf(shape), width, height,
					static_cast<double>(MapsOf(shape)) * width * height * kEntryBytes / (1024.0 * 1024.0));
			} else {
				logger::info("[DCLF] interior sun: window entry maps released");
			}
		}

		// Render thread. The panes' texcoords by material (a key) as the last commit drew them, and as this one does.
		ankerl::unordered_dense::map<const RE::BSShaderMaterial*, std::array<float, 4>> lastTexcoords, texcoords;

		/** @brief Offset in xy, scale in zw: the last commit's while a writer holds the record. Null when it has them, else why not. */
		const char* TexcoordsOf(const RE::BSShaderMaterial* a_material, std::array<float, 4>& a_out)
		{
			// Texcoord buffer 0: the panes do not follow the engine's flips.
			const auto read = TexcoordWrites::Records().TryAt(a_material, 0, FrameGlobals::Current().material.vanilla.textureFlips, a_out);
			if (read == TexcoordRecords::Tried::NotHeld)
				return "its material has no texcoord record";
			if (read == TexcoordRecords::Tried::Busy) {
				const auto last = lastTexcoords.find(a_material);
				if (last == lastTexcoords.end())
					return "its material's first texcoords are being written";
				a_out = last->second;
			}
			texcoords.insert_or_assign(a_material, a_out);
			return nullptr;
		}

		/** @brief Null when made, else why the pane cannot draw. */
		const char* MakePane(const SceneTables& a_tables, const Shape& a_shape, std::uint32_t a_placements, Pane& a_out, std::vector<std::shared_ptr<const void>>& a_owners)
		{
			auto* diffuse = a_tables.materials[a_shape.materialIndex].textures[0];
			if (!diffuse)
				return "its material has no diffuse";
			const auto* rule = InteriorSunWindows::PaneTextureOf(diffuse);
			auto& pulled = a_out.block.shape;
			pulled = PullOf(a_tables, a_shape, a_placements);
			// A mask still loading gives no binding, and the window is taken up again.
			if (BindTexture(a_tables, a_shape, rule ? rule->mask : diffuse, pulled, a_owners) != Bound::Made)
				return "its mask or sampler has no descriptor";
			// The engine's alpha test reference where the pane has one, else half way.
			pulled.alphaReference = a_shape.AlphaTested() ? a_shape.AlphaThreshold() : 0.5f;
			a_out.block.transmitOnly = rule && rule->transmitOnly ? 1u : 0u;
			std::array<float, 4> texcoord;
			if (const char* why = TexcoordsOf(a_tables.materialSlotKey[a_shape.materialIndex].first, texcoord))
				return why;
			pulled.SetTexcoords(texcoord);
			a_out.indexCount = a_tables.geometries[a_shape.geometryIndex].indexCount;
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

		/** @brief Not a focus view or a local light's. */
		bool IsSunCascade(const Draws::PendingView& a_view)
		{
			return a_view.sunView && !a_view.focus && a_view.hasViewProj && a_view.targetIndex == 0;
		}

		/** @brief The way the sun's light goes, from its first cascade's view. False on a frame without one. */
		bool SunDirection(const Api::CommitContext& a_commit, std::array<float, 3>& a_out)
		{
			if (!a_commit.shadowViews)
				return false;
			for (const auto& view : *a_commit.shadowViews) {
				if (!IsSunCascade(view))
					continue;
				// The matrix is stored by rows. An orthographic view's depth, its third row, grows along its light.
				a_out = { view.viewProj[8], view.viewProj[9], view.viewProj[10] };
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
			auto* host = RenderGraphRuntime::Get().Host();
			if (host) {
				const auto run = org::host::CurrentRun(*host);
				resources->runs.DropRun(run);
				Openings::DropRun(run);
			}
			const auto& tables = a_commit.tables;
			const bool active = Active();
			if (active && InteriorSunWindows::HasRules())
				paneShapes.Update(tables, kFeaturePane);
			else
				paneShapes = {};
			const std::uint32_t panes = paneShapes.Marked();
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
			auto& casters = Extensions::SunCasters();
			casters.windowClip = panes != 0;
			// Until the revision that makes the maps is adopted they are one texel, so nothing can draw and the sun is not shut in.
			const bool made = Vars::Adopted(Vars::InteriorSunWindows());
			casters.mapsPending = (panes != 0 && !made) || (openings.wanted && !openings.ready);
			if ((!panes && !openings.ready) || !made || !a_commit.shadowViews)
				return;
			auto data = std::make_shared<RunData>();
			const auto shape = Vars::Adopted(Vars::ShadowCascades());
			data->maps = MapsOf(shape);
			std::uint32_t cascade = 0;
			for (const auto& view : *a_commit.shadowViews) {
				if (!IsSunCascade(view) || view.slice >= data->maps || data->cascades[view.slice].valid)
					continue;
				// The receivers pick a map by cascade, which is the slice.
				++cascade;
				data->cascades[view.slice] = { true, view.slot, view.slice, view.x, view.y, view.width, view.height };
			}
			if (!cascade) {
				NoteDrawn(0, panes, 0, "the frame has no sun cascade view");
				return;
			}
			data->detected = openings.ready;
			data->openings = std::move(openings.draws);
			data->step = EntryStep(shape.size.width, shape.size.height);
			data->width = EntrySize(shape.size.width, data->step);
			data->height = EntrySize(shape.size.height, data->step);
			const std::uint32_t placements = FrameValues::Get().PlacementsIndex();
			const std::span<const Shape> shapes = paneShapes.Get() ? std::span<const Shape>(*paneShapes.Get()) : std::span<const Shape>{};
			data->panes.reserve(shapes.size());
			const char* skipped = shapes.size() < panes ? "its object has no bindings, material or geometry buffers" : nullptr;
			for (const auto& shape : shapes) {
				Pane pane;
				if (const char* why = MakePane(tables, shape, placements, pane, a_commit.executionOwners))
					skipped = why;
				else
					data->panes.push_back(pane);
			}
			lastTexcoords.swap(texcoords);
			texcoords.clear();
			NoteDrawn(static_cast<std::uint32_t>(data->panes.size()), panes, cascade, skipped);
			if (data->panes.empty() && !data->detected)
				return;
			// The panes' own casters would cover the openings they let the sun through.
			if (!data->panes.empty())
				casters.excludedCasters |= kFeaturePaneCaster;
			if (!host)
				return;
			// Each sun cascade's window-clip casters discard where they lie sunward of a pane in the cascade's own map.
			for (std::uint32_t c = 0; c < kCascades; ++c)
				if (std::uint32_t index = 0; !data->panes.empty() && data->cascades[c].valid && Extensions::PublishedIndex(kEntryIds[c], index))
					casters.clipTextures.emplace_back(data->cascades[c].slot, Extensions::CasterClipTexture{ index, 1.0f / static_cast<float>(data->step) });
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
			std::array<FrameAnchors::Texture::Size, kCascades> maps{};  // of the passes that draw into the maps: the size of each map the preparation binds
		};

		std::shared_ptr<const RunData> RunOf(const Frame& a_frame, const org::PassRecordContext& a_recording) { return a_frame.resources->runs.Find(a_recording.Run()); }

		Frame PrepareMaps(const std::shared_ptr<const Resources>& a_resources, const org::PassPrepareContext& a_context)
		{
			Frame frame{ .resources = a_resources };
			for (std::uint32_t c = 0; c < kCascades; ++c)
				frame.maps[c] = FrameAnchors::Texture(std::string(kEntryIds[c]), a_resources->entries[c]->Versioned()).PreparedSize(a_context);
			return frame;
		}

		RasterProgram::Viewport EntryViewport(const Cascade& a_cascade, std::uint32_t a_step)
		{
			return { .x = a_cascade.x / a_step, .y = a_cascade.y / a_step, .width = EntrySize(a_cascade.width, a_step), .height = EntrySize(a_cascade.height, a_step) };
		}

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

			Frame Prepare(const EntriesBindings&, const org::PassPrepareContext& a_context) const { return PrepareMaps(resources, a_context); }

			static bool SkipsAtExecution(const EntriesBindings&, const Frame& a_frame, const org::PassRecordContext& a_recording)
			{
				return !RunOf(a_frame, a_recording);
			}

			static void Record(const EntriesBindings& a_bindings, const Frame& a_frame, org::PassRecordContext& a_recording)
			{
				const auto run = RunOf(a_frame, a_recording);
				if (!run)
					return;
				const auto program = a_frame.resources->pane.Get();
				const auto erase = a_frame.resources->paneErase.Get(), opening = a_frame.resources->opening.Get();
				if (!program || !erase || !opening)
					return;
				const RenderGraph::BufferRef viewBlocks = SceneRenderer::Draws::RecordingBufferRef(a_recording, a_bindings.viewBlocks);
				RasterProgram::PassRun passes(a_recording);
				for (std::uint32_t c = 0; c < run->maps; ++c) {
					const auto& cascade = run->cascades[c];
					// Leaving a windowed cell makes the maps one texel, which a recording can bind while its run still has the cell's panes.
					// Nothing reads those maps.
					if (a_frame.maps[c].width != run->width || a_frame.maps[c].height != run->height)
						continue;
					// The whole map starts cleared, since a cascade's viewport can be a part of its slice: no pane, so every receiver is shut
					// in. The openings are MIN-blended, so they start from the deepest entry, a closed one.
					constexpr float kDeepestClosed = 65520.0f / 65535.0f;
					const float start = run->openings.empty() ? 0.0f : kDeepestClosed;
					const RasterProgram::Colour clear{ .view = &a_bindings.targets[c], .load = rhi::LoadOp::Clear, .clear = { start, start, start, start } };
					program->Draw(passes, { .colours = std::span(&clear, 1),
											  .viewport = { .width = run->width, .height = run->height },
											  .vertexCount = 0,
											  .debugName = "WindowEntries clear" });
					if (!cascade.valid || !viewBlocks)
						continue;
					const RasterProgram::Viewport viewport = EntryViewport(cascade, run->step);
					const RenderGraph::BufferRef frame = viewBlocks + std::uint64_t(cascade.slot) * SceneRenderer::Draws::kShadowViewSlotBytes +
					                                     SceneRenderer::Draws::kShadowPerFrameOffset;
					const RasterProgram::Colour target{ .view = &a_bindings.targets[c], .load = rhi::LoadOp::Load };
					for (const auto& draw : run->openings) {
						Openings::DrawBlock block = draw.block;
						block.viewFrame = frame;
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
							block.viewFrame = frame;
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
				for (std::uint32_t c = 0; c < kCascades; ++c)
					bindings.entries[c] = a_builder.ShaderResource(org::ResourceResolverAndRange(*resources->entries[c]->Versioned())).View();
				if (slots->depth[0])
					for (std::uint32_t slice = 0; slice < slots->depthLayers[0]; ++slice)
						bindings.slices.push_back(a_builder.DepthReadWrite(slots->depth[0], org::DsvView{ UINT32_MAX, 0, slice }).View());
				return bindings;
			}

			void Revision(std::vector<std::uint64_t>&) const {}

			Frame Prepare(const DepthBindings&, const org::PassPrepareContext&) const { return { resources }; }

			static bool SkipsAtExecution(const DepthBindings&, const Frame& a_frame, const org::PassRecordContext& a_recording)
			{
				return !RunOf(a_frame, a_recording);
			}

			static void Record(const DepthBindings& a_bindings, const Frame& a_frame, org::PassRecordContext& a_recording)
			{
				const auto run = RunOf(a_frame, a_recording);
				const auto program = a_frame.resources->depth.Get();
				if (!run || !program)
					return;
				RasterProgram::PassRun passes(a_recording);
				for (std::uint32_t c = 0; c < kCascades; ++c) {
					const auto& cascade = run->cascades[c];
					if (!cascade.valid || cascade.slice >= a_bindings.slices.size())
						continue;
					const InitBlock block{ .entries = a_recording.Index(a_bindings.entries[c]), .step = run->step };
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

		struct CloseBindings
		{
			std::array<org::DeclaredViewToken, kCascades> targets{};
			org::DeclaredViewToken cascades;
		};

		/**
		 * @brief After the casters, closes the openings that have none behind them in their cascade: no receiver of the room is there, and
		 * the light would go past its shell. The entry maps carry it to every reader, so the cascades keep their depth.
		 */
		class ClosePass final : public org::TypedRenderGraphPass<ClosePass, Frame, CloseBindings>
		{
		public:
			static constexpr bool kRecordOnWorker = true;

			ClosePass(std::shared_ptr<const Resources> a_resources, std::shared_ptr<const Draws::ShadowSlotBuffers> a_slots) :
				resources(std::move(a_resources)), slots(std::move(a_slots)) {}

			CloseBindings Declare(org::PassBuilder& a_builder)
			{
				a_builder.PreferQueue(org::QueueKind::Graphics);
				CloseBindings bindings;
				for (std::uint32_t c = 0; c < kCascades; ++c)
					bindings.targets[c] = a_builder.RenderTarget(org::ResourceResolverAndRange(*resources->entries[c]->Versioned())).View();
				bindings.cascades = a_builder.ShaderResource(slots->depth[0], org::SrvView{ .variant = static_cast<std::uint32_t>(org::SRVViewType::Texture2DArrayFull) }).View();
				return bindings;
			}

			void Revision(std::vector<std::uint64_t>&) const {}

			Frame Prepare(const CloseBindings&, const org::PassPrepareContext& a_context) const { return PrepareMaps(resources, a_context); }

			static bool SkipsAtExecution(const CloseBindings&, const Frame& a_frame, const org::PassRecordContext& a_recording)
			{
				const auto run = RunOf(a_frame, a_recording);
				return !run || run->openings.empty();
			}

			static void Record(const CloseBindings& a_bindings, const Frame& a_frame, org::PassRecordContext& a_recording)
			{
				const auto run = RunOf(a_frame, a_recording);
				const auto program = a_frame.resources->close.Get();
				if (!run || run->openings.empty() || !program)
					return;
				RasterProgram::PassRun passes(a_recording);
				for (std::uint32_t c = 0; c < run->maps; ++c) {
					const auto& cascade = run->cascades[c];
					if (!cascade.valid || a_frame.maps[c].width != run->width || a_frame.maps[c].height != run->height)
						continue;
					const CloseBlock block{ .shadowMaps = a_recording.Index(a_bindings.cascades), .slice = cascade.slice, .step = run->step };
					const RasterProgram::Colour target{ .view = &a_bindings.targets[c], .load = rhi::LoadOp::Load };
					program->Draw(passes, { .colours = std::span(&target, 1),
											  .viewport = EntryViewport(cascade, run->step),
											  .constants = ShaderBindings::Data(block),
											  .debugName = "WindowEntries close" });
				}
			}

		private:
			std::shared_ptr<const Resources> resources;
			std::shared_ptr<const Draws::ShadowSlotBuffers> slots;
		};

		// Every interior build has the passes: a cell's windows are only known once its scene is, and finding some rebuilds no epoch.
		bool PassesWanted(const Api::PassContext& a_context)
		{
			return resources && a_context.Interior();
		}

		std::shared_ptr<org::RenderPass> MakeEntries(const Api::PassContext& a_context)
		{
			return PassesWanted(a_context) ? std::make_shared<EntriesPass>(resources, a_context.Shadow()) : nullptr;
		}

		std::shared_ptr<org::RenderPass> MakeDepth(const Api::PassContext& a_context)
		{
			const auto& slots = a_context.Build().shadowSlots;
			return PassesWanted(a_context) && slots ? std::make_shared<DepthPass>(resources, slots) : nullptr;
		}

		std::shared_ptr<org::RenderPass> MakeClose(const Api::PassContext& a_context)
		{
			const auto& slots = a_context.Build().shadowSlots;
			return PassesWanted(a_context) && slots && slots->depth[0] ? std::make_shared<ClosePass>(resources, slots) : nullptr;
		}

		template <std::uint32_t Cascade>
		std::string_view EntriesId()
		{
			return entriesThisFrame ? kEntryIds[Cascade] : std::string_view{};
		}

		RasterProgram::Desc DepthDesc(rhi::Format a_format)
		{
			return { .pixelSource = kShader,
				.pixelEntry = L"InitializeDepthPS",
				.constantWords = ShaderBindings::Words<InitBlock>(),
				.defines = { { L"WINDOW_ENTRY_INIT", L"1" } },
				.depthFormat = a_format,
				.depth = { .depthEnable = true, .depthWrite = true, .depthFunc = rhi::CompareOp::Always } };
		}

		namespace H = ::Snapshot::Holders;
		[[maybe_unused]] const bool g_entryHolders = H::Register({ .name = "InteriorSun.WindowEntries", .bound = H::Bound::World, .side = H::Side::Render, .count = [] { return H::Count{ .items = windowsSet ? kCascades : 0u }; }, .holds = "the sun cascades' window entry maps (R16_UNORM, at most the cascade's size each)", .end = [] { SetWindows(false); paneShapes = {}; auto& casters = Extensions::SunCasters(); casters.windowClip = casters.mapsPending = false; }, .endSide = H::Side::Render });
	}

	void Setup()
	{
		resources.reset();
		Openings::Setup();
		auto made = std::make_shared<Resources>();
		using namespace RenderGraph::Frame;
		const auto descOf = [](const Inputs& a_in, std::uint32_t a_map) {
			const auto shape = a_in.Get(Vars::ShadowCascades());
			const bool used = a_map < MapsOf(shape);
			const std::uint32_t step = EntryStep(shape.size.width, shape.size.height);
			return CD3D11_TEXTURE2D_DESC(kEntryFormat, used ? EntrySize(shape.size.width, step) : 1u, used ? EntrySize(shape.size.height, step) : 1u, 1, 1, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET);
		};
		// The shadow draws declare the maps in every graph, also on frames that draw no entries, so they are born zero: no pane, every
		// receiver shut in.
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
		// 16-bit, or 32-bit float with bUse16BitsDepthTarget off. The format is fixed for the session.
		made->depth = RenderGraph::Programs::Queue(kOwner, DepthDesc(rhi::helpers::ToRHI(SceneRenderer::DeclaredTargets::ShadowMap())));
		made->close = RenderGraph::Programs::Queue(kOwner, RasterProgram::Desc{ .pixelSource = kShader,
															   .pixelEntry = L"CloseClearPS",
															   .constantWords = ShaderBindings::Words<CloseBlock>(),
															   .defines = { { L"WINDOW_ENTRY_CLOSE", L"1" } },
															   .targets = { entryTarget({}) } });
		resources = std::move(made);
		logger::info("[DCLF] interior sun: window entry maps declared, one per sun cascade");
	}

	bool DrewThisFrame() { return entriesThisFrame; }
	bool Declared() { return resources != nullptr; }

	void RegisterPasses(Api::InstallContext& a_context)
	{
		Openings::RegisterPasses(a_context, &Loaded);
		a_context.RegisterPass({ .key = "interior-sun.window-entries", .passName = "cs.dclf.shadow.window-entries", .kind = Api::PassKind::Render, .make = &MakeEntries, .cpuPipeline = true, .recordAtExecution = true, .gpuLate = true, .present = &Loaded });
		a_context.RegisterPass({ .key = "interior-sun.window-depth", .passName = "cs.dclf.shadow.window-depth", .kind = Api::PassKind::Render, .make = &MakeDepth, .cpuPipeline = true, .recordAtExecution = true, .gpuLate = true, .present = &Loaded });
		a_context.RegisterPass({ .key = "interior-sun.window-close", .passName = "cs.dclf.shadow.window-close", .kind = Api::PassKind::Render, .make = &MakeClose, .cpuPipeline = true, .recordAtExecution = true, .gpuLate = true, .present = &Loaded });
	}

	void Install(Api::InstallContext& a_context)
	{
		a_context.RegisterCommitHook({ .name = "interior sun window entries", .commit = &Commit });
		Extensions::SunCasters().clipIds = kEntryIds;
		a_context.RegisterFrameTexture({ .name = "window entries near", .textureRegister = 34, .faces = true, .graphResources = { kEntryIds[0] }, .graphId = &EntriesId<0> });
		a_context.RegisterFrameTexture({ .name = "window entries far", .textureRegister = 40, .faces = true, .graphResources = { kEntryIds[1] }, .graphId = &EntriesId<1> });
		a_context.RegisterFrameTexture({ .name = "window entries distant", .textureRegister = 41, .faces = true, .graphResources = { kEntryIds[2] }, .graphId = &EntriesId<2> });
	}
}
