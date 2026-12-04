#pragma once

#include "RenderGraph/Engine/ImageSpace/ChainSteps.h"
#include "RenderGraph/Engine/ImageSpace/Core.h"
#include "RenderGraph/Engine/ImageSpace/NativeSteps.h"
#include "RenderGraph/Engine/ImageSpace/StartSteps.h"
#include "RenderGraph/Engine/ImageSpace/Steps.h"
#include "RenderGraph/Engine/ImageSpace/WorldSteps.h"
#include "RenderGraph/Frame/Variables.h"
#include "RenderGraph/FrameAnchors.h"

#include <array>
#include <cstdint>
#include <vector>

namespace RenderGraph::Engine::ImageSpace
{
	// The menu and loading screen composites as CS passes, in graph mode. Included by ImageSpace.cpp after StartSteps.cpp.
	//
	// Outside the world chain the engine draws a few ImageSpace effects of its own:
	// - a menu's 3D scene runs the HDR effect and its tonemap into the framebuffer when its light scheme has an ImageSpace override,
	// - otherwise, and after a menu drawn into kMAIN, kMAIN is copied into the framebuffer,
	// - under a menu that freezes the world, the frozen frame (kMENUBG) is composited into the framebuffer,
	// - a menu's 3D scene with TAA marks its pixels in the TAA mask, runs TAA's UI form and copies the result into the framebuffer,
	// - the book menu copies its page texture into each kBOOK_TEXT target before Scaleform draws the page's text there.
	// - the local map runs ISLocalMap from kLOCAL_MAP_SWAP, which its batches drew, into kLOCAL_MAP, which the map menu's displays read.
	// Each is a step of the UI stage in every frame kind. The player's face tint at a load is a step of the start stage in a
	// world frame and of the UI stage in a loading screen. Hooks only stage the engine's constants, and the stage records at execution.

	/** @brief What the composites' registration is a function of. Their clients are declared on these variables (Frame/Declare.h). */
	struct MenuKey
	{
		Frame::Vars::Extent2D display{};
		std::uint32_t levels = 0, effects = 0, states = 0;
		friend bool operator==(const MenuKey&, const MenuKey&) = default;
	};

	/**
	* @brief The composites' build for a key. Part 0 is the menu client's steps. The frozen composite and the face tint are entry 0 of
	* parts 1 and 2, their own clients. Part 3 holds the book page copies.
	*/
	struct MenuBuild : StepBuild<MenuKey, 4>
	{
		std::uint32_t width = 0, height = 0, finalWidth = 0, finalHeight = 0, levels = 0;
	};

	struct MenuSteps
	{
		StepGroup<MenuBuild> group;
		// Inside a menu scene's end-of-frame call, not the world chain's.
		bool inEndOfFrame = false, inHdr = false;
		std::int32_t source = -1, final = -1;
		std::uint32_t lumLevel = 0;
		// Innermost last.
		struct EffectCall
		{
			std::uint32_t effect = 0;
			std::int32_t source = -1, destination = -1;
		};
		std::vector<EffectCall> calls;
		std::uint64_t lagged = 0;  // draws withheld before the UI stage's first build held the client
		// A snapshot bake's mask views while StageFaceTint stages it, in place of the effect's texture list.
		const std::array<ID3D11ShaderResourceView*, kMaxSlots>* bakedMasks = nullptr;
	};

	MenuSteps& Menu();

	/**
	* @brief Setup. The composites' clients, declared on their variables. The first revision registers them, so the build is
	* ready for the main menu.
	*/
	void DeclareMenuSteps();

	/** @brief The source a book page copy names in its key: a loaded texture, not an engine target. No engine target has this index. */
	inline constexpr std::int32_t kLoadedSource = 0x7e;

	/**
	* @brief Render thread, at each Begin. Wants the composites' programs once the engine has made their effects and blend states,
	* which it does after CS's setup. So they build while the game starts, and the first revision with the composites finds them
	* built. Once per new shape. Makes the specs only for their programs and keeps nothing.
	*/
	void WantMenuPrograms(const Frame::Vars::ImageSpaceShape& a_shape);

	bool MenuStepNow(std::size_t a_effect);

	/**
	* @brief Stages the step's constants, matched by effect and by a variant from the call's arguments and the luminance parity, in the
	* build the frame runs. A draw with no pass, or with no open stage holding the client, is a mismatch. Before the stage's first
	* build it is lag.
	*/
	bool TakeMenuStep(std::size_t a_effect, bool a_compute, std::array<std::uint32_t, 3> a_groups);

	bool StageMenuKey(const StepKey& a_key, bool a_known, std::size_t a_effect, bool a_compute, std::array<std::uint32_t, 3> a_groups, std::int32_t a_uiSource);

	struct MenuHdrGuard
	{
		MenuHdrGuard() : active(Menu().inEndOfFrame)
		{
			if (active) {
				Menu().inHdr = true;
				Menu().lumLevel = 0;
			}
		}
		~MenuHdrGuard()
		{
			if (active)
				Menu().inHdr = false;
		}
		bool active = false;
	};

	/** @brief RenderEffect's arguments, for the key of a copy outside the world chain. */
	struct MenuEffectCall
	{
		MenuEffectCall(std::uint32_t a_effect, std::int32_t a_source, std::int32_t a_destination) : active(IS().on && FrameAnchors::IsRenderOwner())
		{
			if (active)
				Menu().calls.push_back({ a_effect, a_source, a_destination });
		}
		~MenuEffectCall()
		{
			if (active && !Menu().calls.empty())
				Menu().calls.pop_back();
		}
		bool active = false;
	};
}
