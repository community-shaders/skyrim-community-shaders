// The view epochs' passes, their PassDefs and graph extension.

#include "RenderGraph/Fatal.h"
#include "SceneRenderer/Extensions/PassContext.h"
#include "SceneRenderer/Gpu/FrameValues.h"
#include "SceneRenderer/Render/Epochs/GraphConditions.h"
#include "SceneRenderer/Render/Epochs/ScheduleExecutor.h"
#include "SceneRenderer/Render/Internal.h"
#include "SceneRenderer/Render/Passes/DrawHelpers.h"

#include <ORGModuleServices/Passes/DispatchPass.h>
#include <Render/RenderGraph/RenderGraph.h>

namespace SceneRenderer
{
	namespace Draws
	{
		namespace
		{
			std::shared_ptr<const ViewFrame> CurrentViewFrame(const org::PassPrepareContext& a_preparation, ViewKind a_kind)
			{
				if (const auto* shapes = RevisionShapesOf(a_preparation))
					return shapes->views[ViewIndex(a_kind)];
				return nullptr;
			}

			/** @brief Passes are gathered only for a view of the build whose passes are ready. */
			ViewBuild ViewBuildOf(const Api::PassContext& a_context)
			{
				if (a_context.build)
					if (const auto* view = a_context.build->ViewOf(a_context.View().get()))
						return *view;
				::RenderGraph::Fatal("Drawcall Limit Fix", "a view pass was made without its view in the build state");
			}

			/** @brief One scan of the inputs (BuildDrawsCS's ViewFaces) tests each against every drawn face and writes face-major bucket counts. */
			std::shared_ptr<org::RenderPass> MakeViewBuildDrawsPass(std::shared_ptr<ViewResources> a_resources, std::shared_ptr<Resources> a_main)
			{
				using Constants = BuildDrawsConstants;
				org::services::DispatchPassDesc<Constants> desc;
				desc.declare = [resources = a_resources, mainResources = std::move(a_main)](org::PassBuilder& a_builder, auto& a_views) {
					const auto& main = *mainResources;
					a_views.Bind(&Constants::sequencesIndex, a_builder.UnorderedAccess(*resources->sequences).View());
					a_views.Bind(&Constants::countIndex, a_builder.UnorderedAccess(resources->count).View());
					a_views.Bind(&Constants::visibilityIndex, a_builder.UnorderedAccess(*main.visibility).View());
					a_views.Bind(&Constants::poolFirstsIndex, a_builder.ShaderResource(*main.scene->pool->firsts).View());
					a_views.Bind(&Constants::bucketCountsIndex, a_builder.UnorderedAccess(*resources->bucketCounts).View());
					if (TakesShadowVolumes(*resources->traits))
						if (const auto& gates = Extensions::CullBindingBuffer(Api::CullBindingSlot::ObjectGates, *main.scene))
							a_views.Bind(&Constants::objectGatesIndex, a_builder.ShaderResource(*gates).View());
					FrameValues::Get().DeclareReads(a_builder, FrameValues::kReadPlacements | FrameValues::kReadRowSets);
					DeclarePayloadReads(a_builder);
				};
				desc.prepare = [resources = std::move(a_resources)](const org::PassPrepareContext& a_preparation) {
					org::services::Dispatch<Constants> dispatch;
					const auto frame = CurrentViewFrame(a_preparation, resources->traits->kind);
					if (!frame || !frame->latch)
						return dispatch;
					dispatch.kernel = resources->buildDraws;
					dispatch.latch = frame->latch;
					dispatch.latchedGroups = 0u;
					auto& constants = dispatch.constants;
					SetRowStrides(constants);
					constants.phaseBits = 0;  // frustum only, nothing published
					constants.faceCount = resources->traits->faces;
					constants.faceBucketStride = frame->latchLayout.buckets;
					return dispatch;
				};
				return org::services::MakeDispatchPass(std::move(desc));
			}

			enum class DrawMode : std::uint8_t
			{
				Faces,
				Depth,
				Colour,
			};

