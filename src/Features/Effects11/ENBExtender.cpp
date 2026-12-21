#include "ENBExtender.h"

#include <d3dcompiler.h>
#include <detours/detours.h>
#include <fstream>
#include <intrin.h>
#include <sstream>
#include <unordered_set>

#include "Features/Effects11/ShaderPatches.h"
#include "Globals.h"
#include "Overlays/PresetOverlays.h"

namespace ENBExtender
{
	static bool IsTruthy(const std::string& s)
	{
		return !s.empty() && s != "0" && s != "false";
	}

	static bool IsIdentChar(char c)
	{
		return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
	}

	static void Trim(std::string& s, const char* chars = " \t")
	{
		s.erase(0, s.find_first_not_of(chars));
		s.erase(s.find_last_not_of(chars) + 1);
	}

	static std::string BuildGroupPath(const std::vector<std::string>& stack)
	{
		std::string path;
		for (size_t i = 0; i < stack.size(); ++i) {
			if (i > 0)
				path += ".";
			path += stack[i];
		}
		return path;
	}

	static std::string ResolveGroup(const std::string& varName, const std::string& explicitGroup,
		const std::vector<std::string>& groupStack, const Effect& effect)
	{
		if (!explicitGroup.empty())
			return explicitGroup;
		if (!groupStack.empty())
			return BuildGroupPath(groupStack);
		auto it = effect.sourceGroupMap.find(varName);
		return (it != effect.sourceGroupMap.end()) ? it->second : std::string{};
	}

	static int GetSourceOrder(const std::string& varName, const Effect& effect)
	{
		auto it = effect.sourceOrderMap.find(varName);
		return (it != effect.sourceOrderMap.end()) ? it->second : INT_MAX;
	}

	static std::string GetStringVariableValue(ID3DX11EffectVariable* variable)
	{
		auto* strVar = variable->AsString();
		if (strVar && strVar->IsValid()) {
			LPCSTR val = nullptr;
			if (SUCCEEDED(strVar->GetString(&val)) && val && val[0] != '\0')
				return val;
		}
		return {};
	}

	int SafeStoi(const std::string& s, int fallback)
	{
		try {
			return std::stoi(s);
		} catch (...) {
			if (!s.empty())
				logger::warn("[ENBExtender] Failed to parse int from '{}'", s);
			return fallback;
		}
	}

	float SafeStof(const std::string& s, float fallback)
	{
		try {
			return std::stof(s);
		} catch (...) {
			if (!s.empty())
				logger::warn("[ENBExtender] Failed to parse float from '{}'", s);
			return fallback;
		}
	}

	static Effect::UIWidgetType ParseWidgetType(const std::string& widget)
	{
		std::string lower = widget;
		std::transform(lower.begin(), lower.end(), lower.begin(), ::tolower);
		if (lower == "dropdown")
			return Effect::UIWidgetType::Dropdown;
		if (lower == "vector")
			return Effect::UIWidgetType::Vector;
		if (lower == "quality")
			return Effect::UIWidgetType::Quality;
		if (lower == "color")
			return Effect::UIWidgetType::Color;
		return Effect::UIWidgetType::Default;
	}

	static std::vector<std::string> ParseDropdownList(const std::string& list)
	{
		std::vector<std::string> items;
		std::stringstream ss(list);
		std::string item;
		while (std::getline(ss, item, ',')) {
			Trim(item);
			items.push_back(item);
		}
		return items;
	}

	static std::string ExtractAnnotation(const std::string& annotations, const std::string& name)
	{
		for (size_t pos = 0;;) {
			pos = annotations.find(name, pos);
			if (pos == std::string::npos)
				return {};
			size_t end = pos + name.size();
			if ((pos > 0 && IsIdentChar(annotations[pos - 1])) ||
				(end < annotations.size() && IsIdentChar(annotations[end]))) {
				pos = end;
				continue;
			}
			size_t eq = annotations.find('=', end);
			if (eq == std::string::npos)
				return {};
			size_t vs = annotations.find_first_not_of(" \t", eq + 1);
			if (vs == std::string::npos)
				return {};
			if (annotations[vs] == '"') {
				std::string combined;
				size_t cur = vs;
				while (cur < annotations.size() && annotations[cur] == '"') {
					size_t qe = annotations.find('"', cur + 1);
					if (qe == std::string::npos)
						return combined;
					combined += annotations.substr(cur + 1, qe - cur - 1);
					cur = qe + 1;
					while (cur < annotations.size() && (annotations[cur] == ' ' || annotations[cur] == '\t'))
						++cur;
				}
				return combined;
			}
			size_t ve = annotations.find_first_of(";>", vs);
			std::string val = (ve != std::string::npos) ? annotations.substr(vs, ve - vs) : annotations.substr(vs);
			Trim(val);
			return val;
		}
	}

	// ConvertExtenderSyntax

	static bool HandlePragmaUIDefine(std::string& line, std::istringstream& stream,
		const std::string& iniPath, const std::string& iniSection, std::string& result, std::vector<Effect::UIDefineInfo>& uiDefines)
	{
		size_t pragmaPos = line.find("pragma");
		if (pragmaPos == std::string::npos)
			return false;
		size_t uidefPos = line.find("uidefine", pragmaPos + 6);
		if (uidefPos == std::string::npos)
			return false;

		for (auto t = line.find_last_not_of(" \t\r");
			t != std::string::npos && line[t] == '\\';
			t = line.find_last_not_of(" \t\r")) {
			line.erase(t);
			std::string next;
			if (!std::getline(stream, next))
				break;
			line += next;
		}

		size_t openParen = line.find('(', uidefPos);
		size_t closeParen = line.rfind(')');
		if (openParen == std::string::npos || closeParen == std::string::npos || closeParen <= openParen)
			return false;

		std::string inner = line.substr(openParen + 1, closeParen - openParen - 1);

		size_t typeEnd = inner.find_first_of(" \t");
		if (typeEnd == std::string::npos)
			return false;
		std::string typeName = inner.substr(0, typeEnd);
		Trim(typeName);

		size_t nameStart = inner.find_first_not_of(" \t", typeEnd);
		if (nameStart == std::string::npos)
			return false;
		size_t nameEnd = inner.find_first_of("<=", nameStart);
		std::string defineName = (nameEnd != std::string::npos) ? inner.substr(nameStart, nameEnd - nameStart) : inner.substr(nameStart);
		Trim(defineName);

		std::string annotations;
		size_t angleOpen = inner.find('<', nameStart);
		size_t angleClose = inner.rfind('>');
		if (angleOpen != std::string::npos && angleClose != std::string::npos && angleClose > angleOpen)
			annotations = inner.substr(angleOpen + 1, angleClose - angleOpen - 1);

		size_t equalsPos = (angleClose != std::string::npos) ? inner.find('=', angleClose) : inner.rfind('=');
		std::string defaultVal = "0";
		if (equalsPos != std::string::npos) {
			defaultVal = inner.substr(equalsPos + 1);
			Trim(defaultVal, " \t;");
			if (defaultVal == "false")
				defaultVal = "0";
			else if (defaultVal == "true")
				defaultVal = "1";
		}

		auto ann = [&](const char* name) { return ExtractAnnotation(annotations, name); };
		std::string uiName = ann("UIName");
		std::string uiGroup = ann("UIGroup");

		std::string finalVal = defaultVal;
		std::string compiledVal;
		if (!iniPath.empty() && !iniSection.empty() && !uiName.empty()) {
			// Same key Effect::GetVariableIniKey saves under, so an edited define survives recompiles
			std::string iniKey = ann("UniqueName");
			if (iniKey.empty())
				iniKey = uiGroup.empty() ? uiName : (uiGroup + "." + uiName);
			char buf[1024];
			if (GetPrivateProfileStringA(iniSection.c_str(), iniKey.c_str(), "", buf, sizeof(buf), iniPath.c_str()) > 0) {
				std::string iniVal(buf);
				Trim(iniVal);
				if (iniVal == "false")
					iniVal = "0";
				else if (iniVal == "true")
					iniVal = "1";
				finalVal = iniVal;
			}
			// The UI keeps the stored value; OnStoresLoaded applies overlays to it like any other slot
			compiledVal = finalVal;
			Overlays::Manager::GetSingleton().TransformDefine(iniSection, iniKey, typeName, compiledVal);
		}

		if (!uiName.empty()) {
			bool alreadyExists = std::any_of(uiDefines.begin(), uiDefines.end(),
				[&](const Effect::UIDefineInfo& existing) { return existing.defineName == defineName; });
			if (!alreadyExists) {
				bool isInt = (typeName == "int");
				Effect::UIDefineInfo info;
				info.defineName = defineName;
				info.displayName = uiName;
				info.group = uiGroup;
				info.type = typeName;
				info.value = finalVal;
				info.widget = ann("UIWidget");
				info.list = ann("UIList");

				auto minStr = ann("UIMin"), maxStr = ann("UIMax");
				if (!minStr.empty()) {
					if (isInt)
						info.intMin = SafeStoi(minStr);
					else
						info.floatMin = SafeStof(minStr);
				}
				if (!maxStr.empty()) {
					if (isInt)
						info.intMax = SafeStoi(maxStr);
					else
						info.floatMax = SafeStof(maxStr);
				}
				auto orderStr = ann("UIOrdering");
				if (!orderStr.empty()) {
					info.ordering = SafeStoi(orderStr);
					info.hasExplicitOrdering = true;
				}
				info.annotations = annotations;
				uiDefines.push_back(std::move(info));
			}
		}

		result += "#define " + defineName + " " + (compiledVal.empty() ? finalVal : compiledVal) + "\n";
		result += "string __uidef_" + defineName + ";\n";
		return true;
	}

