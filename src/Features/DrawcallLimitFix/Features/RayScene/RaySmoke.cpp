// The smoke check: one quad's bottom level structure, a top level structure of three instances, and four rays with known results.
// It proves the device, the descriptor, the shader and the graph's declarations without the scene. Each asked run copies its
// inputs, builds both structures and traces again.

// Main/Resources.h first, because volk must precede every Vulkan header.
#include "SceneRenderer/Render/Main/Resources.h"

#include "Features/DrawcallLimitFix/Features/RayScene/RayScene.h"
#include "Features/DrawcallLimitFix/Features/RayScene/RayVerify.h"
#include "SceneRenderer/Extensions/PassContext.h"
#include "SceneRenderer/Extensions/SceneResources.h"
#include "SceneRenderer/Gpu/SetupPrograms.h"
#include "SceneRenderer/Settings/Switches.h"

#include "RenderGraph/Fatal.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "RenderGraph/ShaderBindings.h"

#include <OpenRenderGraph/Host/HostAccess.h>
#include <Render/PassBuilders.h>
#include <Render/RunReadback.h>
#include <Render/RunSlots.h>
#include <Render/Runtime/ResourceCleanupQueue.h>
#include <RenderPasses/Base/TypedRenderGraphPass.h>
#include <Resources/Buffers/Buffer.h>
#include <rhi.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstring>
#include <memory>
#include <utility>

namespace DCLF::Features::RayScene
{
	namespace
	{
		constexpr std::string_view kOwner = "DCLF ray scene";

		constexpr std::uint32_t kRays = 4, kRayWords = 8;
		constexpr std::uint32_t kResultWords = kRays * kRayWords + 1;  // and the run's stamp
		constexpr std::uint32_t kInstances = 3;
		constexpr std::uint32_t kFirstInstanceId = 100;
		constexpr float kRayDistance = 2.0f;  // from a ray's origin to the quads

		/** @brief RaySmokeCS.hlsl's constants. */
		struct SmokeConstants
		{
			ShaderBindings::Handle tlas, results;
			std::uint32_t stamp = 0;
			std::uint32_t padding = 0;
		};

		// Laid out as the scene's streams are: the position in a vertex's first 12 bytes, with a stride past it, and 16-bit indices.
		struct SmokeVertex
		{
			float position[4];
			float rest[4];
		};
		struct SmokeInputs
		{
			SmokeVertex vertices[4];
			std::uint16_t indices[6];
			std::uint16_t padding[26];
			rhi::PackedRayTracingInstanceDesc instances[kInstances];  // D3D12 wants them 16-byte aligned
		};
		static_assert(offsetof(SmokeInputs, instances) % 16 == 0);

		/** @brief What the GPU uses of the check. Freed through the cleanup queue, past the GPU's last use. */
		struct Structures
		{
			std::shared_ptr<org::Buffer> upload, inputs, blasStorage, tlasStorage, scratch, results;
			rhi::AccelerationStructurePtr blas, tlas;
			std::uint64_t blasScratchBytes = 0, tlasScratchBytes = 0;
		};

		struct Smoke
		{
			std::shared_ptr<const Structures> structures;
			std::shared_ptr<const ComputeProgram> program;
			org::OwnedDescriptorBinding tlasView;
			std::shared_ptr<org::RunReadback> readback;  // one region, since one run is out at a time
			org::RunSlots<std::uint32_t> runs;           // the stamp of a run that traces
			// Render thread, except retired: the last stamp whose execution the GPU is done with.
			std::uint32_t stamp = 0, out = 0;
			std::shared_ptr<std::atomic<std::uint32_t>> retired = std::make_shared<std::atomic<std::uint32_t>>(0u);
		};

		Api::SceneResourcesId resources;        // install
		Api::SwitchId flipSwitch;               // install
		std::uint32_t asked = 0, answered = 0;  // render thread

		const SetupPrograms::Compute kProgram{ kOwner, [] {
												  return ComputeProgram::Desc{ .source = "DrawcallLimitFix/Features/RayScene/RaySmokeCS.hlsl",
													  .constantWords = sizeof(SmokeConstants) / 4 };
											  },
			&Verifying };