			struct DrawBindings
			{
				std::array<org::DeclaredViewToken, kMaxViewFaces> colours;  // a face's cube slice each, or the main targets
				org::DeclaredViewToken depth;
				org::ResourceBindingToken sequences, pool;
				org::ResourceBindingToken bucketCounts;
				std::array<std::array<org::ResourceBindingToken, kMaxViewFaces>, Extensions::kDrawFamilies> faceLists;  // by draw family
			};

			struct DrawPrepared
			{
				std::shared_ptr<const ViewFrame> frame;
				DrawMode mode = DrawMode::Faces;
				std::uint32_t faces = 0;
				bool clearColour = false;
				rhi::Format depthFormat = rhi::Format::D24_UNorm_S8_UInt;
				std::array<std::array<RenderGraph::BufferRef, kMaxViewFaces>, Extensions::kDrawFamilies> faceRows{};  // by draw family
			};

			/** @brief A render pass per face, with a plain indirect draw per bucket. */
			class DrawPass final : public org::TypedRenderGraphPass<DrawPass, DrawPrepared, DrawBindings>
			{
			public:
				DrawPass(ViewBuild a_view, DrawMode a_mode) :
					view(std::move(a_view)), resources(view.resources), mode(a_mode) {}

				DrawBindings Declare(org::PassBuilder& a_builder)
				{
					a_builder.PreferQueue(org::QueueKind::Graphics);
					const std::span<const org::SrvView> noViews{};
					const auto& main = *view.main;
					const auto& scene = *main.scene;
					const std::uint32_t faces = resources->traits->faces;
					DrawBindings bindings{};
					if (mode == DrawMode::Faces) {
						for (std::uint32_t f = 0; f < faces; ++f)
							bindings.colours[f] = a_builder.RenderTarget(view.target, org::RtvView{ UINT32_MAX, 0, f }).View();
						bindings.depth = a_builder.DepthReadWrite(view.depth).View();
					} else if (mode == DrawMode::Colour) {
						for (std::uint32_t i = 0; i < 2; ++i)
							bindings.colours[i] = a_builder.RenderTarget(main.native[i]).View();
						bindings.depth = a_builder.DepthReadWrite(view.target).View();
					} else {
						bindings.depth = a_builder.DepthReadWrite(main.nativeDepth).View();
					}
					// The vertex stage reads them by device address too.
					bindings.sequences = a_builder.IndirectArguments(*resources->sequences).Resource();
					a_builder.ShaderResource(*resources->sequences, noViews);
					bindings.pool = a_builder.IndexBuffer(*scene.pool->indices);
					bindings.bucketCounts = a_builder.IndirectArguments(*resources->bucketCounts).Resource();
					// Read by device address, and declared to order them after their uploads.
					a_builder.ShaderResource(resources->frameConstants ? resources->frameConstants : main.frameConstants, noViews);
					if (const auto& frameBuffers = view.frameBuffers)
						for (const auto& frameBuffer : *frameBuffers)
							a_builder.ShaderResource(frameBuffer.copy, noViews);
					if (scene.vertexStream)
						a_builder.ShaderResource(*scene.vertexStream, noViews);
					a_builder.ShaderResource(resources->blocks, noViews);
					// The frame record's shaders read t117 and t121-t123 and the payload's rows.
					FrameValues::Get().DeclareReads(a_builder);
					DeclarePayloadReads(a_builder);
					if (mode == DrawMode::Colour)
						DeclareFrameBuffers(a_builder, main);
					// Only a frame texture with a view can be read by the faces.
					else if (mode == DrawMode::Faces) {
						Extensions::DeclareGraphTextures(a_builder, Extensions::FacesGraphTextureIds());
						// The character light's noise, an HDR downsample level.
						Extensions::DeclareGraphTextures(a_builder, Extensions::CharacterLightGraphTextureIds());
					}
					for (std::size_t d = 0; d < Extensions::kDrawFamilies && mode == DrawMode::Faces; ++d)
						if (const auto& family = Extensions::DrawFamilies()[d].faces; Extensions::DrawFamilyHasFaces(static_cast<Api::DrawFamily>(d))) {
							Api::DrawFamilyDeclare declare{ a_builder, scene, resources.get(), std::span(bindings.faceLists[d]) };
							family.declare(declare);
						}
					return bindings;
				}

