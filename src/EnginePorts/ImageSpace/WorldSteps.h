#pragma once

#include "EnginePorts/ImageSpace/Core.h"
#include "EnginePorts/ImageSpace/NativeSteps.h"
#include "EnginePorts/ImageSpace/PostChain.h"
#include "EnginePorts/ImageSpace/Steps.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/Frame/Variables.h"

#include <array>
#include <cstdint>
#include <functional>
#include <optional>
#include <string_view>

namespace RenderGraph::Engine::ImageSpace
{
	/** @brief What the world steps' registration is a function of (StepGroup). */
	struct WorldKey
	{
		Frame::Vars::Extent2D size{};  // Frame::Vars::WorldSize
		std::uint32_t effects = 0, states = 0;
		std::uint32_t ssr = 0;  // Dynamic Cubemaps' EnabledSSR (kSsrPermutation)
		bool sao = false;       // ImageSpaceShape::sao
		bool saoHalf = false;   // ImageSpaceShape::saoHalf
		bool focus = false;     // HasFocusDistance
		friend bool operator==(const WorldKey&, const WorldKey&) = default;
	};

	/** @brief Part 0 is the scopes' client, part 1 the water blend's, whose rows follow the scopes'. */
	struct WorldBuild : StepBuild<WorldKey, 2>
	{
		std::uint32_t contrastLevel = 0;
	};

	struct WorldSteps
	{
		StepGroup<WorldBuild> group;
		OwnedTarget ssrMask, saoTemp, sao;
		/**
		* One texel: the depth of field's focus distance (kFocusLevel), which FocusDepthCS writes. It has its own target because the declared camera
		* depth has fewer mips.
		*/
		OwnedTarget focus;
		std::array<OwnedTarget, 2> saoHistory;
		// The scopes' state at this frame's Begin. Render owner.
		PostChain::WorldFields described{};
	};

	WorldSteps& World();

	/**
	* @brief 1 when the frame's normals target (WorldPass::NormalsTargetOf) is the swap, else 0. By the snapshot's frame counter, as the water mask's
	* normals target. The live counter moves with the game thread.
	*/
	std::uint16_t EngineNormalsParity();

	/**
	* @brief The engine target's description, with a UAV for a history's first clear. False while the engine has not made it. The extent is the
	* target's in a_in, a revision's values (by default the running build's). With none, the adopted version's.
	*/
	bool OwnedDescLike(std::int32_t a_like, D3D11_TEXTURE2D_DESC& a_desc, const Frame::Inputs* a_in = ProgramInputs());

	/** @brief OwnedDescLike while a_kept, else one texel of its format. */
	bool HistoryDescLike(std::int32_t a_like, bool a_kept, D3D11_TEXTURE2D_DESC& a_desc, const Frame::Inputs& a_in);

	/** @brief Fatal when it cannot be made. Render thread. */
	void MakeTransient(OwnedTarget& a_out, const D3D11_TEXTURE2D_DESC& a_desc, std::string_view a_name);

	/** @brief Like the engine target. */
	void MakeTransient(OwnedTarget& a_out, RE::RENDER_TARGET a_like, std::string_view a_name);

	/** @brief False when the engine has no target for the values. */
	using KeptDescFn = std::function<bool(const Frame::Inputs&, D3D11_TEXTURE2D_DESC&)>;

	/**
	* @brief Setup. A texture kept across frames: a change of a_dependencies is a new version of its slot, born zero on the revision lane. Its format
	* is the first description's. One texel while a_desc finds no target. Fatal when the engine target it is made like is missing.
	*/
	void DeclareKept(OwnedTarget& a_out, std::string_view a_name, Frame::Dependencies a_dependencies, KeptDescFn a_desc);

	void DeclareKept(OwnedTarget& a_out, RE::RENDER_TARGET a_like, std::string_view a_name);

	/** @brief Sets its extent in the registration being built. */
	void KeptExtentLike(OwnedTarget& a_target, std::int32_t a_like);

	/** @brief None until the engine has its ImageSpace manager. */
	template <class Values>
	std::optional<Frame::Vars::ImageSpaceShape> ReadyShape(const Values& a_values)
	{
		const auto shape = a_values.Get(Frame::Vars::EngineImageSpace());
		if (!IS().on || shape.effects == 0)
			return std::nullopt;
		return shape;
	}

	/** @brief Whether the engine's camera depth has kFocusLevel, by the display's longer side. Without it the depth of field reads no focus distance. */
	constexpr bool HasFocusDistance(const Frame::Vars::Extent2D& a_display)
	{
		return (a_display.width > a_display.height ? a_display.width : a_display.height) >= 1u << kFocusLevel;
	}

	/** @brief Setup. */
	void DeclareWorldSteps();

	/** @brief At Begin, after the frame's description: keeps the scopes' state it read. Render owner. */
	void NoteWorldBegin();

	/**
	* @brief Stages a world step in the build the frame runs. A step that the description at Begin has off, or that has no pass, is a mismatch.
	* Returns whether the pass was queued.
	*/
	bool StageWorldKey(const StepKey& a_key, std::size_t a_effect, const StepInput& a_input);
}
