#include "SceneRenderer/Render/Main/Resources.h"

#include "Features/DrawcallLimitFix/Features/RayScene/RayGrass.h"

#include "Features/DrawcallLimitFix/Features/Grass/GrassMirror.h"
#include "Features/DrawcallLimitFix/Features/Grass/GrassTables.h"
#include "Features/DrawcallLimitFix/Features/RayScene/RayPass.h"
#include "Features/DrawcallLimitFix/Features/RayScene/RayScene.h"
#include "Features/GrassLighting.h"
#include "Globals.h"
#include "SceneRenderer/Extensions/Commits.h"
#include "SceneRenderer/Gpu/SetupPrograms.h"
#include "Snapshot/FrameCamera.h"
#include "Utils/Switches.h"

#include <algorithm>
#include <string>
#include <utility>

namespace DCLF::Features::RayScene
{
	namespace GrassSet
	{
		constexpr std::uint32_t kGroup = 64;
		constexpr std::uint32_t kDefaultMost = 32768;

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
			std::uint32_t addresses = 0;
		};
		static_assert(sizeof(Constants) == 80);
		enum Mode : std::uint32_t
		{
			kClear,  // the instances after the objects', the rings, and the buckets' rows
			kCount,  // the clusters of each ring
			kLimit,  // the rings that fit
			kPlace
		};

		bool Present() { return Wanted() && GrassRadius() > 0.0f; }

		const SetupPrograms::Compute kProgram{ "DCLF ray scene",
			[] { return ComputeProgram::Desc{ .source = "DrawcallLimitFix/Features/RayScene/RayGrassCS.hlsl", .constantWords = sizeof(Constants) / 4 }; }, &Present };

		struct State
		{
			std::shared_ptr<const Resources> resources;
			std::shared_ptr<const Grass::GrassTables> tables;
			std::shared_ptr<const ComputeProgram> program;
		};
		struct Bindings
		{
			org::DeclaredViewToken meshes, addresses, instances, objects, frame, rings;
		};

		class GrassPass final : public RunPass<GrassPass, State, Bindings>
		{
		public:
			using RunPass::RunPass;
			Bindings Declare(org::PassBuilder& a_builder)
			{
				a_builder.PreferQueue(org::QueueKind::Graphics);
				const auto& resources = *state->resources;
				const auto& tables = *state->tables;
				(void)a_builder.ShaderResource(tables.draw);
				(void)a_builder.ShaderResource(*tables.instances);
				(void)a_builder.ShaderResource(*tables.owners);
				(void)a_builder.ShaderResource(*tables.shapes);
				(void)a_builder.ShaderResource(tables.buckets);
				(void)a_builder.ShaderResource(*tables.meshes);
				Bindings bindings{};
				bindings.meshes = a_builder.ShaderResource(resources.meshes).View();
				bindings.addresses = a_builder.ShaderResource(resources.addresses).View();
				bindings.instances = a_builder.UnorderedAccess(*resources.instances).View();
				bindings.objects = a_builder.UnorderedAccess(*resources.objects).View();
				bindings.frame = a_builder.UnorderedAccess(resources.frame).View();
				bindings.rings = a_builder.UnorderedAccess(resources.grassRings).View();
				return bindings;
			}
			static bool SkipsAtExecution(const Bindings&, const RunFrame<State>& a_frame, const org::PassRecordContext& a_recording)
			{
				const auto run = a_frame.state->resources->runs.Find(a_recording.Run());
				return !run || !run->grass.most;
			}

			static void Record(const Bindings& a_bindings, const RunFrame<State>& a_frame, org::PassRecordContext& a_recording)
			{
				const auto run = a_frame.state->resources->runs.Find(a_recording.Run());
				if (!run || !run->grass.most)
					return;
				const auto& grass = run->grass;
				Constants constants{ .draw = a_frame.state->tables->drawRef };
				constants.meshes = a_recording.Index(a_bindings.meshes);
				constants.addresses = a_recording.Index(a_bindings.addresses);
				constants.instances = a_recording.Index(a_bindings.instances);
				constants.objects = a_recording.Index(a_bindings.objects);
				constants.frame = a_recording.Index(a_bindings.frame);
				constants.rings = a_recording.Index(a_bindings.rings);
				constants.first = run->objectCount;
				constants.most = grass.most;
				constants.buckets = grass.buckets;
				constants.complexThreshold = grass.complexThreshold;
				std::copy_n(run->anchor.data(), 3, constants.anchor);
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
		};

		std::shared_ptr<const void> Setup(const Api::PassSetup& a_setup)
		{
			auto resources = ResourcesOf(a_setup.scene);
			auto tables = Grass::SharedTablesOf(a_setup.scene);
			if (!resources || !tables || !tables->drawRef)
				return nullptr;
			return std::make_shared<State>(State{ std::move(resources), std::move(tables), kProgram.Get() });
		}
	}

	float GrassRadius()
	{
		static const auto radius = static_cast<float>(::Switches::Number("CS_DCLF_RAY_SCENE_GRASS"));
		return radius;
	}

	std::uint32_t MostGrass()
	{
		static const auto most = static_cast<std::uint32_t>(::Switches::Number("CS_DCLF_RAY_SCENE_GRASS_MOST", GrassSet::kDefaultMost));
		return GrassRadius() > 0.0f ? most : 0;
	}

	GrassRun PlanGrass(std::uint32_t a_room)
	{
		const auto& mirror = Grass::RenderMirror();
		const auto eye = ::Snapshot::FrameCamera::DrawnEye();
		return { .most = std::min(MostGrass(), a_room), .instanceSlots = mirror.InstanceSlots(), .buckets = std::min(mirror.BucketSlots(), a_room), .radius = GrassRadius(), .eye = { eye.x, eye.y, eye.z }, .complexThreshold = globals::features::grassLighting.loaded ? globals::features::grassLighting.settings.ComplexGrassThreshold : 0.0f };
	}

	MeshSource GrassMesh(std::uint32_t a_slot) { return MeshSourceOf(Grass::RenderMirror().MeshIn(a_slot)); }

	void RegisterGrass(Api::InstallContext& a_context)
	{
		RegisterRunPass<GrassSet::GrassPass, GrassSet::State>(a_context, "ray-scene.grass", "cs.dclf.ray-scene.grass", Api::PassKind::Compute, &GrassSet::Setup, &GrassSet::Present);
	}
}
