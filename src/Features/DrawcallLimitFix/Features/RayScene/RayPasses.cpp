// The ray scene's passes in the depth epoch: the deformed objects' positions and refits, the bottom level builds and compactions of the run's batch, the instances from this
// frame's rows, the top level structure, and the copy of what the batch reports. All are recorded at execution from the run's value,
// and skip a run that has none.

// Main/Resources.h first, because volk must precede every Vulkan header.
#include "SceneRenderer/Render/Main/Resources.h"

#include "Features/DrawcallLimitFix/Features/RayScene/RayPoses.h"
#include "Features/DrawcallLimitFix/Features/RayScene/RayScene.h"
#include "Features/DrawcallLimitFix/Features/RayScene/RayStructures.h"
#include "SceneRenderer/Extensions/CullInputs.h"
#include "SceneRenderer/Extensions/PassContext.h"
#include "SceneRenderer/Gpu/FrameValues.h"
#include "SceneRenderer/Gpu/SetupPrograms.h"

#include <Render/PassBuilders.h>
#include <RenderPasses/Base/TypedRenderGraphPass.h>

#include <memory>
#include <utility>
#include <vector>

namespace DCLF::Features::RayScene
{
	// A name of its own, because a unity build puts other files' anonymous namespaces beside this one.
	namespace Passes
	{
		constexpr std::uint32_t kInstanceGroup = 64;

		/** @brief RayInstancesCS.hlsl's constants. */
		struct InstanceConstants
		{
			std::uint32_t rows = 0, addresses = 0, placements = 0, instances = 0;
			float anchor[3] = {};
			std::uint32_t frame = 0;
			float instanceAnchor[3] = {};
			std::uint32_t objectCount = 0;
			std::uint32_t stampOrSeeds = 0;
			std::uint32_t begin = 0;  // 1: write the frame row, 0: write the instances
			std::uint32_t meshes = 0, objectsOut = 0;
			RenderGraph::BufferRef materialRows, animatedRows;
			std::uint32_t animatedCount = 0;
			std::uint32_t topOrShading = 0, objects = 0;
			std::uint32_t testFlags = 0;
			std::uint32_t fadeRoots = 0, fadeStates = 0, ranges = 0, parts = 0;
			float fadeEye[4] = {};
		};
		static_assert(sizeof(InstanceConstants) == 128);

		const SetupPrograms::Compute kInstanceProgram{ "DCLF ray scene",
			[] { return ComputeProgram::Desc{ .source = "DrawcallLimitFix/Features/RayScene/RayInstancesCS.hlsl", .constantWords = sizeof(InstanceConstants) / 4 }; }, &Wanted };

		const SetupPrograms::Compute kDeformProgram{ "DCLF ray scene",
			[] { return ComputeProgram::Desc{ .source = "DrawcallLimitFix/Features/RayScene/RayDeformCS.hlsl", .constantWords = sizeof(DeformJob) / 4 }; }, &Wanted };

		struct State
		{
			std::shared_ptr<const Resources> resources;
			std::shared_ptr<const ComputeProgram> instances, deform;
			std::shared_ptr<org::VersionedBuffer> vertexStream;  // null when nothing has a second vertex stream
			std::shared_ptr<org::VersionedBuffer> fadeRoots;     // null when nothing keeps fade rows
		};
		struct Frame
		{
			std::shared_ptr<const State> state;
		};

		void Barrier(rhi::CommandList& a_commands)
		{
			const rhi::GlobalBarrier barrier = rhi::FullMemoryBarrier();
			a_commands.Barriers({ {}, {}, { &barrier, 1 } });
		}

		/** @brief What the passes share: their state, and that they record only in a run with a value. */
		template <class Pass, class Bindings, bool kBatchOnly>
		class RunPass : public org::TypedRenderGraphPass<Pass, Frame, Bindings>
		{
		public:
			static constexpr bool kRecordOnWorker = true;

