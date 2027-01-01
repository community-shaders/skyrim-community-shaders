#pragma once

// Material contributors: a CS feature's hook on the Lighting shader's SetupMaterial, ported as data plus callbacks per material and pass.
// The first active Replace contributor that takes a pass evaluates it, then the After contributors write on top.
// Core assigns the texture registers, in ascending order across all contributors, to the feature texture slots.

#include <cstdint>
#include <memory>
#include <span>
#include <string_view>

namespace RE
{
	class BSShaderMaterial;
}

namespace SceneRenderer::Api
{
	class MaterialContributorFrame;
	class MaterialContributorEvaluation;

	enum class MaterialStage : std::uint8_t
	{
		Replace,  // wraps vanilla SetupMaterial
		After,    // runs after vanilla and the replacement
	};

	enum class MaterialOutcome : std::uint8_t
	{
		Made,
		Uncovered,  // its objects are not drawn
		HandBack,   // Replace only: vanilla evaluates it instead
	};

	/**
	 * @brief A contributor's own material class, captured like a Lighting material. All three callbacks or none.
	 *
	 * - bytes: at most MaterialPort::kMaxMaterialBytes, or the material is uncovered.
	 * - textureFields: byte offsets of its NiSourceTexture fields. Sets a_count rather than adding to it.
	 * - vanillaAsBase: vanilla evaluates it as BSLightingShaderMaterialBase. False leaves it uncovered then.
	 */
	struct MaterialClass
	{
		bool (*owns)(const void* a_vtable) = nullptr;
		std::uint32_t (*bytes)(const RE::BSShaderMaterial& a_material) = nullptr;
		void (*textureFields)(const RE::BSShaderMaterial& a_material, std::uint16_t* a_out, std::uint32_t& a_count) = nullptr;
		bool vanillaAsBase = true;
	};

	/**
	 * @brief A material contributor. Core orders them by stage, then order, then registration.
	 *
	 * - textureRegisters: strictly ascending PS registers in static storage.
	 * - textures: the textures the feature keeps beside a vanilla Lighting material, one per texture register, and their owner, which the
	 *   capture holds. Any thread the material is alive on. The feature calls NoteMaterialWritten when it changes them.
	 * - sample: the game half. Must be cheap and must not write to the engine.
	 * - takesPass (Replace only), evaluate: pure, any thread. An After contributor's outcome is ignored. A texture that is still loading has
	 *   no view, and its load captures the material again.
	 */
	struct MaterialContributor
	{
		std::string_view name;
		MaterialStage stage = MaterialStage::After;
		std::uint8_t order = 0;
		std::span<const std::uint32_t> textureRegisters;
		std::uint32_t witnessWords = 0;
		MaterialClass materialClass;
		std::shared_ptr<const void> (*textures)(const RE::BSShaderMaterial& a_material, std::span<const void*> a_out) = nullptr;
		void (*sample)(MaterialContributorFrame& a_frame) = nullptr;
		bool (*takesPass)(const MaterialContributorEvaluation& a_evaluation) = nullptr;
		MaterialOutcome (*evaluate)(MaterialContributorEvaluation& a_evaluation) = nullptr;
	};
}
