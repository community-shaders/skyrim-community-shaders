// The sky's graph clients, one per view. They are declared at setup and registered by the first frame revision.

#include "EnginePorts/Textures/GpuTextures.h"
#include "Features/DrawcallLimitFix/Features/Sky/Sky.h"
#include "SceneRenderer/EngineAccess/Family/DrawPass.h"

#include "Deferred.h"
#include "Features/CloudShadows.h"
#include "Features/CloudShadows/CloudShadowsPasses.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "Globals.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/FrameStaging.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/Native/Native.h"
#include "RenderGraph/RasterProgram.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "RenderGraph/RunGate.h"
#include "RenderGraph/ShaderBindings.h"
#include "RenderGraph/SharedConstants.h"
#include "Utils/Hash.h"
#include "Utils/Logging.h"

#include <OpenRenderGraph/Host/HostAccess.h>
#include <Render/LatchBlock.h>
#include <Render/PassBuilders.h>
#include <Render/RunReadback.h>
#include <RenderPasses/Base/TypedRenderGraphPass.h>
#include <Resources/ExternalTextureResource.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstring>
#include <format>
#include <optional>
#include <string_view>

namespace DCLF::Features::Sky::SkyDraws
{
	namespace
	{
		constexpr const char* kShader = "Sky.hlsl";
		constexpr std::uint32_t kFaces = 6;
		// An anchor's own epoch uses instance 0 alone.
		constexpr std::uint32_t kFaceInstances = kFaces;
		constexpr std::uint32_t kDrawStride = static_cast<std::uint32_t>(sizeof(DrawConstants));

		/** @brief Sky.hlsl's push block (SKY_ORG_RESOURCES). */
		struct SkyBlock
		{
			SharedConstants::Handles shared;
			ShaderBindings::Handle depth, sharedDepth, cloudShadows;
			std::array<ShaderBindings::Handle, kHeaderRegisters.size()> headers;  // EnvIBLTexture, SkyIBLTexture, EnvReflectionsTexture, EnvTexture
			ShaderBindings::Latch draw;
		};
		static_assert(sizeof(SkyBlock) == 48, "Sky.hlsl's push block is 48 bytes");

		/** @brief Effect.hlsl's push block (EFFECT_ORG_RESOURCES), as the menu scenes' builds take it. */
		struct EffectBlock
		{
			SharedConstants::Handles shared;
			ShaderBindings::Latch draw;
			ShaderBindings::Latch bones;  // for a skinned effect
			ShaderBindings::Latch frame;
		};
		static_assert(sizeof(EffectBlock) == 36, "Effect.hlsl's push block is 36 bytes");

		enum class Part : std::uint8_t
		{
			Main,        // every draw, on the GBuffer targets with the depth target
			FaceSky,     // a face's clear, then its draws that write no occlusion, with the face's depth target
			FaceClouds,  // a face's cloud draws that write Cloud Shadows' cubemaps, without a depth target (as Cloud Shadows binds them)
			Sun,         // on kMAIN with its depth, reading the Z-prepass copy at t17
			Glare,       // as Sun, with the depth test off
		};

		bool InPart(Part a_part, const Draw& a_draw)
		{
			return a_part == Part::Main || a_part == Part::Glare || (a_part == Part::FaceClouds) == a_draw.occlusion;
		}

		/** @brief The sun's occlusion query: a query for each run, whose count the run resolves and reads back. */
		struct SunQuery
		{
			// Indexed by the run's lease. As many as the readback has regions, which refuses a lease past them.
			static constexpr std::uint32_t kQueries = 256;
			rhi::QueryPoolPtr pool;
			std::unique_ptr<::GraphResources::StructuredBuffer> count;  // the run's count, 64 bits
			std::shared_ptr<org::RunReadback> readback;
			// The render thread writes both. The game thread reads them.
			std::atomic<std::uint32_t> last{ 0 };  // the last query committed, which is its readback stamp
			std::atomic<SunAnswer> answer{};
			static_assert(std::atomic<SunAnswer>::is_always_lock_free);
		};