	/** @brief Defines KiENBExtender 1.6.0 injects; *_AVAILABLE only for bindings Effect::UpdateExternBindings fills. */
	static constexpr std::string_view extenderDefines =
		"#define ENB_EXT_VER 1\n"
		"#define ENB_EXT_VER_MINOR 6\n"
		"#define ENB_EXT_VER_PATCH 0\n"
		"#define ENB_EXT_GRAFTING 0\n"
		"#define ENB_EXT_INV_CAM_ROT_MAT_AVAILABLE 1\n"
		"#define ENB_EXT_WVP_MAT_AVAILABLE 1\n"
		"#define ENB_EXT_INV_WVP_MAT_AVAILABLE 1\n";

	void ConvertExtenderSyntax(std::string& content, const std::filesystem::path& enbseriesPath, std::vector<Effect::UIDefineInfo>& uiDefines, const std::string& iniPath, const std::string& iniSection)
	{
		std::string result;
		result.reserve(content.size() + extenderDefines.size());
		result += extenderDefines;
		std::istringstream stream(content);
		std::string line;

		while (std::getline(stream, line)) {
			size_t pragmaPos = line.find("#pragma");
			if (pragmaPos != std::string::npos) {
				size_t existsPos = line.find("exists", pragmaPos + 7);
				if (existsPos != std::string::npos) {
					size_t op = line.find('(', existsPos), cp = line.rfind(')');
					if (op != std::string::npos && cp != std::string::npos && cp > op) {
						std::string args = line.substr(op + 1, cp - op - 1);
						size_t q1 = args.find('"');
						size_t q2 = (q1 != std::string::npos) ? args.find('"', q1 + 1) : std::string::npos;
						size_t comma = (q2 != std::string::npos) ? args.find(',', q2 + 1) : std::string::npos;
						if (q1 != std::string::npos && q2 != std::string::npos && comma != std::string::npos) {
							std::string defName = args.substr(comma + 1);
							Trim(defName);
							bool exists = std::filesystem::exists(enbseriesPath / args.substr(q1 + 1, q2 - q1 - 1));
							result += "#define " + defName + (exists ? " 1" : " 0") + "\n";
							continue;
						}
					}
				}
			}

			if (HandlePragmaUIDefine(line, stream, iniPath, iniSection, result, uiDefines))
				continue;
			result += line + "\n";
		}

		content = std::move(result);
	}

	// D3DPreprocess doesn't support the # stringification operator, so macros like
	// #define TO_STRING(x) #x produce unexpanded tokens instead of string literals.
	// We detect these definitions, strip them, and replace all invocations with quoted arguments.

	static std::optional<std::string> ParseStringifyDefine(const std::string& line)
	{
		std::string trimmed = line;
		if (!trimmed.empty() && trimmed.back() == '\r')
			trimmed.pop_back();

		auto hash = trimmed.find_first_not_of(" \t");
		if (hash == std::string::npos || trimmed[hash] != '#')
			return std::nullopt;

		auto keyword = trimmed.find_first_not_of(" \t", hash + 1);
		if (keyword == std::string::npos || trimmed.compare(keyword, 6, "define") != 0)
			return std::nullopt;

		auto nameStart = trimmed.find_first_not_of(" \t", keyword + 6);
		if (nameStart == std::string::npos)
			return std::nullopt;

		auto nameEnd = trimmed.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_", nameStart);
		if (nameEnd == std::string::npos || nameEnd == nameStart)
			return std::nullopt;

		auto openParen = trimmed.find('(', nameEnd);
		if (openParen == std::string::npos || trimmed.find_first_not_of(" \t", nameEnd) != openParen)
			return std::nullopt;

		auto closeParen = trimmed.find(')', openParen);
		if (closeParen == std::string::npos)
			return std::nullopt;

		std::string param = trimmed.substr(openParen + 1, closeParen - openParen - 1);
		Trim(param);

		auto bodyStart = trimmed.find_first_not_of(" \t", closeParen + 1);
		if (bodyStart == std::string::npos || trimmed[bodyStart] != '#')
			return std::nullopt;

		std::string body = trimmed.substr(bodyStart + 1);
		Trim(body, " \t\r");

		if (body != param)
			return std::nullopt;

		return trimmed.substr(nameStart, nameEnd - nameStart);
	}

	static std::string ReplaceStringifyInvocations(const std::string& source, const std::string& macroName)
	{
		std::string result;
		result.reserve(source.size());
		size_t pos = 0;

		while (pos < source.size()) {
			size_t found = source.find(macroName, pos);
			if (found == std::string::npos) {
				result.append(source, pos);
				break;
			}

			bool partOfLargerIdent =
				(found > 0 && IsIdentChar(source[found - 1])) ||
				(found + macroName.size() < source.size() && IsIdentChar(source[found + macroName.size()]));

			if (partOfLargerIdent) {
				result.append(source, pos, found + macroName.size() - pos);
				pos = found + macroName.size();
				continue;
			}

			size_t afterName = found + macroName.size();
			while (afterName < source.size() && (source[afterName] == ' ' || source[afterName] == '\t'))
				++afterName;

			if (afterName >= source.size() || source[afterName] != '(') {
				result.append(source, pos, found + macroName.size() - pos);
				pos = found + macroName.size();
				continue;
			}

			int depth = 1;
			size_t argEnd = afterName + 1;
			while (argEnd < source.size() && depth > 0) {
				if (source[argEnd] == '(')
					++depth;
				else if (source[argEnd] == ')')
					--depth;
				++argEnd;
			}

			if (depth != 0) {
				result.append(source, pos, found + macroName.size() - pos);
				pos = found + macroName.size();
				continue;
			}

			std::string arg = source.substr(afterName + 1, argEnd - afterName - 2);
			Trim(arg);

			// D3DPreprocess inserts spaces between tokens. Collapse to
			// match the spacing ENB's #x stringification would produce:
			//   "| -" → "|-"  (UI name prefix)
			//   " . " → "."  (group path separator — no spaces)
			std::string collapsed;
			collapsed.reserve(arg.size());
			for (size_t ci = 0; ci < arg.size(); ++ci) {
				if (ci + 2 < arg.size() && arg[ci] == '|' && arg[ci + 1] == ' ' && arg[ci + 2] == '-') {
					collapsed += "|-";
					ci += 2;
				} else if (arg[ci] == ' ' && ci + 1 < arg.size() && arg[ci + 1] == '.') {
					continue;
				} else if (arg[ci] == '.' && ci + 1 < arg.size() && arg[ci + 1] == ' ') {
					collapsed += '.';
					++ci;
				} else {
					collapsed += arg[ci];
				}
			}

			result.append(source, pos, found - pos);
			result += "\"" + collapsed + "\"";
			pos = argEnd;
		}

		return result;
	}

	void ExpandStringificationMacros(std::string& source)
	{
		std::vector<std::string> macroNames;
		StripStringifyDefines(source, macroNames);
		if (!macroNames.empty())
			ExpandStringifyMacros(source, macroNames);
	}

	void StripStringifyDefines(std::string& source, std::vector<std::string>& macroNames)
	{
		std::string stripped;
		stripped.reserve(source.size());

		std::istringstream stream(source);
		std::string line;
		while (std::getline(stream, line)) {
			if (auto name = ParseStringifyDefine(line)) {
				macroNames.push_back(*name);
				stripped += "\n";
			} else {
				stripped += line + "\n";
			}
		}

		source = std::move(stripped);
	}

