#include "EffectReflection.h"

#include <Effects11/d3dx11effect.h>

#include <cctype>

namespace EffectReflection
{
	namespace
	{
		/** @brief An annotation's value as text: a string's value, an int, float or bool as std::to_string writes it. */
		std::string ReadAnnotationValue(ID3DX11EffectVariable* a_annotation)
		{
			if (!a_annotation || !a_annotation->IsValid())
				return {};

			auto* stringVar = a_annotation->AsString();
			if (stringVar && stringVar->IsValid()) {
				LPCSTR value = nullptr;
				if (SUCCEEDED(stringVar->GetString(&value)) && value)
					return value;
			}

			auto* scalarVar = a_annotation->AsScalar();
			if (scalarVar && scalarVar->IsValid()) {
				D3DX11_EFFECT_TYPE_DESC typeDesc{};
				auto* type = a_annotation->GetType();
				if (type && SUCCEEDED(type->GetDesc(&typeDesc))) {
					switch (typeDesc.Type) {
					case D3D_SVT_INT:
						if (int v; SUCCEEDED(scalarVar->GetInt(&v)))
							return std::to_string(v);
						break;
					case D3D_SVT_FLOAT:
						if (float v; SUCCEEDED(scalarVar->GetFloat(&v)))
							return std::to_string(v);
						break;
					case D3D_SVT_BOOL:
						if (bool v; SUCCEEDED(scalarVar->GetBool(&v)))
							return std::to_string(v ? 1 : 0);
						break;
					default:
						break;
					}
				}
				if (int v; SUCCEEDED(scalarVar->GetInt(&v)))
					return std::to_string(v);
			}
			return {};
		}

		fx::Annotations ReadAnnotations(std::uint32_t a_count, auto a_byIndex)
		{
			fx::Annotations out;
			for (std::uint32_t i = 0; i < a_count; ++i) {
				auto* annotation = a_byIndex(i);
				D3DX11_EFFECT_VARIABLE_DESC desc{};
				if (!annotation || !annotation->IsValid() || FAILED(annotation->GetDesc(&desc)) || !desc.Name)
					continue;
				D3DX11_EFFECT_TYPE_DESC typeDesc{};
				auto* type = annotation->GetType();
				fx::Annotation a;
				a.name = desc.Name;
				if (type && SUCCEEDED(type->GetDesc(&typeDesc)) && typeDesc.TypeName)
					a.type = typeDesc.TypeName;
				a.text = ReadAnnotationValue(annotation);
				out.push_back(std::move(a));
			}
			return out;
		}

