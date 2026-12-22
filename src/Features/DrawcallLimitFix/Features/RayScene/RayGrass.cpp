// Grass in the ray scene: a structure per grass mesh, and the pass that makes instances of the clusters around the eye.

// Main/Resources.h first, because volk must precede every Vulkan header.
#include "SceneRenderer/Render/Main/Resources.h"

#include "Features/DrawcallLimitFix/Features/RayScene/RayGrass.h"

#include "Features/DrawcallLimitFix/Features/Grass/GrassMirror.h"
#include "Features/DrawcallLimitFix/Features/Grass/GrassTables.h"
#include "Features/DrawcallLimitFix/Features/RayScene/RayScene.h"
#include "Features/DrawcallLimitFix/Features/RayScene/RayStructures.h"
#include "Features/GrassLighting.h"
#include "Globals.h"
#include "SceneRenderer/Extensions/Commits.h"
#include "SceneRenderer/Extensions/PassContext.h"
#include "SceneRenderer/Gpu/SetupPrograms.h"
#include "SceneRenderer/Settings/Switches.h"
#include "Snapshot/FrameCamera.h"

#include <Render/PassBuilders.h>
#include <RenderPasses/Base/TypedRenderGraphPass.h>

#include <algorithm>
#include <charconv>
#include <optional>
#include <string>
#include <utility>

namespace DCLF::Features::RayScene
{
	// A name of its own, because a unity build puts other files' anonymous namespaces beside this one.
	namespace GrassSet
	{
		constexpr std::uint32_t kGroup = 64;
		constexpr std::uint32_t kDefaultMost = 32768;

		Api::SwitchId radiusSwitch, mostSwitch;  // install

		std::uint32_t ValueOf(Api::SwitchId a_switch, std::uint32_t a_default)
		{
			const auto& value = SwitchValue(a_switch);
			std::uint32_t given = a_default;
			if (!value.empty())
				std::from_chars(value.data(), value.data() + value.size(), given);
			return given;
		}

		/** @brief RayGrassCS.hlsl's constants. */
		struct Constants
		{
			RenderGraph::BufferRef draw;
			std::uint32_t meshes = 0, instances = 0;
			std::uint32_t objects = 0, frame = 0, rings = 0, mode = 0;
			std::uint32_t first = 0, most = 0, buckets = 0;
			float complexThreshold = 0.0f;
			float anchor[3] = {};
			float radius = 0.0f;
			float eye[3] = {};
			std::uint32_t pad = 0;
		};
		static_assert(sizeof(Constants) == 80);
		enum Mode : std::uint32_t
		{
			kClear,  // the instances after the objects', the rings, and the buckets' rows
			kCount,  // the clusters of each ring
			kLimit,  // the rings that fit
			kPlace
		};

		const SetupPrograms::Compute kProgram{ "DCLF ray scene",
			[] { return ComputeProgram::Desc{ .source = "DrawcallLimitFix/Features/RayScene/RayGrassCS.hlsl", .constantWords = sizeof(Constants) / 4 }; }, [] { return Wanted() && GrassRadius() > 0.0f; } };

		struct State
		{
			std::shared_ptr<const Resources> resources;
			std::shared_ptr<const Grass::GrassTables> tables;
			std::shared_ptr<const ComputeProgram> program;
		};
		struct Frame
		{
			std::shared_ptr<const State> state;
		};
		struct Bindings
		{
			org::DeclaredViewToken meshes, instances, objects, frame, rings;
		};

		void Barrier(rhi::CommandList& a_commands)
		{
			const rhi::GlobalBarrier barrier = rhi::FullMemoryBarrier();
			a_commands.Barriers({ {}, {}, { &barrier, 1 } });
		}

		class GrassPass final : public org::TypedRenderGraphPass<GrassPass, Frame, Bindings>
		{
		public:
			static constexpr bool kRecordOnWorker = true;

			explicit GrassPass(std::shared_ptr<const State> a_state) :
				state(std::move(a_state)) {}

			Bindings Declare(org::PassBuilder& a_builder)
			{
				a_builder.PreferQueue(org::QueueKind::Graphics);
				const auto& resources = *state->resources;
				const auto& tables = *state->tables;
				// Read through the draw row's refs.
				(void)a_builder.ShaderResource(tables.draw);
				(void)a_builder.ShaderResource(*tables.instances);
				(void)a_builder.ShaderResource(*tables.owners);
				(void)a_builder.ShaderResource(*tables.shapes);
				(void)a_builder.ShaderResource(*tables.buckets);
				(void)a_builder.ShaderResource(*tables.meshes);
				Bindings bindings{};
				bindings.meshes = a_builder.ShaderResource(resources.grassMeshes).View();
				bindings.instances = a_builder.UnorderedAccess(*resources.instances).View();
				bindings.objects = a_builder.UnorderedAccess(*resources.objects).View();
				bindings.frame = a_builder.UnorderedAccess(resources.frame).View();
				bindings.rings = a_builder.UnorderedAccess(resources.grassRings).View();
				return bindings;
			}
			void Revision(std::vector<std::uint64_t>&) const {}
			Frame Prepare(const Bindings&, const org::PassPrepareContext&) const { return { state }; }
			static bool SkipsAtExecution(const Bindings&, const Frame& a_frame, const org::PassRecordContext& a_recording)
			{
				const auto run = a_frame.state->resources->runs.Find(a_recording.Run());
				return !run || !run->grass.most;
			}