				void Revision(std::vector<std::uint64_t>& a_out) const { a_out.push_back(static_cast<std::uint64_t>(mode)); }

				DrawPrepared Prepare(const DrawBindings&, const org::PassPrepareContext& a_preparation) const
				{
					DrawPrepared prepared{};
					auto frame = CurrentViewFrame(a_preparation, resources->traits->kind);
					// The faces' pass clears its targets even with nothing to draw.
					if (!frame || !frame->indirect.valid || !frame->width || !frame->height || (mode != DrawMode::Faces && frame->buckets.empty()))
						return prepared;
					prepared.faces = resources->traits->faces;
					for (std::size_t d = 0; d < Extensions::kDrawFamilies; ++d)
						if (Extensions::DrawFamilyHasFaces(static_cast<Api::DrawFamily>(d)))
							for (std::uint32_t f = 0; f < prepared.faces; ++f)
								prepared.faceRows[d][f] = resources->faceRowsRef[d][f];
					prepared.frame = std::move(frame);
					prepared.mode = mode;
					prepared.clearColour = resources->traits->targets == Api::ViewTargets::Owned;
					if (resources->depthFormat != rhi::Format::Unknown)
						prepared.depthFormat = resources->depthFormat;
					return prepared;
				}

				static void Record(const DrawBindings& a_bindings, const DrawPrepared& a_prepared, org::PassRecordContext& a_recording)
				{
					if (!a_prepared.frame)
						return;
					const auto& frame = *a_prepared.frame;
					const auto mode = a_prepared.mode;
					auto& commands = a_recording.Commands();
					commands.SetDescriptorHeaps(frame.resourceHeap, frame.samplerHeap);
					const auto sequences = a_recording.Resolve(a_bindings.sequences).GetHandle();
					const RenderGraph::BufferRef sequencesRef = SceneRenderer::Draws::RecordingBufferRef(a_recording, a_bindings.sequences);
					const rhi::IndexBufferView pool{ a_recording.Resolve(a_bindings.pool).GetHandle(), 0, 0, rhi::Format::R16_UInt };
					const auto& families = Extensions::DrawFamilies();
					static const std::shared_ptr<const void> kNothing;  // the face's pipeline is the shape's
					for (std::uint32_t f = 0; f < a_prepared.faces; ++f) {
						std::array<rhi::ColorAttachment, 2> colours{};
						auto depth = LoadedDepth(a_recording, a_bindings.depth);
						rhi::PassBeginInfo begin{ .depth = &depth, .width = frame.width, .height = frame.height, .maxDepth = frame.depthRange };
						if (mode == DrawMode::Faces) {
							begin.debugName = "DCLF view face";
							colours[0].rtv = a_recording.View(a_bindings.colours[f]);
							// An engine target holds the engine's sky, so only the depth is cleared.
							if (a_prepared.clearColour) {
								colours[0].loadOp = rhi::LoadOp::Clear;
								colours[0].resource = a_recording.Resolve(a_bindings.colours[f].Resource()).GetHandle();
								colours[0].clear.type = rhi::ClearValueType::Color;
								colours[0].clear.rgba[3] = 0.0f;  // uncovered texels hold nothing
							}
							begin.colors = { colours.data(), 1 };
							depth = { .dsv = depth.dsv, .depthLoad = rhi::LoadOp::Clear };
							depth.clear.type = rhi::ClearValueType::DepthStencil;
							depth.clear.format = a_prepared.depthFormat;
							depth.clear.depthStencil = { 1.0f, 0 };
						} else if (mode == DrawMode::Colour) {
							for (std::uint32_t i = 0; i < 2; ++i)
								colours[i] = { .rtv = a_recording.View(a_bindings.colours[i]), .resource = a_recording.Resolve(a_bindings.colours[i].Resource()).GetHandle() };
							begin.colors = { colours.data(), 2 };
							begin.debugName = "DCLF first person";
						} else {
							begin.debugName = "DCLF first-person depth";
						}
						commands.BeginPass(begin);
						commands.SetPrimitiveTopology(rhi::PrimitiveTopology::TriangleList);
						commands.BindLayout(frame.indirect.zLayout);
						PushFrameWords(commands, frame.push[f], frame.frameTextures.get(), a_recording.Run());
						commands.SetIndexBuffer(pool);
						const auto counts = a_recording.Resolve(a_bindings.bucketCounts).GetHandle();
						org::services::RecordBuckets(commands,
							PlainBucketSource(mode == DrawMode::Depth ? PlainDepthDraws(frame.indirect) : PlainColourDraws(frame.indirect), sequences, counts, std::uint64_t(f) * frame.latchLayout.buckets),
							std::uint64_t(f) * frame.sequenceDraws,
							frame.buckets, [&](rhi::CommandList& a_list, const ViewFrame::Bucket& a_bucket, std::uint64_t a_record) {
								a_list.BindPipeline(mode == DrawMode::Depth ? a_bucket.depth : a_bucket.colour);
								PushBucketDrawWords(a_list, sequencesRef, a_record);
								return true;
							});
						// Tree LOD: one instanced draw of the face's list.
						for (std::size_t d = 0; d < Extensions::kDrawFamilies && mode == DrawMode::Faces; ++d) {
							const auto& faces = families[d].faces;
							const auto& drawn = frame.faces[d];
							if (Extensions::DrawFamilyHasFaces(static_cast<Api::DrawFamily>(d)) && drawn.pipeline.valid() && drawn.groups) {
								faces.record({ commands, Api::DrawFamilyPass::Face, kNothing, a_prepared.faceRows[d][f], a_recording.Resolve(a_bindings.faceLists[d][f]).GetHandle(),
									drawn.pipeline, drawn.signature });
							}
						}
						commands.EndPass();
					}
				}

