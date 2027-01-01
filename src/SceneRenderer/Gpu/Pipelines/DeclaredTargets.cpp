#include "SceneRenderer/Gpu/Pipelines/DeclaredTargets.h"
#include "Snapshot/EngineReads.h"

#include "Deferred.h"
#include "EnginePorts/Targets/EngineTargetSet.h"
#include "Globals.h"
#include "RenderGraph/Fatal.h"
#include "SceneRenderer/Gpu/Pipelines/DrawPipelines.h"

#include <d3d11.h>

namespace SceneRenderer::DeclaredTargets
{
	namespace
	{
		namespace Targets = RenderGraph::Engine::Targets;

		// The deferred pass's order: the engine's own two, then the G-buffer.
		constexpr std::array<RE::RENDER_TARGET, 8> kMainPassTargets{ RE::RENDER_TARGET::kMAIN, RE::RENDER_TARGET::kMOTION_VECTOR, NORMALROUGHNESS, ALBEDO, SPECULAR,
			REFLECTANCE, MASKS, MASKS2 };

		DXGI_FORMAT DepthFormat(std::uint32_t a_target)
		{
			return Targets::ViewFormat(Targets::Depth(a_target, Targets::View::Dsv));
		}
	}

	std::span<const std::uint32_t> MainPassTargets()
	{
		static constexpr auto kTargets = [] {
			std::array<std::uint32_t, kMainPassTargets.size()> targets{};
			for (std::size_t i = 0; i < targets.size(); ++i)
				targets[i] = static_cast<std::uint32_t>(kMainPassTargets[i]);
			return targets;
		}();
		return kTargets;
	}

	TargetFormats MainPass()
	{
		TargetFormats formats;
		for (std::uint32_t i = 0; i < kMainPassTargets.size(); ++i) {
			formats.colors[i] = Targets::ViewFormat(Targets::Colour(kMainPassTargets[i], Targets::View::Rtv));
			if (formats.colors[i] != DXGI_FORMAT_UNKNOWN)
				formats.colorCount = i + 1;
		}
		formats.depth = DepthFormat(RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN);
		return formats;
	}

	DXGI_FORMAT TaaMask()
	{
		return Targets::ViewFormat(Targets::Colour(RE::RENDER_TARGET::kTEMPORAL_AA_MASK, Targets::View::Rtv));
	}

	DXGI_FORMAT ShadowMap()
	{
		const auto format = DepthFormat(RE::RENDER_TARGETS_DEPTHSTENCIL::kSHADOWMAPS_ESRAM);
		return format != DXGI_FORMAT_UNKNOWN ? format : OcclusionMap();
	}

	DXGI_FORMAT OcclusionMap()
	{
		return DepthFormat(RE::RENDER_TARGETS_DEPTHSTENCIL::kPRECIPITATION_OCCLUSION_MAP);
	}

	void Init()
	{
		auto& pipelines = DrawPipelines::Get();
		const auto formats = MainPass();
		// All eight are bound, so a gap is a target the set does not know.
		for (std::uint32_t i = 0; i < kMainPassTargets.size(); ++i)
			if (formats.colors[i] == DXGI_FORMAT_UNKNOWN)
				::RenderGraph::Fatal("Drawcall Limit Fix", fmt::format("main pass target {} (render target {}) has no declared format", i,
															   static_cast<std::uint32_t>(kMainPassTargets[i])));
		const auto taaMask = TaaMask();
		if (taaMask == DXGI_FORMAT_UNKNOWN)
			::RenderGraph::Fatal("Drawcall Limit Fix", "the TAA mask, the forward pass's second target, has no declared format");
		pipelines.InitTargetFormats(formats, taaMask);
	}

	void InitShadows()
	{
		// The engine makes its Utility shader when the game's data loads, after CS's setup.
		auto* utility = CS_ENGINE_READ(Shaders, globals::game::utilityShader);
		if (!utility)
			::RenderGraph::Fatal("Drawcall Limit Fix", "the Utility shader is not loaded when the game's data has loaded");
		DrawPipelines::Get().InitShadowInputs(ShadowMap(), OcclusionMap(), *utility);
	}
}
