#pragma once

#include "EnginePorts/ImageSpace/Core.h"
#include "EnginePorts/ImageSpace/MenuSteps.h"
#include "EnginePorts/ImageSpace/NativeSteps.h"
#include "EnginePorts/ImageSpace/StartSteps.h"
#include "EnginePorts/ImageSpace/Steps.h"
#include "EnginePorts/ImageSpace/WorldSteps.h"
#include "RenderGraph/Frame/Variables.h"

#include <array>
#include <cstdint>
#include <string_view>

namespace RenderGraph::Engine::ImageSpace
{
	/** @brief The blend states the steps use. */
	inline constexpr std::array<std::uint32_t, 5> kShapeBlends{ PackBlend(0, 0, 2, 0), PackBlend(5, 0, 2, 0), PackBlend(1, 0, 2, 0), PackBlend(0, 0, 1, 0),
		PackBlend(0, 0, 5, 0) };

	void WaterShapeNow(Frame::Vars::ImageSpaceShape& a_shape);

	/**
	* @brief Render owner. Writes the engine's shape as the EngineImageSpace variable. Called at each event that can change it. A change registers
	* the step clients again at the next revision.
	*/
	void RaiseShape(std::string_view a_writer);

	/** @brief bTAAWater, which the console can change at any time. */
	bool TaaWaterNow();

	/** @brief Whether the blurs draw after the tonemap (usesLDR), which only a console command changes. */
	bool LdrSlotsNow();

	/** @brief How many of kEffects the engine has made. It makes some late, and each one makes a pass possible. */
	std::uint32_t MadeEffects();

	/** @brief The game's setting. Frames draw SAO once a revision with it is adopted (SaoDraws). */
	bool SaoWanted();

	/** @brief Whether the game has the SAO at half size. Frames draw it so once a revision with it is adopted. */
	bool SaoHalfNow();

	Frame::Vars::ImageSpaceShape RaisedShape();

	/** @brief Setup. A missing engine target is fatal. */
	void DeclareSteps();

	/** @brief Reports an ImageSpace draw with no CS pass: fatal in development builds, logged once in release. */
	void NoPassDraw(const RE::BSImagespaceShader* a_shader, bool a_compute, std::string_view a_why);

	/** @brief The batch runs when the outermost scope ends. */
	void EnterScope();

	void LeaveScope();
}
