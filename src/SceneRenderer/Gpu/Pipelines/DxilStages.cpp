// DCLF's D3D12 pulled builds: the frame rewrite their compile applies, and the DXIL facts of their stages.
#include "SceneRenderer/Gpu/Pipelines/DxilStages.h"

#include "SceneRenderer/Gpu/Pipelines/DrawPipelines.h"
#include "SceneRenderer/Gpu/Pipelines/FrameSource.h"
#include "SceneRenderer/Gpu/Pipelines/ShaderPrograms.h"

#include <ORGModuleServices/ShaderCompiler.h>

#include <ankerl/unordered_dense.h>

#include <algorithm>
#include <cstring>
#include <format>
#include <memory>
#include <shared_mutex>
#include <string_view>

namespace SceneRenderer::DxilStages
{
	ModuleKey KeyOf(std::span<const std::byte> a_module)
	{
		ModuleKey key;
		key.hash = ankerl::unordered_dense::detail::wyhash::hash(a_module.data(), a_module.size());
		key.size = a_module.size();
		if (a_module.size() >= 4 + key.digest.size())
			std::memcpy(key.digest.data(), a_module.data() + 4, key.digest.size());
		return key;
	}

	FragmentFacts Fragment(std::span<const std::byte> a_dxil)
	{
		// A pipeline build asks for its pixel stages' facts several times, and the same stages serve many pipelines.
		struct Kept
		{
			std::shared_mutex lock;
			ankerl::unordered_dense::map<ModuleKey, FragmentFacts, ModuleKeyHash> byModule;
		};
		// Never destroyed, because pipeline builds may still run while the process tears down.
		static auto* kept = new Kept;
		const auto key = KeyOf(a_dxil);
		{
			std::shared_lock lock(kept->lock);
			if (const auto found = kept->byModule.find(key); found != kept->byModule.end())
				return found->second;
		}
		const auto facts = org::services::DxilFragment(a_dxil);
		std::unique_lock lock(kept->lock);
		kept->byModule.try_emplace(key, facts);
		return facts;
	}

	bool NeedsFrameSource(const org::services::ShaderCompileRequest& a_request)
	{
		return std::ranges::any_of(a_request.defines, [](const org::services::ShaderDefine& a_define) { return a_define.name == kFrameDefine; });
	}

	void AddFrameTransform(org::services::ShaderCompileRequest& a_request)
	{
		FrameSource::Options options;
		options.pixel = a_request.target.starts_with(L"ps");
		options.vertexBlocks = kFramePushVS;
		options.pixelBlocks = kFramePushPS;
		options.keepFirst = kDrawPushBinding;
		options.keepLast = kFramePushBinding;
		options.shadow = std::ranges::any_of(a_request.defines, [](const org::services::ShaderDefine& a_define) { return a_define.name == kShadowFrameDefine; });
		options.boundBlocks = true;

		auto transform = std::make_shared<org::services::ShaderSourceTransform>();
		// This plugin holds FrameSource::Rewrite, so a new build of it rewrites each source once more.
		static const std::string build = org::services::ModuleBuildIdentity(reinterpret_cast<const void*>(&AddFrameTransform));
		transform->identity = std::format("dclf-frame-source|{}|{}:{}:{}:{}:{}:{}:{}", build, options.pixel, options.vertexBlocks, options.pixelBlocks, options.keepFirst,
			options.keepLast, options.shadow, options.boundBlocks);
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