		struct Client : Family::ClientState<Run>
		{
			View view = View::Main;
			bool cloudShadows = false;  // Cloud Shadows' published occlusion is read (t25)
			std::array<FrameAnchors::Texture, 3> colours;
			FrameAnchors::Texture cubemap, depth, sceneDepth;
			std::shared_ptr<SunQuery> sun;                           // View::Sun only
			FrameAnchors::Texture clouds;                            // Cloud Shadows' cubemap of all clouds, for the faces
			std::array<FrameAnchors::Texture, kCloudLayers> layers;  // and of the clouds up to each layer, null without Physical Sky
			std::uint32_t null2D = GpuTextures::kInvalid, nullCube = GpuTextures::kInvalid;
			// Kept per run, since a pass may record after the render thread published the next one.
			std::array<Family::RunDraws<Run>, kFaceInstances> draws;
			std::uint32_t instances = 1;
		};

		struct Bindings
		{
			SharedConstants::Bindings shared;
			std::array<org::DeclaredViewToken, 3> colours{};
			std::array<org::DeclaredViewToken, kFaces> faces{}, clouds{};
			std::array<std::array<org::DeclaredViewToken, kFaces>, kCloudLayers> layers{};
			org::DeclaredViewToken depth{}, sceneDepth{}, cloudShadows{};
			bool hasCloudShadows = false;
			org::ResourceBindingToken count;  // the sun's part: what its query counted
		};

		struct Frame
		{
			std::shared_ptr<const Client> client;
			Part part = Part::Main;
			std::uint32_t instance = 0;
		};

		class SkyPass final : public org::TypedRenderGraphPass<SkyPass, Frame, Bindings>
		{
		public:
			// Record reads only its run's committed draws and latches, and fields the client fixed at setup.
			static constexpr bool kRecordOnWorker = true;

			SkyPass(std::shared_ptr<Client> a_client, Part a_part, std::uint32_t a_instance = 0) :
				client(std::move(a_client)), part(a_part), instance(a_instance) {}

			Bindings Declare(org::PassBuilder& a_builder)
			{
				Bindings bindings{};
				bindings.shared = SharedConstants::Declare(a_builder);
				const auto& c = *client;
				if (part == Part::Sun) {
					bindings.colours[0] = a_builder.RenderTarget(c.colours[0]).View();
					bindings.depth = a_builder.DepthReadWrite(c.depth).View();
					bindings.sceneDepth = a_builder.ShaderResource(c.sceneDepth).View();
					bindings.count = a_builder.CopyDestination(c.sun->count->Graph());
					return bindings;
				}
				if (part == Part::Main) {
					for (std::size_t i = 0; i < c.colours.size(); ++i)
						bindings.colours[i] = a_builder.RenderTarget(c.colours[i]).View();
				} else if (part == Part::Glare) {
					bindings.colours[0] = a_builder.RenderTarget(c.colours[0]).View();
				} else {
					for (std::uint32_t f = 0; f < kFaces; ++f)
						bindings.faces[f] = a_builder.RenderTarget(c.cubemap, org::RtvView{ UINT32_MAX, 0, f }).View();
				}
				if (part == Part::FaceClouds) {
					for (std::uint32_t f = 0; f < kFaces; ++f) {
						const org::RtvView view{ UINT32_MAX, 0, f };
						bindings.clouds[f] = a_builder.RenderTarget(c.clouds, view).View();
						for (std::uint32_t l = 0; l < kCloudLayers && c.layers[l]; ++l)
							bindings.layers[l][f] = a_builder.RenderTarget(c.layers[l], view).View();
					}
					// Read, not tested, as Cloud Shadows binds it.
					bindings.sceneDepth = a_builder.ShaderResource(c.depth).View();
				} else {
					bindings.depth = a_builder.DepthReadWrite(c.depth).View();
					if (part != Part::FaceSky)
						bindings.sceneDepth = a_builder.ShaderResource(c.sceneDepth).View();
				}
				client->inputs.Declare(a_builder);
				if (c.cloudShadows) {
					bindings.cloudShadows = a_builder.ShaderResource(org::ResourceIdentifier(std::string(CloudShadowsPasses::kOcclusionId))).View();
					bindings.hasCloudShadows = true;
				}
				return bindings;
			}

