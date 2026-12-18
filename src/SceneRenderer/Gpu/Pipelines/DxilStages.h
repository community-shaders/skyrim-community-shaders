#pragma once

// DCLF's stages on D3D12: the pulled builds' frame rewrite, which OMS's compiler applies between its preprocess and compile,
// and OMS's DXIL reflection under DCLF's names. Uses the dxcompiler.dll the render graph's compiler loaded. Any thread.

#include <ORGModuleServices/ShaderReflection.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>

namespace org::services
{
	struct ShaderCompileRequest;
}

namespace SceneRenderer::DxilStages
{
	/** @brief Marks a D3D12 pulled build, whose source is preprocessed and rewritten before it compiles. */
	inline constexpr const wchar_t* kFrameDefine = L"DCLF_D3D12_FRAME";
	/** @brief Marks a D3D12 pulled Utility build, whose blocks come from the shadow view's push words. */
	inline constexpr const wchar_t* kShadowFrameDefine = L"DCLF_D3D12_SHADOW_FRAME";

	/** @brief Whether a_binary is a DXIL container. */
	using org::services::IsDxil;

	/** @brief A DXIL module by content: its hash, its size and the container's own digest (bytes 4-19). */
	struct ModuleKey
	{
		std::uint64_t hash = 0;
		std::uint64_t size = 0;
		std::array<std::byte, 16> digest{};
		bool operator==(const ModuleKey&) const = default;
	};

	struct ModuleKeyHash
	{
		using is_avalanching = void;
		std::uint64_t operator()(const ModuleKey& a_key) const noexcept { return a_key.hash; }
	};

	/** @brief a_module's key, for results kept per module for the session. */
	ModuleKey KeyOf(std::span<const std::byte> a_module);

	/**
	 * @brief A DXIL pixel stage's depth-related facts. A stage DXC cannot read is treated as deferring depth.
	 * DXC disassembles the whole module to find them, so each module's facts are kept for the session.
	 */
	using FragmentFacts = org::services::DxilFragmentFacts;
	FragmentFacts Fragment(std::span<const std::byte> a_dxil);

	/** @brief Whether a_request is a D3D12 pulled build. */
	bool NeedsFrameSource(const org::services::ShaderCompileRequest& a_request);

	/**
	 * @brief Makes a_request a D3D12 pulled build's compile: the compiler preprocesses its source with Common/DCLFFrameRecord.hlsli
	 * first and compiles what FrameSource rewrites, keeping the rewritten text in the shader store.
	 */
	void AddFrameTransform(org::services::ShaderCompileRequest& a_request);
}