		rhi::RayTracingGeometryDesc QuadOf(const Structures& a_structures)
		{
			const auto inputs = a_structures.inputs->GetAPIResource().GetHandle();
			rhi::RayTracingGeometryDesc geometry{};
			geometry.type = rhi::RayTracingGeometryType::Triangles;
			geometry.flags = rhi::RTGeometry_Opaque;
			geometry.triangles.vertexBuffer = { inputs, offsetof(SmokeInputs, vertices), sizeof(SmokeInputs::vertices) };
			geometry.triangles.vertexStride = sizeof(SmokeVertex);
			geometry.triangles.vertexFormat = rhi::Format::R32G32B32_Float;
			geometry.triangles.vertexCount = 4;
			geometry.triangles.indexBuffer = { inputs, offsetof(SmokeInputs, indices), sizeof(SmokeInputs::indices) };
			geometry.triangles.indexFormat = rhi::Format::R16_UInt;
			geometry.triangles.indexCount = 6;
			return geometry;
		}

		rhi::RayTracingGeometryDesc InstancesOf(const Structures& a_structures)
		{
			rhi::RayTracingGeometryDesc geometry{};
			geometry.type = rhi::RayTracingGeometryType::Instances;
			geometry.instances.instanceBuffer = { a_structures.inputs->GetAPIResource().GetHandle(), offsetof(SmokeInputs, instances), sizeof(SmokeInputs::instances) };
			geometry.instances.stride = sizeof(rhi::PackedRayTracingInstanceDesc);
			geometry.instances.count = kInstances;
			return geometry;
		}

		rhi::AccelerationStructureBuildInputs BuildOf(rhi::RayTracingAccelerationStructureType a_type, rhi::RayTracingGeometryDesc& a_geometry)
		{
			rhi::AccelerationStructureBuildInputs inputs{};
			inputs.type = a_type;
			inputs.flags = rhi::RTASBuild_PreferFastTrace;
			inputs.geometries = { &a_geometry, 1 };
			return inputs;
		}

		std::shared_ptr<org::Buffer> MakeBuffer(const char* a_name, std::uint64_t a_bytes, rhi::HeapType a_heap, bool a_written, bool a_structure = false)
		{
			auto buffer = org::Buffer::CreateSharedUnmaterialized(rhi::ContentLifetime::Persistent, a_heap, a_bytes, a_written);
			buffer->SetAllowAlias(false);
			buffer->SetAccelerationStructureStorage(a_structure);
			buffer->SetName(a_name);
			buffer->Materialize();
			return buffer;
		}

		/** @brief Storage for a_inputs' structure, the structure in it, and what its build needs as scratch. */
		std::shared_ptr<org::Buffer> MakeStructure(rhi::Device a_device, const char* a_name, const rhi::AccelerationStructureBuildInputs& a_inputs,
			rhi::AccelerationStructurePtr& a_structure, std::uint64_t& a_scratchBytes)
		{
			rhi::AccelerationStructurePrebuildInfo sizes{};
			if (!rhi::IsOk(a_device.GetAccelerationStructurePrebuildInfo(a_inputs, sizes)) || !sizes.resultDataMaxSizeInBytes)
				::RenderGraph::Fatal(kOwner, fmt::format("the device gave no sizes for {}", a_name));
			auto storage = MakeBuffer(a_name, sizes.resultDataMaxSizeInBytes, rhi::HeapType::DeviceLocal, true, true);
			rhi::AccelerationStructureDesc desc{};
			desc.type = a_inputs.type;
			desc.storage = storage->GetAPIResource().GetHandle();
			desc.sizeBytes = sizes.resultDataMaxSizeInBytes;
			desc.flags = a_inputs.flags;
			desc.debugName = a_name;
			if (!rhi::IsOk(a_device.CreateAccelerationStructure(desc, a_structure)))
				::RenderGraph::Fatal(kOwner, fmt::format("{} could not be made", a_name));
			a_scratchBytes = sizes.scratchDataSizeInBytes;
			return storage;
		}

