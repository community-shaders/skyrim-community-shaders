// The view epochs' recording: their passes (cull, a trees view's draw family, draws, a two-pass set's pyramid and second pass),
// their PassDefs and graph extension.

#include "SceneRenderer/Render/Internal.h"
#include "SceneRenderer/Render/Resources/DepthPyramids.h"
#include "SceneRenderer/Render/Passes/DrawHelpers.h"
#include "SceneRenderer/Render/Epochs/GraphConditions.h"
#include "SceneRenderer/Render/Epochs/ScheduleExecutor.h"
#include "SceneRenderer/Extensions/PassContext.h"
#include "SceneRenderer/Gpu/FrameValues.h"

#include <ORGModuleServices/Passes/HzbPass.h>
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

			/** @brief The build state's part of the view a pass is made for. Empty when the build has no such view, and then no pass is added. */
			ViewBuild ViewBuildOf(const Api::PassContext& a_context)
			{
				if (a_context.build)
					if (const auto* view = a_context.build->ViewOf(a_context.View().get()))
						return *view;
				static std::atomic<bool> logged{ false };
				if (!logged.exchange(true))
					logger::error("[DCLF] a view pass was made without its view in the build state; it is left out");
				return {};
			}

			constexpr std::uint32_t kSrvArray = static_cast<std::uint32_t>(org::SRVViewType::Texture2DArrayFull);

			struct BuildBindings
			{
				org::DeclaredViewToken sequences, count, visibility, poolFirsts;
				org::DeclaredViewToken bucketCounts;
				org::DeclaredViewToken hzb, retests, retestDispatch;  // a two-pass set's
				org::ResourceBindingToken retestArguments;            // the second pass's dispatch
			};

			struct BuildPrepared
			{
				std::shared_ptr<const ComputeProgram> program;
				std::shared_ptr<const org::LatchBlock> latch;
				rhi::CommandSignatureHandle signature{};
				BuildDrawsConstants constants{};
				std::uint32_t phase = 1;
				bool twoPass = false;
			};

			/**
			 * @brief A view's cull: BuildDrawsCS's ViewFaces, one scan of the inputs that tests each against every face and writes the
			 * faces' bucket counts face-major. A face not drawn tests nothing. With a pyramid this revision, the scan is the first of
			 * two passes and lists what last frame's depth rejects; phase 2 is ViewFacesRetest over that list, dispatched by the
			 * arguments the list's appends grew.
			 */
			class ViewBuildDrawsPass final : public org::TypedRenderGraphPass<ViewBuildDrawsPass, BuildPrepared, BuildBindings>
			{
			public:
				ViewBuildDrawsPass(std::shared_ptr<ViewResources> a_resources, std::shared_ptr<Resources> a_main, std::shared_ptr<DepthPyramid> a_pyramid,
					std::uint32_t a_phase) :
					resources(std::move(a_resources)), mainResources(std::move(a_main)), pyramid(std::move(a_pyramid)), phase(a_phase) {}

				BuildBindings Declare(org::PassBuilder& a_builder)
				{
					a_builder.PreferQueue(org::QueueKind::Graphics);
					const auto& main = *mainResources;
					BuildBindings bindings{};
					bindings.sequences = a_builder.UnorderedAccess(*resources->sequences).View();
					bindings.count = a_builder.UnorderedAccess(resources->count).View();
					// Only read in the single phase, never written.
					bindings.visibility = a_builder.UnorderedAccess(*main.visibility).View();
					bindings.poolFirsts = a_builder.ShaderResource(*main.scene->pool->firsts).View();
					bindings.bucketCounts = a_builder.UnorderedAccess(*resources->bucketCounts).View();
					// The first pass reads last frame's pyramid and the second this frame's. Same resource, ordered around the rebuild.
					if (pyramid && resources->retests && resources->retestDispatch) {
						bindings.hzb = a_builder.ShaderResource(pyramid->texture, org::SrvView{ .variant = kSrvArray }).View();
						bindings.retests = a_builder.UnorderedAccess(resources->retests).View();
						if (phase == 2)
							bindings.retestArguments = a_builder.IndirectArguments(resources->retestDispatch);
						else
							bindings.retestDispatch = a_builder.UnorderedAccess(resources->retestDispatch).View();
					}
					FrameValues::Get().DeclareReads(a_builder, FrameValues::kReadPlacements | FrameValues::kReadRowSets);
					DeclarePayloadReads(a_builder);
					return bindings;
				}

				// The view's shape and the pool's version come from the revision.
				void Revision(std::vector<std::uint64_t>& a_out) const { a_out.push_back(phase); }

				BuildPrepared Prepare(const BuildBindings& a_bindings, const org::PassPrepareContext& a_preparation) const
				{
					BuildPrepared prepared{};
					const auto frame = CurrentViewFrame(a_preparation, resources->traits->kind);
					if (!frame || !frame->latch || !resources->buildDraws || !resources->dispatchSignature)
						return prepared;
					// Both passes decide this from the same shape, so the second never reads a list the first did not fill.
					prepared.twoPass = frame->pyramid && frame->pyramid == pyramid && a_bindings.hzb.layout;
					if (phase == 2 && (!prepared.twoPass || !resources->retestProgram || !resources->retestSignature))
						return prepared;
					prepared.phase = phase;
					prepared.program = phase == 2 ? resources->retestProgram : resources->buildDraws;
					prepared.latch = frame->latch;
					prepared.signature = phase == 2 ? resources->retestSignature->GetHandle() : resources->dispatchSignature->GetHandle();
					const std::uint32_t faces = resources->traits->faces;
					auto& constants = prepared.constants;
					SetRowStrides(constants);
					constants.phaseBits = 0;  // the single phase, frustum only, nothing published
					// Bucket draws are bounded by their buckets. This bounds the other path, which nothing takes.
					constants.phaseTwoBase = faces * frame->sequenceDraws;
					// ViewFaces reads the face count and the counts' face stride from these two words.
					constants.rootProgramsIndex = faces;
					constants.memberQueriesIndex = frame->latchLayout.buckets;
					if (prepared.twoPass) {
						constants.hzbSizePacked = (pyramid->layout.width & 0xFFFF) | (pyramid->layout.height << 16);
						constants.hzbMips = pyramid->layout.mips;
					}
					return prepared;
				}

				static void Record(const BuildBindings& a_bindings, const BuildPrepared& a_prepared, org::PassRecordContext& a_recording)
				{
					if (!a_prepared.program || !a_prepared.latch)
						return;
					auto viewed = a_prepared.constants;
					viewed.sequencesIndex = a_recording.Index(a_bindings.sequences);
					viewed.countIndex = a_recording.Index(a_bindings.count);
					viewed.visibilityIndex = a_recording.Index(a_bindings.visibility);
					viewed.poolFirstsIndex = a_recording.Index(a_bindings.poolFirsts);
					auto& commands = a_recording.Commands();
					commands.BindLayout(a_prepared.program->layout->GetHandle());
					commands.BindPipeline(a_prepared.program->Pipeline(a_recording));
					viewed.bucketCountsIndex = a_recording.Index(a_bindings.bucketCounts);
					if (a_prepared.twoPass) {
						viewed.hzbIndex = a_recording.Index(a_bindings.hzb);
						viewed.retestsIndex = a_recording.Index(a_bindings.retests);
						if (a_prepared.phase == 1)
							viewed.retestDispatchIndex = a_recording.Index(a_bindings.retestDispatch);
					}
					if (a_prepared.phase == 2) {
						SetLatchWords(viewed, *a_prepared.latch, a_recording.Run());
						commands.PushConstants(rhi::ShaderStage::Compute, 0, 0, 0, kBuildDrawsConstantWords, reinterpret_cast<const std::uint32_t*>(&viewed));
						commands.ExecuteIndirect(a_prepared.signature, a_recording.Resolve(a_bindings.retestArguments).GetHandle(), 0, {}, 0, 1);
						return;
					}
					RecordLatchedDispatch(viewed, *a_prepared.latch, a_prepared.signature, 0, a_recording);
				}

			private:
				std::shared_ptr<ViewResources> resources;
				std::shared_ptr<Resources> mainResources;
				std::shared_ptr<DepthPyramid> pyramid;  // a two-pass set's, else null
				std::uint32_t phase;
			};

			/** @brief What a view's draw pass draws into. */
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
				std::array<org::DeclaredViewToken, kMaxViewFaces> depths;  // a depth-only set's layer per face
				org::ResourceBindingToken sequences, pool;
				org::ResourceBindingToken bucketCounts;
				std::array<std::array<org::ResourceBindingToken, kMaxViewFaces>, Extensions::kDrawFamilies> faceLists;  // by draw family
			};

			struct DrawPrepared
			{
				std::shared_ptr<const ViewFrame> frame;
				DrawMode mode = DrawMode::Faces;
				std::uint32_t phase = 1;
				std::uint32_t faces = 0;
				bool clearColour = false;
				bool depthOnly = false;
				bool depthLayers = false;  // a depth attachment per face
				rhi::Format depthFormat = rhi::Format::D24_UNorm_S8_UInt;
				std::array<std::array<RenderGraph::BufferRef, kMaxViewFaces>, Extensions::kDrawFamilies> faceRows{};  // by draw family
			};

			/**
			 * @brief A view's draws, a pass per face and a plain indirect draw per bucket. Faces load the cube slice because the engine's
			 * sky is there. Colour uses kPOST_ZPREPASS_COPY, FUN_1414cb6d0's depth target 7, and the first-person depth range.
			 */
			class DrawPass final : public org::TypedRenderGraphPass<DrawPass, DrawPrepared, DrawBindings>
			{
			public:
				DrawPass(ViewBuild a_view, DrawMode a_mode, std::uint32_t a_phase) :
					resources(a_view.resources), view(std::move(a_view)), mode(a_mode), phase(a_phase) {}

				DrawBindings Declare(org::PassBuilder& a_builder)
				{
					a_builder.PreferQueue(org::QueueKind::Graphics);
					const std::span<const org::SrvView> noViews{};
					const auto& main = *view.main;
					const auto& scene = *main.scene;
					const std::uint32_t faces = resources->traits->faces;
					DrawBindings bindings{};
					if (mode == DrawMode::Depth && resources->traits->depthOnly) {
						// Each face's layer of the depth array is its only attachment.
						for (std::uint32_t f = 0; f < faces; ++f)
							bindings.depths[f] = a_builder.DepthReadWrite(view.target, org::DsvView{ UINT32_MAX, 0, f }).View();
					} else if (mode == DrawMode::Faces) {
						for (std::uint32_t f = 0; f < faces; ++f)
							bindings.colours[f] = a_builder.RenderTarget(view.target, org::RtvView{ UINT32_MAX, 0, f }).View();
						// With a pyramid the depth has a layer per face, which the pyramid is built from.
						if (view.pyramid) {
							for (std::uint32_t f = 0; f < faces; ++f)
								bindings.depths[f] = a_builder.DepthReadWrite(view.depth, org::DsvView{ UINT32_MAX, 0, f }).View();
						} else {
							bindings.depth = a_builder.DepthReadWrite(view.depth).View();
						}
					} else if (mode == DrawMode::Colour) {
						for (std::uint32_t i = 0; i < 2; ++i)
							bindings.colours[i] = a_builder.RenderTarget(main.native[i]).View();
						bindings.depth = a_builder.DepthReadWrite(view.target).View();
					} else {
						bindings.depth = a_builder.DepthReadWrite(main.nativeDepth).View();
					}
					// The sequences are both the draw arguments and what the vertex stage reads by device address.
					bindings.sequences = a_builder.IndirectArguments(*resources->sequences).Resource();
					a_builder.ShaderResource(*resources->sequences, noViews);
					bindings.pool = a_builder.IndexBuffer(*scene.pool->indices);
					bindings.bucketCounts = a_builder.IndirectArguments(*resources->bucketCounts).Resource();
					// Read through device addresses, but declared so the graph orders them after their uploads.
					a_builder.ShaderResource(resources->frameConstants ? resources->frameConstants : main.frameConstants, noViews);
					// A view with its own frame constants also has its own copies of the main frame buffers.
					if (const auto frameBuffers = resources->frameBuffers.Load())
						for (const auto& frameBuffer : *frameBuffers)
							a_builder.ShaderResource(frameBuffer.copy, noViews);
					if (scene.vertexStream)
						a_builder.ShaderResource(*scene.vertexStream, noViews);
					a_builder.ShaderResource(resources->blocks, noViews);
					// Every mode draws through a frame record, whose shaders read t117 and t121-t123 and the payload's rows.
					FrameValues::Get().DeclareReads(a_builder);
					DeclarePayloadReads(a_builder);
					if (mode == DrawMode::Colour)
						DeclareFrameBuffers(a_builder, main);
					// The faces read the published textures their frame textures' views export. Only a frame texture with a view can be read there.
					else if (mode == DrawMode::Faces) {
						Extensions::DeclareGraphTextures(a_builder, Extensions::FacesGraphTextureIds());
						// And the character light's noise, an HDR downsample level.
						Extensions::DeclareGraphTextures(a_builder, Extensions::CharacterLightGraphTextureIds());
					}
					for (std::size_t d = 0; d < Extensions::kDrawFamilies && mode == DrawMode::Faces && phase == 1; ++d)
						if (const auto& family = Extensions::DrawFamilies()[d].contribution.faces; Extensions::DrawFamilyHasFaces(static_cast<Api::DrawFamily>(d))) {
							Api::DrawFamilyDeclare declare{ a_builder, scene, resources.get(), std::span(bindings.faceLists[d]) };
							family.declare(declare);
						}
					return bindings;
				}

				void Revision(std::vector<std::uint64_t>& a_out) const
				{
					a_out.push_back(static_cast<std::uint64_t>(mode));
					a_out.push_back(phase);
				}

				DrawPrepared Prepare(const DrawBindings&, const org::PassPrepareContext& a_preparation) const
				{
					DrawPrepared prepared{};
					auto frame = CurrentViewFrame(a_preparation, resources->traits->kind);
					if (!frame || !frame->indirect.valid || !frame->width || !frame->height || (mode != DrawMode::Faces && frame->buckets.empty()))
						return prepared;
					// The second pass draws only while the set culls in two passes.
					if (phase == 2 && (!frame->pyramid || frame->pyramid != view.pyramid || frame->buckets.empty()))
						return prepared;
					prepared.phase = phase;
					prepared.faces = resources->traits->faces;
					for (std::size_t d = 0; d < Extensions::kDrawFamilies; ++d)
						if (Extensions::DrawFamilyHasFaces(static_cast<Api::DrawFamily>(d)))
							for (std::uint32_t f = 0; f < prepared.faces; ++f)
								prepared.faceRows[d][f] = resources->faceRowsRef[d][f];
					prepared.frame = std::move(frame);
					prepared.mode = mode;
					prepared.clearColour = resources->traits->clearColour;
					prepared.depthOnly = resources->traits->depthOnly;
					prepared.depthLayers = view.pyramid != nullptr || prepared.depthOnly;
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
					// The second pass draws on top of the first's colour and depth, from its own count blocks and sequence ranges.
					const bool second = a_prepared.phase == 2;
					const std::uint32_t phaseFaces = second ? a_prepared.faces : 0u;
					auto& commands = a_recording.Commands();
					commands.SetDescriptorHeaps(frame.resourceHeap, frame.samplerHeap);
					const auto sequences = a_recording.Resolve(a_bindings.sequences).GetHandle();
					const RenderGraph::BufferRef sequencesRef = SceneRenderer::Draws::RecordingBufferRef(a_recording, a_bindings.sequences);
					const rhi::IndexBufferView pool{ a_recording.Resolve(a_bindings.pool).GetHandle(), 0, 0, rhi::Format::R16_UInt };
					const auto& families = Extensions::DrawFamilies();
					static const std::shared_ptr<const void> kNothing;  // the face's pipeline is the shape's
					for (std::uint32_t f = 0; f < a_prepared.faces; ++f) {
						std::array<rhi::ColorAttachment, 2> colours{};
						rhi::PassBeginInfo begin{};
						if (mode == DrawMode::Faces) {
							colours[0].rtv = a_recording.View(a_bindings.colours[f]);
							// An engine target holds the engine's sky, so it is loaded. An owned one starts clear.
							const bool clearColour = a_prepared.clearColour && !second;
							colours[0].loadOp = clearColour ? rhi::LoadOp::Clear : rhi::LoadOp::Load;
							if (clearColour) {
								colours[0].resource = a_recording.Resolve(a_bindings.colours[f].Resource()).GetHandle();
								colours[0].clear.type = rhi::ClearValueType::Color;
								colours[0].clear.rgba[3] = 0.0f;  // uncovered texels hold nothing
							}
							colours[0].storeOp = rhi::StoreOp::Store;
							begin.colors = { colours.data(), 1 };
						} else if (mode == DrawMode::Colour) {
							for (std::uint32_t i = 0; i < 2; ++i) {
								colours[i].rtv = a_recording.View(a_bindings.colours[i]);
								colours[i].loadOp = rhi::LoadOp::Load;
								colours[i].storeOp = rhi::StoreOp::Store;
								colours[i].resource = a_recording.Resolve(a_bindings.colours[i].Resource()).GetHandle();
							}
							begin.colors = { colours.data(), 2 };
						}
						rhi::DepthAttachment depth{};
						// The faces and a depth-only set's depth start each layer clear. The main depth and first person's copy hold the main view's.
						const bool clearsDepth = !second && (mode == DrawMode::Faces || (mode == DrawMode::Depth && a_prepared.depthOnly));
						depth.dsv = a_recording.View(a_prepared.depthLayers ? a_bindings.depths[f] : a_bindings.depth);
						depth.depthLoad = clearsDepth ? rhi::LoadOp::Clear : rhi::LoadOp::Load;
						depth.depthStore = rhi::StoreOp::Store;
						if (clearsDepth) {
							depth.clear.type = rhi::ClearValueType::DepthStencil;
							depth.clear.format = a_prepared.depthFormat;
							depth.clear.depthStencil = { 1.0f, 0 };
						} else {
							depth.stencilLoad = rhi::LoadOp::Load;
							depth.stencilStore = rhi::StoreOp::Store;
						}
						begin.depth = &depth;
						begin.width = frame.width;
						begin.height = frame.height;
						begin.minDepth = 0.0f;
						begin.maxDepth = frame.depthRange;
						begin.debugName = second ? (a_prepared.depthOnly ? "DCLF view depth face, second pass" : "DCLF view face, second pass") :
							a_prepared.depthOnly ? "DCLF view depth face" : mode == DrawMode::Faces ? "DCLF view face" : mode == DrawMode::Colour ? "DCLF first person" : "DCLF first-person depth";
						commands.BeginPass(begin);
						commands.SetPrimitiveTopology(rhi::PrimitiveTopology::TriangleList);
						commands.BindLayout(frame.indirect.zLayout);
						commands.PushConstants(rhi::ShaderStage::AllGraphics, 0, kFramePushBinding, 0, kFramePushWords, frame.push[f].data());
						commands.SetIndexBuffer(pool);
						const auto counts = a_recording.Resolve(a_bindings.bucketCounts).GetHandle();
						org::services::RecordBuckets(commands,
							PlainBucketSource(frame.indirect.zDrawSignature, sequences, counts, std::uint64_t(phaseFaces + f) * frame.latchLayout.buckets),
							std::uint64_t(phaseFaces + f) * frame.sequenceDraws,
							frame.buckets, [&](rhi::CommandList& a_list, const ViewFrame::Bucket& a_bucket, std::uint64_t a_record) {
								a_list.BindPipeline(mode == DrawMode::Depth ? a_bucket.depth : a_bucket.colour);
								PushBucketDrawWords(a_list, sequencesRef, a_record);
								return true;
							});
						// The faces' tree LOD, one instanced draw of the face's list with the shape's pipeline.
						for (std::size_t d = 0; d < Extensions::kDrawFamilies && mode == DrawMode::Faces && !second; ++d) {
							const auto& faces = families[d].contribution.faces;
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
				std::shared_ptr<ViewResources> resources;
				ViewBuild view;
				DrawMode mode;
				std::uint32_t phase;
			};

			class ViewExtension final : public org::IRenderGraphExtension
			{
			public:
				ViewExtension(std::shared_ptr<const BuildState> a_build, ViewBuild a_view) :
					build(std::move(a_build)), view(std::move(a_view)), resources(view.resources) {}

				void PrepareForBuild(org::RenderGraph& a_graph) override
				{
					// The main pass's resources, under the main extension's identifiers.
					const auto& main = *view.main;
					Register(a_graph, org::ResourceIdentifier("cs.dclf.visibility"), main.visibility);
					RegisterSceneBuffers(a_graph, *main.scene);
					const auto& traits = *resources->traits;
					const auto id = [&](std::string_view a_name) { return org::ResourceIdentifier(fmt::format("{}.{}", traits.prefix, a_name)); };
					Register(a_graph, id("draw-count"), resources->count);
					Register(a_graph, id(traits.blocks), resources->blocks);
					if (resources->frameConstants)
						Register(a_graph, id("frame-constants"), resources->frameConstants);
					if (const auto frameBuffers = resources->frameBuffers.Load())
						for (const auto& frameBuffer : *frameBuffers)
							Register(a_graph, id(fmt::format("frame-buffer.t{}", frameBuffer.textureRegister)), frameBuffer.copy);
					if (view.depth)
						Register(a_graph, id("depth"), view.depth);
					Register(a_graph, id(traits.target), view.target);
					for (std::size_t d = 0; d < Extensions::kDrawFamilies && traits.trees; ++d)
						if (Extensions::DrawFamilyHasFaces(static_cast<Api::DrawFamily>(d)))
							for (std::uint32_t f = 0; f < traits.faces; ++f)
								Register(a_graph, id(fmt::format("{}{}", Extensions::DrawFamilies()[d].rowName, f)), resources->faceRows[d][f]);
				}

				void GatherStructuralPasses(org::RenderGraph& a_graph, std::vector<org::ExternalPassDesc>& a_out) override
				{
					if (!view.main || !ViewPassesReady(view, *view.main))
						return;
					// A hosted epoch gets no passes here, since its host's extension adds them.
					Api::PassContext context{};
					context.main = &view.main;
					context.view = &resources;
					context.build = build.get();
					GatherScheduled(Api::EpochShape::View, resources->traits->kind, context, a_graph.PassEpochFilter(), a_out);
				}

			private:
				std::shared_ptr<const BuildState> build;  // held for the build
				ViewBuild view;
				std::shared_ptr<ViewResources> resources;
			};

			std::shared_ptr<org::RenderPass> ViewLatchedCopies(const Api::PassContext& a_context)
			{
				const auto& resources = a_context.View();
				return MakeLatchedCopiesPass(a_context.Conditions(), [resources, scene = a_context.Main()->scene] { return ViewLatchedTargets(*resources, *scene); }, [kind = resources->traits->kind](const org::PassPrepareContext& a_preparation) {
					const auto frame = CurrentViewFrame(a_preparation, kind);
					return frame ? LatchedSource{ frame, frame->latched } : LatchedSource{};
				});
			}

			std::shared_ptr<org::RenderPass> ViewBuildDraws(const Api::PassContext& a_context)
			{
				auto view = ViewBuildOf(a_context);
				return view.main ? std::make_shared<ViewBuildDrawsPass>(a_context.View(), std::move(view.main), std::move(view.pyramid), 1u) : nullptr;
			}

			// The second pass needs the pyramid, so the set has none without the gpu-occlusion feature.
			std::shared_ptr<org::RenderPass> ViewRetest(const Api::PassContext& a_context)
			{
				if (!HasViewStage(*a_context.View()->traits, "view.retest"))
					return nullptr;
				auto view = ViewBuildOf(a_context);
				if (!view.main || !view.pyramid)
					return nullptr;
				return std::make_shared<ViewBuildDrawsPass>(a_context.View(), std::move(view.main), std::move(view.pyramid), 2u);
			}

			/**
			 * @brief The set's pyramid, rebuilt from its faces' depth after the first pass, a layer per slot in one OMS array dispatch.
			 * Faces map to layers one to one. A capped base keeps the pyramid small; the test picks its level by footprint either way.
			 */
			std::shared_ptr<org::RenderPass> ViewHzb(const Api::PassContext& a_context)
			{
				const auto& resources = a_context.View();
				if (!HasViewStage(*resources->traits, "view.hzb"))
					return nullptr;
				auto view = ViewBuildOf(a_context);
				if (!view.main || !view.pyramid || !resources->hzbProgram)
					return nullptr;
				// A depth-only set's target is its depth array; any other set's faces draw into its own.
				auto depth = resources->traits->depthOnly ? view.target : view.depth;
				if (!depth)
					return nullptr;
				const auto& pyramid = *view.pyramid;
				org::services::HzbDesc desc{};
				desc.program.kernel = resources->hzbProgram;
				desc.program.reduction = org::services::HzbReduction::Max;
				desc.declareDepth = [depth](org::RenderPassBuilder& a_builder) { return a_builder.ShaderResource(depth, org::SrvView{ .variant = kSrvArray }).View(); };
				desc.hzb = pyramid.texture;
				desc.counter = pyramid.counter;
				desc.layout = pyramid.layout;
				desc.farValue = 1.0f;  // padding never occludes
				desc.source = [kind = resources->traits->kind, held = view.pyramid](const org::PassPrepareContext& a_preparation) -> org::services::HzbSource {
					const auto frame = CurrentViewFrame(a_preparation, kind);
					if (!frame || frame->pyramid != held)
						return {};
					return { frame->width, frame->height };
				};
				desc.revision = [kind = resources->traits->kind](std::vector<std::uint64_t>& a_out) { a_out.push_back(ViewIndex(kind)); };
				return org::services::MakeHzbPass(std::move(desc));
			}

			/** @brief The set's draw pass in a_mode when a_stage is one of its stages (Api::ViewPipelineStages), else none. */
			std::shared_ptr<org::RenderPass> StageDraw(const Api::PassContext& a_context, std::string_view a_stage, DrawMode a_mode, std::uint32_t a_phase = 1)
			{
				if (!HasViewStage(*a_context.View()->traits, a_stage))
					return nullptr;
				auto view = ViewBuildOf(a_context);
				if (a_phase == 2 && !view.pyramid)
					return nullptr;
				return view.main ? std::make_shared<DrawPass>(std::move(view), a_mode, a_phase) : nullptr;
			}

			// A set without a depth stage, the reflection, draws its faces in one epoch. First person draws its depth in the depth
			// epoch after the HZB and both depth phases, then its colour in the colour epoch. A depth-only set draws only depth.
			std::shared_ptr<org::RenderPass> FacesDraw(const Api::PassContext& a_context) { return StageDraw(a_context, "view.faces", DrawMode::Faces); }
			std::shared_ptr<org::RenderPass> DepthDraw(const Api::PassContext& a_context) { return StageDraw(a_context, "view.depth", DrawMode::Depth); }
			std::shared_ptr<org::RenderPass> ColourDraw(const Api::PassContext& a_context) { return StageDraw(a_context, "view.colour", DrawMode::Colour); }
			// A two-pass set's second draws, after the pyramid and the retest.
			std::shared_ptr<org::RenderPass> FacesDrawPhase2(const Api::PassContext& a_context) { return StageDraw(a_context, "view.faces-phase2", DrawMode::Faces, 2); }
			std::shared_ptr<org::RenderPass> DepthDrawPhase2(const Api::PassContext& a_context) { return StageDraw(a_context, "view.depth-phase2", DrawMode::Depth, 2); }

			// Named with the view's prefix.
			constexpr Api::PassDef kViewPasses[] = {
				{ .key = "view.latched-copies", .passName = "{view}.latched-copies", .kind = PassKind::Copy, .make = &ViewLatchedCopies },
				{ .key = "view.build-draws", .passName = "{view}.build-draws", .make = &ViewBuildDraws },
				{ .key = "view.faces", .passName = "{view}.faces", .kind = PassKind::Render, .make = &FacesDraw },
				{ .key = "view.depth", .passName = "{view}.depth", .kind = PassKind::Render, .make = &DepthDraw },
				{ .key = "view.colour", .passName = "{view}.colour", .kind = PassKind::Render, .make = &ColourDraw },
				{ .key = "view.hzb", .passName = "{view}.hzb", .make = &ViewHzb },
				{ .key = "view.retest", .passName = "{view}.retest", .make = &ViewRetest },
				{ .key = "view.faces-phase2", .passName = "{view}.faces-phase2", .kind = PassKind::Render, .make = &FacesDrawPhase2 },
				{ .key = "view.depth-phase2", .passName = "{view}.depth-phase2", .kind = PassKind::Render, .make = &DepthDrawPhase2 },
			};
		}

		std::span<const Api::PassDef> ViewPassDefs()
		{
			return kViewPasses;
		}

		bool ViewPassesReady(const ViewBuild& a_view, const Resources& a_main)
		{
			return a_view.resources && a_view.main.get() == &a_main && a_main.scene && a_main.scene->pool && a_view.target &&
			       (!a_view.resources->traits->depthPass || (a_main.nativeDepth && a_main.native[0] && a_main.native[1]));
		}

		std::vector<LatchedTarget> ViewLatchedTargets(const ViewResources& a_view, const SceneBuffers& a_scene)
		{
			std::vector<LatchedTarget> out{ { a_view.count, nullptr }, { a_view.blocks, nullptr } };
			if (a_view.retestDispatch)
				out.push_back({ a_view.retestDispatch, nullptr });
			if (a_view.pyramid)
				out.push_back({ a_view.pyramid->counter, nullptr });
			if (a_view.frameConstants)
				out.push_back({ a_view.frameConstants, nullptr });
			if (const auto frameBuffers = a_view.frameBuffers.Load())
				for (const auto& frameBuffer : *frameBuffers)
					out.push_back({ frameBuffer.copy, nullptr });
			std::array<bool, Extensions::kDrawFamilies> families{};
			for (std::size_t d = 0; d < Extensions::kDrawFamilies; ++d)
				families[d] = FamilySetUp(a_scene, static_cast<Api::DrawFamily>(d)) && a_view.faceLists[d][0];
			out.push_back({ nullptr, a_view.bucketCounts });
			for (std::uint32_t f = 0; f < a_view.traits->faces; ++f) {
				for (std::size_t d = 0; d < Extensions::kDrawFamilies; ++d)
					if (families[d]) {
						out.push_back({ a_view.faceRows[d][f], nullptr });
						out.push_back({ nullptr, a_view.faceLists[d][f] });
					}
			}
			return out;
		}

		std::unique_ptr<org::IRenderGraphExtension> MakeViewExtension(std::shared_ptr<const BuildState> a_build, ViewKind a_kind)
		{
			if (!a_build)
				return nullptr;
			auto view = a_build->View(a_kind);
			if (!view.resources)
				return nullptr;
			return std::make_unique<ViewExtension>(std::move(a_build), std::move(view));
		}
	}
}