			void Revision(std::vector<std::uint64_t>& a_out) const
			{
				a_out.push_back(static_cast<std::uint64_t>(part));
				a_out.push_back(instance);
			}

			Frame Prepare(const Bindings&, const org::PassPrepareContext&) const
			{
				return { client, part, instance };
			}

			// The commands depend on the run's structure (Run::Hash), the gates' answer and its storage. The sun's query is indexed by the run's
			// lease, which a stable run keeps.
			static constexpr bool kRecordKeyedBySkip = true;
			static std::uint64_t RecordKeyAtExecution(const Bindings&, const Frame& a_frame, const org::PassRecordContext& a_recording)
			{
				const auto committed = a_frame.client->draws[a_frame.instance].Find(a_recording.Run());
				if (!committed)
					return 0;
				Util::Fnv1a key;
				key.Mix(committed->run->revision);
				key.Mix(committed->storage->serial);
				key.Mix(a_frame.instance);
				return key.Value();
			}

			static bool SkipsAtExecution(const Bindings&, const Frame& a_frame, const org::PassRecordContext& a_recording)
			{
				const auto& draws = a_frame.client->draws[a_frame.instance];
				// A face is cleared also without a sky.
				return a_frame.part == Part::FaceSky ? !draws.Find(a_recording.Run()) : draws.Skips(a_recording.Run());
			}