		/** @brief The quad, clockwise as the rays see it, and its instances. */
		SmokeInputs InputsOf(std::uint64_t a_blasAddress)
		{
			SmokeInputs inputs{};
			constexpr std::array<std::array<float, 2>, 4> kCorners{ { { -1, -1 }, { -1, 1 }, { 1, 1 }, { 1, -1 } } };
			for (std::size_t i = 0; i < kCorners.size(); ++i)
				inputs.vertices[i] = { { kCorners[i][0], kCorners[i][1], 0.0f, 1.0f }, { 7.0f, 7.0f, 7.0f, 7.0f } };
			constexpr std::uint16_t kIndices[6]{ 0, 1, 2, 0, 2, 3 };
			std::memcpy(inputs.indices, kIndices, sizeof(kIndices));
			// The test switch puts the empty instance where the check expects the quad, which must fail the check.
			const std::uint32_t empty = SwitchEnabled(flipSwitch) ? 0u : 1u;
			for (std::uint32_t i = 0; i < kInstances; ++i) {
				rhi::RayTracingInstanceDesc instance{};
				// Half a turn about y shows the rays the last quad's back.
				const float facing = i == 2 ? -1.0f : 1.0f;
				const float transform[3][4]{ { facing, 0.0f, 0.0f, 10.0f * i }, { 0.0f, 1.0f, 0.0f, 0.0f }, { 0.0f, 0.0f, facing, 0.0f } };
				for (std::size_t row = 0; row < 3; ++row)
					for (std::size_t column = 0; column < 4; ++column)
						instance.transform[row][column] = transform[row][column];
				instance.instanceID = kFirstInstanceId + i;
				instance.instanceMask = 0xFF;
				inputs.instances[i] = rhi::PackRayTracingInstanceDesc(instance, i == empty ? 0ull : a_blasAddress);
			}
			return inputs;
		}

		std::shared_ptr<void> Setup(const Api::SceneResourcesSetup& a_setup)
		{
			auto device = a_setup.device;
			if (!Available(device))
				return nullptr;
			auto& host = ::RenderGraph::RequireGraphHost(kOwner);
			const auto cleanup = org::host::ResourceCleanup(host);
			if (!cleanup)
				::RenderGraph::Fatal(kOwner, "the render graph's host has no cleanup queue");
			auto structures = cleanup->Make<Structures>();
			structures->inputs = MakeBuffer("RayScene::SmokeInputs", sizeof(SmokeInputs), rhi::HeapType::DeviceLocal, false);
			structures->upload = MakeBuffer("RayScene::SmokeUpload", sizeof(SmokeInputs), rhi::HeapType::Upload, false);
			auto quad = QuadOf(*structures);
			structures->blasStorage = MakeStructure(device, "RayScene::SmokeBottomLevel", BuildOf(rhi::RayTracingAccelerationStructureType::BottomLevel, quad),
				structures->blas, structures->blasScratchBytes);
			auto instances = InstancesOf(*structures);
			structures->tlasStorage = MakeStructure(device, "RayScene::SmokeTopLevel", BuildOf(rhi::RayTracingAccelerationStructureType::TopLevel, instances),
				structures->tlas, structures->tlasScratchBytes);
			structures->scratch = MakeBuffer("RayScene::SmokeScratch", std::max({ structures->blasScratchBytes, structures->tlasScratchBytes, std::uint64_t(256) }),
				rhi::HeapType::DeviceLocal, true);
			structures->results = a_setup.StructuredBuffer(kResultWords, 4, "RayScene::SmokeResults", true);

			const auto inputs = InputsOf(device.GetAccelerationStructureDeviceAddress(structures->blas->GetHandle()));
			void* mapped = nullptr;
			structures->upload->GetAPIResource().Map(&mapped);
			if (!mapped)
				::RenderGraph::Fatal(kOwner, "the smoke check's upload buffer could not be mapped");
			std::memcpy(mapped, &inputs, sizeof(inputs));
			structures->upload->GetAPIResource().Unmap(0, sizeof(inputs));

			auto smoke = std::make_shared<Smoke>();
			smoke->program = kProgram.Get();
			rhi::SrvDesc view{};
			view.dimension = rhi::SrvDim::AccelerationStruct;
			// The union's other fields are not zeroed by its initialiser.
			view.accel = {};
			view.accel.accelerationStructure = structures->tlas->GetHandle();
			smoke->tlasView = ShaderBindings::CreateShaderResourceView(rhi::Resource{}, structures, view);
			smoke->readback = org::RunReadback::CreateRegions("RayScene::SmokeReadback", kResultWords * 4, 1, ::RenderGraph::FatalHandler(kOwner));
			smoke->structures = std::move(structures);
			logger::info("[RayScene] smoke check made: {} bytes of bottom level, {} of top level, {} of scratch", smoke->structures->blasStorage->GetSize(),
				smoke->structures->tlasStorage->GetSize(), smoke->structures->scratch->GetSize());
			return smoke;
		}

