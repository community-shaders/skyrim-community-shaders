#pragma once

#include "RenderGraph/Engine/ImageSpace/Core.h"
#include "RenderGraph/Engine/ImageSpace/NativeSteps.h"
#include "RenderGraph/Engine/ImageSpace/Steps.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/Frame/PostChain.h"
#include "RenderGraph/Frame/Variables.h"

#include <array>
#include <cstdint>
#include <functional>
#include <optional>
#include <string_view>

namespace RenderGraph::Engine::ImageSpace
{
	/**
	* @brief What the world steps' registration is a function of. Their clients are declared on these variables (Frame/Declare.h),
	* so a change registers them again when a revision starts, and the revision switches the new builds in.
	*/
	struct WorldKey
	{
		Frame::Vars::Extent2D display{};
		std::uint32_t saoLevels = 0, effects = 0, states = 0;
		std::uint32_t ssr = 0;  // Dynamic Cubemaps' EnabledSSR: the SSR raymarch's ENABLESSR permutation
		friend bool operator==(const WorldKey&, const WorldKey&) = default;
	};

	/** @brief The world steps' build for a key. Part 0 is the scopes' client, part 1 the water blend's, whose rows follow the scopes'. */
	struct WorldBuild : StepBuild<WorldKey, 2>
	{
		std::uint32_t saoLevels = 0, contrastLevel = 0, width = 0, height = 0;
	};

	struct WorldSteps
	{
		StepGroup<WorldBuild> group;
		OwnedTarget ssrMask, saoTemp, sao;
		std::array<OwnedTarget, 2> saoHistory;
		WorldScope scope = WorldScope::None;
		std::uint32_t minifyLevel = 0;
		// The scopes' state at this frame's Begin, which its description read (WorldScopeRows). Render owner.
		Frame::WorldFields described{};
	};

	WorldSteps& World();

	/**
	* @brief gFrameCounter (525008 / 411489). Its parity picks the frame's normals target and water history. Native: the snapshot's, which
	* the water mask's normals target came from (EngineNormalsParity). The live counter moves with the game thread, so on every other
	* snapshot the water blend read the normals target the mask did not write, and the river vanished for a frame.
	*/
	std::uint32_t EngineFrameCounter();

	/** @brief 1 when the frame's normals target (WorldPass::NormalsTargetOf) is the swap, else 0. */
	std::uint16_t EngineNormalsParity();

	/**
	* @brief Like the engine target, with a UAV for a history's first clear. False while the engine has not made it. The extent is the
	* target's shape in a_in, a revision's values (by default the one a step group build reads): the engine's texture is the adopted
	* version until that revision is adopted. With no values, the adopted version's.
	*/
	bool OwnedDescLike(std::int32_t a_like, D3D11_TEXTURE2D_DESC& a_desc, const Frame::Inputs* a_in = ProgramInputs());

	/** @brief A registration's transient texture of a_desc. Fatal when it cannot be made. Render thread. */
	void MakeTransient(OwnedTarget& a_out, const D3D11_TEXTURE2D_DESC& a_desc, std::string_view a_name);

	/** @brief A transient texture like the engine target. Fatal when the target or the texture is missing. */
	void MakeTransient(OwnedTarget& a_out, RE::RENDER_TARGET a_like, std::string_view a_name);

	/** @brief A kept texture's description at a revision's values. False when the engine has no target for them. */
	using KeptDescFn = std::function<bool(const Frame::Inputs&, D3D11_TEXTURE2D_DESC&)>;

	/**
	* @brief Setup. A texture kept across frames, declared on a_dependencies with a_desc, so a new size is a new version of its slot.
	* Every version, the first too, is born zero on the revision lane. Its format is the first description's. One texel while a_desc finds no target.
	* Fatal when the engine target it is made like is missing.
	*/
	void DeclareKept(OwnedTarget& a_out, std::string_view a_name, Frame::Dependencies a_dependencies, KeptDescFn a_desc);

	/** @brief Setup. A kept texture like an engine target. The engine makes its targets once a session (Q4), with the display size. */
	void DeclareKept(OwnedTarget& a_out, RE::RENDER_TARGET a_like, std::string_view a_name);

	/** @brief A kept texture like an engine target: its extent in the registration being built. */
	void KeptExtentLike(OwnedTarget& a_target, std::int32_t a_like);

	/** @brief The covered effects and blend states the engine has made. Steps register once it has its ImageSpace manager. */
	template <class Values>
	std::optional<Frame::Vars::ImageSpaceShape> ReadyShape(const Values& a_values)
	{
		const auto shape = a_values.Get(Frame::Vars::EngineImageSpace());
		if (!IS().on || shape.effects == 0)
			return std::nullopt;
		return shape;
	}

	/** @brief The SAO level count (528105 / 415050). The minify loop draws levels 1 to count - 1. */
	std::uint32_t EngineSaoLevels();

	/** @brief Setup. The kept SAO textures, and the scopes and water blend clients declared on their variables. */
	void DeclareWorldSteps();

	/** @brief Begin, after the frame's description: keeps the scopes' state it read, which the hooks check their draws against. Render owner. */
	void NoteWorldBegin();

	/** @brief None means the draw goes the main client's way. */
	WorldScope WorldStepScope();

	/**
	* @brief Stages a world step by its key in the build the frame runs: the engine's draw (TakeWorldStep) or a native step
	* (NativeWorld.cpp). A step the frame's description at Begin has off, or that has no pass, is a mismatch.
	*/
	bool StageWorldKey(const StepKey& a_key, std::size_t a_effect, bool a_compute, std::array<std::uint32_t, 3> a_groups);

	/**
	* @brief Matches the draw to its pass by scope, effect and the variant the engine picked, in the build the frame runs, then stages
	* its constants. A draw the frame's description at Begin has off, or that has no pass, is a mismatch.
	*/
	bool TakeWorldStep(WorldScope a_scope, std::size_t a_effect, bool a_compute, std::array<std::uint32_t, 3> a_groups);

	/** @brief Entering sets the scope. Leaving stages its draws. */
	struct WorldScopeGuard
	{
		explicit WorldScopeGuard(WorldScope a_scope)
		{
			auto& world = World();
			previous = world.scope;
			world.scope = a_scope;
			if (a_scope == WorldScope::Ssao)
				world.minifyLevel = 0;
		}
		~WorldScopeGuard() { World().scope = previous; }
		WorldScope previous = WorldScope::None;
	};
}