			static void Record(const Bindings& a_bindings, const Frame& a_frame, org::PassRecordContext& a_recording)
			{
				const org::RunRef latchRun = a_recording.Run();
				const auto committed = a_frame.client->draws[a_frame.instance].Find(latchRun);
				if (!committed)
					return;
				const auto& run = *committed->run;
				const auto& storage = *committed->storage;
				const auto& c = *a_frame.client;
				const Part part = a_frame.part;
				SkyBlock block{};
				block.shared = SharedConstants::Index(a_recording, a_bindings.shared);
				block.depth = part == Part::FaceClouds                     ? a_recording.Index(a_bindings.sceneDepth) :
				              run.sceneDepthIndex != GpuTextures::kInvalid ? run.sceneDepthIndex :
				              part == Part::FaceSky                        ? c.null2D :
				                                                             a_recording.Index(a_bindings.sceneDepth);
				block.sharedDepth = block.depth;
				block.cloudShadows = a_bindings.hasCloudShadows ? a_recording.Index(a_bindings.cloudShadows) : c.nullCube;
				block.headers = run.headerIndices;
				const std::uint32_t face = run.face < kFaces ? run.face : 0;

				if (part == Part::FaceSky)
					ClearFace(a_recording, a_bindings, run);
				RasterProgram::PassRun passes(a_recording);
				EffectBlock effectBlock{ .shared = block.shared };
				const auto draw = [&](const RasterProgram& a_program, std::uint32_t a_index, std::span<const RasterProgram::Colour> a_colours,
									  rhi::QueryPoolHandle a_queries = {}, std::uint32_t a_query = 0) {
					const auto& latched = run.draws[a_index];
					block.draw = ShaderBindings::LatchOf(*storage.latch, latchRun, a_index * kDrawStride);
					const bool effect = !latched.effect.empty();
					if (effect) {
						effectBlock.draw = ShaderBindings::LatchOf(*storage.latch, latchRun, latched.effectOffset);
						effectBlock.bones = latched.effect.size() > kEffectBonesAt ? ShaderBindings::LatchOf(*storage.latch, latchRun, latched.effectOffset + kEffectBonesAt) : effectBlock.draw;
						effectBlock.frame = ShaderBindings::LatchOf(*storage.latch, latchRun, latched.effectOffset + kEffectFrameAt);
					}
					const RasterProgram::Depth depth{ .view = &a_bindings.depth, .readOnly = false };
					auto desc = Family::DescOf(latched, storage, a_index);
					desc.colours = a_colours;
					desc.depth = part == Part::FaceClouds ? nullptr : &depth;
					desc.constants = effect ? ShaderBindings::Data(effectBlock) : ShaderBindings::Data(block);
					desc.debugName = effect ? "SkyEffect" : "Sky";
					desc.occlusionPool = a_queries;
					desc.occlusionIndex = a_query;
					return a_program.Draw(passes, desc);
				};

				if (part == Part::Sun) {
					block.depth = a_recording.Index(a_bindings.sceneDepth);
					block.sharedDepth = block.depth;
					block.cloudShadows = c.nullCube;
					block.headers = { c.null2D, c.null2D, c.nullCube, c.nullCube };
					const auto pool = c.sun->pool->GetHandle();
					const std::uint32_t query = latchRun.lease;
					auto& commands = a_recording.Commands();
					commands.ResetQueries(pool, query, 1);
					const RasterProgram::Colour colour{ .view = &a_bindings.colours[0] };
					const auto& program = run.draws.front().program;
					const bool counted = program && draw(*static_cast<const RasterProgram*>(program.get()), 0, { &colour, 1 }, pool, query);
					passes.End();
					// The resolve waits for a query that never began.
					if (!counted) {
						commands.BeginQuery(pool, query);
						commands.EndQuery(pool, query);
					}
					commands.ResolveQueryData(pool, query, 1, a_recording.Resolve(a_bindings.count).GetHandle(), 0);
					return;
				}

				const auto count = static_cast<std::uint32_t>(run.draws.size());
				if (part == Part::FaceClouds) {
					// The clouds before a_end, into one cubemap.
					const auto fill = [&](const org::DeclaredViewToken& a_target, std::uint32_t a_end, auto a_program) {
						std::array colours{ RasterProgram::Colour{ .view = &a_bindings.faces[face] }, RasterProgram::Colour{ .view = &a_target, .load = rhi::LoadOp::Clear } };
						for (std::uint32_t i = 0; i < a_end; ++i)
							if (run.draws[i].occlusion && draw(*static_cast<const RasterProgram*>((run.draws[i].*a_program).get()), i, colours))
								colours[1].load = rhi::LoadOp::Load;
					};
					fill(a_bindings.clouds[face], count, &Draw::program);
					// The layers' programs mask the face, which has its clouds now.
					for (std::uint32_t i = 0; i < count; ++i)
						if (const auto& cloud = run.draws[i]; cloud.occlusion && cloud.occlusionProgram)
							fill(a_bindings.layers[cloud.layer][face], i + 1, &Draw::occlusionProgram);
					return;
				}
				for (std::uint32_t i = 0; i < count; ++i) {
					const auto& latched = run.draws[i];
					if (!InPart(part, latched) || !latched.program)
						continue;
					const auto& program = *static_cast<const RasterProgram*>(latched.program.get());
					std::array<RasterProgram::Colour, 3> colours{};
					std::uint32_t targets = 0;
					if (part == Part::Main) {
						for (const auto& token : a_bindings.colours)
							colours[targets++] = { .view = &token };
					} else
						colours[targets++] = { .view = part == Part::Glare ? &a_bindings.colours[0] : &a_bindings.faces[face] };
					draw(program, i, { colours.data(), targets });
				}
			}

		private:
			static void ClearFace(org::PassRecordContext& a_recording, const Bindings& a_bindings, const Run& a_run)
			{
				const auto& colourView = a_bindings.faces[a_run.face];
				rhi::ColorAttachment colour{};
				colour.rtv = a_recording.View(colourView);
				colour.resource = a_recording.Resolve(colourView).GetHandle();
				colour.loadOp = rhi::LoadOp::Clear;
				colour.storeOp = rhi::StoreOp::Store;
				colour.clear.type = rhi::ClearValueType::Color;
				std::ranges::copy(a_run.clear, colour.clear.rgba);
				rhi::DepthAttachment depth{};
				depth.dsv = a_recording.View(a_bindings.depth);
				depth.resource = a_recording.Resolve(a_bindings.depth).GetHandle();
				depth.depthLoad = depth.stencilLoad = rhi::LoadOp::Clear;
				depth.depthStore = depth.stencilStore = rhi::StoreOp::Store;
				depth.clear.type = rhi::ClearValueType::DepthStencil;
				depth.clear.depthStencil.depth = 1.0f;
				depth.clear.depthStencil.stencil = 0;
				rhi::PassBeginInfo begin{};
				begin.colors = { &colour, 1 };
				begin.depth = &depth;
				begin.x = a_run.rect[0];
				begin.y = a_run.rect[1];
				begin.width = a_run.rect[2];
				begin.height = a_run.rect[3];
				begin.debugName = "Sky face clear";
				auto& commands = a_recording.Commands();
				commands.BeginPass(begin);
				commands.EndPass();
			}