		void RegisterGraph(const Api::SceneResourcesGraph& a_graph)
		{
			const auto& structures = *a_graph.State<Smoke>().structures;
			for (const auto& buffer : { structures.upload, structures.inputs, structures.blasStorage, structures.tlasStorage, structures.scratch, structures.results })
				Draws::Register(a_graph.graph, org::ResourceIdentifier(buffer->GetName()), buffer);
		}

		struct Ray
		{
			bool hit = false;
			std::uint32_t instance = 0;
			bool front = false;
			float distance = 0.0f;
		};
		Ray RayOf(const std::uint32_t* a_words)
		{
			return { a_words[0] != 0, a_words[1], a_words[2] != 0, std::bit_cast<float>(a_words[3]) };
		}
		std::string Describe(const Ray& a_ray)
		{
			return a_ray.hit ? fmt::format("instance {} {} at {:.3f}", a_ray.instance, a_ray.front ? "front" : "back", a_ray.distance) : std::string("miss");
		}
		bool Hits(const Ray& a_ray, std::uint32_t a_instance, bool a_front)
		{
			return a_ray.hit && a_ray.instance == kFirstInstanceId + a_instance && a_ray.front == a_front && std::fabs(a_ray.distance - kRayDistance) < 1e-3f;
		}

		void Judge(const std::uint32_t* a_words)
		{
			std::array<Ray, kRays> culled, both;
			for (std::uint32_t r = 0; r < kRays; ++r) {
				culled[r] = RayOf(a_words + r * kRayWords);
				both[r] = RayOf(a_words + r * kRayWords + 4);
			}
			const bool pass = Hits(culled[0], 0, true) && Hits(both[0], 0, true) && !culled[1].hit && !both[1].hit && !culled[2].hit && Hits(both[2], 2, false) &&
			                  !culled[3].hit && !both[3].hit;
			const auto line = fmt::format("[RayScene] VERIFY {} smoke: the quad {}; the empty instance {}; the turned quad {} (culling off: {}); no instance {}", pass ? "PASS" : "FAIL",
				Describe(culled[0]), Describe(both[1]), Describe(culled[2]), Describe(both[2]), Describe(both[3]));
			if (pass)
				logger::info("{}", line);
			else
				logger::error("{}", line);
		}

		/** @brief Lives as long as a run's execution, and says when the GPU is done with it. */
		struct Retires
		{
			std::shared_ptr<std::atomic<std::uint32_t>> retired;
			std::uint32_t stamp = 0;
			~Retires() { retired->store(stamp, std::memory_order_release); }
		};

		void Commit(const Api::CommitContext& a_commit)
		{
			if (a_commit.kind != Api::CommitKind::Depth || answered == asked)
				return;
			auto* smoke = Extensions::SceneResourcesOf<Smoke>(a_commit.scene, resources);
			auto* host = RenderGraphRuntime::Get().Host();
			if (!host)
				return;
			if (!smoke) {
				logger::info("[RayScene] smoke check: not run, the ray scene is unavailable");
				answered = asked;
				return;
			}
			if (smoke->out) {
				if (smoke->retired->load(std::memory_order_acquire) != smoke->out)
					return;
				std::array<std::uint32_t, kResultWords> words{};
				smoke->readback->ReadRegion(0, [&](const std::byte* a_bytes) { std::memcpy(words.data(), a_bytes, sizeof(words)); });
				// Another stamp means that the run was let go without tracing, as when its epoch was withdrawn: ask again.
				const bool traced = words.back() == smoke->out;
				smoke->out = 0;
				if (traced) {
					Judge(words.data());
					answered = asked;
					return;
				}
			}
			smoke->out = ++smoke->stamp;
			smoke->runs.Store(org::host::CurrentRun(*host), std::make_shared<const std::uint32_t>(smoke->out));
			a_commit.executionOwners.push_back(std::make_shared<Retires>(smoke->retired, smoke->out));
		}

		struct Frame
		{
			std::shared_ptr<const Smoke> smoke;
		};

