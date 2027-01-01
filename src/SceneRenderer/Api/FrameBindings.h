#pragma once

// Resources that every DCLF draw reads at a fixed register. The install checks the registers for clashes.

#include "SceneRenderer/Api/FrameValues.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

namespace org::runtime
{
	enum class NullViewKind : std::uint32_t;
}

namespace SceneRenderer::Api
{
	class FrameBindingSelect;

	/**
	 * @brief A versioned feature buffer. select reads only handles made at scene setup. No answer leaves the register as the record set it.
	 * Core fills rowSet, in place of select, for a frame row set's own register (FrameRowSet::textureRegister).
	 */
	struct FrameBinding
	{
		std::string_view name;
		std::uint32_t textureRegister = ~0u;
		void (*select)(FrameBindingSelect& a_select) = nullptr;
		FrameRowSetId rowSet{};
	};

	/** @brief Most published graph ids one frame texture may list. */
	inline constexpr std::size_t kFrameTextureGraphIds = 3;

	/**
	 * @brief A texture every DCLF colour draw reads at a texture register. A register that a program reads and nobody registers is fatal.
	 *
	 * - faces: the reflection faces read the texture too.
	 * - graphResources: ids a producer ported to ORG publishes the texture under. Every pass declares each of them at setup, so list all that
	 *   the register can ever hold.
	 * - facesGraphResources: ids the reflection faces read in place of the main view's texture. They read the first one published, and the
	 *   null texture until one is. Empty: they read what the main view reads.
	 * - graphId: render thread, per colour commit and per epoch of a view with its own frame constants. Picks one of graphResources, or
	 *   returns empty for none, which reads the null texture. Without it the first of graphResources is read once that is published.
	 * - standingGraphId: what the main view reads when graphId is empty, left from an earlier frame. The faces don't read it.
	 * - depth: the vertex stages and the Z-prepass read it too. The producer writes it before the depth pass and not again
	 *   before the colour pass, or the two place the same vertex differently.
	 * - declared: how the shaders declare the register, which gives the null's dimension. Texture2D by default.
	 */
	struct FrameTexture
	{
		std::string_view name;
		std::uint32_t textureRegister = ~0u;
		bool faces = false;
		std::array<std::string_view, kFrameTextureGraphIds> graphResources{};
		std::array<std::string_view, kFrameTextureGraphIds> facesGraphResources{};
		std::string_view (*graphId)() = nullptr;
		std::string_view (*standingGraphId)() = nullptr;
		bool depth = false;
		org::runtime::NullViewKind declared{};

		bool FacesOwnIds() const { return facesGraphResources != decltype(facesGraphResources){}; }
	};

	/**
	 * @brief A small structured buffer whose contents the CPU gives every frame, read by every DCLF colour draw. contents runs on the render
	 * thread, per colour commit and per epoch of a view with its own frame constants, and returns stride * elements bytes, copied at once.
	 */
	struct FrameData
	{
		std::string_view name;
		std::uint32_t textureRegister = ~0u;
		std::uint32_t stride = 0;
		std::uint32_t elements = 0;
		std::span<const std::byte> (*contents)() = nullptr;
	};

	enum class ShaderStage : std::uint8_t
	{
		Vertex,
		Pixel,
	};

	/** @brief A constant buffer another feature binds per draw. What is bound there belongs to the last drawn object, so frame blocks skip it. */
	struct PerDrawBuffer
	{
		std::string_view name;
		ShaderStage stage = ShaderStage::Pixel;
		std::uint32_t constantRegister = ~0u;  // below D3D11's 14 constant buffer slots
	};
}