			explicit RunPass(std::shared_ptr<const State> a_state) :
				state(std::move(a_state)) {}
			void Revision(std::vector<std::uint64_t>&) const {}
			Frame Prepare(const Bindings&, const org::PassPrepareContext&) const { return { state }; }
			static bool SkipsAtExecution(const Bindings&, const Frame& a_frame, const org::PassRecordContext& a_recording)
			{
				const auto run = a_frame.state->resources->runs.Find(a_recording.Run());
				return !run || (kBatchOnly && run->region == ~0u);
			}

		protected:
			std::shared_ptr<const State> state;
		};

		/** @brief The poses of the run a_recording is of, or null when it has none. */
		PoseRun* PosesOf(const Frame& a_frame, const org::PassRecordContext& a_recording)
		{
			const auto run = a_frame.state->resources->runs.Find(a_recording.Run());
			return run ? run->poses.get() : nullptr;
		}

		/** @brief The poses whose choice is made. The passes that record them wait for it (WhenRecordable). */
		const PoseRun* ChosenPosesOf(const Frame& a_frame, const org::PassRecordContext& a_recording)
		{
			const auto* poses = PosesOf(a_frame, a_recording);
			if (poses && !poses->chosen.IsOpen())
				::RenderGraph::Fatal("DCLF ray scene", "a pass was recorded before the poses of its run were chosen");
			return poses;
		}

		/** @brief Opens once the run's poses are chosen. The scene's draws in the same epoch wait for the same job's rows. */
		void WhenChosen(const Frame& a_frame, const org::PassRecordContext& a_recording, std::function<void()> a_ready)
		{
			if (auto* poses = PosesOf(a_frame, a_recording))
				poses->chosen.Then(std::move(a_ready));
			else
				a_ready();
		}

		struct DeformBindings
		{};

		/**
		 * @brief Writes the positions of the deformed objects whose pose changed. Their pages are not declared, like the structures': the barriers
		 * order them. The scratch buffer it declares keeps the pass before the builds that read them.
		 */
		class DeformPass final : public RunPass<DeformPass, DeformBindings, false>
		{
		public:
			using RunPass::RunPass;
			DeformBindings Declare(org::PassBuilder& a_builder)
			{
				a_builder.PreferQueue(org::QueueKind::Graphics);
				a_builder.AccelerationStructureBuildOutput(state->resources->scratch);
				if (state->vertexStream)
					(void)a_builder.ShaderResource(*state->vertexStream, std::span<const org::SrvView>{});  // read through a ref
				FrameValues::Get().DeclareReads(a_builder, FrameValues::kReadPlacements | FrameValues::kReadPalettes | FrameValues::kReadShading);
				(void)a_builder.UnorderedAccess(state->resources->weights);
				if (state->resources->poseCheck)
					(void)a_builder.UnorderedAccess(state->resources->poseCheck);
				return {};
			}
			static bool SkipsAtExecution(const DeformBindings&, const Frame& a_frame, const org::PassRecordContext& a_recording) { return !PosesOf(a_frame, a_recording); }
			static void WhenRecordable(const DeformBindings&, const Frame& a_frame, const org::PassRecordContext& a_recording, std::function<void()> a_ready) { WhenChosen(a_frame, a_recording, std::move(a_ready)); }

