#include "SceneRenderer/EngineAccess/Family/DrawHelpers.h"

#include "EnginePorts/Targets/EngineTargetSet.h"
#include "EnginePorts/Tripwire/Tripwire.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"

#include <rhi_helpers.h>

namespace SceneRenderer::Family
{
	ID3D11ShaderResourceView* ViewOf(const void* a_texture)
	{
		const auto* renderer = a_texture ? Engine::At<const std::byte*>(a_texture, 0x48) : nullptr;
		return renderer ? ::RenderGraph::Engine::Tripwire::Unwrap(Engine::At<ID3D11ShaderResourceView*>(renderer, 0x10)) : nullptr;
	}

	std::uint32_t TargetFormat(::RenderGraph::Engine::Targets::TargetRef a_target)
	{
		return static_cast<std::uint32_t>(rhi::helpers::ToRHI(::RenderGraph::Engine::Targets::ViewFormat(a_target)));
	}
}