	void ExpandStringifyMacros(std::string& source, const std::vector<std::string>& macroNames)
	{
		for (auto& name : macroNames) {
			logger::debug("[ENBEXTENDER] Expanding stringification macro: {}", name);
			source = ReplaceStringifyInvocations(source, name);
		}
	}

	// Source-based group scoping (compiled effect reorders variable types, so source text is the ground truth for declaration order)

	static bool IsHLSLType(const std::string& s)
	{
		static const std::unordered_set<std::string> types = { "float", "float2", "float3", "float4", "int", "bool", "string" };
		return types.count(s) > 0;
	}

	void ParseSourceGroupScopes(const std::string& preprocessedSource, Effect& effect)
	{
		effect.sourceGroupMap.clear();
		effect.sourceOrderMap.clear();
		std::vector<std::string> groupStack;
		int declarationIndex = 0;

		std::istringstream stream(preprocessedSource);
		std::string line;

		while (std::getline(stream, line)) {
			size_t firstNonSpace = line.find_first_not_of(" \t");
			if (firstNonSpace == std::string::npos || line[firstNonSpace] == '#')
				continue;

			if (line.find("UIGroupBegin") != std::string::npos) {
				std::string groupName;
				size_t gt = line.rfind('>');
				size_t q1 = (gt != std::string::npos) ? line.find('"', gt) : std::string::npos;
				size_t q2 = (q1 != std::string::npos) ? line.find('"', q1 + 1) : std::string::npos;
				if (q2 != std::string::npos)
					groupName = line.substr(q1 + 1, q2 - q1 - 1);
				if (groupName.empty())
					groupName = ExtractAnnotation(line, "UIGroup");
				if (!groupName.empty()) {
					groupStack.push_back(groupName);
					auto groupPath = BuildGroupPath(groupStack);
					auto& gm = effect.groupMeta[groupPath];
					auto orderStr = ExtractAnnotation(line, "UIOrdering");
					if (!orderStr.empty()) {
						gm.ordering = SafeStoi(orderStr);
						gm.hasOrdering = true;
					}
				}
				continue;
			}

			if (line.find("UIGroupEnd") != std::string::npos) {
				if (!groupStack.empty())
					groupStack.pop_back();
				continue;
			}

			std::string trimmed = line.substr(firstNonSpace);
			size_t spacePos = trimmed.find_first_of(" \t");
			if (spacePos == std::string::npos || !IsHLSLType(trimmed.substr(0, spacePos)))
				continue;

			size_t nameStart = trimmed.find_first_not_of(" \t", spacePos);
			if (nameStart == std::string::npos)
				continue;
			size_t nameEnd = nameStart;
			while (nameEnd < trimmed.size() && IsIdentChar(trimmed[nameEnd]))
				nameEnd++;

			if (nameEnd > nameStart) {
				std::string varName = trimmed.substr(nameStart, nameEnd - nameStart);
				if (varName.find("UIGroupBegin") == std::string::npos && varName.find("UIGroupEnd") == std::string::npos) {
					auto [it, inserted] = effect.sourceOrderMap.try_emplace(varName, declarationIndex);
					if (inserted) {
						declarationIndex++;
						if (!groupStack.empty())
							effect.sourceGroupMap[varName] = BuildGroupPath(groupStack);
					}
				}
			}
		}
	}

	// Group metadata tracking

	static void CollectGroupMeta(const std::string& groupPath, ID3DX11EffectVariable* variable, Effect& effect)
	{
		if (groupPath.empty())
			return;
		auto& gm = effect.groupMeta[groupPath];
		auto get = [&](const char* name) { return effect.GetUIAnnotation(variable, name); };
		if (gm.displayName.empty()) {
			auto s = get("UIGroupName");
			if (!s.empty())
				gm.displayName = s;
		}
		if (!gm.defaultOpen) {
			auto s = get("UIGroupOpen");
			if (!s.empty())
				gm.defaultOpen = IsTruthy(s);
		}
		if (!gm.hasOrdering) {
			auto s = get("UIOrdering");
			if (!s.empty()) {
				gm.ordering = SafeStoi(s);
				gm.hasOrdering = true;
			}
		}
		if (!gm.isTopLevel) {
			auto s = get("UITopLevel");
			if (!s.empty())
				gm.isTopLevel = IsTruthy(s);
		}
	}

	// Shared annotation application (file-local, used by CreateUIVariable and ProcessExtenderStringVariable)

	static void ApplyAnnotations(Effect::UIVariable& uiVar, ID3DX11EffectVariable* variable,
		const std::vector<std::string>& groupStack, Effect& effect)
	{
		auto get = [&](const char* name) { return effect.GetUIAnnotation(variable, name); };

		auto explicitGroup = get("UIGroup");
		uiVar.group = ResolveGroup(uiVar.name, explicitGroup, groupStack, effect);
		uiVar.sourceOrder = GetSourceOrder(uiVar.name, effect);

		auto orderStr = get("UIOrdering");
		if (!orderStr.empty())
			uiVar.ordering = SafeStoi(orderStr);

		uiVar.isReadOnly = IsTruthy(get("UIReadOnly"));
		auto hiddenStr = get("UIHidden"), visibleStr = get("UIVisible");
		uiVar.isHidden = IsTruthy(hiddenStr) || (!visibleStr.empty() && !IsTruthy(visibleStr));

		CollectGroupMeta(uiVar.group, variable, effect);
		uiVar.isTopLevel = IsTruthy(get("UITopLevel"));
		if (uiVar.isTopLevel && explicitGroup.empty())
			uiVar.group.clear();

		uiVar.uniqueName = get("UniqueName");

		auto readBindings = [&](const char* prefix, bool inverted) {
			auto target = get(prefix);
			if (!target.empty()) {
				Effect::UIBindingInfo b;
				b.target = target;
				b.file = get("UIBindingFile");
				b.property = get("UIBindingProperty");
				b.condition = get("UIBindingCondition");
				b.inverted = inverted;
				uiVar.uiBindings.push_back(std::move(b));
			}
			for (int i = 0; i < 16; ++i) {
				auto iStr = std::to_string(i);
				target = get((std::string(prefix) + iStr).c_str());
				if (target.empty())
					continue;
				Effect::UIBindingInfo b;
				b.target = target;
				b.file = get(("UIBindingFile" + iStr).c_str());
				b.property = get(("UIBindingProperty" + iStr).c_str());
				b.condition = get(("UIBindingCondition" + iStr).c_str());
				b.inverted = inverted;
				uiVar.uiBindings.push_back(std::move(b));
			}
		};
		readBindings("UIBinding", false);
		readBindings("UIInvBinding", true);

		uiVar.ignorePerfMode = IsTruthy(get("UIIgnorePerfMode"));
		uiVar.isWeatherString = IsTruthy(get("UIWeatherString"));
		uiVar.isWeatherOnlyString = IsTruthy(get("UIWeatherOnlyString"));
		if (uiVar.isWeatherOnlyString)
			uiVar.isWeatherString = true;
		if (uiVar.type == Effect::UIVariableType::Float || uiVar.type == Effect::UIVariableType::Float2 ||
			uiVar.type == Effect::UIVariableType::Float3 || uiVar.type == Effect::UIVariableType::Float4)
			uiVar.separation = get("Separation");
	}

	static void ParseTimePeriod(Effect::UIVariable& uiVar)
	{
		if (uiVar.separation.empty() || uiVar.separation == "None")
			return;
		static const std::string_view periods[] = { "Dawn", "Sunrise", "Day", "Sunset", "Dusk", "Night", "Interior" };
		for (auto period : periods) {
			auto suffix = std::string(period) + " - ";
			if (uiVar.displayName.compare(0, 3 + suffix.size(), "|- " + suffix) == 0 ||
				uiVar.displayName.compare(0, suffix.size(), suffix) == 0) {
				uiVar.timePeriod = period;
				return;
			}
		}
	}

	// CreateUIVariable — consolidated annotation reading for compiled effect variables