			std::shared_ptr<Client> client;
			Part part;
			std::uint32_t instance = 0;
		};

		Family::Defines VariantDefines(std::uint32_t a_variant)
		{
			if (a_variant & kVariantFaces)
				return { { L"SKY_ORG_FACES", L"" } };
			return {};
		}

		/** @brief The main view uses the DEFERRED form (| 256), the reflection faces the plain one. */
		void StagesOf(bool a_pixel, std::uint32_t a_descriptor, std::vector<Family::StageRequest>& a_out)
		{
			// Only the glare's client draws the sun glare, outside CS's deferred pass.
			if (!a_pixel || a_descriptor == (1u | 256u))
				return;
			a_out.push_back({ .descriptor = a_descriptor, .stage = Family::DefineStage::Pixel, .variant = (a_descriptor & 256) ? 0u : kVariantFaces });
		}

		/** @brief Render thread. */
		struct DrawsState
		{
			Family::Client<Run, View> clients{ "sky" };
			Family::EngineDrawPrograms programs{ "sky", { .source = kShader,
															.languageVersion = L"2018",
															.constantWords = ShaderBindings::Words<SkyBlock>(),
															.shaderType = static_cast<std::uint32_t>(RE::BSShader::Type::Sky),
															.variantDefines = &VariantDefines,
															.stagesOf = &StagesOf } };
			Family::EngineDrawPrograms effects{ "sky (Effect)", { .source = "Effect.hlsl",
																	.languageVersion = L"2018",
																	.constantWords = ShaderBindings::Words<EffectBlock>(),
																	.shaderType = static_cast<std::uint32_t>(RE::BSShader::Type::Effect) } };
			std::shared_ptr<SunQuery> sun;  // the sun client's, made at setup
		};

		/** @brief Every published id a view's draws can read. Exporting an id not listed here is refused and logged once. */
		void ListInputs(Family::PublishedInputs& a_inputs, View a_view)
		{
			a_inputs.Add(Family::RegisteredIdsAt(kHeaderRegisters));
			// Only the main batch reads the scene depth by its id. The faces draw before this frame's Z-prepass copy is made.
			constexpr std::array<std::uint32_t, 1> kSceneDepthRegister{ 17 };
			if (a_view == View::Main)
				a_inputs.Add(Family::RegisteredIdsAt(kSceneDepthRegister));
			a_inputs.Add(Family::RegisteredIdsAt(Integrations::PhysicalSky::kLatchedTextureRegisters));
			// Follows the medium each view's stage reads.
			a_inputs.Add(Integrations::PhysicalSky::LatchedMediumIds(a_view == View::Face));
		}

		DrawsState& GetState()
		{
			static DrawsState state;
			return state;
		}

		std::shared_ptr<SunQuery> MakeSunQuery(const std::string& a_name)
		{
			auto sun = std::make_shared<SunQuery>();
			rhi::QueryPoolDesc desc{};
			desc.type = rhi::QueryType::Occlusion;
			desc.count = SunQuery::kQueries;
			auto* host = RenderGraphRuntime::Get().Host();
			if (!host || org::host::Device(*host).CreateQueryPool(desc, sun->pool) != rhi::Result::Ok || !sun->pool)
				::RenderGraph::Fatal("sky", "the sun's occlusion queries cannot be made");
			sun->pool->SetName((a_name + ".queries").c_str());
			constexpr std::uint32_t kBytes = sizeof(std::uint64_t);
			sun->count = std::make_unique<GraphResources::StructuredBuffer>(
				D3D11_BUFFER_DESC{ .ByteWidth = kBytes,
					.Usage = D3D11_USAGE_DEFAULT,
					.BindFlags = D3D11_BIND_SHADER_RESOURCE,
					.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED,
					.StructureByteStride = kBytes },
				1, a_name + ".count", GraphResources::Options{ .lifetime = GraphResources::Lifetime::Transient });
			sun->readback = org::RunReadback::Create(a_name + ".readback", { kBytes }, ::RenderGraph::FatalHandler("sky"));
			return sun;
		}

