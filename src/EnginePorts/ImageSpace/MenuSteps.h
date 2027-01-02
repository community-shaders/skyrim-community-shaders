#pragma once

// The ImageSpace effects outside the world chain, each a step of the UI stage in every frame kind:
// - a menu's 3D scene runs the HDR effect into the framebuffer when its light scheme has an ImageSpace override, else kMAIN is copied there,
// - under a menu that freezes the world, the frozen frame (kMENUBG) is composited into the framebuffer,
// - the book menu copies its page texture into each kBOOK_TEXT target before Scaleform draws the text,
// - the local map runs ISLocalMap from kLOCAL_MAP_SWAP into kLOCAL_MAP.
// The framebuffer is the interface's target (Engine::UiTargets): HDR Display's UI texture while HDR is on. The frozen frame then draws nothing, as
// the HDR composite reads the scene texture, which still holds it. The player's face tint is a step of the pre-depth stage too.

#include "EnginePorts/ImageSpace/ChainSteps.h"
#include "EnginePorts/ImageSpace/Core.h"
#include "EnginePorts/ImageSpace/NativeSteps.h"
#include "EnginePorts/ImageSpace/StartSteps.h"
#include "EnginePorts/ImageSpace/Steps.h"
#include "EnginePorts/ImageSpace/WorldSteps.h"
#include "RenderGraph/Frame/Variables.h"
#include "RenderGraph/FrameAnchors.h"

#include <array>
#include <cstdint>
#include <vector>

namespace RenderGraph::Engine::ImageSpace
{
	/** @brief What the composites' registration is a function of (StepGroup). */
	struct MenuKey
	{
		Frame::Vars::Extent2D display{};
		std::uint32_t levels = 0, effects = 0, states = 0;
		bool hdr = false;  // the interface draws into HDR Display's UI texture
		friend bool operator==(const MenuKey&, const MenuKey&) = default;
	};

	/**
	* @brief Part 0 is the menu client's steps, part 1 the frozen composite, part 2 the face tint, part 3 the book page copies and part 4 the local
	* map's effect.
	*/
	using MenuBuild = StepBuild<MenuKey, 5>;

	struct MenuSteps
	{
		StepGroup<MenuBuild> group;
		std::uint64_t lagged = 0;  // draws withheld before the first build
	};

	MenuSteps& Menu();

	/** @brief Setup. The first revision registers the clients, for the main menu. */
	void DeclareMenuSteps();

	/** @brief The source in a book page copy's key: a loaded texture. No engine target has this index. */
	inline constexpr std::int32_t kLoadedSource = 0x7e;
	static_assert(RE::RENDER_TARGET::kTOTAL <= kLoadedSource);

	/**
	* @brief Render thread, at each Begin. Wants the composites' programs once the engine has made their effects and blend states, which is after
	* CS's setup. So the first revision with the composites finds them built. Once per new shape.
	*/
	void WantMenuPrograms(const Frame::Vars::ImageSpaceShape& a_shape);

	/** @brief RenderEffect with ISCopy, from an engine target or the loaded texture a_view (a_source is kLoadedSource). Returns as StageMenuKey. */
	bool StageMenuCopy(std::int32_t a_source, std::int32_t a_destination, ID3D11ShaderResourceView* a_view);

	/**
	* @brief Stages a menu's step. A step without a pass is a mismatch, or lag before the stage's first build.
	* @return False when it draws nothing yet and a later frame's call will: its build or its texture is still to come.
	*/
	bool StageMenuKey(const StepKey& a_key, const StepInput& a_input);
}