	bool CreateUIVariable(Effect::UIVariable& out, ID3DX11EffectVariable* variable,
		const D3DX11_EFFECT_VARIABLE_DESC& varDesc, const D3DX11_EFFECT_TYPE_DESC& typeDesc,
		const std::vector<std::string>& groupStack, Effect& effect)
	{
		auto get = [&](const char* name) { return effect.GetUIAnnotation(variable, name); };

		std::string uiName = get("UIName");
		if (uiName.empty())
			return false;
		if (uiName.find_first_not_of(" \t") != std::string::npos)
			Trim(uiName);

		out = {};
		out.name = varDesc.Name;
		out.displayName = uiName;
		out.effectVariable.copy_from(variable);

		if (typeDesc.Class == D3D_SVC_SCALAR) {
			switch (typeDesc.Type) {
			case D3D_SVT_FLOAT:
				out.type = Effect::UIVariableType::Float;
				break;
			case D3D_SVT_INT:
				out.type = Effect::UIVariableType::Int;
				break;
			case D3D_SVT_BOOL:
				out.type = Effect::UIVariableType::Bool;
				break;
			default:
				return false;
			}
		} else if (typeDesc.Class == D3D_SVC_VECTOR && typeDesc.Type == D3D_SVT_FLOAT && typeDesc.Elements == 0) {
			if (typeDesc.Columns == 2)
				out.type = Effect::UIVariableType::Float2;
			else if (typeDesc.Columns == 3)
				out.type = Effect::UIVariableType::Float3;
			else if (typeDesc.Columns == 4)
				out.type = Effect::UIVariableType::Float4;
			else
				return false;
		} else {
			return false;
		}

		out.widgetType = ParseWidgetType(get("UIWidget"));

		if (out.type == Effect::UIVariableType::Float || out.type == Effect::UIVariableType::Float2 ||
			out.type == Effect::UIVariableType::Float3 || out.type == Effect::UIVariableType::Float4) {
			auto s = get("UIMin");
			if (!s.empty())
				out.floatMin = SafeStof(s, out.floatMin);
			s = get("UIMax");
			if (!s.empty())
				out.floatMax = SafeStof(s, out.floatMax);
		} else if (out.type == Effect::UIVariableType::Int) {
			auto s = get("UIMin");
			if (!s.empty())
				out.intMin = SafeStoi(s, out.intMin);
			s = get("UIMax");
			if (!s.empty())
				out.intMax = SafeStoi(s, out.intMax);
			if (out.widgetType == Effect::UIWidgetType::Dropdown) {
				s = get("UIList");
				if (!s.empty())
					out.dropdownItems = ParseDropdownList(s);
			} else if (out.widgetType == Effect::UIWidgetType::Quality) {
				out.dropdownItems = { "Very High", "High", "Medium", "Low", "Very Low" };
				out.intMin = -1;
				out.intMax = 3;
			}
		}

		ApplyAnnotations(out, variable, groupStack, effect);
		if (out.isHidden)
			return false;

		if (!out.isReadOnly) {
			if ((out.type == Effect::UIVariableType::Float || out.type == Effect::UIVariableType::Float2 ||
					out.type == Effect::UIVariableType::Float3 || out.type == Effect::UIVariableType::Float4) &&
				out.floatMin == out.floatMax)
				out.isReadOnly = true;
			else if (out.type == Effect::UIVariableType::Int && out.intMin == out.intMax)
				out.isReadOnly = true;
		}

		ParseTimePeriod(out);
		return true;
	}

	// ProcessExtenderStringVariable

	bool ProcessExtenderStringVariable(ID3DX11EffectVariable* variable, const D3DX11_EFFECT_VARIABLE_DESC& varDesc,
		std::vector<std::string>& groupStack, Effect& effect)
	{
		auto get = [&](const char* name) { return effect.GetUIAnnotation(variable, name); };

		if (IsTruthy(get("UIGroupBegin"))) {
			std::string groupName = GetStringVariableValue(variable);
			if (groupName.empty())
				groupName = get("UIGroup");
			if (!groupName.empty()) {
				groupStack.push_back(groupName);
				CollectGroupMeta(BuildGroupPath(groupStack), variable, effect);
			}
			return true;
		}

		if (IsTruthy(get("UIGroupEnd"))) {
			if (!groupStack.empty())
				groupStack.pop_back();
			return true;
		}

		if (IsTruthy(get("UISeparator"))) {
			Effect::SeparatorInfo sep;
			sep.name = varDesc.Name;
			sep.group = ResolveGroup(varDesc.Name, get("UIGroup"), groupStack, effect);
			sep.sourceOrder = GetSourceOrder(varDesc.Name, effect);
			auto orderStr = get("UIOrdering");
			if (!orderStr.empty()) {
				sep.ordering = SafeStoi(orderStr);
				sep.hasOrdering = true;
			}
			sep.isTopLevel = IsTruthy(get("UITopLevel"));
			effect.separators.push_back(sep);
			return true;
		}

		std::string labelText = get("UIName");
		if (labelText.empty())
			labelText = GetStringVariableValue(variable);
		Trim(labelText);
		if (labelText.empty())
			return true;

		Effect::UIVariable labelVar = {};
		labelVar.name = varDesc.Name;
		labelVar.displayName = labelText;
		labelVar.isLabel = true;
		ApplyAnnotations(labelVar, variable, groupStack, effect);
		if (!labelVar.isHidden)
			effect.uiVariables.push_back(labelVar);
		return true;
	}

	// InsertUIDefines

	void InsertUIDefines(Effect& effect)
	{
		int fallbackOrder = -static_cast<int>(effect.uiDefines.size());
		for (const auto& def : effect.uiDefines) {
			Effect::UIVariable uiVar = {};
			uiVar.name = def.defineName;
			uiVar.displayName = def.displayName;
			uiVar.group = def.group;
			uiVar.ordering = def.ordering;
			uiVar.isDefine = true;

			auto it = effect.sourceOrderMap.find("__uidef_" + def.defineName);
			uiVar.sourceOrder = (it != effect.sourceOrderMap.end()) ? it->second : fallbackOrder++;

			if (def.type == "bool") {
				uiVar.type = Effect::UIVariableType::Bool;
				uiVar.boolValue = (def.value != "0");
			} else if (def.type == "int") {
				uiVar.type = Effect::UIVariableType::Int;
				uiVar.intValue = SafeStoi(def.value);
				uiVar.intMin = def.intMin;
				uiVar.intMax = def.intMax;
				uiVar.widgetType = ParseWidgetType(def.widget);
				if (uiVar.widgetType == Effect::UIWidgetType::Dropdown && !def.list.empty())
					uiVar.dropdownItems = ParseDropdownList(def.list);
				else if (uiVar.widgetType == Effect::UIWidgetType::Quality) {
					uiVar.dropdownItems = { "Very High", "High", "Medium", "Low", "Very Low" };
					uiVar.intMin = -1;
					uiVar.intMax = 3;
				}
			} else {
				uiVar.type = Effect::UIVariableType::Float;
				uiVar.floatValue = SafeStof(def.value);
				uiVar.floatMin = def.floatMin;
				uiVar.floatMax = def.floatMax;
			}

			if (!def.group.empty() && def.hasExplicitOrdering) {
				auto& gm = effect.groupMeta[def.group];
				if (!gm.hasOrdering) {
					gm.ordering = def.ordering;
					gm.hasOrdering = true;
				}
			}

			if (!def.annotations.empty()) {
				auto ann = [&](const char* name) { return ExtractAnnotation(def.annotations, name); };

				uiVar.isReadOnly = IsTruthy(ann("UIReadOnly"));
				auto hiddenStr = ann("UIHidden"), visibleStr = ann("UIVisible");
				uiVar.isHidden = IsTruthy(hiddenStr) || (!visibleStr.empty() && !IsTruthy(visibleStr));
				uiVar.uniqueName = ann("UniqueName");
				uiVar.isTopLevel = IsTruthy(ann("UITopLevel"));
				uiVar.ignorePerfMode = IsTruthy(ann("UIIgnorePerfMode"));
				uiVar.isWeatherString = IsTruthy(ann("UIWeatherString"));
				uiVar.isWeatherOnlyString = IsTruthy(ann("UIWeatherOnlyString"));
				if (uiVar.isWeatherOnlyString)
					uiVar.isWeatherString = true;
				if (uiVar.isTopLevel && uiVar.group.empty())
					uiVar.group.clear();
				if (uiVar.type == Effect::UIVariableType::Float || uiVar.type == Effect::UIVariableType::Float2 ||
					uiVar.type == Effect::UIVariableType::Float3 || uiVar.type == Effect::UIVariableType::Float4)
					uiVar.separation = ann("Separation");

				auto readDefBindings = [&](const char* prefix, bool inverted) {
					auto target = ann(prefix);
					if (!target.empty()) {
						Effect::UIBindingInfo b;
						b.target = target;
						b.file = ann("UIBindingFile");
						b.property = ann("UIBindingProperty");
						b.condition = ann("UIBindingCondition");
						b.inverted = inverted;
						uiVar.uiBindings.push_back(std::move(b));
					}
					for (int i = 0; i < 16; ++i) {
						auto iStr = std::to_string(i);
						target = ann((std::string(prefix) + iStr).c_str());
						if (target.empty())
							continue;
						Effect::UIBindingInfo b;
						b.target = target;
						b.file = ann(("UIBindingFile" + iStr).c_str());
						b.property = ann(("UIBindingProperty" + iStr).c_str());
						b.condition = ann(("UIBindingCondition" + iStr).c_str());
						b.inverted = inverted;
						uiVar.uiBindings.push_back(std::move(b));
					}
				};
				readDefBindings("UIBinding", false);
				readDefBindings("UIInvBinding", true);
			}

			effect.uiVariables.push_back(uiVar);
		}
	}