		fx::Type TypeOf(const D3DX11_EFFECT_TYPE_DESC& a_desc)
		{
			fx::Type t;
			t.name = a_desc.TypeName ? a_desc.TypeName : "";
			t.rows = static_cast<std::uint8_t>(a_desc.Rows);
			t.cols = static_cast<std::uint8_t>(a_desc.Columns);
			switch (a_desc.Class) {
			case D3D_SVC_SCALAR:
			case D3D_SVC_VECTOR:
				t.cls = fx::TypeClass::Numeric;
				break;
			case D3D_SVC_MATRIX_ROWS:
			case D3D_SVC_MATRIX_COLUMNS:
				t.cls = fx::TypeClass::Numeric;
				t.matrix = true;
				break;
			case D3D_SVC_STRUCT:
				t.cls = fx::TypeClass::Struct;
				break;
			case D3D_SVC_OBJECT:
				switch (a_desc.Type) {
				case D3D_SVT_STRING:
					t.cls = fx::TypeClass::String;
					break;
				case D3D_SVT_SAMPLER:
				case D3D_SVT_SAMPLER1D:
				case D3D_SVT_SAMPLER2D:
				case D3D_SVT_SAMPLER3D:
				case D3D_SVT_SAMPLERCUBE:
					t.cls = fx::TypeClass::Sampler;
					break;
				case D3D_SVT_VERTEXSHADER:
				case D3D_SVT_PIXELSHADER:
				case D3D_SVT_GEOMETRYSHADER:
				case D3D_SVT_HULLSHADER:
				case D3D_SVT_DOMAINSHADER:
				case D3D_SVT_COMPUTESHADER:
					t.cls = fx::TypeClass::Shader;
					break;
				case D3D_SVT_BLEND:
				case D3D_SVT_DEPTHSTENCIL:
				case D3D_SVT_RASTERIZER:
					t.cls = fx::TypeClass::StateObject;
					break;
				case D3D_SVT_RWTEXTURE1D:
				case D3D_SVT_RWTEXTURE1DARRAY:
				case D3D_SVT_RWTEXTURE2D:
				case D3D_SVT_RWTEXTURE2DARRAY:
				case D3D_SVT_RWTEXTURE3D:
				case D3D_SVT_RWBUFFER:
				case D3D_SVT_RWBYTEADDRESS_BUFFER:
				case D3D_SVT_RWSTRUCTURED_BUFFER:
				case D3D_SVT_APPEND_STRUCTURED_BUFFER:
				case D3D_SVT_CONSUME_STRUCTURED_BUFFER:
					t.cls = fx::TypeClass::RWResource;
					break;
				default:
					t.cls = fx::TypeClass::Texture;
					break;
				}
				break;
			default:
				t.cls = fx::TypeClass::Unknown;
				break;
			}
			switch (a_desc.Type) {
			case D3D_SVT_BOOL:
				t.scalar = fx::Scalar::Bool;
				break;
			case D3D_SVT_INT:
				t.scalar = fx::Scalar::Int;
				break;
			case D3D_SVT_UINT:
				t.scalar = fx::Scalar::Uint;
				break;
			case D3D_SVT_FLOAT:
				t.scalar = fx::Scalar::Float;
				break;
			case D3D_SVT_DOUBLE:
				t.scalar = fx::Scalar::Double;
				break;
			case D3D_SVT_MIN16FLOAT:
				t.scalar = fx::Scalar::Min16Float;
				break;
			case D3D_SVT_MIN10FLOAT:
				t.scalar = fx::Scalar::Min10Float;
				break;
			case D3D_SVT_MIN16INT:
				t.scalar = fx::Scalar::Min16Int;
				break;
			case D3D_SVT_MIN12INT:
				t.scalar = fx::Scalar::Min12Int;
				break;
			case D3D_SVT_MIN16UINT:
				t.scalar = fx::Scalar::Min16Uint;
				break;
			default:
				break;
			}
			return t;
		}

		bool IsBufferMember(const fx::Variable& a_variable)
		{
			return a_variable.type.cls == fx::TypeClass::Numeric || a_variable.type.cls == fx::TypeClass::Struct;
		}
	}