		std::shared_ptr<Client> MakeClient(View a_view)
		{
			auto client = std::make_shared<Client>();
			client->view = a_view;
			const auto needed = [](FrameAnchors::Texture a_texture, std::string_view a_what) {
				if (!a_texture)
					::RenderGraph::Fatal("sky", std::format("{} cannot be imported", a_what));
				return a_texture;
			};
			const auto colour = [&](std::uint32_t a_target, std::string_view a_what) { return needed(FrameAnchors::EngineTexture(FrameAnchors::Colour(a_target)), a_what); };
			const auto depth = [&](std::uint32_t a_target, std::string_view a_what) { return needed(FrameAnchors::EngineTexture(FrameAnchors::Depth(a_target)), a_what); };
			switch (a_view) {
			case View::Main:
				client->id = "cs.sky.main";
				client->segment = ::RenderGraph::Frame::SegmentId::PreMain;
				client->anchor = FrameAnchors::Anchor::Sky;
				client->colours = { colour(RE::RENDER_TARGETS::kMAIN, "kMAIN"), colour(RE::RENDER_TARGETS::kMOTION_VECTOR, "kMOTION_VECTOR"),
					colour(static_cast<std::uint32_t>(NORMALROUGHNESS), "the normals and roughness target") };
				break;
			case View::Face:
				client->id = "cs.sky.faces";
				client->segment = ::RenderGraph::Frame::SegmentId::PreDepth;
				client->anchor = FrameAnchors::Anchor::SkyReflections;
				client->instances = kFaceInstances;
				client->cubemap = needed(FrameAnchors::EngineTexture(FrameAnchors::Cubemap(static_cast<std::uint32_t>(RE::RENDER_TARGETS_CUBEMAP::kREFLECTIONS))), "the reflection cubemap");
				client->depth = depth(RE::RENDER_TARGETS_DEPTHSTENCIL::kCUBEMAP_REFLECTIONS, "the reflection cubemap's depth");
				break;
			case View::Sun:
				client->id = "cs.sky.sun";
				client->segment = ::RenderGraph::Frame::SegmentId::Sun;
				client->anchor = FrameAnchors::Anchor::EngineQueries;
				client->colours[0] = colour(RE::RENDER_TARGETS::kMAIN, "kMAIN");
				client->sun = GetState().sun = MakeSunQuery(client->id);
				break;
			default:
				client->id = "cs.sky.glare";
				client->segment = ::RenderGraph::Frame::SegmentId::Sun;
				client->anchor = FrameAnchors::Anchor::EngineDraws;
				client->colours[0] = colour(RE::RENDER_TARGETS::kMAIN, "kMAIN");
				break;
			}
			if (a_view != View::Face) {
				client->depth = depth(RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN, "the main depth");
				client->sceneDepth = depth(static_cast<std::uint32_t>(kSceneDepth), "the Z-prepass copy (t17)");
			}
			client->null2D = GpuTextures::Get().NullIndex();
			client->nullCube = GpuTextures::Get().NullIndex(GpuTextures::ViewKind::Cube);
			// SunOcclude samples nothing.
			if (a_view == View::Sun)
				return client;
			ListInputs(client->inputs, a_view);
			client->cloudShadows = globals::features::cloudShadows.loaded;
			if (!client->cloudShadows)
				return client;
			if (a_view == View::Face)
				client->clouds = needed(CloudShadowsPasses::Get().ImportTotal(), "Cloud Shadows' cubemap");
			for (std::uint32_t l = 0; l < kCloudLayers && CloudShadowsPasses::HasLayers(); ++l) {
				if (a_view == View::Main)
					client->inputs.Add(CloudShadowsPasses::PublishedLayerId(static_cast<int>(l)));
				else if (a_view == View::Face)
					client->layers[l] = needed(CloudShadowsPasses::ImportLayer(static_cast<int>(l)), std::format("Cloud Shadows' layer {}", l));
			}
			return client;
		}

