// DCLF's binding layout for OMS's stage reflection.

#include "Features/DrawcallLimitFix/Core/Gpu/Pipelines/SpirvReflection.h"

#include "Features/DrawcallLimitFix/Core/Gpu/Pipelines/DrawPipelines.h"
#include "Features/DrawcallLimitFix/Core/Gpu/Pipelines/DxilStages.h"
#include "Features/DrawcallLimitFix/Core/Gpu/Pipelines/ShaderPrograms.h"

#include <ankerl/unordered_dense.h>

#include <memory>
#include <shared_mutex>

namespace DCLF
{
	namespace
	{
		// DXIL reflection goes through DXC, which loads the whole module: about a millisecond a stage. The same pulled stages
		// serve many pipelines, so each module is read once a session.
		struct DxilReflections
		{
			std::shared_mutex lock;
			ankerl::unordered_dense::map<DxilStages::ModuleKey, std::shared_ptr<const org::services::ShaderReflection>, DxilStages::ModuleKeyHash> byModule;
		};

		DxilReflections& Reflections()
		{
			// Never destroyed, because pipeline builds may still run while the process tears down.
			static auto* reflections = new DxilReflections;
			return *reflections;
		}
	}

	bool SpirvReflection::Parse(std::span<const std::byte> a_module)
	{
		// DXIL keeps its HLSL registers. They are shifted as the SPIR-V builds shift them. The pass's push block is push
		// data; the draw's (kDrawPushBinding) is kept for the checks.
		org::services::DxilBindingLayout layout;
		layout.constantBufferShift = kBindingShiftB;
		layout.textureShift = kBindingShiftT;
		layout.samplerShift = kBindingShiftS;
		layout.unorderedShift = kBindingShiftU;
		layout.pushConstantRegister = kFramePushBinding;
		if (!org::services::IsDxil(a_module))
			return ShaderReflection::Parse(a_module, layout);

		auto& reflections = Reflections();
		const auto key = DxilStages::KeyOf(a_module);
		{
			std::shared_lock lock(reflections.lock);
			if (const auto found = reflections.byModule.find(key); found != reflections.byModule.end()) {
				static_cast<org::services::ShaderReflection&>(*this) = *found->second;
				return true;
			}
		}
		if (!ShaderReflection::Parse(a_module, layout))
			return false;
		auto kept = std::make_shared<const org::services::ShaderReflection>(static_cast<const org::services::ShaderReflection&>(*this));
		std::unique_lock lock(reflections.lock);
		reflections.byModule.try_emplace(key, std::move(kept));
		return true;
	}
}
