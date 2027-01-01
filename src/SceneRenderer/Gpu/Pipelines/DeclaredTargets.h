#pragma once

// The formats DCLF's pipelines are built for, read once at setup from the engine target set's declarations.

#include <dxgiformat.h>

namespace SceneRenderer
{
	struct TargetFormats;

	namespace DeclaredTargets
	{
		/** @brief In their order. */
		std::span<const std::uint32_t> MainPassTargets();

		/** @brief The deferred pass's eight targets, and kMAIN's depth view. */
		TargetFormats MainPass();

		DXGI_FORMAT TaaMask();

		/** @brief 16-bit, or 32-bit float with bUse16BitsDepthTarget off. */
		DXGI_FORMAT ShadowMap();

		/** @brief The precipitation map's: always 16-bit. */
		DXGI_FORMAT OcclusionMap();

		/** @brief Render thread, at CS's setup, after the target set is declared and Deferred made its targets. Fatal when a format is missing. */
		void Init();

		/** @brief Once the game's data has loaded: the shadow pipelines' inputs, from the engine's Utility shader. Fatal without it. */
		void InitShadows();
	}
}