		bool MakeDesc(const std::shared_ptr<Client>& a_client, FrameAnchors::ClientDesc& a_desc)
		{
			a_desc.id = a_client->id;
			a_desc.sharedConstants = true;
			const auto addPass = [&](const char* a_name, Part a_part, std::int32_t a_order) {
				FrameAnchors::PassDesc pass{ .name = a_client->id + "." + a_name,
					.anchor = a_client->anchor,
					.order = a_order,
					.kind = FrameAnchors::PassKind::Render,
					.make = [client = a_client, a_part]() -> std::shared_ptr<org::RenderPass> {
						return std::make_shared<SkyPass>(client, a_part);
					},
					// Recorded after the commit, when the draws are known.
					.atExecution = true };
				if (a_client->instances > 1) {
					pass.make = nullptr;
					pass.makeInstance = [client = a_client, a_part](std::uint32_t a_instance) -> std::shared_ptr<org::RenderPass> {
						return std::make_shared<SkyPass>(client, a_part, a_instance);
					};
				}
				a_desc.passes.push_back(std::move(pass));
			};
			if (a_client->view == View::Sun) {
				addPass("occlusion", Part::Sun, 0);
				const auto& sun = a_client->sun;
				std::string why;
				auto copy = sun->readback->BufferPass(0, sun->count->Graph(), why);
				if (!copy)
					::RenderGraph::Fatal("sky", std::format("the sun's count cannot be read back: {}", why));
				a_desc.passes.push_back({ .name = a_client->id + ".readback",
					.anchor = a_client->anchor,
					.order = 1,
					.kind = FrameAnchors::PassKind::Copy,
					.make = std::move(copy) });
				a_desc.registerResources = [sun](org::RenderGraph& a_graph) { sun->count->Register(a_graph); };
				// The host lets PollSun read this run when its GPU work is done.
				a_desc.executed = [sun](const FrameAnchors::Point&) { sun->readback->Executed(RenderGraphRuntime::Get().Host()); };
			} else if (a_client->view == View::Glare) {
				addPass("draws", Part::Glare, 0);
			} else if (a_client->view == View::Main) {
				addPass("draws", Part::Main, 0);
			} else {
				addPass("draws", Part::FaceSky, 0);
				if (a_client->cloudShadows)
					addPass("clouds", Part::FaceClouds, 1);
			}
			a_desc.commit = [client = a_client](const FrameAnchors::Point&) {
				const auto run = client->Current();
				const org::RunRef latchRun = Family::CommittingRun();
				// The k-th face the pre-depth stage's run draws this frame.
				const std::uint32_t instance = (std::min)(FrameAnchors::TapInstance(), client->instances - 1);
				const auto storage = client->draws[instance].Store(client->id, latchRun, run, run ? run->latchBytes : 0);
				if (!run || !storage)
					return;
				for (std::uint32_t i = 0; i < run->draws.size(); ++i) {
					const auto& draw = run->draws[i];
					storage->latch->WriteValue(latchRun, i * kDrawStride, draw.constants);
					if (!draw.effect.empty())
						storage->latch->Write(latchRun, draw.effectOffset, std::span<const std::byte>(draw.effect));
					if (draw.program)
						storage->gate->OpenDraw(latchRun, i, draw.indexCount, 1);
				}
				if (client->sun)
					client->sun->last.store(client->sun->readback->Commit(latchRun), std::memory_order_relaxed);
			};
			if (a_client->instances > 1) {
				a_desc.maxInstances = a_client->instances;
				// The engine decides late how many faces it draws. Unused instances stay closed.
				a_desc.instances = [n = a_client->instances] { return n; };
			}
			logger::info("[DCLF] sky: the {} client is made (cloud shadows {}, published inputs it may read: {})", a_client->id, a_client->cloudShadows ? "on" : "off",
				a_client->inputs.Describe());
			return true;
		}
	}