			static void Record(const Bindings& a_bindings, const Frame& a_frame, org::PassRecordContext& a_recording)
			{
				const auto run = a_frame.state->resources->runs.Find(a_recording.Run());
				if (!run || !run->grass.most)
					return;
				const auto& grass = run->grass;
				Constants constants{ .draw = a_frame.state->tables->drawRef };
				constants.meshes = a_recording.Index(a_bindings.meshes);
				constants.instances = a_recording.Index(a_bindings.instances);
				constants.objects = a_recording.Index(a_bindings.objects);
				constants.frame = a_recording.Index(a_bindings.frame);
				constants.rings = a_recording.Index(a_bindings.rings);
				constants.first = run->objectCount;
				constants.most = grass.most;
				constants.buckets = grass.buckets;
				constants.complexThreshold = grass.complexThreshold;
				std::copy_n(run->instanceAnchor.data(), 3, constants.anchor);
				constants.radius = grass.radius;
				std::copy_n(grass.eye.data(), 3, constants.eye);
				const auto dispatch = [&](Mode a_mode, std::uint32_t a_threads) {
					Barrier(a_recording.Commands());
					constants.mode = a_mode;
					Draws::RecordDispatch(a_recording, *a_frame.state->program, constants, (a_threads + kGroup - 1) / kGroup);
				};
				dispatch(kClear, std::max({ grass.most, grass.buckets, kGrassRings }));
				if (!grass.instanceSlots)
					return;
				dispatch(kCount, grass.instanceSlots);
				dispatch(kLimit, 1);
				dispatch(kPlace, grass.instanceSlots);
			}

		private:
			std::shared_ptr<const State> state;
		};

		std::shared_ptr<const void> Setup(const Api::PassSetup& a_setup)
		{
			auto resources = ResourcesOf(a_setup.scene);
			auto tables = Grass::SharedTablesOf(a_setup.scene);
			if (!resources || !tables || !tables->drawRef)
				return nullptr;
			auto state = std::make_shared<State>();
			state->resources = std::move(resources);
			state->tables = std::move(tables);
			state->program = kProgram.Get();
			return state;
		}

		std::shared_ptr<org::RenderPass> Make(const Api::PassContext& a_context)
		{
			auto state = a_context.State<State>();
			return state ? std::make_shared<GrassPass>(std::move(state)) : nullptr;
		}
	}

	float GrassRadius() { return static_cast<float>(GrassSet::ValueOf(GrassSet::radiusSwitch, 0)); }
	std::uint32_t MostGrass() { return GrassRadius() > 0.0f ? GrassSet::ValueOf(GrassSet::mostSwitch, GrassSet::kDefaultMost) : 0; }

	void PlanGrass(MeshSet& a_meshes, const MeshSet::Planning& a_planning, std::uint32_t a_room)
	{
		const auto& mirror = Grass::RenderMirror();
		std::vector<std::optional<MeshSet::Source>> sources(std::min(mirror.MeshSlots(), a_meshes.MostMeshes()));
		for (std::uint32_t slot = 0; slot < sources.size(); ++slot)
			if (const auto* mesh = mirror.MeshIn(slot); mesh && mesh->resolved && !mesh->failed && mesh->vertexOwner && mesh->indexOwner)
				sources[slot] = { &mesh->vertexOwner, &mesh->indexOwner, mesh->row.vertexDesc, mesh->row.vertexStride, mesh->row.indexCount };
		a_meshes.Plan(a_planning, sources, a_planning.resources.grassMeshes);
		auto& grass = a_planning.run->grass;
		const auto eye = ::Snapshot::FrameCamera::DrawnEye();
		grass.most = std::min(MostGrass(), a_room);
		grass.buckets = std::min(mirror.BucketSlots(), a_room);
		grass.instanceSlots = mirror.InstanceSlots();
		grass.radius = GrassRadius();
		grass.eye = { eye.x, eye.y, eye.z };
		grass.complexThreshold = globals::features::grassLighting.loaded ? globals::features::grassLighting.settings.ComplexGrassThreshold : 0.0f;
	}

	void RegisterGrass(Api::InstallContext& a_context)
	{
		GrassSet::radiusSwitch = a_context.RegisterSwitch({ .name = "CS_DCLF_RAY_SCENE_GRASS", .kind = Api::SwitchKind::Feature, .description = "how far from the eye the ray scene has grass, in world units (default 0: nowhere)", .after = "CS_DCLF_RAY_SCENE_BUDGET_MB" });
		GrassSet::mostSwitch = a_context.RegisterSwitch({ .name = "CS_DCLF_RAY_SCENE_GRASS_MOST", .kind = Api::SwitchKind::Other, .description = "the most clusters of grass in the ray scene, the nearest first (default 32768)", .after = "CS_DCLF_RAY_SCENE_GRASS" });
		const auto present = [] { return Wanted() && GrassRadius() > 0.0f; };
		a_context.RegisterPass({ .key = "ray-scene.grass", .passName = "cs.dclf.ray-scene.grass", .kind = Api::PassKind::Compute, .make = &GrassSet::Make, .setup = present() ? &GrassSet::Setup : nullptr, .cpuPipeline = true, .recordAtExecution = true, .gpuLate = true, .present = present });
	}
}
