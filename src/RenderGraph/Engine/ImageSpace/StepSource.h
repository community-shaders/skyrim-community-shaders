#pragma once

// Where a step's constants, targets, textures and geometry come from. A native step is armed in NativeSteps (ArmedStep) with the
// rows, shader and geometry CS computed, and applies no engine state. Otherwise the engine drew and the capture reads what it bound.
// This file is the only one that tells the two apart; the step groups ask it and stay the same for both.

#include "RenderGraph/Engine/ImageSpace/Core.h"
#include "RenderGraph/Engine/ImageSpace/NativeSteps.h"
#include "RenderGraph/Engine/Constants/EngineConstants.h"

#include <array>
#include <cstdint>
#include <memory>
#include <vector>

namespace RenderGraph::Engine::ImageSpace
{
	/**
	* @brief Arms NativeSteps for one native step while it lives, with the effect and shader it stands for: StageStep and the step
	* lookups then read the step's rows, shader and geometry, not the engine's bound state. a_boundTargets marks an explicit Render's
	* step, whose caller bound its targets and t0 in the shadow state. The caller sets the rows, sprite, masks or flow source the step
	* reads. Leaving disarms it and clears the per-step switches (compute rows, full viewport, bound targets, flow source, masks).
	*/
	class ArmedStep
	{
	public:
		ArmedStep(std::size_t a_effect, const RE::BSImagespaceShader* a_shader, bool a_computeRows = false, bool a_fullViewport = false,
			bool a_boundTargets = false);
		~ArmedStep();
		ArmedStep(const ArmedStep&) = delete;
		ArmedStep& operator=(const ArmedStep&) = delete;
	};

	namespace StepSource
	{
		/** @brief Sets the rows a native step stages, with no rows in the ring yet and no sprite. */
		void SetRows(const NativeSteps::Rows& a_rows);

		/** @brief Whether the engine bound the step's state: true for a captured draw, false while a native step is armed. */
		bool EngineStateBound();

		/**
		* @brief The draw's t0 target and its output target (u0 for a compute step): from the effect's texture list for a native draw
		* through base Render, else from the shadow state, where an explicit Render's caller and a captured draw's engine bound them. -1
		* for none or a loaded texture.
		*/
		void DrawTargets(bool a_compute, std::int32_t& a_input, std::int32_t& a_output);

		/**
		* @brief What input slot a_slot of a loaded-texture step reads: an engine target in a_target, else a loaded texture's view in
		* a_view. A face tint bake's masks, the effect's texture list for a native draw, else the shadow state (default textures count as
		* loaded textures).
		*/
		void SlotSource(std::uint32_t a_slot, std::int32_t& a_target, ID3D11ShaderResourceView*& a_view);

		/** @brief A geometry step's draw: the quad a native step built, or the shape DrawTriShape passed and the bound topology. */
		struct Geometry
		{
			const void* shape = nullptr;  // BSGraphics::TriShape
			std::uint32_t start = 0, triangles = 0;
			std::uint32_t topology = D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
		};
		Geometry DrawGeometry();

		/** @brief A lens flare sprite's texture at t0: an engine target in a_target, else a loaded texture's view in a_view. */
		void SpriteTexture(std::int32_t& a_target, ID3D11ShaderResourceView*& a_view);

		/**
		* @brief A lens flare sprite's pixel and vertex PerGeometry. Returns why it has none, which is a NoPass tap error, or null.
		* Captured constants without a ring chunk are fatal.
		*/
		const char* SpriteConstants(Constants::Location& a_pixel, Constants::Location& a_vertex);

		/** @brief Whether a StepArea::Dynamic step draws its whole output: a native step whose rows scale no UVs (NativePost's dynamicViewport). */
		bool WholeOutput();

		/** @brief A flow copy's source texture: the native water work's, else the bound CS t0. */
		ID3D11ShaderResourceView* FlowSource();

		/**
		* @brief A step's constants into a_pending (and the vertex count of a render-size quad), holding their ring chunks in a_blocks:
		* computed rows and CS's FrameBuffer for a native step, else the engine's state applied and its constants captured. a_spec is the
		* step's spec in the build the frame runs, or null for a copy. Missing constants are fatal.
		*/
		void StepConstants(Pending& a_pending, std::vector<std::shared_ptr<const void>>& a_blocks, const Spec* a_spec, std::size_t a_effect, bool a_compute);
	}
}