	void LoadTechniqueDropdownMetadata(Effect& effect)
	{
		if (!effect.IsCompiled())
			return;
		auto* fx = effect.GetEffect();
		if (!fx)
			return;
		D3DX11_EFFECT_DESC effectDesc;
		if (FAILED(fx->GetDesc(&effectDesc)))
			return;

		ID3DX11EffectGroup* annotationGroup = nullptr;
		ID3DX11EffectTechnique* annotationTechnique = nullptr;

		for (UINT g = 0; g < effectDesc.Groups; ++g) {
			auto* group = fx->GetGroupByIndex(g);
			if (!group || !group->IsValid())
				continue;
			D3DX11_GROUP_DESC groupDesc;
			if (FAILED(group->GetDesc(&groupDesc)))
				continue;

			if (groupDesc.Name && groupDesc.Name[0]) {
				annotationGroup = group;
				break;
			} else if (!annotationTechnique && groupDesc.Techniques > 0) {
				auto* tech = group->GetTechniqueByIndex(0);
				if (tech && tech->IsValid())
					annotationTechnique = tech;
			}
		}

		if (!annotationGroup && !annotationTechnique)
			return;

		auto get = [&](const char* name) -> std::string {
			if (annotationGroup)
				return Effect::GetGroupAnnotation(annotationGroup, name);
			return Effect::GetTechniqueAnnotation(annotationTechnique, name);
		};

		auto str = [&](const char* name, std::string& out) { auto s = get(name); if (!s.empty()) out = s; };
		auto flag = [&](const char* name, bool& out) { auto s = get(name); if (!s.empty()) out = IsTruthy(s); };

		auto& td = effect.techniqueDropdown;
		str("UIDropdownName", td.name);
		str("UIDropdownGroup", td.group);
		str("UIDropdownGroupName", td.groupName);
		flag("UIDropdownGroupOpen", td.groupOpen);
		flag("UIDropdownVisible", td.visible);
		flag("UIDropdownTopLevel", td.topLevel);
		auto s = get("UIDropdownOrdering");
		if (!s.empty())
			td.ordering = SafeStoi(s, td.ordering);
	}

	// File preprocessing

	void StripLineDirectives(std::string& source)
	{
		std::string result;
		result.reserve(source.size());
		std::istringstream stream(source);
		std::string line;
		while (std::getline(stream, line)) {
			size_t firstNonSpace = line.find_first_not_of(" \t");
			if (firstNonSpace != std::string::npos && line[firstNonSpace] == '#') {
				auto directive = line.substr(firstNonSpace + 1);
				size_t dirStart = directive.find_first_not_of(" \t");
				if (dirStart != std::string::npos && directive.compare(dirStart, 4, "line") == 0) {
					result += "\n";
					continue;
				}
			}
			result += line;
			result += "\n";
		}
		source = std::move(result);
	}

	static std::string ReadAndProcessInclude(const std::filesystem::path& fullPath,
		const std::filesystem::path& basePath,
		const std::string& iniPath,
		const std::string& iniSection,
		std::vector<std::filesystem::path>& includeDirs,
		std::unordered_set<std::string>& visited,
		std::vector<Effect::UIDefineInfo>& uiDefines,
		int depth);

	std::string InlineIncludes(const std::string& source,
		const std::filesystem::path& basePath,
		const std::string& iniPath,
		const std::string& iniSection,
		std::vector<std::filesystem::path>& includeDirs,
		std::unordered_set<std::string>& visited,
		std::vector<Effect::UIDefineInfo>& uiDefines,
		int depth)
	{
		if (depth > 20)
			return source;

		std::string result;
		result.reserve(source.size());
		std::istringstream stream(source);
		std::string line;
		while (std::getline(stream, line)) {
			size_t firstNonSpace = line.find_first_not_of(" \t");
			if (firstNonSpace != std::string::npos && line[firstNonSpace] == '#') {
				auto rest = line.substr(firstNonSpace + 1);
				size_t dirStart = rest.find_first_not_of(" \t");
				if (dirStart != std::string::npos && rest.compare(dirStart, 7, "include") == 0) {
					size_t q1 = rest.find('"', dirStart + 7);
					size_t q2 = (q1 != std::string::npos) ? rest.find('"', q1 + 1) : std::string::npos;
					if (q1 != std::string::npos && q2 != std::string::npos) {
						std::string includeName = rest.substr(q1 + 1, q2 - q1 - 1);

						std::string_view nameView(includeName);
						while (!nameView.empty() && (nameView.front() == '/' || nameView.front() == '\\'))
							nameView.remove_prefix(1);
						includeName = std::string(nameView);

						std::filesystem::path inclPath;
						bool found = false;
						auto baseCanonical = std::filesystem::weakly_canonical(basePath);
						for (auto& dir : includeDirs) {
							auto candidate = std::filesystem::weakly_canonical(dir / includeName);
							auto [baseEnd, _] = std::mismatch(baseCanonical.begin(), baseCanonical.end(), candidate.begin(), candidate.end());
							if (baseEnd != baseCanonical.end())
								continue;
							if (std::filesystem::exists(candidate)) {
								inclPath = candidate;
								found = true;
								break;
							}
						}
						if (!found) {
							auto candidate = std::filesystem::weakly_canonical(basePath / includeName);
							auto [baseEnd, _] = std::mismatch(baseCanonical.begin(), baseCanonical.end(), candidate.begin(), candidate.end());
							if (baseEnd != baseCanonical.end()) {
								result += "\n";
								continue;
							}
							inclPath = candidate;
						}

						std::string canonical = inclPath.string();
						if (visited.count(canonical)) {
							result += "\n";
							continue;
						}

						std::string expanded = ReadAndProcessInclude(inclPath, basePath, iniPath, iniSection, includeDirs, visited, uiDefines, depth + 1);
						result += expanded;
						result += "\n";
						continue;
					}
				}
			}
			result += line;
			result += "\n";
		}
		return result;
	}

	static std::string ReadAndProcessInclude(const std::filesystem::path& fullPath,
		const std::filesystem::path& basePath,
		const std::string& iniPath,
		const std::string& iniSection,
		std::vector<std::filesystem::path>& includeDirs,
		std::unordered_set<std::string>& visited,
		std::vector<Effect::UIDefineInfo>& uiDefines,
		int depth)
	{
		std::string canonical = fullPath.string();
		visited.insert(canonical);

		std::ifstream file(fullPath, std::ios::binary | std::ios::ate);
		if (!file.is_open())
			return "";

		auto size = file.tellg();
		if (size < 0)
			return "";
		file.seekg(0, std::ios::beg);

		std::string content(static_cast<size_t>(size), '\0');
		if (!file.read(content.data(), size))
			return "";

		Util::ShaderPatches::Apply(fullPath.filename().string().c_str(), content);
		ConvertExtenderSyntax(content, basePath, uiDefines, iniPath, iniSection);

		auto parentDir = fullPath.parent_path();
		if (std::find(includeDirs.begin(), includeDirs.end(), parentDir) == includeDirs.end())
			includeDirs.push_back(parentDir);

		auto expanded = InlineIncludes(content, basePath, iniPath, iniSection, includeDirs, visited, uiDefines, depth);
		visited.erase(canonical);
		return expanded;
	}

	PresetInclude::PresetInclude(const std::filesystem::path& a_basePath, std::vector<Effect::UIDefineInfo>& a_uiDefines, const std::string& a_iniPath, const std::string& a_iniSection) :
		basePath(a_basePath), uiDefines(a_uiDefines), iniPath(a_iniPath), iniSection(a_iniSection) {}

