// Ray scene feature registration: its switches, whether the device can hold it, and its test commands.

#include "Features/DrawcallLimitFix/Features/RayScene/RayScene.h"

#include "Features/DrawcallLimitFix/Features/RayScene/RayStructures.h"
#include "Features/DrawcallLimitFix/Features/RayScene/RayVerify.h"
#include "RenderGraph/Mode.h"
#include "SceneRenderer/Settings/Switches.h"
#include "Testing/Testing.h"

#include <rhi.h>
#include <rhi_feature_info.h>

#include <charconv>
#include <optional>
#include <string>

namespace DCLF::Features::RayScene
{
	namespace
	{
		Api::SwitchId wantedSwitch, verifySwitch, budgetSwitch;  // install

		/** @brief Why the device or the mode has no ray scene. Empty when it can have one. */
		std::string WhyUnavailable(rhi::Device a_device)
		{
			if (!::RenderGraph::Mode::Native())
				return fmt::format("it needs native Vulkan or native D3D12, and this session runs in {}", ::RenderGraph::Mode::Name(::RenderGraph::Mode::Current()));
			::RayTracingFeatureInfo info{};
			if (!rhi::IsOk(a_device.QueryFeatureInfo(&info.header)))
				return "the device reports no ray tracing support";
			std::string missing;
			const auto need = [&](bool a_has, std::string_view a_name) {
				if (!a_has)
					missing += fmt::format("{}{}", missing.empty() ? "" : ", ", a_name);
			};
			need(info.accelerationStructure, "acceleration structures");
			need(info.rayQuery, "ray queries");
			need(info.accelerationStructureCompaction, "acceleration structure compaction");
			need(info.accelerationStructureViews, "acceleration structures in the descriptor heap");
			return missing.empty() ? std::string() : fmt::format("the device has no {}", missing);
		}

		void RegisterTestCommands()
		{
			::Testing::RegisterFeatureCommand("rayscene", "verify", [](const std::string& a_arg, std::string& a_error) {
				if (a_arg != "smoke")
					return AskVerify(a_arg, a_error);
				AskSmoke();
				return true;
			});
			::Testing::RegisterFeatureCommand("rayscene", "census", [](const std::string&, std::string&) {
				AskCensus();
				return true;
			});
			::Testing::RegisterWait("rayscene", [] { return SmokeAnswered() && CensusAnswered() && VerifyAnswered(); });
		}

		void Install(Api::InstallContext& a_context)
		{
			wantedSwitch = a_context.RegisterSwitch({ .name = "CS_DCLF_RAY_SCENE", .kind = Api::SwitchKind::Feature, .description = "1: keep a ray tracing acceleration structure of the scene (native Vulkan and native D3D12)", .after = "CS_DCLF_VIEW_OCCLUSION" });
			budgetSwitch = a_context.RegisterSwitch({ .name = "CS_DCLF_RAY_SCENE_BUDGET_MB", .kind = Api::SwitchKind::Other, .description = "the most video memory the acceleration structures may take, in MiB (default 2048)", .after = "CS_DCLF_RAY_SCENE" });
			verifySwitch = a_context.RegisterSwitch({ .name = "CS_DCLF_RAY_SCENE_VERIFY", .kind = Api::SwitchKind::Diagnostic, .description = "1: with CS_DCLF_RAY_SCENE, make the ray scene's checks and test commands", .after = "CS_DCLF_RAY_SCENE_BUDGET_MB" });
			if (Wanted()) {
				a_context.RegisterFeatureObjectBit({ .bit = kFeatureFading, .applies = &FadesOnly });
				a_context.RegisterFeatureObjectBit({ .bit = kFeatureObjectLod, .applies = &IsObjectLodShape });
			}
			RegisterSmoke(a_context);
			RegisterGrass(a_context);
			RegisterTreeLod(a_context);
			RegisterStructures(a_context);
			RegisterPasses(a_context);
			RegisterAgreement(a_context);
			if (!Verifying())
				return;
			RegisterCensus(a_context);
			RegisterTestCommands();
		}
	}

	bool Wanted() { return SwitchEnabled(wantedSwitch); }
	bool Verifying() { return Wanted() && SwitchEnabled(verifySwitch); }

	std::uint64_t BudgetBytes()
	{
		const auto& value = SwitchValue(budgetSwitch);
		std::uint64_t megabytes = 2048;
		if (!value.empty()) {
			std::uint64_t given = 0;
			const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), given);
			if (error == std::errc{} && end == value.data() + value.size())
				megabytes = given;
		}
		return megabytes << 20;
	}

	bool Available(rhi::Device a_device)
	{
		static std::optional<bool> s_available;  // render thread
		if (!s_available) {
			const auto why = WhyUnavailable(a_device);
			s_available = why.empty();
			if (why.empty())
				logger::info("[RayScene] available, with a budget of {} MB", BudgetBytes() >> 20);
			else
				logger::warn("[RayScene] unavailable: {}", why);
		}
		return *s_available;
	}

	Api::Feature Feature()
	{
		return { "ray-scene", &Install };
	}
}
