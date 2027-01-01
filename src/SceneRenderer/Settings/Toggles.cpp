// The pipeline setting and the cull mode, with the switches that seed them.
#include "SceneRenderer/Settings/Toggles.h"

#include "SceneRenderer/Extensions/Views.h"
#include "SceneRenderer/Render/Direct/Direct.h"
#include "Utils/Switches.h"

#include <algorithm>

namespace SceneRenderer
{
	namespace
	{
		constexpr std::string_view kPipelineNames[] = { "auto", "gpu", "cpu" };

		// The fixed lists' names. A view set's list takes its set's name.
		constexpr std::string_view kCpuViewNames[] = { "main", "decal", "forward", "refraction", "sun", "spot", "point", "sky", "precipitation" };
		static_assert(std::size(kCpuViewNames) == static_cast<std::size_t>(Direct::ViewType::ViewSetFirst));
	}

	std::string_view PipelineName(Pipeline a_pipeline)
	{
		return kPipelineNames[static_cast<std::size_t>(a_pipeline)];
	}

	std::optional<Pipeline> PipelineOf(std::string_view a_name)
	{
		const auto found = std::ranges::find(kPipelineNames, a_name);
		return found != std::end(kPipelineNames) ? std::optional(static_cast<Pipeline>(found - std::begin(kPipelineNames))) : std::nullopt;
	}

	std::string_view CpuViewName(std::size_t a_view)
	{
		const auto type = static_cast<Direct::ViewType>(a_view);
		if (a_view < std::size(kCpuViewNames))
			return kCpuViewNames[a_view];
		if (Direct::IsViewSetType(type))
			return Extensions::ViewRegistered(Direct::SetOfViewType(type)) ? std::string_view(Extensions::ViewEntryOf(Direct::SetOfViewType(type)).shape.name) : std::string_view{};
		return a_view == static_cast<std::size_t>(Direct::ViewType::Water) ? "water" : std::string_view{};
	}

	CS::Setting<Pipeline>& PipelineSetting()
	{
		struct Bound
		{
			CS::Setting<Pipeline> value{ SeededPipeline() };
			Bound() { value.Bind(CS::SettingRegistry::Declare("DrawcallLimitFix.Pipeline")); }
		};
		static Bound bound;
		return bound.value;
	}

	Pipeline SeededPipeline()
	{
		static const Pipeline seeded = [] {
			const auto name = ::Switches::Value("CS_DCLF_PIPELINE");
			const auto pipeline = PipelineOf(name);
			if (!pipeline && !name.empty())
				logger::warn("[DCLF] CS_DCLF_PIPELINE={}: not a pipeline (auto, gpu, cpu); auto", name);
			return pipeline.value_or(Pipeline::Auto);
		}();
		return seeded;
	}

	CullMode ConfiguredCull()
	{
		static const CullMode mode = [] {
			const auto cull = ::Switches::Value("CS_DCLF_CULL");
			if (cull == "off")
				return CullMode::Off;
			if (cull == "frustum")
				return CullMode::Frustum;
			if (!cull.empty() && cull != "occlusion")
				logger::warn("[DCLF] CS_DCLF_CULL={}: not a cull mode (occlusion, frustum, off); the default", cull);
			return CullMode::Occlusion;
		}();
		return mode;
	}
}
