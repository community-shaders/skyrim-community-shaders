#pragma once

#include <d3d11.h>

#include <array>
#include <cstdint>
#include <optional>

/** @brief Names for the engine's render targets and their views. This header includes nothing of ORG or OMS, so ports include it cheaply. */
namespace RenderGraph::Engine::Targets
{
	// Room above the engine's counts: render targets SE 114 / AE 116, depth-stencils 12, one cubemap, three 3D.
	inline constexpr std::uint32_t kColourSlots = 128;
	inline constexpr std::uint32_t kDepthSlots = 32;
	inline constexpr std::uint32_t kCubeSlots = 4;
	inline constexpr std::uint32_t kVolumeSlots = 8;
	// DepthStencilData has eight DSVs and eight read-only DSVs, one per slice.
	inline constexpr std::uint32_t kMaxDepthSlices = 8;

	/** @brief Which table of the engine's targets. */
	enum class Kind : std::uint8_t
	{
		Colour,      // RE::RENDER_TARGET
		ColourCopy,  // the same index, for its textureCopy and SRVCopy
		Depth,       // RE::RENDER_TARGETS_DEPTHSTENCIL
		Cubemap,     // RE::RENDER_TARGETS_CUBEMAP
		Volume,      // RE::RENDER_TARGETS_3D
	};

	enum class View : std::uint8_t
	{
		Texture,
		Rtv,
		Srv,
		Uav,
		Dsv,          // a depth target's views[slice]
		ReadOnlyDsv,  // a depth target's readOnlyViews[slice]
		StencilSrv,   // a depth target's stencilSRV
		CubeFace,     // a cubemap's cubeSideRTV[slice]
	};

	/** @brief One engine target, or one of its views. A target the engine makes as views of another's mip is named by its source's index and the mip. */
	struct TargetRef
	{
		Kind kind = Kind::Colour;
		std::uint16_t index = 0;
		View view = View::Texture;
		std::uint8_t slice = 0;  // a depth DSV's slice or a cubemap face
		std::uint8_t mip = 0;
		bool operator==(const TargetRef&) const = default;
	};

	constexpr TargetRef Colour(std::uint32_t a_index, View a_view = View::Texture)
	{
		return { Kind::Colour, static_cast<std::uint16_t>(a_index), a_view };
	}

	constexpr TargetRef ColourCopy(std::uint32_t a_index, View a_view = View::Texture)
	{
		return { Kind::ColourCopy, static_cast<std::uint16_t>(a_index), a_view };
	}

	constexpr TargetRef Depth(std::uint32_t a_index, View a_view = View::Texture, std::uint32_t a_slice = 0)
	{
		return { Kind::Depth, static_cast<std::uint16_t>(a_index), a_view, static_cast<std::uint8_t>(a_slice) };
	}

	constexpr TargetRef Cubemap(std::uint32_t a_index, View a_view = View::Texture, std::uint32_t a_face = 0)
	{
		return { Kind::Cubemap, static_cast<std::uint16_t>(a_index), a_view, static_cast<std::uint8_t>(a_face) };
	}

	constexpr TargetRef Volume(std::uint32_t a_index, View a_view = View::Texture)
	{
		return { Kind::Volume, static_cast<std::uint16_t>(a_index), a_view };
	}

	/** @brief One target's properties. A width of 0 means the engine never made it. */
	struct Shape
	{
		std::uint32_t width = 0;
		std::uint32_t height = 0;
		std::uint32_t depthOrSlices = 1;  // a 3D target's depth, a depth target's slices, 6 for a cubemap
		std::uint32_t mips = 1;
		DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
		std::uint32_t bindFlags = 0;  // D3D11_BIND_*
		bool copy = false;            // a colour target with a copy texture
		bool cube = false;
		bool volume = false;
		bool operator==(const Shape&) const = default;
	};

	/** @brief The value of Vars::EngineTargetShapes(). */
	struct ShapeTable
	{
		std::array<Shape, kColourSlots> colours{};
		std::array<Shape, kDepthSlots> depths{};
		std::array<Shape, kCubeSlots> cubes{};
		std::array<Shape, kVolumeSlots> volumes{};
		bool operator==(const ShapeTable&) const = default;
	};

	/** @brief a_recorded with the world's screen targets at the size the engine gives them at a screen of a_render. Any thread. */
	ShapeTable WorldShapes(const ShapeTable& a_recorded, std::array<std::uint32_t, 2> a_display, std::array<std::uint32_t, 2> a_render);

	/**
	 * @brief kSAO_CAMERAZ's mip count. All versions of a slot have one count while the camera depth follows the render size, so it is fixed at what
	 * every size of at least 256 on its longer side has. The SAO samples levels up to 8.
	 */
	inline constexpr std::uint32_t kNativeCameraZLevels = 9;

	/** @brief kSAO_CAMERAZ's extent for a screen: scaled up so that its longer side is at least 256. Its passes read and write it by texture coordinate. */
	std::array<std::uint32_t, 2> NativeCameraZExtent(std::uint32_t a_width, std::uint32_t a_height);

	/** @brief Which engine target a field handle is, or nothing for anything else (an unwrapped object too: pass the handle). Any thread. */
	std::optional<TargetRef> Identify(const ID3D11View* a_view);
	std::optional<TargetRef> Identify(const ID3D11Resource* a_resource);
}