			private:
				ViewBuild view;
				std::shared_ptr<ViewResources> resources;
				DrawMode mode;
			};

			std::shared_ptr<org::RenderPass> ViewLatchedCopies(const Api::PassContext& a_context)
			{
				auto view = ViewBuildOf(a_context);
				const auto kind = view.resources->traits->kind;
				return MakeLatchedCopiesPass(a_context.Conditions(), [view = std::move(view), scene = a_context.Main()->scene] { return ViewLatchedTargets(view, *scene); }, [kind](const org::PassPrepareContext& a_preparation) {
					const auto frame = CurrentViewFrame(a_preparation, kind);
					return frame ? LatchedSource{ frame, frame->latched } : LatchedSource{}; });
			}

			std::shared_ptr<org::RenderPass> ViewBuildDraws(const Api::PassContext& a_context)
			{
				auto view = ViewBuildOf(a_context);
				return MakeViewBuildDrawsPass(a_context.View(), std::move(view.main));
			}

			/** @brief None when a_stage is not one of the set's stages (Api::ViewStages). */
			std::shared_ptr<org::RenderPass> StageDraw(const Api::PassContext& a_context, std::string_view a_stage, DrawMode a_mode)
			{
				if (!HasViewStage(*a_context.View()->traits, a_stage))
					return nullptr;
				return std::make_shared<DrawPass>(ViewBuildOf(a_context), a_mode);
			}

			std::shared_ptr<org::RenderPass> FacesDraw(const Api::PassContext& a_context) { return StageDraw(a_context, "view.faces", DrawMode::Faces); }
			std::shared_ptr<org::RenderPass> DepthDraw(const Api::PassContext& a_context) { return StageDraw(a_context, "view.depth", DrawMode::Depth); }
			std::shared_ptr<org::RenderPass> ColourDraw(const Api::PassContext& a_context) { return StageDraw(a_context, "view.colour", DrawMode::Colour); }
			constexpr Api::PassDef kViewPasses[] = {
				{ .key = "view.latched-copies", .passName = "{view}.latched-copies", .kind = PassKind::Copy, .make = &ViewLatchedCopies },
				{ .key = "view.build-draws", .passName = "{view}.build-draws", .make = &ViewBuildDraws },
				{ .key = "view.faces", .passName = "{view}.faces", .kind = PassKind::Render, .make = &FacesDraw },
				{ .key = "view.depth", .passName = "{view}.depth", .kind = PassKind::Render, .make = &DepthDraw },
				{ .key = "view.colour", .passName = "{view}.colour", .kind = PassKind::Render, .make = &ColourDraw },
			};
		}

