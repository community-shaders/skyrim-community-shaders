#pragma once

#include "EnginePorts/ImageSpace/Core.h"
#include "EnginePorts/ImageSpace/NativeSteps.h"
#include "EnginePorts/ImageSpace/Steps.h"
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
		Frame::Vars::Extent2D size{};  // the world's screen targets' size (Frame::Vars::WorldSize)
		std::uint32_t saoLevels = 0, effects = 0, states = 0;
		std::uint32_t ssr = 0;  // Dynamic Cubemaps' EnabledSSR: the SSR raymarch's ENABLESSR permutation
		bool sao = false;       // the SAO's textures, its steps and the composites that read it (ImageSpaceShape::sao)
		bool focus = false;     // the engine's chain has kFocusLevel: the screen is at least 1024 wide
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
		/**
		* One texel: the depth of field's focus distance, which FocusDepthCS writes as the first texel of level kFocusLevel of the camera
		* depth's chain at the render size. Up to 2047 pixels wide that level is one texel over the whole screen, as at 1080p; on a wider
		* render it is the first of a few, as the engine reads it. It has its own target because the declared camera depth has fewer mips.
		*/
		OwnedTarget focus;
		std::array<OwnedTarget, 2> saoHistory;
		// The scopes' state at this frame's Begin, which its description read (WorldScopeRows). Render owner.
		Frame::WorldFields described{};
	};

	WorldSteps& World();

	/**
	* @brief 1 when the frame's normals target (WorldPass::NormalsTargetOf) is the swap, else 0. Native: by the snapshot's frame counter,
	* which the water mask's normals target came from. The live counter moves with the game thread, so on every other snapshot the
	* water blend would read the normals target the mask did not write.
	*/
	std::uint16_t EngineNormalsParity();

	/**
	* @brief Like the engine target, with a UAV for a history's first clear. False while the engine has not made it. The extent is the
	* target's shape in a_in, a revision's values (by default the one a step group build reads): the engine's texture is the adopted
	* version until that revision is adopted. With no values, the adopted version's.
	*/
	bool OwnedDescLike(std::int32_t a_like, D3D11_TEXTURE2D_DESC& a_desc, const Frame::Inputs* a_in = ProgramInputs());

	/** @brief OwnedDescLike a_like at a_in's values while a_kept, else one texel of its format. */
	bool HistoryDescLike(std::int32_t a_like, bool a_kept, D3D11_TEXTURE2D_DESC& a_desc, const Frame::Inputs& a_in);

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

	/**
	* @brief The levels the world's SAO draws for the engine's count a_engine: at most kSAO_CAMERAZ's mips. Native mode declares it with
	* Targets::kNativeCameraZLevels, since its size follows the render size.
	*/
	std::uint32_t WorldSaoLevels(std::uint32_t a_engine);

	/** @brief Setup. The kept SAO textures, and the scopes and water blend clients declared on their variables. */
	void DeclareWorldSteps();

	/** @brief Begin, after the frame's description: keeps the scopes' state it read, which the hooks check their draws against. Render owner. */
	void NoteWorldBegin();

	/**
	* @brief Stages a world step by its key in the build the frame runs (NativeWorld.cpp). A step the frame's description at
	* Begin has off, or that has no pass, is a mismatch.
	*/
	bool StageWorldKey(const StepKey& a_key, std::size_t a_effect, bool a_compute, std::array<std::uint32_t, 3> a_groups);
}