	void Setup()
	{
		auto& state = GetState();
		state.programs.Prebuild();
		state.effects.Prebuild();
		if (globals::features::cloudShadows.loaded && !CloudShadowsPasses::Get().IsActive())
			::RenderGraph::Fatal("sky", "Cloud Shadows was not set up on the graph before the sky's clients");
		namespace RF = ::RenderGraph::Frame;
		for (const auto view : { View::Main, View::Face, View::Sun, View::Glare }) {
			const auto client = MakeClient(view);
			state.clients.Declare<Family::NoKey>(
				view, client, RF::DependsOn(), [](const RF::Inputs&) -> std::optional<Family::NoKey> { return Family::NoKey{}; },
				[client](const Family::NoKey&, FrameAnchors::ClientDesc& a_desc) { return MakeDesc(client, a_desc); });
		}
	}

	Family::Client<Run, View>& Clients() { return GetState().clients; }
	Family::EngineDrawPrograms& Programs() { return GetState().programs; }
	Family::EngineDrawPrograms& Effects() { return GetState().effects; }

	void PollSun()
	{
		auto* host = RenderGraphRuntime::Get().Host();
		const auto& sun = GetState().sun;
		if (!host || !sun)
			return;
		sun->readback->Poll(*host);
		SunAnswer answer;
		const auto bytes = sun->readback->Take(0, &answer.query);
		std::uint64_t samples = 0;
		if (bytes.size() < sizeof(samples))
			return;
		std::memcpy(&samples, bytes.data(), sizeof(samples));
		answer.samples = static_cast<std::uint32_t>((std::min)(samples, std::uint64_t{ UINT32_MAX }));
		sun->answer.store(answer, std::memory_order_release);
	}

	SunAnswer LastSunAnswer()
	{
		const auto& sun = GetState().sun;
		return sun ? sun->answer.load(std::memory_order_acquire) : SunAnswer{};
	}

	std::uint32_t LastSunQuery()
	{
		const auto& sun = GetState().sun;
		return sun ? sun->last.load(std::memory_order_relaxed) : 0;
	}

	bool Submit(std::shared_ptr<Run> a_run)
	{
		// Each 16-byte aligned, after every draw's constants.
		std::size_t bytes = a_run->draws.size() * kDrawStride;
		for (auto& draw : a_run->draws) {
			if (draw.effect.empty())
				continue;
			bytes = (bytes + 15) & ~std::size_t{ 15 };
			draw.effectOffset = static_cast<std::uint32_t>(bytes);
			bytes += draw.effect.size();
		}
		a_run->latchBytes = static_cast<std::uint32_t>(bytes);
		a_run->revision = a_run->Hash();
		return GetState().clients.Submit(std::move(a_run));
	}
}

namespace DCLF::Features::Sky
{
	std::uint64_t Run::Hash() const
	{
		Util::Fnv1a hash;
		hash.Mix(face);
		for (const auto v : rect)
			hash.Mix(v);
		for (const auto v : clear)
			hash.Mix(std::bit_cast<std::uint32_t>(v));
		hash.Mix(draws.size());
		hash.Mix(sceneDepthIndex);
		for (const auto index : headerIndices)
			hash.Mix(index);
		for (const auto& draw : draws) {
			hash.Mix(draw.program.get());
			hash.Mix(draw.occlusionProgram.get());
			hash.Mix((std::uint64_t(draw.occlusion) << 32) | static_cast<std::uint32_t>(draw.layer));
			hash.Mix(draw.stencilRef);
			hash.Mix(draw.effectOffset);
			for (const auto v : draw.viewport.rect)
				hash.Mix(v);
			std::uint32_t range[2];
			std::memcpy(range, draw.viewport.depthRange.data(), sizeof(range));
			hash.Mix((std::uint64_t(range[0]) << 32) | range[1]);
		}
		return hash.Value();
	}
}