			static void Record(const DeformBindings&, const Frame& a_frame, org::PassRecordContext& a_recording)
			{
				const auto* poses = ChosenPosesOf(a_frame, a_recording);
				if (!poses || (poses->deforms.empty() && poses->builds.empty() && poses->checkRegion == ~0u && poses->weighings.empty()))
					return;
				// Bound once: D3D12 takes about a microsecond for each layout and pipeline that is set, which is longer than most of these jobs. This
				// function records the whole pass, and neither push constants nor barriers change what is bound.
				auto& commands = a_recording.Commands();
				const auto& program = *a_frame.state->deform;
				commands.BindLayout(program.layout->GetHandle());
				commands.BindPipeline(program.Pipeline(a_recording));
				const auto dispatch = [&](const DeformJob& a_job) {
					commands.PushConstants(rhi::ShaderStage::Compute, 0, 0, 0, sizeof(a_job) / 4, reinterpret_cast<const std::uint32_t*>(&a_job));
					const auto grid = ::RenderGraph::LinearGroups((a_job.vertexCount + kInstanceGroup - 1) / kInstanceGroup);
					commands.Dispatch(grid.x, grid.y, 1);
				};
				// The last frame's traces read what this one writes.
				Barrier(a_recording.Commands());
				if (!poses->weighings.empty()) {
					dispatch({ .vertexCount = kWeightRows, .flags = kDeformClear, .results = poses->weighings.front().results });
					Barrier(a_recording.Commands());
					for (const auto& job : poses->weighings)
						dispatch(job);
				}
				if (poses->checkRegion != ~0u) {
					dispatch({ .vertexCount = kPoseCheckRows, .flags = kDeformClear, .results = poses->checkIndex });
					Barrier(a_recording.Commands());
					for (const auto& job : poses->comparisons)
						dispatch(job);
					Barrier(a_recording.Commands());
				}
				for (const auto& job : poses->deforms)
					dispatch(job);
				Barrier(a_recording.Commands());
			}
		};

		struct RefitBindings
		{
			org::ResourceBindingToken scratch;
		};

		/** @brief Refits the deformed objects' structures to the positions, and builds those that are new. Their addresses are in the table already. */
		class RefitPass final : public RunPass<RefitPass, RefitBindings, false>
		{
		public:
			using RunPass::RunPass;
			RefitBindings Declare(org::PassBuilder& a_builder)
			{
				a_builder.PreferQueue(org::QueueKind::Graphics);
				a_builder.AccelerationStructureBuild(state->resources->buildPage);
				return { a_builder.AccelerationStructureBuildOutput(state->resources->scratch).Resource() };
			}
			static bool SkipsAtExecution(const RefitBindings&, const Frame& a_frame, const org::PassRecordContext& a_recording)
			{
				const auto run = a_frame.state->resources->runs.Find(a_recording.Run());
				return !run || (!run->poses && run->meshes.empty());
			}
			static void WhenRecordable(const RefitBindings&, const Frame& a_frame, const org::PassRecordContext& a_recording, std::function<void()> a_ready) { WhenChosen(a_frame, a_recording, std::move(a_ready)); }

			static void Record(const RefitBindings& a_bindings, const Frame& a_frame, org::PassRecordContext& a_recording)
			{
				const auto run = a_frame.state->resources->runs.Find(a_recording.Run());
				if (!run)
					return;
				const auto* poses = ChosenPosesOf(a_frame, a_recording);
				const auto scratch = a_recording.Resolve(a_bindings.scratch).GetHandle();
				if (poses)
					RecordBuilds(a_recording.Commands(), poses->builds, poses->geometries, scratch);
				RecordBuilds(a_recording.Commands(), run->meshes, run->meshGeometries, scratch);
			}

		private:
			static void RecordBuilds(rhi::CommandList& a_commands, const std::vector<BodyBuild>& a_builds, const std::vector<rhi::RayTracingGeometryDesc>& a_geometries, rhi::ResourceHandle a_scratch)
			{
				if (a_builds.empty())
					return;
				std::vector<rhi::AccelerationStructureBuildDesc> builds;
				Barrier(a_commands);
				for (std::size_t i = 0; i < a_builds.size();) {
					const std::uint32_t wave = a_builds[i].wave;
					builds.clear();
					for (; i < a_builds.size() && a_builds[i].wave == wave; ++i) {
						const auto& body = a_builds[i];
						auto& build = builds.emplace_back();
						build.mode = body.update ? rhi::RayTracingAccelerationStructureBuildMode::Update : rhi::RayTracingAccelerationStructureBuildMode::Build;
						build.destination = body.structure;
						if (body.update)
							build.source = body.structure;
						build.inputs = BodyInputs({ a_geometries.data() + body.firstGeometry, body.geometryCount });
						build.scratch = { a_scratch, body.scratchOffset, body.scratchBytes };
					}
					a_commands.BuildAccelerationStructures(builds.data(), static_cast<std::uint32_t>(builds.size()));
					Barrier(a_commands);
				}
			}
		};