		/** @brief What the smoke passes share: their state, and that they record only in a run that traces. */
		template <class Pass, class Bindings>
		class SmokePass : public org::TypedRenderGraphPass<Pass, Frame, Bindings>
		{
		public:
			static constexpr bool kRecordOnWorker = true;

			explicit SmokePass(std::shared_ptr<const Smoke> a_smoke) :
				smoke(std::move(a_smoke)) {}
			void Revision(std::vector<std::uint64_t>&) const {}
			Frame Prepare(const Bindings&, const org::PassPrepareContext&) const { return { smoke }; }
			static bool SkipsAtExecution(const Bindings&, const Frame& a_frame, const org::PassRecordContext& a_recording)
			{
				return !a_frame.smoke->runs.Holds(a_recording.Run());
			}

		protected:
			std::shared_ptr<const Smoke> smoke;
		};

		struct NoBindings
		{};

		class InputsPass final : public SmokePass<InputsPass, NoBindings>
		{
		public:
			using SmokePass::SmokePass;
			NoBindings Declare(org::PassBuilder& a_builder)
			{
				a_builder.PreferQueue(org::QueueKind::Graphics);
				a_builder.CopySource(smoke->structures->upload);
				a_builder.CopyDestination(smoke->structures->inputs);
				return {};
			}
			static void Record(const NoBindings&, const Frame& a_frame, org::PassRecordContext& a_recording)
			{
				const auto& structures = *a_frame.smoke->structures;
				a_recording.Commands().CopyBufferRegion(structures.inputs->GetAPIResource().GetHandle(), 0, structures.upload->GetAPIResource().GetHandle(), 0, sizeof(SmokeInputs));
			}
		};

		void RecordBuild(org::PassRecordContext& a_recording, const Structures& a_structures, rhi::AccelerationStructureHandle a_structure,
			const rhi::AccelerationStructureBuildInputs& a_inputs, std::uint64_t a_scratchBytes)
		{
			rhi::AccelerationStructureBuildDesc build{};
			build.destination = a_structure;
			build.inputs = a_inputs;
			build.scratch = { a_structures.scratch->GetAPIResource().GetHandle(), 0, a_scratchBytes };
			a_recording.Commands().BuildAccelerationStructures(&build, 1);
		}

		class BottomLevelPass final : public SmokePass<BottomLevelPass, NoBindings>
		{
		public:
			using SmokePass::SmokePass;
			NoBindings Declare(org::PassBuilder& a_builder)
			{
				a_builder.PreferQueue(org::QueueKind::Graphics);
				a_builder.AccelerationStructureBuildInput(smoke->structures->inputs);
				a_builder.AccelerationStructureBuildOutput(smoke->structures->scratch);
				a_builder.AccelerationStructureBuild(smoke->structures->blasStorage);
				return {};
			}
			static void Record(const NoBindings&, const Frame& a_frame, org::PassRecordContext& a_recording)
			{
				const auto& structures = *a_frame.smoke->structures;
				auto quad = QuadOf(structures);
				RecordBuild(a_recording, structures, structures.blas->GetHandle(), BuildOf(rhi::RayTracingAccelerationStructureType::BottomLevel, quad), structures.blasScratchBytes);
			}
		};

		class TopLevelPass final : public SmokePass<TopLevelPass, NoBindings>
		{
		public:
			using SmokePass::SmokePass;
			NoBindings Declare(org::PassBuilder& a_builder)
			{
				a_builder.PreferQueue(org::QueueKind::Graphics);
				a_builder.AccelerationStructureBuildInput(smoke->structures->inputs);
				a_builder.AccelerationStructureRead(smoke->structures->blasStorage);
				a_builder.AccelerationStructureBuildOutput(smoke->structures->scratch);
				a_builder.AccelerationStructureBuild(smoke->structures->tlasStorage);
				return {};
			}
			static void Record(const NoBindings&, const Frame& a_frame, org::PassRecordContext& a_recording)
			{
				const auto& structures = *a_frame.smoke->structures;
				auto instances = InstancesOf(structures);
				RecordBuild(a_recording, structures, structures.tlas->GetHandle(), BuildOf(rhi::RayTracingAccelerationStructureType::TopLevel, instances), structures.tlasScratchBytes);
			}
		};

		struct TraceBindings
		{
			org::DeclaredViewToken results;
		};

