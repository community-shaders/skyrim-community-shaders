#pragma once

namespace RenderGraph
{
	/** @brief Whether DXC stages carry source-level debug info, which makes them several times larger. Off outside developer mode and in
	*  release builds, unless CS_DCLF_SHADER_DEBUG says otherwise. Read once, so the store keys stay stable. */
	bool ShaderDebugInfo();
}