		struct BuildBindings
		{
			org::ResourceBindingToken addresses, ranges, sizes, scratch;
			org::DeclaredViewToken sizesView;
		};

		/**
		 * @brief Compacts and builds the batch's structures and writes their addresses into the table the instances read, so an address is
		 * there only once the commands that make its structure ran. The first indices of its ranges go with it. The compacted structures' pages and the meshes' pages are not declared:
		 * they come and go without a graph build, and neither has a layout, so the full barriers order every use of them on this queue.
		 */
		class BuildPass final : public RunPass<BuildPass, BuildBindings, true>
		{
		public:
			using RunPass::RunPass;
			BuildBindings Declare(org::PassBuilder& a_builder)
			{
				a_builder.PreferQueue(org::QueueKind::Graphics);
				const auto& resources = *state->resources;
				BuildBindings bindings{};
				a_builder.AccelerationStructureBuild(resources.buildPage);
				bindings.scratch = a_builder.AccelerationStructureBuildOutput(resources.scratch).Resource();
				const auto sizes = a_builder.UnorderedAccess(resources.sizes);
				bindings.sizes = sizes.Resource();
				bindings.sizesView = sizes.View();
				a_builder.CopySource(resources.addressUpload);
				bindings.addresses = a_builder.CopyDestination(resources.addresses);
				bindings.ranges = a_builder.CopyDestination(resources.ranges);
				return bindings;
			}

			static void Record(const BuildBindings& a_bindings, const Frame& a_frame, org::PassRecordContext& a_recording)
			{
				const auto& resources = *a_frame.state->resources;
				const auto run = resources.runs.Find(a_recording.Run());
				if (!run || run->region == ~0u)
					return;
				auto& commands = a_recording.Commands();
				Barrier(commands);
				for (const auto& compaction : run->compactions) {
					rhi::AccelerationStructureCopyDesc copy{};
					copy.mode = rhi::RayTracingAccelerationStructureCopyMode::Compact;
					copy.destination = compaction.to;
					copy.source = compaction.from;
					commands.CopyAccelerationStructure(copy);
				}
				if (!run->builds.empty()) {
					std::vector<rhi::AccelerationStructureBuildDesc> builds(run->builds.size());
					std::vector<rhi::AccelerationStructureHandle> structures(run->builds.size());
					const auto scratch = a_recording.Resolve(a_bindings.scratch).GetHandle();
					for (std::size_t i = 0; i < builds.size(); ++i) {
						const auto& build = run->builds[i];
						builds[i].destination = build.structure;
						builds[i].inputs = BottomInputs({ run->geometries.data() + build.firstGeometry, build.geometryCount });
						builds[i].scratch = { scratch, build.scratchOffset, build.scratchBytes };
						structures[i] = build.structure;
					}
					commands.BuildAccelerationStructures(builds.data(), static_cast<std::uint32_t>(builds.size()));
					Barrier(commands);
					rhi::AccelerationStructurePropertiesDesc properties{};
					properties.accelerationStructures = { structures.data(), static_cast<std::uint32_t>(structures.size()) };
					properties.property = rhi::RayTracingAccelerationStructureProperty::CompactedSize;
					properties.destinationBuffer = { a_recording.Resolve(a_bindings.sizes).GetHandle(), 0, structures.size() * kSizeBytes };
					commands.WriteAccelerationStructureProperties(properties);
				}
				const auto upload = resources.addressUpload->GetAPIResource().GetHandle();
				const auto addresses = a_recording.Resolve(a_bindings.addresses).GetHandle();
				const std::uint64_t first = std::uint64_t(run->region) * kUploadRegionBytes;
				for (std::size_t i = 0; i < run->addressIndices.size(); ++i)
					commands.CopyBufferRegion(addresses, std::uint64_t(run->addressIndices[i]) * kAddressBytes, upload, first + i * kAddressBytes, kAddressBytes);
				const auto ranges = a_recording.Resolve(a_bindings.ranges).GetHandle();
				for (const auto& range : run->ranges)
					commands.CopyBufferRegion(ranges, std::uint64_t(range.to) * 4, upload, first + kUploadRangesAt + std::uint64_t(range.from) * 4, std::uint64_t(range.count) * 4);
				Barrier(commands);
			}
		};