	HRESULT PresetInclude::Open(D3D_INCLUDE_TYPE, LPCSTR pFileName, LPCVOID, LPCVOID* ppData, UINT* pBytes)
	{
		std::string_view name(pFileName);
		while (!name.empty() && (name.front() == '/' || name.front() == '\\'))
			name.remove_prefix(1);

		std::filesystem::path fullPath;
		bool found = false;

		auto baseCanonical = std::filesystem::weakly_canonical(basePath);
		for (auto& dir : includeDirs) {
			auto candidate = std::filesystem::weakly_canonical(dir / name);
			auto [baseEnd, _] = std::mismatch(baseCanonical.begin(), baseCanonical.end(), candidate.begin(), candidate.end());
			if (baseEnd != baseCanonical.end())
				continue;
			if (std::filesystem::exists(candidate)) {
				fullPath = candidate;
				found = true;
				break;
			}
		}

		if (!found) {
			auto candidate = std::filesystem::weakly_canonical(basePath / name);
			auto [baseEnd, _] = std::mismatch(baseCanonical.begin(), baseCanonical.end(), candidate.begin(), candidate.end());
			if (baseEnd != baseCanonical.end()) {
				logger::warn("[ENBEXTENDER] Include path escapes base directory: '{}'", std::string(name));
				auto* buf = new char[1];
				buf[0] = '\n';
				*ppData = buf;
				*pBytes = 1;
				return S_OK;
			}
			fullPath = candidate;
		}

		std::ifstream file(fullPath, std::ios::binary | std::ios::ate);
		if (!file.is_open()) {
			logger::debug("[ENBEXTENDER] Include file not found: '{}' (resolved: '{}')", std::string(name), fullPath.string());
			auto* buf = new char[1];
			buf[0] = '\n';
			*ppData = buf;
			*pBytes = 1;
			return S_OK;
		}

		auto size = file.tellg();
		if (size < 0)
			return E_FAIL;
		file.seekg(0, std::ios::beg);

		std::string content(static_cast<size_t>(size), '\0');
		if (!file.read(content.data(), size))
			return E_FAIL;

		Util::ShaderPatches::Apply(pFileName, content);
		ConvertExtenderSyntax(content, basePath, uiDefines, iniPath, iniSection);
		StripStringifyDefines(content, stringifyMacros);

		auto parentDir = fullPath.parent_path();
		if (std::find(includeDirs.begin(), includeDirs.end(), parentDir) == includeDirs.end())
			includeDirs.push_back(parentDir);

		auto* buf = new char[content.size()];
		memcpy(buf, content.data(), content.size());
		*ppData = buf;
		*pBytes = static_cast<UINT>(content.size());
		return S_OK;
	}

	HRESULT PresetInclude::Close(LPCVOID pData)
	{
		delete[] static_cast<const char*>(pData);
		return S_OK;
	}

	/** @brief ENB Extender's preset file slots, as exported by KiENBExtender.dll. */
	enum class KiCompileFileIndex : uint32_t
	{
		None,
		PreProcessing,
		DepthOfField,
		Bloom,
		Lens,
		Adaptation,
		MainProcessing,
		PostProcessing,
		SunSprite,
		Underwater,
	};

	using KiCompileFn = HRESULT (*)(KiCompileFileIndex, ID3DBlob**, ID3DBlob**);

	/** @brief Maps an effect file name to its ENB Extender compile slot, if it has one. */
	static std::optional<KiCompileFileIndex> GetKiCompileFileIndex(std::string_view effectName)
	{
		static constexpr std::pair<std::string_view, KiCompileFileIndex> slots[] = {
			{ "enbdepthoffield.fx", KiCompileFileIndex::DepthOfField },
			{ "enbbloom.fx", KiCompileFileIndex::Bloom },
			{ "enblens.fx", KiCompileFileIndex::Lens },
			{ "enbadaptation.fx", KiCompileFileIndex::Adaptation },
			{ "enbeffect.fx", KiCompileFileIndex::MainProcessing },
			{ "enbeffectpostpass.fx", KiCompileFileIndex::PostProcessing },
		};
		for (const auto& [name, index] : slots)
			if (name == effectName)
				return index;
		return std::nullopt;
	}

	bool IsEncryptedSource(std::string_view source)
	{
		return source.starts_with("KIEFX");
	}

	/** @brief Maps the game root's enbseries onto the selected preset's for one ENBExt_Compile call. */
	struct CompileRedirect
	{
		std::wstring from;
		std::wstring to;
		uint32_t opens = 0;
	};

	static thread_local CompileRedirect* activeRedirect = nullptr;

	/** @brief Rewrites a path under the root's enbseries to the preset's, if this thread has an active redirect. */
	static std::optional<std::wstring> RedirectPath(LPCWSTR path)
	{
		if (!activeRedirect || !path)
			return std::nullopt;
		std::error_code ec;
		auto full = std::filesystem::absolute(path, ec).native();
		const auto& from = activeRedirect->from;
		if (ec || full.size() < from.size() || _wcsnicmp(full.c_str(), from.c_str(), from.size()) != 0 ||
			(full.size() > from.size() && full[from.size()] != L'\\'))
			return std::nullopt;
		return activeRedirect->to + full.substr(from.size());
	}

	/** @brief Whether a file-opening import's result means the file was opened. */
	static bool Opened(HRESULT result) { return SUCCEEDED(result); }
	static bool Opened(FILE* file) { return file != nullptr; }
	static bool Opened(HANDLE handle) { return handle != INVALID_HANDLE_VALUE; }

	/** @brief KiENBExtender import hook that redirects its leading path argument. */
	template <class Signature, bool OpensFile>
	struct PathImportHook;

	template <class R, bool OpensFile, class... Args>
	struct PathImportHook<R(LPCWSTR, Args...), OpensFile>
	{
		static R Thunk(LPCWSTR path, Args... args)
		{
			auto redirected = RedirectPath(path);
			R result = original(redirected ? redirected->c_str() : path, args...);
			if constexpr (OpensFile) {
				if (redirected && Opened(result))
					++activeRedirect->opens;
			}
			return result;
		}
		static inline R (*original)(LPCWSTR, Args...) = nullptr;
	};

	using ReadFileToBlobHook = PathImportHook<HRESULT(LPCWSTR, ID3DBlob**), true>;
	using FiopenHook = PathImportHook<FILE*(LPCWSTR, int, int), true>;
	using CreateFileHook = PathImportHook<HANDLE(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE), true>;
	using GetFileAttributesExHook = PathImportHook<BOOL(LPCWSTR, GET_FILEEX_INFO_LEVELS, LPVOID), false>;
	using FindFirstFileExHook = PathImportHook<HANDLE(LPCWSTR, FINDEX_INFO_LEVELS, LPVOID, FINDEX_SEARCH_OPS, LPVOID, DWORD), false>;
	using FindFirstFileHook = PathImportHook<HANDLE(LPCWSTR, LPWIN32_FIND_DATAW), false>;

	/** @brief Points one of the module's IAT entries at Hook::Thunk, keeping the previous target. */
	template <class Hook>
	static bool PatchImport(HMODULE module, std::string_view dll, std::string_view function)
	{
		auto* entry = SKSE::GetIATPtr<decltype(Hook::original)>(reinterpret_cast<REX::W32::HMODULE>(module), dll, function);
		if (!entry)
			return false;
		assert(!Hook::original);
		Hook::original = *entry;
		REL::safe_write(reinterpret_cast<std::uintptr_t>(entry), reinterpret_cast<std::uintptr_t>(&Hook::Thunk));
		return true;
	}

	/** @brief Hooks every file-reading import of KiENBExtender once; false if any is missing. */
	static bool InstallCompileRedirect(HMODULE module)
	{
		static const bool installed =
			PatchImport<ReadFileToBlobHook>(module, "D3DCOMPILER_47.dll", "D3DReadFileToBlob") &&
			PatchImport<FiopenHook>(module, "MSVCP140.dll", "?_Fiopen@std@@YAPEAU_iobuf@@PEB_WHH@Z") &&
			PatchImport<CreateFileHook>(module, "KERNEL32.dll", "CreateFileW") &&
			PatchImport<GetFileAttributesExHook>(module, "KERNEL32.dll", "GetFileAttributesExW") &&
			PatchImport<FindFirstFileExHook>(module, "KERNEL32.dll", "FindFirstFileExW") &&
			PatchImport<FindFirstFileHook>(module, "KERNEL32.dll", "FindFirstFileW");
		return installed;
	}

