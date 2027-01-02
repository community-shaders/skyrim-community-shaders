#pragma once

#include "EnginePorts/Constants/EngineConstants.h"
#include "EnginePorts/ImageSpace/Core.h"
#include "EnginePorts/ImageSpace/ImageSpace.h"
#include "Globals.h"
#include "State.h"

#include <array>
#include <cstdint>
#include <functional>
#include <utility>

namespace RenderGraph::Engine::ImageSpace
{
	/** @brief Builds a step's rows and quad. The engine's Render does not run. */
	namespace NativeSteps
	{
		using Rows = StepRows;

		/** @brief A draw of one of the engine's quads. */
		struct Sprite
		{
			Rows vertex;
			const void* shape = nullptr;  // BSGraphics::TriShape
			std::uint32_t triangles = 0;
			ID3D11ShaderResourceView* view = nullptr;  // a loaded texture, unwrapped
		};

		/** @brief Its table places the param's rows. */
		const RE::BSGraphics::PixelShader* PixelShaderOf(const RE::BSImagespaceShader& a_shader);

		/** @brief BuildRows from the param's +0x40 group: a_rows float4 rows at a_constants. Any thread: it and BuildRows only write a_out. */
		const char* BuildRowsFrom(const RE::BSImagespaceShader& a_shader, const float* a_constants, std::uint32_t a_rows, Rows& a_out);

		/**
		* @brief The rows the generic SetupGeometry (AE 107729) copies into PS b2: the param's pixel constants (+0x40), one float4 per name the
		* shader lists (+0x160), each at its offset in the shader's table. None when the shader's +0x1A0 is set.
		*/
		const char* BuildRows(const RE::BSImagespaceShader& a_shader, const void* a_param, Rows& a_out);

		/**
		* @brief A lens flare sprite's draw as the generic SetupGeometry (AE 107729) makes it into an output of a_output's size: VS b2 row table[0] =
		* (0, 0, 0.5 / width, 0.5 / height), then rows 1 to n - 1 (n at +0x148) from a_constants (a_rows float4 rows, the param's +0x30 group).
		* a_view is slot 0's raw view.
		*/
		const char* BuildSpriteFrom(const RE::BSImagespaceShader& a_shader, const std::pair<float, float>& a_output, const float* a_constants, std::uint32_t a_rows,
			const void* a_geometry, ID3D11ShaderResourceView* a_view, Sprite& a_out);

		/** @brief The TriShape's renderer data and its whole index range. */
		const char* BuildShape(const void* a_geometry, Sprite& a_out);

		/** @brief CS's FrameBuffer, uploaded again only when it changed. */
		Constants::Location FrameLocation();
	}

	/** @brief What a step's caller hands over with it. */
	struct StepInput
	{
		StepRows rows;
		Constants::Location rowsAt;                                                 // rows that are uploaded already, used instead of rows
		NativeSteps::Sprite sprite;                                                 // for a step that draws a quad of the engine's
		std::array<std::uint32_t, 3> groups{};                                      // a compute step's
		const std::array<ID3D11ShaderResourceView*, kMaxSlots>* sources = nullptr;  // by slot, for a step that reads loaded textures
		std::function<void()> submitted;                                            // once the step's stage was submitted: a staged step can be dropped
	};
}