		struct InstanceBindings
		{
			org::DeclaredViewToken rows, addresses, meshes, ranges, parts, instances, objects, frame;
		};

		class InstancePass final : public RunPass<InstancePass, InstanceBindings, false>
		{
		public:
			using RunPass::RunPass;
			InstanceBindings Declare(org::PassBuilder& a_builder)
			{
				a_builder.PreferQueue(org::QueueKind::Graphics);
				const auto& resources = *state->resources;
				InstanceBindings bindings{};
				bindings.rows = a_builder.ShaderResource(*resources.rows).View();
				bindings.addresses = a_builder.ShaderResource(resources.addresses).View();
				bindings.meshes = a_builder.ShaderResource(resources.meshes).View();
				bindings.ranges = a_builder.ShaderResource(resources.ranges).View();
				bindings.parts = a_builder.ShaderResource(resources.parts).View();
				// The states are the last frame's, which no pass of this frame writes before.
				if (state->fadeRoots)
					(void)a_builder.ShaderResource(*state->fadeRoots);
				bindings.objects = a_builder.UnorderedAccess(*resources.objects).View();
				bindings.instances = a_builder.UnorderedAccess(*resources.instances).View();
				bindings.frame = a_builder.UnorderedAccess(resources.frame).View();
				FrameValues::Get().DeclareReads(a_builder, FrameValues::kReadPlacements | FrameValues::kReadShading);
				return bindings;
			}

			static void Record(const InstanceBindings& a_bindings, const Frame& a_frame, org::PassRecordContext& a_recording)
			{
				const auto run = a_frame.state->resources->runs.Find(a_recording.Run());
				if (!run)
					return;
				InstanceConstants constants{ .rows = a_recording.Index(a_bindings.rows), .addresses = a_recording.Index(a_bindings.addresses), .placements = run->placementsIndex, .instances = a_recording.Index(a_bindings.instances), .frame = a_recording.Index(a_bindings.frame), .objectCount = run->objectCount, .stampOrSeeds = run->stamp, .begin = 1 };
				constants.meshes = a_recording.Index(a_bindings.meshes);
				constants.objectsOut = a_recording.Index(a_bindings.objects);
				constants.materialRows = run->materialRows;
				constants.animatedRows = run->animatedRows;
				constants.animatedCount = run->animatedCount;
				constants.topOrShading = run->topIndex;
				constants.objects = run->objectsIndex;
				constants.testFlags = run->testFlags;
				constants.fadeRoots = run->fadeRootsIndex;
				constants.fadeStates = run->fadeStatesIndex;
				constants.ranges = a_recording.Index(a_bindings.ranges);
				constants.parts = a_recording.Index(a_bindings.parts);
				std::copy_n(run->fadeEye.data(), 4, constants.fadeEye);
				std::copy_n(run->anchor.data(), 3, constants.anchor);
				std::copy_n(run->instanceAnchor.data(), 3, constants.instanceAnchor);
				// Consumers of the last run declare only the frame buffer, so this also orders their traces before the writes below, and the
				// frame's copy of the animated material rows before its reads.
				Barrier(a_recording.Commands());
				Draws::RecordDispatch(a_recording, *a_frame.state->instances, constants, 1);
				Barrier(a_recording.Commands());
				constants.begin = 0;
				constants.topOrShading = run->shadingIndex;
				constants.stampOrSeeds = run->fadeSeedsIndex;
				Draws::RecordDispatch(a_recording, *a_frame.state->instances, constants, (run->objectCount + kInstanceGroup - 1) / kInstanceGroup);
			}
		};

