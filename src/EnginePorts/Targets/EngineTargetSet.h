#pragma once

#include "EnginePorts/Targets/TargetRef.h"
#include "RenderGraph/FrameAnchors.h"

#include <d3d11.h>

#include <string>
#include <string_view>

/**
 * @brief CS owns the engine's render targets.
 *
 * Each engine target is a declared, versioned texture. The engine's fields hold tripwire handles that live for the session. A window resize
 * raises new shapes (Resize), the revision lane makes the new versions, and at adoption the set points the handles at them and writes the
 * engine's size state. So a slot, a field handle and an Identify answer never change.
 *
 * An unbacked target is a handle with nothing behind it. Any GPU use of one is fatal in development builds. A mip view of a backed target is
 * named by its source (TargetRef::mip).
 *
 * Render thread unless a function says otherwise.
 */
namespace RenderGraph::Engine::Targets
{
	/**
	 * @brief Once, inside Engine::Setup, after the first BSShaderRenderTargets::Create and before any feature reads a target: declares every target from
	 * the recorded shapes and the plans, and replaces the engine's first objects with the field handles. Fatal on any failure.
	 */
	void DeclareSet();

	/** @brief Whether DeclareSet ran. Any thread. */
	bool SetDeclared();

	/**
	 * @brief The declared texture's slot, stable for the session. Empty for an unbacked target, which is a recipe mismatch (fatal in development
	 * builds). A mip view target gives its source's slot. The view and slice of a_target are ignored.
	 */
	FrameAnchors::Texture Slot(TargetRef a_target);

	/**
	 * @brief The scene's colour after the upscale, at the display size, which everything after it reads and draws (the post chain's HDR part and later,
	 * menus, Scaleform). Empty before the set is declared.
	 */
	FrameAnchors::Texture DisplayColour();

	/** @brief DisplayColour's depth. */
	FrameAnchors::Texture DisplayDepth();

	/** @brief DisplayColour's D3D11 handle, which follows its versions, for the SDK upscalers' calls. Null before the set is declared. */
	ID3D11Texture2D* DisplayColourTexture();

	/** @brief For a pass after the upscale: DisplayColour for kMAIN, DisplayDepth for the main depth, empty for any other target. */
	FrameAnchors::Texture DisplayTwinOf(TargetRef a_target);

	/**
	 * @brief The local map's own depth and stencil at kLOCAL_MAP_SWAP's size, since a map can be drawn in a world frame whose main depth is still read.
	 * It has memory only while the local map does (MemoryDemand).
	 */
	FrameAnchors::Texture LocalMapDepth();

	/** @brief kFRAMEBUFFER's slot: the scene back buffer, which present copies into the swap chain. */
	FrameAnchors::Texture FramebufferSlot();

	/** @brief The swap chain's format without sRGB. UNKNOWN before DeclareSet. Any thread. */
	DXGI_FORMAT FramebufferFormat();

	/** @brief The adopted description of a 2D target. It changes only at adoption. Zeroed for an unknown target. */
	D3D11_TEXTURE2D_DESC Desc(TargetRef a_target);

	/** @brief Zeroed for an unknown target. */
	Shape AdoptedShape(TargetRef a_target);

	/** @brief The format of the view a_target.view names, or the texture's for View::Texture. UNKNOWN for an unknown target. */
	DXGI_FORMAT ViewFormat(TargetRef a_target);

	/** @brief Whether the target has no memory this session. Any thread after DeclareSet. */
	bool Unbacked(TargetRef a_target);

	/** @brief "" for a backed target. Any thread after DeclareSet. */
	std::string_view UnbackedReason(TargetRef a_target);

	/** @brief The declaration's name, such as "Engine::kMAIN Copy" or "Engine::Depth::kMAIN". */
	std::string Name(TargetRef a_target);
}