	fx::EffectDesc FromFx11(ID3DX11Effect* a_effect)
	{
		fx::EffectDesc out;
		D3DX11_EFFECT_DESC effectDesc{};
		if (!a_effect || FAILED(a_effect->GetDesc(&effectDesc)))
			return out;

		for (UINT i = 0; i < effectDesc.GlobalVariables; ++i) {
			auto* variable = a_effect->GetVariableByIndex(i);
			D3DX11_EFFECT_VARIABLE_DESC varDesc{};
			D3DX11_EFFECT_TYPE_DESC typeDesc{};
			if (!variable || !variable->IsValid() || FAILED(variable->GetDesc(&varDesc)) || !varDesc.Name || FAILED(variable->GetType()->GetDesc(&typeDesc)))
				continue;
			fx::Variable v;
			v.name = varDesc.Name;
			v.type = TypeOf(typeDesc);
			v.arraySize = typeDesc.Elements;
			v.annotations = ReadAnnotations(varDesc.Annotations, [&](std::uint32_t a) { return variable->GetAnnotationByIndex(a); });
			if (v.type.cls == fx::TypeClass::String) {
				LPCSTR value = nullptr;
				if (auto* s = variable->AsString(); s && s->IsValid() && SUCCEEDED(s->GetString(&value)) && value)
					v.initializerText = value;
			}
			out.variables.push_back(std::move(v));
		}

		for (UINT g = 0; g < effectDesc.Groups; ++g) {
			auto* group = a_effect->GetGroupByIndex(g);
			D3DX11_GROUP_DESC groupDesc{};
			if (!group || !group->IsValid() || FAILED(group->GetDesc(&groupDesc)))
				continue;
			const bool named = groupDesc.Name && groupDesc.Name[0];
			fx::Group fxGroup;
			if (named) {
				fxGroup.name = groupDesc.Name;
				fxGroup.annotations = ReadAnnotations(groupDesc.Annotations, [&](std::uint32_t a) { return group->GetAnnotationByIndex(a); });
			}
			for (UINT t = 0; t < groupDesc.Techniques; ++t) {
				auto* technique = group->GetTechniqueByIndex(t);
				D3DX11_TECHNIQUE_DESC techDesc{};
				if (!technique || !technique->IsValid() || FAILED(technique->GetDesc(&techDesc)))
					continue;
				fx::Technique fxTechnique;
				// FX11 names an unnamed technique by its index in the group, as Effect::LoadTechniques did.
				fxTechnique.name = techDesc.Name ? std::string(techDesc.Name) : "technique" + std::to_string(t);
				fxTechnique.group = fxGroup.name;
				fxTechnique.annotations = ReadAnnotations(techDesc.Annotations, [&](std::uint32_t a) { return technique->GetAnnotationByIndex(a); });
				fxTechnique.passes.resize(techDesc.Passes);
				if (named)
					fxGroup.techniques.push_back(static_cast<std::uint32_t>(out.techniques.size()));
				out.techniques.push_back(std::move(fxTechnique));
			}
			if (named)
				out.groups.push_back(std::move(fxGroup));
		}
		return out;
	}

	std::string VariableAnnotation(const fx::Annotations& a_annotations, std::string_view a_name)
	{
		for (const auto& a : a_annotations)
			if (a.name == a_name && !a.text.empty())
				return a.text;
		for (const auto& a : a_annotations)
			if (a.name.size() == a_name.size() && _strnicmp(a.name.data(), a_name.data(), a_name.size()) == 0)
				return a.text;
		return {};
	}

	std::string ObjectAnnotation(const fx::Annotations& a_annotations, std::string_view a_name)
	{
		for (const auto& a : a_annotations)
			if (a.name == a_name)
				return a.text;
		return {};
	}

	bool IsVector(const fx::Type& a_type)
	{
		if (a_type.cls != fx::TypeClass::Numeric || a_type.matrix)
			return false;
		return a_type.cols > 1 || (!a_type.name.empty() && std::isdigit(static_cast<unsigned char>(a_type.name.back())));
	}

	std::vector<const fx::Variable*> Globals(const fx::EffectDesc& a_fx)
	{
		std::vector<const fx::Variable*> out;
		auto add = [&](auto a_take) {
			for (const auto& v : a_fx.variables)
				if (!v.modifiers.isStatic && a_take(v))
					out.push_back(&v);
		};
		add([](const fx::Variable& v) { return IsBufferMember(v) && v.cbuffer.empty(); });
		for (const auto& cb : a_fx.constantBuffers)
			add([&](const fx::Variable& v) { return IsBufferMember(v) && v.cbuffer == cb.name; });
		add([](const fx::Variable& v) { return !IsBufferMember(v); });
		return out;
	}

	std::vector<GroupView> Groups(const fx::EffectDesc& a_fx)
	{
		std::vector<GroupView> out;
		std::size_t ungrouped = SIZE_MAX;
		for (std::uint32_t t = 0; t < a_fx.techniques.size(); ++t) {
			const auto& technique = a_fx.techniques[t];
			if (technique.group.empty()) {
				if (ungrouped == SIZE_MAX) {
					ungrouped = out.size();
					out.push_back({});
				}
				out[ungrouped].techniques.push_back(t);
				continue;
			}
			const auto it = std::ranges::find_if(out, [&](const GroupView& g) { return g.group && g.group->name == technique.group; });
			if (it != out.end())
				continue;  // the group's techniques were listed with its first
			for (const auto& group : a_fx.groups)
				if (group.name == technique.group) {
					out.push_back({ &group, group.techniques });
					break;
				}
		}
		return out;
	}
}