		struct TopBindings
		{
			org::ResourceBindingToken instances, scratch;
		};

		/**
		 * @brief Builds the top level structure anew each frame, from every object slot's instance. It declares the frame buffer as written
		 * too: that is all a consumer declares, so the graph orders it after this pass, and the barrier at the end covers the rest.
		 */
		class TopPass final : public RunPass<TopPass, TopBindings, false>
		{
		public:
			using RunPass::RunPass;
			TopBindings Declare(org::PassBuilder& a_builder)
			{
				a_builder.PreferQueue(org::QueueKind::Graphics);
				const auto& resources = *state->resources;
				TopBindings bindings{};
				bindings.instances = a_builder.AccelerationStructureBuildInput(*resources.instances).Resource();
				a_builder.AccelerationStructureRead(resources.buildPage);
				bindings.scratch = a_builder.AccelerationStructureBuildOutput(*resources.topScratch).Resource();
				a_builder.AccelerationStructureBuild(*resources.top);
				(void)a_builder.UnorderedAccess(resources.frame);
				return bindings;
			}

			static void Record(const TopBindings& a_bindings, const Frame& a_frame, org::PassRecordContext& a_recording)
			{
				const auto run = a_frame.state->resources->runs.Find(a_recording.Run());
				if (!run)
					return;
				rhi::RayTracingGeometryDesc geometry{};
				rhi::AccelerationStructureBuildDesc build{};
				build.destination = run->top;
				build.inputs = TopInputs(geometry, a_recording.Resolve(a_bindings.instances).GetHandle(), std::max(run->objectCount + run->grass.most + run->treeLod.most, 1u));
				build.scratch = { a_recording.Resolve(a_bindings.scratch).GetHandle(), 0, run->topScratchBytes };
				a_recording.Commands().BuildAccelerationStructures(&build, 1);
				Barrier(a_recording.Commands());
				run->recorded.store(true, std::memory_order_release);
			}
		};

		struct ReadbackBindings
		{
			org::ResourceBindingToken frame, sizes;
		};

		class ReadbackPass final : public RunPass<ReadbackPass, ReadbackBindings, true>
		{
		public:
			using RunPass::RunPass;
			ReadbackBindings Declare(org::PassBuilder& a_builder)
			{
				a_builder.PreferQueue(org::QueueKind::Graphics);
				return { a_builder.CopySource(state->resources->frame), a_builder.CopySource(state->resources->sizes) };
			}

			static void Record(const ReadbackBindings& a_bindings, const Frame& a_frame, org::PassRecordContext& a_recording)
			{
				const auto& resources = *a_frame.state->resources;
				const auto run = resources.runs.Find(a_recording.Run());
				if (!run || run->region == ~0u)
					return;
				resources.readback->RecordCopy(a_recording.Commands(), run->region, 0, a_recording.Resolve(a_bindings.frame).GetHandle(), 0, sizeof(FrameRow));
				if (!run->builds.empty())
					resources.readback->RecordCopy(a_recording.Commands(), run->region, sizeof(FrameRow), a_recording.Resolve(a_bindings.sizes).GetHandle(), 0,
						run->builds.size() * kSizeBytes);
			}
		};

		struct ResultsBindings
		{
			org::ResourceBindingToken results;
		};
		/** @brief Copies what a kind of the deform pass's measurements found: the buffer, its readback, its rows, and the run's region of the readback. */
		template <std::shared_ptr<org::Buffer> Resources::* kBuffer, std::shared_ptr<org::RunReadback> Resources::* kReadback, std::uint32_t kRows, std::uint32_t PoseRun::* kRegion>
		class ResultsPass final : public RunPass<ResultsPass<kBuffer, kReadback, kRows, kRegion>, ResultsBindings, false>
		{
			using Base = RunPass<ResultsPass, ResultsBindings, false>;

