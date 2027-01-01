#include "SceneRenderer/Gpu/Pipelines/DxilStages.h"

#include "SceneRenderer/Gpu/Pipelines/FrameSource.h"
#include "SceneRenderer/Gpu/Pipelines/ShaderPrograms.h"

#include <ORGModuleServices/ShaderCompiler.h>

namespace SceneRenderer::DxilStages
{
	bool NeedsFrameSource(const org::services::ShaderCompileRequest& a_request)
	{
		return std::ranges::any_of(a_request.defines, [](const org::services::ShaderDefine& a_define) { return a_define.name == kFrameDefine; });
	}

	void AddFrameTransform(org::services::ShaderCompileRequest& a_request)
	{
		FrameSource::Options options;
		const auto defined = [&](std::wstring_view a_name) {
			return std::ranges::any_of(a_request.defines, [&](const org::services::ShaderDefine& a_define) { return a_define.name == a_name; });
		};
		options.pixel = a_request.target.starts_with(L"ps") || defined(kFoliageLightDefine);
		options.shadow = defined(kShadowFrameDefine);

		auto transform = std::make_shared<org::services::ShaderSourceTransform>();
		// The identity of the build that holds FrameSource::Rewrite, so a new one rewrites each source once more.
		static const std::string build = org::services::ModuleBuildIdentity(reinterpret_cast<const void*>(&AddFrameTransform));
		transform->identity = std::format("dclf-frame-source|{}|{}:{}", build, options.pixel, options.shadow);
		transform->prologue = "#include \"Common/DCLFFrameRecord.hlsli\"\n";
		transform->rewrite = [options](std::string_view a_preprocessed) {
			org::services::ShaderTransformOutput output;
			auto rewritten = FrameSource::Rewrite(a_preprocessed, options);
			if (!rewritten.error.empty()) {
				output.diagnostics = "the D3D12 build's frame rewrite failed: " + rewritten.error;
				return output;
			}
			output.text = std::move(rewritten.source);
			output.succeeded = true;
			return output;
		};
		a_request.transform = std::move(transform);
	}
}
