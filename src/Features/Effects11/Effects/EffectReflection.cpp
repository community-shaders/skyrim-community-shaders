#include "EffectReflection.h"

#include <cctype>

namespace EffectReflection
{
	namespace
	{
		bool IsBufferMember(const fx::Variable& a_variable)
		{
			return a_variable.type.cls == fx::TypeClass::Numeric || a_variable.type.cls == fx::TypeClass::Struct;
		}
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
		for (std::uint32_t t = 0; t < a_fx.techniques.size(); ++t) {
			const auto& name = a_fx.techniques[t].group;
			auto view = std::ranges::find(out, name, [](const GroupView& g) { return g.group ? std::string_view(g.group->name) : std::string_view(); });
			if (name.empty()) {
				if (view == out.end())
					view = out.insert(view, GroupView{});
				view->techniques.push_back(t);
			} else if (view == out.end()) {
				const auto group = std::ranges::find(a_fx.groups, name, &fx::Group::name);
				if (group != a_fx.groups.end())
					out.push_back({ &*group, group->techniques });
			}
		}
		return out;
	}
}
