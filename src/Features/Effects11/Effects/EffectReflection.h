#pragma once

#include <ORGModuleServices/Fx/FxModel.h>

#include <string>
#include <string_view>
#include <vector>

/**
 * @brief What Effects11 reads of an effect's parsed model. Lookups and orders are those of Direct3D's effects framework (FX11), which
 * presets and their saved settings are written against.
 */
namespace EffectReflection
{
	namespace fx = org::services::fx;

	/** @brief A variable's annotation by name, else the first that matches without case. */
	std::string VariableAnnotation(const fx::Annotations& a_annotations, std::string_view a_name);

	/** @brief A technique's or group's annotation by exact name. */
	std::string ObjectAnnotation(const fx::Annotations& a_annotations, std::string_view a_name);

	/** @brief A vector type ("float3", "float1"); a scalar names no width ("float"). */
	bool IsVector(const fx::Type& a_type);

	/**
	 * @brief The effect's globals in FX11's order: the constant buffers' members first ($Globals, then each cbuffer), then the
	 * objects (strings, textures, samplers, shaders), each in declaration order. Statics are not globals.
	 */
	std::vector<const fx::Variable*> Globals(const fx::EffectDesc& a_fx);

	/** @brief One of FX11's technique groups: a named fxgroup, or (group null) the techniques outside any. */
	struct GroupView
	{
		const fx::Group* group = nullptr;
		std::vector<std::uint32_t> techniques;  // indices into EffectDesc::techniques, in order
	};

	/**
	 * @brief FX11's groups in its order: each in the order its first technique is declared, the techniques outside any fxgroup
	 * forming one group at the first of them.
	 */
	std::vector<GroupView> Groups(const fx::EffectDesc& a_fx);
}
