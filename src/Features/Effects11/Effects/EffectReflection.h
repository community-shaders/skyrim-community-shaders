#pragma once

#include <ORGModuleServices/Fx/FxModel.h>

#include <string>
#include <string_view>
#include <vector>

struct ID3DX11Effect;

/**
 * @brief What Effects11 reads about an effect, as the FX compiler's model (org::services::fx::EffectDesc): its globals with their
 * types and annotations, its techniques and fxgroups. In graph mode the parser makes it from the preprocessed text; on the D3D11
 * path FromFx11 makes it from FX11's reflection of the compiled effect, so the UI reads one model on both paths.
 */
namespace EffectReflection
{
	namespace fx = org::services::fx;

	/**
	 * @brief FX11's reflection as the model. Variables are FX11's globals in its order, with their type, array size, annotations
	 * (their text as Effect::ReadAnnotationValue gives it) and a string's value in initializerText. Techniques are in FX11's group
	 * order, each with its annotations and pass count; named fxgroups list theirs. D3D11 path only.
	 */
	fx::EffectDesc FromFx11(ID3DX11Effect* a_effect);

	/** @brief A variable's annotation as FX11's GetUIAnnotation reads it: by name, else the first that matches without case. */
	std::string VariableAnnotation(const fx::Annotations& a_annotations, std::string_view a_name);

	/** @brief A technique's or group's annotation by exact name, as FX11's GetAnnotationByName. Empty when it has none. */
	std::string ObjectAnnotation(const fx::Annotations& a_annotations, std::string_view a_name);

	/** @brief A vector type ("float3", "float1"); a scalar names no width ("float"). */
	bool IsVector(const fx::Type& a_type);

	/**
	 * @brief The effect's globals in FX11's order: the constant buffers' members first ($Globals, then each cbuffer), then the
	 * objects (strings, textures, samplers, shaders), each in declaration order. Statics are not globals. FromFx11's model is
	 * already in this order.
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
	 * forming one group at the first of them. FromFx11's model gives FX11's own order back.
	 */
	std::vector<GroupView> Groups(const fx::EffectDesc& a_fx);
}
