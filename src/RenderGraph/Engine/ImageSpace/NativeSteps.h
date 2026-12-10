#pragma once

#include "RenderGraph/Engine/ImageSpace/Core.h"
#include "Globals.h"
#include "RenderGraph/Engine/Constants/EngineConstants.h"
#include "State.h"

#include <array>
#include <cstdint>

namespace RenderGraph::Engine::ImageSpace
{
	/**
	* @brief ImageSpace steps without the engine's draw: a covered draw is staged from rows computed from the engine's param, and the
	* engine's Render returns at once. Steps NativeStepNow declines stay the capture's.
	*/
	namespace NativeSteps
	{
		/** @brief The PerFrame bytes a step reads (FrameBuffer, c0-c44). */
		inline constexpr std::uint32_t kFrameBytes = static_cast<std::uint32_t>(sizeof(globals::game::frameBufferCached.data));

		/** @brief A draw's PerGeometry (PS b2) as the engine's SetupGeometry would write it, and which rows it wrote. */
		struct Rows
		{
			std::array<std::byte, 1024> bytes{};
			std::uint32_t size = 0;  // 0: the engine writes no PerGeometry rows for it
			std::array<std::uint8_t, 64> offsets{};  // each written row's offset in floats
			std::uint32_t count = 0;
		};

		struct State
		{
			bool armed = false;  // StageStep stages rows from here, not from a capture
			bool computeRows = false;  // with armed, a compute step's CS b0 rows are these (the native post chain), not the engine's buffer
			bool fullViewport = false;  // with armed, a StepArea::Dynamic step draws the whole output (NativePost's dynamicViewport)
			bool boundTargets = false;  // with armed, an explicit Render's step: its caller bound the targets and t0 in the shadow state
			ID3D11ShaderResourceView* flowSource = nullptr;  // with armed, a flow copy's source (native water work), not the shadow state's
			const std::array<ID3D11ShaderResourceView*, kMaxSlots>* masks = nullptr;  // with armed, a face tint bake's mask views (StageFaceTint)
			Rows rows;
			const RE::BSImagespaceShader* shader = nullptr;  // the step's shader, while armed
			// A lens flare sprite's draw: its vertex rows, its quad and the texture at slot 0.
			struct Sprite
			{
				Rows vertex;
				const void* shape = nullptr;  // BSGraphics::TriShape (the geometry's renderer data)
				std::uint32_t triangles = 0;
				ID3D11ShaderResourceView* view = nullptr;  // a loaded texture, unwrapped
				std::int32_t target = -1;  // or an engine target
			} sprite;
			// The rows already in the ring: an explicit step's PS b2 as its setter bound it. Null to upload rows.
			Constants::Location rowsAt;
			std::size_t effect = 0;
			// The PerFrame bytes uploaded last, reused while they do not change.
			std::array<std::byte, kFrameBytes> frame{};
			Constants::Location frameAt;
			std::uint64_t frameAtFrame = ~0ull;
			std::uint64_t taken = 0, declined = 0;
		};

		State& Get();

		/**
		* @brief A draw's engine targets from its effect's texture list, as base Render and the generic SetupGeometry bind them: the
		* output is texture 0 (render target 0), input slot i is texture i + 1. -1 for a loaded texture or none.
		*/
		void TextureTargets(const RE::BSImagespaceShader& a_shader, std::int32_t& a_input, std::int32_t& a_output);

		/**
		* @brief What input slot a_slot of a draw reads, from its effect's texture list as the generic SetupGeometry binds it (texture
		* a_slot + 1, 0x1414e8bc0): an engine target in a_target, else a loaded texture's view (unwrapped) in a_view. False for a depth
		* texture, which the list names by its own index. A loaded texture is checked first: the texture form of RenderEffect (99029 /
		* 105680) leaves that index at 0.
		*/
		bool SlotTexture(const RE::BSImagespaceShader& a_shader, std::uint32_t a_slot, std::int32_t& a_target, ID3D11ShaderResourceView*& a_view);

		/** @brief The one pixel shader of an ImageSpace shader, or null. Its table places the param's rows. */
		const RE::BSGraphics::PixelShader* PixelShaderOf(const RE::BSImagespaceShader& a_shader);

		/**
		* @brief The rows the generic SetupGeometry (AE 0x1414f8500) copies into PS b2: the param's pixel constants (+0x40), one float4 per
		* name the shader lists (+0x160), each at its offset in the pixel shader's table. None when the shader's +0x1A0 is set.
		*/
		/**
		* @brief BuildRows from pixel constants CS holds itself (a_constants, a_rows float4 rows, the param's +0x40 group as SetupGeometry
		* reads it), for a step CS computes without the engine's param.
		*/
		const char* BuildRowsFrom(const RE::BSImagespaceShader& a_shader, const float* a_constants, std::uint32_t a_rows, Rows& a_out);

		const char* BuildRows(const RE::BSImagespaceShader& a_shader, const void* a_param, Rows& a_out);

		/**
		* @brief An explicit step's rows (the SAO family, SSR): its per-shader setter (ISMinify's at AE 0x14151f710 and the rest) maps an
		* engine pool buffer, copies its struct and binds it at PS b2 on the context before the explicit Render. The capture tracks that
		* bind and answers the map from CS memory, so the rows are read here without applying the engine's state.
		*/
		const char* BoundRows(Rows& a_out);

		/**
		* @brief A lens flare sprite's draw as the generic SetupGeometry (AE 0x1414f8500) and RenderPassImmediately would make it: VS b2 row
		* table[0] = (0, 0, 0.5 / width, 0.5 / height) of the output at the dynamic-resolution ratio, rows 1 to n - 1 (n at +0x148) from the
		* param's vertex constants (+0x30); the quad's whole index range; slot 0 from texture 1 of the effect's list (0x1414e8bc0: an
		* engine target, else the loaded texture's view at +0x48 -> +0x10).
		*/
		/**
		* @brief BuildSprite for the output target a_output, from vertex constants CS holds itself (a_constants, a_rows float4 rows, the
		* param's +0x30 group) and the
		* sprite's input (an engine target a_target, else the loaded texture a_texture), for a sprite CS computes without the engine's
		* param.
		*/
		const char* BuildSpriteFrom(const RE::BSImagespaceShader& a_shader, std::int32_t a_output, const float* a_constants, std::uint32_t a_rows,
			const void* a_geometry, std::int32_t a_target, const RE::NiTexture* a_texture, State::Sprite& a_out);

		const char* BuildSprite(const RE::BSImagespaceShader& a_shader, const void* a_param, const void* a_geometry, State::Sprite& a_out);

		/** @brief A geometry step's quad (a wading ripple): the TriShape's renderer data and its whole index range, as the dispatcher draws it. */
		const char* BuildShape(const void* a_geometry, State::Sprite& a_out);

		/** @brief The PerFrame bytes for a step: CS's FrameBuffer, uploaded again only when it changed. */
		Constants::Location FrameLocation();
	}
}
