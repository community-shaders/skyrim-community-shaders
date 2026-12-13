#pragma once

// The step being staged: ArmedStep names the effect, the rows, the shader and the geometry CS computed for it, and the step groups read
// them here. No engine state is applied for a step.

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
	* @brief Arms NativeSteps for one step while it lives, with the effect and shader it stands for: StageStep and the step lookups
	* read the step's rows, shader and geometry from it. a_boundTargets marks an explicit Render's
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

		/**
		* @brief The draw's t0 target and its output target: from the effect's texture list for a draw through base Render, else from the
		* shadow state, where an explicit Render's caller bound them. -1 for none or a loaded texture.
		*/
		void DrawTargets(std::int32_t& a_input, std::int32_t& a_output);

		/**
		* @brief What input slot a_slot of a loaded-texture step reads: an engine target in a_target, else a loaded texture's view in
		* a_view. A face tint bake's masks, else the effect's texture list.
		*/
		void SlotSource(std::uint32_t a_slot, std::int32_t& a_target, ID3D11ShaderResourceView*& a_view);

		/** @brief A geometry step's draw: the shape its builder read (BuildShape, BuildSprite). */
		struct Geometry
		{
			const void* shape = nullptr;  // BSGraphics::TriShape
			std::uint32_t triangles = 0;
		};
		Geometry DrawGeometry();

		/** @brief A lens flare sprite's texture at t0: an engine target in a_target, else a loaded texture's view in a_view. */
		void SpriteTexture(std::int32_t& a_target, ID3D11ShaderResourceView*& a_view);

		/**
		* @brief A lens flare sprite's pixel and vertex PerGeometry. Returns why it has none, which is a NoPass tap error, or null.
		*/
		const char* SpriteConstants(Constants::Location& a_pixel, Constants::Location& a_vertex);

		/** @brief Whether a StepArea::Dynamic step draws its whole output: one whose rows scale no UVs (NativePost's dynamicViewport). */
		bool WholeOutput();

		/** @brief A flow copy's source texture: the native water work's, else the one the engine's flow copy set at CS t0. */
		ID3D11ShaderResourceView* FlowSource();

		/**
		* @brief A step's constants into a_pending (and the vertex count of a render-size quad), holding their ring chunks in a_blocks:
		* the step's rows and CS's FrameBuffer, or the CS b0 buffer a compute effect filled. a_spec is the step's spec in the build the
		* frame runs, or null for a copy. Missing constants are fatal.
		*/
		void StepConstants(Pending& a_pending, std::vector<std::shared_ptr<const void>>& a_blocks, const Spec* a_spec, std::size_t a_effect, bool a_compute);
	}
}