		std::span<const Api::PassDef> ViewPassDefs()
		{
			return kViewPasses;
		}

		bool ViewPassesReady(const ViewBuild& a_view, const Resources& a_main)
		{
			return a_view.resources && a_view.main.get() == &a_main && a_main.scene && a_main.scene->pool && a_view.target &&
			       (!a_view.resources->traits->OverMainView() || (a_main.nativeDepth && a_main.native[0] && a_main.native[1]));
		}

		std::vector<LatchedTarget> ViewLatchedTargets(const ViewBuild& a_build, const SceneBuffers& a_scene)
		{
			const auto& view = *a_build.resources;
			std::vector<LatchedTarget> out{ { view.count, nullptr }, { view.blocks, nullptr } };
			if (view.frameConstants)
				out.push_back({ view.frameConstants, nullptr });
			if (const auto& frameBuffers = a_build.frameBuffers)
				for (const auto& frameBuffer : *frameBuffers)
					out.push_back({ frameBuffer.copy, nullptr });
			out.push_back({ nullptr, view.bucketCounts });
			for (std::uint32_t f = 0; f < view.traits->faces; ++f)
				for (std::size_t d = 0; d < Extensions::kDrawFamilies; ++d)
					if (FamilySetUp(a_scene, static_cast<Api::DrawFamily>(d)) && view.faceLists[d][0]) {
						out.push_back({ view.faceRows[d][f], nullptr });
						out.push_back({ nullptr, view.faceLists[d][f] });
					}
			return out;
		}

		std::unique_ptr<org::IRenderGraphExtension> MakeViewExtension(std::shared_ptr<const BuildState> a_build, ViewKind a_kind)
		{
			if (!a_build)
				return nullptr;
			const auto& built = a_build->View(a_kind);
			if (!built.resources)
				return nullptr;
			auto registers = [view = built](org::RenderGraph& a_graph) {
				// Under the main extension's identifiers.
				const auto& main = *view.main;
				Register(a_graph, org::ResourceIdentifier("cs.dclf.visibility"), main.visibility);
				RegisterSceneBuffers(a_graph, *main.scene);
				const auto& resources = view.resources;
				const auto& traits = *resources->traits;
				const auto id = [&](std::string_view a_name) { return org::ResourceIdentifier(fmt::format("{}.{}", traits.prefix, a_name)); };
				Register(a_graph, id("draw-count"), resources->count);
				Register(a_graph, id(traits.blocks), resources->blocks);
				Register(a_graph, id("frame-constants"), resources->frameConstants);
				if (const auto& frameBuffers = view.frameBuffers)
					for (const auto& frameBuffer : *frameBuffers)
						Register(a_graph, id(fmt::format("frame-buffer.t{}", frameBuffer.textureRegister)), frameBuffer.copy);
				Register(a_graph, id("depth"), view.depth);
				Register(a_graph, id(traits.target), view.target);
				for (std::size_t d = 0; d < Extensions::kDrawFamilies && traits.trees; ++d)
					if (Extensions::DrawFamilyHasFaces(static_cast<Api::DrawFamily>(d)))
						for (std::uint32_t f = 0; f < traits.faces; ++f)
							Register(a_graph, id(fmt::format("{}{}", Extensions::DrawFamilies()[d].faces.rowName, f)), resources->faceRows[d][f]);
			};
			return MakeEpochExtension(std::move(a_build), Api::EpochShape::View, a_kind, std::move(registers));
		}
	}
}