		public:
			using Base::Base;
			ResultsBindings Declare(org::PassBuilder& a_builder)
			{
				a_builder.PreferQueue(org::QueueKind::Graphics);
				return { a_builder.CopySource((*this->state->resources).*kBuffer) };
			}
			static bool SkipsAtExecution(const ResultsBindings&, const Frame& a_frame, const org::PassRecordContext& a_recording)
			{
				const auto* poses = PosesOf(a_frame, a_recording);
				return !poses || poses->*kRegion == ~0u;
			}
			static void Record(const ResultsBindings& a_bindings, const Frame& a_frame, org::PassRecordContext& a_recording)
			{
				if (const auto* poses = PosesOf(a_frame, a_recording); poses && poses->*kRegion != ~0u)
					((*a_frame.state->resources).*kReadback)->RecordCopy(a_recording.Commands(), poses->*kRegion, 0, a_recording.Resolve(a_bindings.results).GetHandle(), 0, std::uint64_t(kRows) * 4);
			}
		};
		using WeightsPass = ResultsPass<&Resources::weights, &Resources::weightsReadback, kWeightRows, &PoseRun::weightsRegion>;
		using PoseCheckPass = ResultsPass<&Resources::poseCheck, &Resources::poseCheckReadback, kPoseCheckRows, &PoseRun::checkRegion>;

		std::shared_ptr<const void> Setup(const Api::PassSetup& a_setup)
		{
			auto resources = ResourcesOf(a_setup.scene);
			if (!resources)
				return nullptr;
			auto state = std::make_shared<State>();
			state->resources = std::move(resources);
			state->instances = kInstanceProgram.Get();
			state->deform = kDeformProgram.Get();
			state->vertexStream = a_setup.scene.vertexStream;
			state->fadeRoots = Extensions::CullBindingBuffer(Api::CullBindingSlot::RootRows, a_setup.scene);
			return state;
		}

		template <class Pass>
		std::shared_ptr<org::RenderPass> Make(const Api::PassContext& a_context)
		{
			auto state = a_context.State<State>();
			return state ? std::make_shared<Pass>(std::move(state)) : nullptr;
		}

		template <class Pass>
		void RegisterPass(Api::InstallContext& a_context, std::string_view a_key, std::string_view a_name, Api::PassKind a_kind, bool (*a_present)() = &Wanted)
		{
			a_context.RegisterPass({ .key = a_key, .passName = a_name, .kind = a_kind, .make = &Make<Pass>, .setup = a_present() ? &Setup : nullptr, .cpuPipeline = true, .recordAtExecution = true, .gpuLate = true, .present = a_present });
		}
	}

	void RegisterPasses(Api::InstallContext& a_context)
	{
		Passes::RegisterPass<Passes::DeformPass>(a_context, "ray-scene.deform", "cs.dclf.ray-scene.deform", Api::PassKind::Compute);
		Passes::RegisterPass<Passes::RefitPass>(a_context, "ray-scene.refit", "cs.dclf.ray-scene.refit", Api::PassKind::Compute);
		Passes::RegisterPass<Passes::BuildPass>(a_context, "ray-scene.build", "cs.dclf.ray-scene.build", Api::PassKind::Compute);
		Passes::RegisterPass<Passes::InstancePass>(a_context, "ray-scene.instances", "cs.dclf.ray-scene.instances", Api::PassKind::Compute);
		Passes::RegisterPass<Passes::TopPass>(a_context, "ray-scene.top", "cs.dclf.ray-scene.top", Api::PassKind::Compute);
		Passes::RegisterPass<Passes::ReadbackPass>(a_context, "ray-scene.readback", "cs.dclf.ray-scene.readback", Api::PassKind::Copy);
		Passes::RegisterPass<Passes::WeightsPass>(a_context, "ray-scene.weights-readback", "cs.dclf.ray-scene.weights-readback", Api::PassKind::Copy);
		Passes::RegisterPass<Passes::PoseCheckPass>(a_context, "ray-scene.pose-check-readback", "cs.dclf.ray-scene.pose-check-readback", Api::PassKind::Copy, &Verifying);
	}
}