	bool CreateEncryptedEffect(const std::filesystem::path& effectPath, winrt::com_ptr<ID3DX11Effect>& effect, std::string& error)
	{
		auto effectName = effectPath.filename().string();
		auto index = GetKiCompileFileIndex(effectName);
		if (!index) {
			error = fmt::format("Encrypted effect '{}' has no ENB Extender compile slot", effectName);
			return false;
		}

		auto* module = GetModuleHandleW(L"KiENBExtender");
		auto compile = module ? reinterpret_cast<KiCompileFn>(GetProcAddress(module, "ENBExt_Compile")) : nullptr;
		if (!compile) {
			error = "Encrypted preset: requires KiLoader and ENB Extender (KiENBExtender.dll)";
			return false;
		}

		// ENBExt_Compile takes no path and always reads <current directory>\enbseries
		const auto rootSeries = std::filesystem::absolute("enbseries");
		std::error_code ec;
		const bool redirecting = !std::filesystem::equivalent(effectPath.parent_path(), rootSeries, ec);
		if (redirecting && !InstallCompileRedirect(module)) {
			error = "Encrypted preset: this ENB Extender version only loads presets from the game folder's enbseries";
			return false;
		}
		CompileRedirect redirect{ rootSeries.native(), std::filesystem::absolute(effectPath.parent_path()).native() };

		winrt::com_ptr<ID3DBlob> code, errors;
		HRESULT hr;
		{
			activeRedirect = redirecting ? &redirect : nullptr;
			const SKSE::stl::scope_exit clearRedirect([]() noexcept { activeRedirect = nullptr; });
			hr = compile(*index, code.put(), errors.put());
		}
		if (redirecting && !redirect.opens) {
			error = "Encrypted preset: ENB Extender did not read the selected preset's files, so it only loads presets from the game folder's enbseries";
			return false;
		}
		if (FAILED(hr) || !code) {
			if (errors) {
				auto* text = static_cast<const char*>(errors->GetBufferPointer());
				error.assign(text, strnlen(text, errors->GetBufferSize()));
			}
			if (error.empty())
				error = fmt::format("ENB Extender compile failed ({:#x})", static_cast<uint32_t>(hr));
			return false;
		}

		if (FAILED(D3DX11CreateEffectFromMemory(code->GetBufferPointer(), code->GetBufferSize(), 0, globals::d3d::device, effect.put()))) {
			error = "Failed to create effect from ENB Extender output";
			return false;
		}
		return true;
	}

	/** @brief Lowercase so it matches KiLoader's prompt after lowercasing; file lookups are case-insensitive. */
	static constexpr std::wstring_view helperFileName = L"enbhelperse.dll";

	/** @brief Real MessageBoxW; Detours repoints it at a trampoline. */
	static auto* RealMessageBoxW = &MessageBoxW;