		class TracePass final : public SmokePass<TracePass, TraceBindings>
		{
		public:
			using SmokePass::SmokePass;
			TraceBindings Declare(org::PassBuilder& a_builder)
			{
				a_builder.PreferQueue(org::QueueKind::Graphics);
				// A trace reads the bottom level structures too, though the shader names only the top level one.
				a_builder.AccelerationStructureRead(smoke->structures->tlasStorage);
				a_builder.AccelerationStructureRead(smoke->structures->blasStorage);
				return { a_builder.UnorderedAccess(smoke->structures->results).View() };
			}
			static void Record(const TraceBindings& a_bindings, const Frame& a_frame, org::PassRecordContext& a_recording)
			{
				const auto run = a_frame.smoke->runs.Find(a_recording.Run());
				if (!run)
					return;
				const SmokeConstants constants{ a_frame.smoke->tlasView.Index(), a_recording.Index(a_bindings.results), *run };
				Draws::RecordDispatch(a_recording, *a_frame.smoke->program, constants, 1);
			}
		};

		struct ReadbackBindings
		{
			org::ResourceBindingToken results;
		};

		class ReadbackPass final : public SmokePass<ReadbackPass, ReadbackBindings>
		{
		public:
			using SmokePass::SmokePass;
			ReadbackBindings Declare(org::PassBuilder& a_builder)
			{
				a_builder.PreferQueue(org::QueueKind::Graphics);
				return { a_builder.CopySource(smoke->structures->results) };
			}
			static void Record(const ReadbackBindings& a_bindings, const Frame& a_frame, org::PassRecordContext& a_recording)
			{
				a_frame.smoke->readback->RecordCopy(a_recording.Commands(), 0, 0, a_recording.Resolve(a_bindings.results).GetHandle(), 0, kResultWords * 4);
			}
		};

		std::shared_ptr<const void> PassSetup(const Api::PassSetup& a_setup)
		{
			return Extensions::SharedSceneResourcesOf<Smoke>(a_setup.scene, resources);
		}

		template <class Pass>
		std::shared_ptr<org::RenderPass> Make(const Api::PassContext& a_context)
		{
			return std::make_shared<Pass>(a_context.State<Smoke>());
		}

		template <class Pass>
		void RegisterPass(Api::InstallContext& a_context, std::string_view a_key, std::string_view a_name, Api::PassKind a_kind)
		{
			a_context.RegisterPass({ .key = a_key, .passName = a_name, .kind = a_kind, .make = &Make<Pass>, .setup = Verifying() ? &PassSetup : nullptr, .cpuPipeline = true, .recordAtExecution = true, .gpuLate = true, .present = &Verifying });
		}
	}

	void RegisterSmoke(Api::InstallContext& a_context)
	{
		flipSwitch = a_context.RegisterSwitch({ .name = "CS_DCLF_RAY_SCENE_TEST_SMOKE_FLIP", .kind = Api::SwitchKind::Test, .description = "1: the ray scene's smoke check gets its empty instance in the wrong place, so it must fail", .after = "CS_DCLF_RAY_SCENE_VERIFY" });
		RegisterPass<InputsPass>(a_context, "ray-scene.smoke-inputs", "cs.dclf.ray-scene.smoke-inputs", Api::PassKind::Copy);
		RegisterPass<BottomLevelPass>(a_context, "ray-scene.smoke-bottom", "cs.dclf.ray-scene.smoke-bottom", Api::PassKind::Compute);
		RegisterPass<TopLevelPass>(a_context, "ray-scene.smoke-top", "cs.dclf.ray-scene.smoke-top", Api::PassKind::Compute);
		RegisterPass<TracePass>(a_context, "ray-scene.smoke-trace", "cs.dclf.ray-scene.smoke-trace", Api::PassKind::Compute);
		RegisterPass<ReadbackPass>(a_context, "ray-scene.smoke-readback", "cs.dclf.ray-scene.smoke-readback", Api::PassKind::Copy);
		if (!Verifying())
			return;
		resources = a_context.RegisterSceneResources({ .name = "ray scene smoke check", .setup = &Setup, .registerGraph = &RegisterGraph });
		a_context.RegisterCommitHook({ .name = "ray scene smoke check", .commit = &Commit });
	}

	void AskSmoke() { ++asked; }
	bool SmokeAnswered() { return answered == asked; }
}
