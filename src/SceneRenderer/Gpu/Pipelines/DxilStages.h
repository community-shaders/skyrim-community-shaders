#pragma once

// The pulled builds' frame rewrite on D3D12. Any thread.

namespace org::services
{
	struct ShaderCompileRequest;
}

namespace SceneRenderer::DxilStages
{
	/** @brief Marks a D3D12 pulled build, which is preprocessed and rewritten before it compiles. */
	inline constexpr const wchar_t* kFrameDefine = L"DCLF_D3D12_FRAME";
	/** @brief The same for Utility, whose blocks come from the shadow view's push words. */
	inline constexpr const wchar_t* kShadowFrameDefine = L"DCLF_D3D12_SHADOW_FRAME";
	// Lighting's pixel stage as a compute stage (FoliageVisibility.h): it reads the pixel stage's blocks.
	inline constexpr const wchar_t* kFoliageLightDefine = L"DCLF_FOLIAGE_LIGHT";

	bool NeedsFrameSource(const org::services::ShaderCompileRequest& a_request);

	/** @brief Has a D3D12 pulled build's source preprocessed with Common/DCLFFrameRecord.hlsli and rewritten by FrameSource. */
	void AddFrameTransform(org::services::ShaderCompileRequest& a_request);
}