	/** @brief Picks No when KiLoader's Yes/No prompt lists only ENBHelperSE.dll as missing a loading point. */
	static int WINAPI DetouredMessageBoxW(HWND window, LPCWSTR text, LPCWSTR caption, UINT type)
	{
		HMODULE caller = nullptr;
		GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<LPCWSTR>(_ReturnAddress()), &caller);
		std::wstring message = text ? text : L"";
		std::ranges::transform(message, message.begin(), ::towlower);
		const bool onlyHelperListed = message.find(L'\'' + std::wstring(helperFileName) + L'\'') != std::wstring::npos && message.find(L".dll'") == message.rfind(L".dll'");
		if (caller && caller == GetModuleHandleW(L"KiLoader.dll") && (type & MB_TYPEMASK) == MB_YESNO &&
			onlyHelperListed && message.find(L"loading point") != std::wstring_view::npos) {
			logger::info("[ENBEXTENDER] Skipped KiLoader's prompt for ENBHelperSE.dll: Effects 11 does not use it");
			return IDNO;
		}
		return RealMessageBoxW(window, text, caption, type);
	}

	void SuppressHelperPrompt()
	{
		if (!std::filesystem::exists(std::filesystem::path(L"Data/KiLoader/Plugins") / helperFileName))
			return;
		DetourTransactionBegin();
		DetourUpdateThread(GetCurrentThread());
		DetourAttach(reinterpret_cast<PVOID*>(&RealMessageBoxW), reinterpret_cast<PVOID>(&DetouredMessageBoxW));
		if (const auto result = DetourTransactionCommit(); result != NO_ERROR)
			logger::warn("[ENBEXTENDER] Could not hook MessageBoxW ({}); KiLoader will still prompt about ENBHelperSE.dll", result);
	}

	/** @brief Collects the normalized keys of one ini section (case-insensitive section match). */
	static std::unordered_set<std::string> ReadIniSectionKeys(const std::filesystem::path& iniPath, const std::string& section)
	{
		std::unordered_set<std::string> keys;
		std::ifstream file(iniPath);
		std::string line;
		bool inSection = false;
		while (std::getline(file, line)) {
			Trim(line, " \t\r");
			if (line.empty() || line[0] == ';')
				continue;
			if (line[0] == '[') {
				auto close = line.find(']');
				inSection = close != std::string::npos && _stricmp(line.substr(1, close - 1).c_str(), section.c_str()) == 0;
				continue;
			}
			auto equals = line.find('=');
			if (!inSection || equals == std::string::npos)
				continue;
			std::string key = line.substr(0, equals);
			Trim(key);
			if (!key.empty())
				keys.insert(Effect::NormalizeIniKey(key));
		}
		return keys;
	}

	/** @brief Group paths in declaration order, one per UIGroupBegin/End marker, starting with the root scope. */
	static std::vector<std::string> CollectGroupScopes(Effect& effect)
	{
		std::vector<std::string> scopes{ std::string{} };
		D3DX11_EFFECT_DESC effectDesc;
		if (FAILED(effect.effect->GetDesc(&effectDesc)))
			return scopes;

		std::vector<std::string> groupStack;
		for (UINT i = 0; i < effectDesc.GlobalVariables; ++i) {
			auto* variable = effect.effect->GetVariableByIndex(i);
			D3DX11_EFFECT_TYPE_DESC typeDesc;
			if (!variable || !variable->IsValid() || FAILED(variable->GetType()->GetDesc(&typeDesc)))
				continue;
			if (typeDesc.Class != D3D_SVC_OBJECT || typeDesc.Type != D3D_SVT_STRING)
				continue;

			if (IsTruthy(effect.GetUIAnnotation(variable, "UIGroupBegin"))) {
				std::string groupName = GetStringVariableValue(variable);
				if (groupName.empty())
					groupName = effect.GetUIAnnotation(variable, "UIGroup");
				if (groupName.empty())
					continue;
				groupStack.push_back(groupName);
			} else if (IsTruthy(effect.GetUIAnnotation(variable, "UIGroupEnd")) && !groupStack.empty()) {
				groupStack.pop_back();
			} else {
				continue;
			}
			scopes.push_back(BuildGroupPath(groupStack));
		}
		return scopes;
	}

	static bool HasStoredValue(const Effect::UIVariable& field, const std::string& key, const std::unordered_set<std::string>& keys)
	{
		if (!Effect::IsPerComponentVector(field))
			return keys.contains(key);
		for (int c = 0; c < Effect::GetComponentCount(field.type); ++c)
			if (keys.contains(key + Effect::kComponentSuffixes[c]))
				return true;
		return false;
	}

	// Ki may include UIGroup in UIName, or return a qualified UIName alone.
	static void ResolveQualifiedNames(Effect& effect, const std::unordered_set<std::string>& keys)
	{
		auto visitKeys = [](const Effect::UIVariable& field, const std::string& key, auto visit) {
			visit(key);
			if (Effect::IsPerComponentVector(field))
				for (int c = 0; c < Effect::GetComponentCount(field.type); ++c)
					visit(key + Effect::kComponentSuffixes[c]);
		};
		std::unordered_map<std::string, size_t> occupied;
		auto reserve = [&](const std::string& key) { ++occupied[key]; };
		auto unique = [&](const Effect::UIVariable& field, const std::string& key) {
			bool result = true;
			visitKeys(field, key, [&](const std::string& address) {
				if (occupied.at(address) != 1)
					result = false;
			});
			return result;
		};
		auto candidate = [&](const Effect::UIVariable& field) {
			if (field.group.empty() || field.hasRootAlias || field.isDefine || !field.uniqueName.empty() ||
				!field.displayName.starts_with(field.group + ".") || field.displayName.size() == field.group.size() + 1)
				return false;
			return HasStoredValue(field, Effect::NormalizeIniKey(field.displayName), keys) ||
			       HasStoredValue(field, Effect::NormalizeIniKey(Effect::GetVariableIniKey(field)), keys);
		};
		// Count original and proposed addresses before changing any names.
		std::vector<Effect::UIVariable*> candidates, aliases;
		for (auto& field : effect.uiVariables) {
			if (field.isLabel || (!field.effectVariable && !field.isDefine))
				continue;
			const auto key = Effect::NormalizeIniKey(Effect::GetVariableIniKey(field));
			visitKeys(field, key, reserve);
			if (field.hasRootAlias)
				aliases.push_back(&field);
			else if (candidate(field))
				candidates.push_back(&field);
		}

		for (const auto* field : candidates)
			visitKeys(*field, Effect::NormalizeIniKey(field->displayName), reserve);
		for (auto* field : candidates) {
			const auto previous = Effect::GetVariableIniKey(*field);
			const auto key = Effect::NormalizeIniKey(previous);
			if (!unique(*field, Effect::NormalizeIniKey(field->displayName)) || !unique(*field, key))
				continue;
			field->legacyKey = previous;
			field->displayName.erase(0, field->group.size() + 1);
			// Existing edits stay at the address older builds wrote. New edits use the single prefix.
			if (Effect::IsPerComponentVector(*field)) {
				for (int c = 0; c < Effect::GetComponentCount(field->type); ++c)
					field->useLegacyKey[c] = keys.contains(key + Effect::kComponentSuffixes[c]);
			} else {
				field->useLegacyKey[0] = keys.contains(key);
			}
		}

		for (const auto* field : aliases)
			visitKeys(*field, Effect::NormalizeIniKey(field->displayName), reserve);
		for (auto* field : aliases)
			field->hasRootAlias = unique(*field, Effect::NormalizeIniKey(field->displayName));

		// Only resolved, distinct sibling addresses provide evidence for a flat vector.
		std::unordered_map<std::string, size_t> owners, stored;
		std::unordered_set<std::string> siblings;
		for (const auto& field : effect.uiVariables) {
			if (field.isLabel || (!field.effectVariable && !field.isDefine))
				continue;
			const auto key = Effect::NormalizeIniKey(Effect::GetVariableIniKey(field));
			const auto dot = key.rfind('.');
			if (dot == std::string::npos)
				continue;
			const auto leaf = key.substr(dot + 1);
			++owners[leaf];
			if (!field.isDefine && field.uniqueName.empty() && keys.contains(key) && siblings.insert(key).second)
				++stored[leaf];
		}

		for (auto& field : effect.uiVariables) {
			if (field.isLabel || field.isDefine || !field.effectVariable || !field.uniqueName.empty())
				continue;
			if (!Effect::IsPerComponentVector(field) || field.isTopLevel || (!field.group.empty() && field.legacyKey.empty()))
				continue;
			const auto key = Effect::NormalizeIniKey(Effect::GetVariableIniKey(field));
			const auto dot = key.rfind('.');
			if (dot == std::string::npos || dot == 0 || dot + 1 == key.size())
				continue;
			const auto leaf = key.substr(dot + 1);
			bool grouped = false, missing = false;
			bool blocked = occupied.contains(leaf) || owners.at(leaf) != 1;
			for (int c = 0; c < Effect::GetComponentCount(field.type); ++c) {
				const auto suffix = Effect::kComponentSuffixes[c];
				const bool present = keys.contains(key + suffix);
				grouped |= present;
				missing |= !present && keys.contains(leaf + suffix);
				blocked |= occupied.contains(leaf + suffix);
			}
			if (!grouped || !missing || blocked)
				continue;

			// Dots can be literal. Without UIGroup require a sibling stored
			// under two distinct prefixes, such as A.Level and B.Level.
			const auto prefix = key.substr(0, dot + 1);
			if (!field.legacyKey.empty() || std::ranges::any_of(siblings, [&](const auto& sibling) {
					if (!sibling.starts_with(prefix))
						return false;
					const auto it = stored.find(sibling.substr(prefix.size()));
					return it != stored.end() && it->second > 1;
				}))
				field.componentAlias = leaf;
		}
	}

	static void RecoverScopes(Effect& effect, const std::vector<std::string>& scopes, const std::unordered_set<std::string>& keys, const std::filesystem::path& iniPath)
	{
		std::vector<Effect::UIVariable*> vars;
		for (auto& uiVar : effect.uiVariables)
			if (!uiVar.isLabel && !uiVar.isDefine && !uiVar.isTopLevel && uiVar.group.empty() && uiVar.uniqueName.empty() && uiVar.effectVariable)
				vars.push_back(&uiVar);
		if (vars.empty())
			return;

		std::unordered_map<std::string, uint32_t> scopeIds;
		std::vector<uint32_t> scopeIdOf(scopes.size());
		std::vector<const std::string*> uniqueScopes;
		for (size_t scope = 0; scope < scopes.size(); ++scope) {
			auto [it, inserted] = scopeIds.try_emplace(scopes[scope], static_cast<uint32_t>(uniqueScopes.size()));
			if (inserted)
				uniqueScopes.push_back(&it->first);
			scopeIdOf[scope] = it->second;
		}

		// A scoped ini hit beats a root hit, which beats a miss
		static constexpr uint8_t scopedHitCost = 0, rootHitCost = 1, missCost = 4;
		const size_t varCount = vars.size(), scopeCount = scopes.size(), uniqueCount = uniqueScopes.size();
		std::vector<uint8_t> cost(varCount * uniqueCount);
		for (size_t var = 0; var < varCount; ++var) {
			const auto& field = *vars[var];
			for (size_t unique = 0; unique < uniqueCount; ++unique) {
				const auto& scope = *uniqueScopes[unique];
				auto key = Effect::NormalizeIniKey(scope.empty() ? field.displayName : scope + "." + field.displayName);
				const bool found = HasStoredValue(field, key, keys);
				cost[var * uniqueCount + unique] = found ? (scope.empty() ? rootHitCost : scopedHitCost) : missCost;
			}
		}

		// A leftover root key does not break a tie between equally good group matches.
		std::vector<size_t> preferred(varCount, uniqueCount);
		std::unordered_map<std::string, std::vector<size_t>> occurrences;
		for (size_t var = 0; var < varCount; ++var)
			occurrences[Effect::NormalizeIniKey(vars[var]->displayName)].push_back(var);
		for (const auto& [label, rows] : occurrences) {
			if (rows.size() < 2)
				continue;
			const auto first = cost.begin() + rows.front() * uniqueCount;
			if (!std::ranges::all_of(rows, [&](size_t row) {
					return std::equal(first, first + uniqueCount, cost.begin() + row * uniqueCount);
				}))
				continue;
			std::vector<size_t> hits;
			for (size_t unique = 0; unique < uniqueCount; ++unique)
				if (first[unique] == scopedHitCost)
					hits.push_back(unique);
			if (hits.size() == rows.size())
				for (size_t i = 0; i < rows.size(); ++i)
					preferred[rows[i]] = hits[i];
		}

		// All preferences together must cost less than one point in the original search.
		auto score = [&](size_t var, size_t scope) {
			const auto id = scopeIdOf[scope];
			const bool penalty = preferred[var] != uniqueCount && preferred[var] != id;
			return cost[var * uniqueCount + id] * (varCount + 1) + penalty;
		};

		// Variables and group markers share declaration order, so pick the cheapest non-decreasing scope sequence
		std::vector<size_t> total(scopeCount), next(scopeCount);
		std::vector<uint32_t> from(varCount * scopeCount);
		for (size_t scope = 0; scope < scopeCount; ++scope)
			total[scope] = score(0, scope);
		for (size_t var = 1; var < varCount; ++var) {
			size_t best = SIZE_MAX;
			uint32_t bestScope = 0;
			for (size_t scope = 0; scope < scopeCount; ++scope) {
				if (total[scope] < best) {
					best = total[scope];
					bestScope = static_cast<uint32_t>(scope);
				}
				next[scope] = best + score(var, scope);
				from[var * scopeCount + scope] = bestScope;
			}
			std::swap(total, next);
		}

		size_t scope = std::min_element(total.begin(), total.end()) - total.begin();
		size_t matched = 0;
		for (size_t var = varCount; var-- > 0;) {
			auto& field = *vars[var];
			const bool hit = cost[var * uniqueCount + scopeIdOf[scope]] < missCost;
			// Neighbouring markers can force a qualified label into an unrelated scope.
			const bool qualified = cost[var * uniqueCount] == rootHitCost && field.displayName.find('.') != std::string::npos;
			if (hit || !qualified)
				field.group = scopes[scope];
			// A repeated prefix needs the same per-component handling as an explicit UIGroup.
			field.hasRootAlias = !field.group.empty() && !(qualified && field.displayName.starts_with(field.group + "."));
			if (hit || qualified)
				++matched;
			scope = from[var * scopeCount + scope];
		}

		logger::info("[ENBEXTENDER] Recovered groups for encrypted '{}': {}/{} parameters matched '{}'", effect.GetName(), matched, varCount, iniPath.filename().string());
	}

	void ResolveCompiledGroups(Effect& effect, const std::filesystem::path& iniPath)
	{
		auto keys = ReadIniSectionKeys(iniPath, effect.GetName());
		auto scopes = CollectGroupScopes(effect);
		if (keys.empty())
			return;
		if (scopes.size() >= 2)
			RecoverScopes(effect, scopes, keys, iniPath);
		ResolveQualifiedNames(effect, keys);
	}
}
