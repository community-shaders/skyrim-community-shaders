#pragma once

#include <array>
#include <cstdint>

struct ID3D11ShaderResourceView;

namespace SceneRenderer::MaterialPort
{
	/** @brief The render targets SetupMaterial can index (SRVs at AE 411399 + 0x30 * index) in either runtime. */
	inline constexpr std::uint32_t kVanillaRenderTargetCapacity = 116;
	inline std::uint32_t VanillaRenderTargets() { return REL::Module::IsSE() ? 114u : 116u; }

	/**
	 * @brief The per-frame engine sources that SetupMaterial and Community Shaders' hooks on it read. Floats are the engine's own bits.
	 * Extensions/Materials.h forward-declares this, so it must stay a struct.
	 */
	struct VanillaFrame
	{
		bool sampled = false;

		// AE 390937 and AE 391632, which TechniqueDescriptor remaps by.
		std::uint8_t techniqueByte12 = 0;
		std::uint8_t techniqueByte7 = 0;

		// AE 391006, which Main::Update flips.
		std::uint32_t textureTransformBuffer = 0;
		// Simulation::TextureFlips() read with it, which stamps the texcoord records of this buffer.
		std::uint64_t textureFlips = 0;

		// CharacterLightParams (PS 35): 16 bytes at AE 391001 while the full-bright byte AE 390964 is set, else zero.
		std::array<float, 4> characterLight{};
		std::uint8_t fullBright = 0;

		// For t5 when an envmap material has no mask: the default texture at AE 411503.
		ID3D11ShaderResourceView* envMaskDefaultView = nullptr;

		// BSGraphics::State's default NiSourceTextures, which material fields are compared with, and their views.
		const void* defaultBlack = nullptr;
		const void* defaultWhite = nullptr;
		const void* defaultNormalMap = nullptr;
		ID3D11ShaderResourceView* defaultBlackView = nullptr;
		ID3D11ShaderResourceView* defaultWhiteView = nullptr;
		ID3D11ShaderResourceView* defaultNormalMapView = nullptr;

		// t12 and t13 of WorldMap passes, rock and snow normals: BSShaderManager::State +0x70 and +0x78.
		std::array<ID3D11ShaderResourceView*, 2> worldMapOverlayViews{};

		// For t0.
		std::array<ID3D11ShaderResourceView*, kVanillaRenderTargetCapacity> renderTargetViews{};
	};

	VanillaFrame SampleVanillaFrame();

	/** @brief Null outside the array. The engine indexes unchecked. */
	inline ID3D11ShaderResourceView* RenderTargetView(const VanillaFrame& a_frame, std::int32_t a_index)
	{
		return a_index >= 0 && static_cast<std::uint32_t>(a_index) < kVanillaRenderTargetCapacity ? a_frame.renderTargetViews[static_cast<std::size_t>(a_index)] : nullptr;
	}

	/** @brief The descriptor after SetupTechnique's remap (AE 107297): 0x12 -> 9 and 7 -> 0, each unless its byte is set. Idempotent. */
	inline std::uint32_t TechniqueDescriptor(std::uint32_t a_pass, std::uint8_t a_byte12, std::uint8_t a_byte7)
	{
		const std::uint32_t technique = a_pass & 0x3f000000u;
		if (technique == 0x12000000u && !a_byte12)
			return (a_pass & 0xc9ffffffu) | 0x9000000u;
		if (technique == 0x7000000u && !a_byte7)
			return a_pass & 0xc0ffffffu;
		return a_pass;
	}
	inline std::uint32_t TechniqueDescriptor(std::uint32_t a_pass, const VanillaFrame& a_frame)
	{
		return TechniqueDescriptor(a_pass, a_frame.techniqueByte12, a_frame.techniqueByte7);
	}
}
