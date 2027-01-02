#include "Effect.h"
#include "EffectReflection.h"
#include "Snapshot/FrameCamera.h"
#include <d3dcompiler.h>
#include <fstream>
#include <sstream>

#include <DirectXTex.h>
#include <ORGModuleServices/Fx/FxParser.h>
#include <ORGModuleServices/Fx/FxRewrite.h>

#include "../ENBExtender.h"
#include "../IniSerialization.h"
#include "../Overlays/PresetOverlays.h"
#include "../PresetManager.h"
#include "Features/Effects11.h"
#include "Features/Effects11/PresetPath.h"
#include "Features/Effects11/SettingsPatches.h"
#include "Features/Effects11/ShaderPatches.h"

std::filesystem::path Effect::GetFilePath() const
{
	return PresetManager::GetSingleton().GetENBSeriesPath() / GetName();
}

bool Effect::Load()
{
	std::filesystem::path iniPath = PresetManager::GetSingleton().GetENBSeriesPath() / (GetName() + ".ini");

	if (!std::filesystem::exists(iniPath)) {
		logger::info("[EFFECTS11] Could not find ini file '{}' for effect '{}', using defaults", iniPath.string(), GetName());
		// Patches force off preset effects that clash with Community Shaders, so they apply without an ini too
		Util::SettingsPatches::Apply(*this);
		CaptureBaseValues();
		CaptureSavedValues();
		return true;
	}

	std::string section = GetName();
	std::transform(section.begin(), section.end(), section.begin(), ::toupper);

	// Build a normalized lookup from INI keys to handle whitespace differences
	// around dots (D3DPreprocess vs ENB's #x produce different spacing).
	std::unordered_multimap<std::string, std::string> normalizedIniKeys;
	{
		std::vector<char> keysBuf(65536);
		DWORD keysLen = GetPrivateProfileStringA(section.c_str(), nullptr, "", keysBuf.data(), static_cast<DWORD>(keysBuf.size()), iniPath.string().c_str());
		const char* p = keysBuf.data();
		while (p < keysBuf.data() + keysLen && *p) {
			std::string iniKey(p);
			normalizedIniKeys.emplace(NormalizeIniKey(iniKey), iniKey);
			p += iniKey.size() + 1;
		}
	}

	auto findIniKey = [&](const std::string& key) -> const std::string& {
		// Save writes the literal key. Only fall back to a different dot spacing when that key is absent.
		auto [first, last] = normalizedIniKeys.equal_range(NormalizeIniKey(key));
		for (auto it = first; it != last; ++it)
			if (_stricmp(it->second.c_str(), key.c_str()) == 0)
				return key;
		return first != last ? first->second : key;
	};

	for (auto& uiVar : uiVariables) {
		if (uiVar.isLabel)
			continue;
		if (!uiVar.value && !uiVar.isDefine)
			continue;
		std::string iniKey = GetVariableIniKey(uiVar);
		if (iniKey.empty())
			continue;

		bool isPerComponent = IsPerComponentVector(uiVar);
		if (isPerComponent) {
			int numComponents = (uiVar.type == UIVariableType::Float2) ? 2 : (uiVar.type == UIVariableType::Float3) ? 3 :
			                                                                                                          4;
			for (int i = 0; i < numComponents; ++i) {
				const auto& realKey = findIniKey(iniKey + kComponentSuffixes[i]);
				std::vector<char> valueBuffer(1024);
				DWORD result = GetPrivateProfileStringA(section.c_str(), realKey.c_str(), "", valueBuffer.data(), 1024, iniPath.string().c_str());
				if (result > 0) {
					try {
						uiVar.vectorValue[i] = std::stof(std::string(valueBuffer.data()));
					} catch (...) {}
				}
			}
			uiVar.value.SetFloatVector(uiVar.vectorValue);
		} else {
			const auto& realKey = findIniKey(iniKey);
			std::vector<char> valueBuffer(1024);
			DWORD result = GetPrivateProfileStringA(section.c_str(), realKey.c_str(), "", valueBuffer.data(), 1024, iniPath.string().c_str());
			if (result > 0) {
				std::string value(valueBuffer.data());
				LoadVariableFromString(uiVar, value);
			}
		}
	}

	if (!uiTechniques.empty()) {
		uint32_t techniqueFromIni = static_cast<uint32_t>(GetPrivateProfileIntA(section.c_str(), "TECHNIQUE", selectedTechniqueIndex + 1, iniPath.string().c_str()));
		if (techniqueFromIni > 0) {
			uint32_t maxIndex = static_cast<uint32_t>(uiTechniques.size() - 1);
			selectedTechniqueIndex = (techniqueFromIni - 1 < maxIndex) ? (techniqueFromIni - 1) : maxIndex;
		} else {
			selectedTechniqueIndex = 0;
		}
	}

	Util::SettingsPatches::Apply(*this);
	CaptureBaseValues();
	CaptureSavedValues();

	logger::debug("[EFFECTS11] Loaded settings from '{}' for effect '{}'", iniPath.string(), GetName());
	return true;
}

void Effect::CaptureBaseValue(UIVariable& uiVar)
{
	if (uiVar.type == UIVariableType::Float)
		uiVar.baseFloatValue = uiVar.floatValue;
	std::copy(std::begin(uiVar.vectorValue), std::end(uiVar.vectorValue), std::begin(uiVar.baseVectorValue));
}

void Effect::CaptureDefaultValue(UIVariable& uiVar)
{
	// #define-backed values are read from the preset ini while preprocessing, so they have no shader default
	if (uiVar.isLabel || uiVar.isDefine || !uiVar.value)
		return;
	switch (uiVar.type) {
	case UIVariableType::Float:
		uiVar.defaultFloatValue = uiVar.floatValue;
		break;
	case UIVariableType::Int:
		uiVar.defaultIntValue = uiVar.intValue;
		break;
	case UIVariableType::Bool:
		uiVar.defaultBoolValue = uiVar.boolValue;
		break;
	default:
		std::copy(std::begin(uiVar.vectorValue), std::end(uiVar.vectorValue), std::begin(uiVar.defaultVectorValue));
		break;
	}
	uiVar.hasDefaultValue = true;
}

bool Effect::RestoreDefaultValue(UIVariable& uiVar)
{
	if (!uiVar.hasDefaultValue)
		return false;
	switch (uiVar.type) {
	case UIVariableType::Float:
		uiVar.floatValue = uiVar.defaultFloatValue;
		break;
	case UIVariableType::Int:
		uiVar.intValue = uiVar.defaultIntValue;
		break;
	case UIVariableType::Bool:
		uiVar.boolValue = uiVar.defaultBoolValue;
		break;
	default:
		std::copy(std::begin(uiVar.defaultVectorValue), std::end(uiVar.defaultVectorValue), std::begin(uiVar.vectorValue));
		break;
	}
	return true;
}

void Effect::CaptureBaseValues()
{
	for (auto& uiVar : uiVariables)
		CaptureBaseValue(uiVar);
}

std::vector<std::pair<std::string, std::string>> Effect::SerializeValues() const
{
	std::vector<std::pair<std::string, std::string>> values;
	std::unordered_map<std::string, size_t> indexByKey;
	// Variables can share an ini key; the last one written wins, as it did on disk
	const auto add = [&](std::string key, std::string value) {
		if (const auto [existing, inserted] = indexByKey.try_emplace(key, values.size()); !inserted)
			values[existing->second].second = std::move(value);
		else
			values.emplace_back(std::move(key), std::move(value));
	};
	for (const auto& uiVar : uiVariables) {
		if (uiVar.isLabel || uiVar.isPatched)
			continue;
		if (!uiVar.value && !uiVar.isDefine)
			continue;
		std::string iniKey = GetVariableIniKey(uiVar);
		if (iniKey.empty())
			continue;

		const bool useBase = IsWeatherSeparated(uiVar);
		const float* vectorValue = useBase ? uiVar.baseVectorValue : uiVar.vectorValue;

		switch (uiVar.type) {
		case UIVariableType::Float:
			add(std::move(iniKey), Effects11Util::Ini::FormatFloat(useBase ? uiVar.baseFloatValue : uiVar.floatValue));
			break;
		case UIVariableType::Int:
			add(std::move(iniKey), std::to_string(uiVar.intValue));
			break;
		case UIVariableType::Bool:
			add(std::move(iniKey), uiVar.boolValue ? "true" : "false");
			break;
		case UIVariableType::Float2:
		case UIVariableType::Float3:
		case UIVariableType::Float4:
			{
				const int numComponents = GetComponentCount(uiVar.type);
				if (IsPerComponentVector(uiVar)) {
					for (int i = 0; i < numComponents; ++i)
						add(iniKey + kComponentSuffixes[i], Effects11Util::Ini::FormatFloat(vectorValue[i]));
				} else {
					add(std::move(iniKey), Effects11Util::Ini::FormatFloatList({ vectorValue, static_cast<size_t>(numComponents) }));
				}
				break;
			}
		}
	}
	add("TECHNIQUE", std::to_string(selectedTechniqueIndex + 1u));
	return values;
}

void Effect::CaptureSavedValues()
{
	savedValues.clear();
	for (auto& [key, value] : SerializeValues())
		savedValues.insert_or_assign(std::move(key), std::move(value));
}

bool Effect::Save()
{
	// Nothing loaded means nothing to persist; writing would leave stub ini files in the preset
	if (!IsCompiled())
		return true;
	assert(!Overlays::Manager::GetSingleton().IsApplied() && "save inside Overlays::Manager::RemovedScope");

	const std::string iniPath = (PresetManager::GetSingleton().GetENBSeriesPath() / (GetName() + ".ini")).string();

	std::string section = GetName();
	std::transform(section.begin(), section.end(), section.begin(), ::toupper);

	bool ok = true;
	size_t written = 0;
	for (auto& [key, value] : SerializeValues()) {
		if (const auto saved = savedValues.find(key); saved != savedValues.end() && saved->second == value)
			continue;
		if (!WritePrivateProfileStringA(section.c_str(), key.c_str(), value.c_str(), iniPath.c_str())) {
			logger::warn("[EFFECTS11] Failed to write key '{}' to ini file '{}'", key, iniPath);
			ok = false;
			continue;
		}
		savedValues.insert_or_assign(std::move(key), std::move(value));
		++written;
	}

	if (written > 0) {
		WritePrivateProfileStringA(NULL, NULL, NULL, iniPath.c_str());
		logger::info("[EFFECTS11] Saved {} setting(s) to '{}' for effect '{}'", written, iniPath, GetName());
	}

	ok &= SaveWeatherOverrides();
	return ok;
}

bool Effect::Apply()
{
	logger::info("[EFFECTS11] Applying effect '{}'", GetName());

	Unload();

	if (!LoadFXFile()) {
		if (!filePresent) {
			// A missing optional effect is normal, a missing required one means there is no preset
			if (IsRequired()) {
				logger::error("[EFFECTS11] Required effect file not found: '{}'", GetFilePath().string());
				return false;
			}
			logger::info("[EFFECTS11] Effect file not found, skipping: '{}'", GetFilePath().string());
			return true;
		}
		// The file exists but could not be read or parsed; errors holds the specific reason
		logger::error("[EFFECTS11] Failed to load '{}': {}", GetFilePath().string(), errors.empty() ? "unknown error" : errors.back());
		return false;
	}

	if (!Load()) {
		errors.push_back("Failed to load settings");
		logger::error("[EFFECTS11] Failed to load settings for effect '{}'", GetName());
		return false;
	}

	logger::info("[EFFECTS11] Successfully applied effect '{}'", GetName());
	return true;
}

void Effect::Unload()
{
	techniques.clear();
	textureFiles.clear();
	uiVariables.clear();
	separators.clear();
	externBindings.clear();
	uiTechniques.clear();
	selectedTechniqueIndex = 0;
	groupMeta.clear();
	techniqueDropdown = {};
	sourceGroupMap.clear();
	sourceOrderMap.clear();

	valueCache.clear();
	desc.reset();
	values.reset();

	filePresent = false;
	errors.clear();
	graphError.clear();
	preprocessedSource.clear();

	logger::info("[EFFECTS11] Unloaded effect '{}'", GetName());
}

bool Effect::LoadFXFile()
{
	auto filePath = GetFilePath();

	if (!std::filesystem::exists(filePath)) {
		filePresent = false;
		return false;
	}
	filePresent = true;

	std::ifstream mainFile(filePath, std::ios::binary | std::ios::ate);
	if (!mainFile.is_open()) {
		errors.push_back("Failed to open effect file: " + filePath.string());
		return false;
	}

	std::streamsize size = mainFile.tellg();
	if (size < 0) {
		errors.push_back("Failed to determine size of effect file: " + filePath.string());
		return false;
	}
	mainFile.seekg(0, std::ios::beg);
	std::string sourceCode(size, '\0');
	if (!mainFile.read(sourceCode.data(), size)) {
		errors.push_back("Failed to read effect file: " + filePath.string());
		return false;
	}
	mainFile.close();

	if (ENBExtender::IsEncryptedSource(sourceCode)) {
		errors.push_back("Encrypted preset file (KIEFX): Community Shaders runs presets from their source, so encrypted ones do not work. Use an unencrypted version of the preset");
		return false;
	}

	auto enbseriesPath = filePath.parent_path();
	auto iniFilePath = enbseriesPath / (GetName() + ".ini");
	std::string iniPathStr = iniFilePath.string();
	std::string iniSection = GetName();
	std::transform(iniSection.begin(), iniSection.end(), iniSection.begin(), ::toupper);

	uiDefines.clear();
	Util::ShaderPatches::Apply(GetName().c_str(), sourceCode);
	ENBExtender::ConvertExtenderSyntax(sourceCode, enbseriesPath, uiDefines, iniPathStr, iniSection);

	std::vector<std::string> stringifyMacros;
	ENBExtender::StripStringifyDefines(sourceCode, stringifyMacros);

	auto filePathStr = filePath.string();

	std::string parseError;
	auto preprocess = [&](const std::string& source, ID3DInclude* include) -> std::string {
		winrt::com_ptr<ID3DBlob> blob, err;
		if (FAILED(D3DPreprocess(source.c_str(), source.size(), filePathStr.c_str(),
				nullptr, include, blob.put(), err.put())) ||
			!blob)
			return {};
		return { static_cast<const char*>(blob->GetBufferPointer()), blob->GetBufferSize() };
	};

	// The first of three texts that parses wins: through the include handler, with the includes inlined, then without the stringify macros.
	bool parsed = false;

	{
		ENBExtender::PresetInclude ppInclude(enbseriesPath, uiDefines, iniPathStr, iniSection);
		auto pp = preprocess(sourceCode, &ppInclude);
		if (!pp.empty()) {
			auto allMacros = stringifyMacros;
			auto& inclMacros = ppInclude.GetStringifyMacros();
			allMacros.insert(allMacros.end(), inclMacros.begin(), inclMacros.end());
			if (!allMacros.empty())
				ENBExtender::ExpandStringifyMacros(pp, allMacros);
			ENBExtender::ParseSourceGroupScopes(pp, *this);
			ENBExtender::StripLineDirectives(pp);
			parsed = ParseText(std::move(pp), parseError);
		}
	}

	if (!parsed) {
		std::vector<std::filesystem::path> dirs = { enbseriesPath };
		std::unordered_set<std::string> visited;
		auto inlined = ENBExtender::InlineIncludes(sourceCode, enbseriesPath, iniPathStr, iniSection, dirs, visited, uiDefines);
		ENBExtender::ExpandStringificationMacros(inlined);
		if (auto pp = preprocess(inlined, nullptr); !pp.empty()) {
			ENBExtender::ParseSourceGroupScopes(pp, *this);
			ENBExtender::StripLineDirectives(pp);
			parsed = ParseText(std::move(pp), parseError);
		}
	}

	if (!parsed) {
		ENBExtender::PresetInclude ppInclude(enbseriesPath, uiDefines, iniPathStr, iniSection);
		if (auto pp = preprocess(sourceCode, &ppInclude); !pp.empty()) {
			ENBExtender::StripLineDirectives(pp);
			parsed = ParseText(std::move(pp), parseError);
		}
	}

	if (!parsed) {
		errors.push_back(parseError.empty() ? "Preprocessing failed" : parseError);
		return false;
	}

	values = std::make_shared<org::services::fx::Values>(desc);
	LoadTextureFiles();
	LoadTechniques();
	LoadUITechniques();

	LoadUIVariables();

	logger::info("[EFFECTS11] Successfully loaded FX file: {}", filePathStr);
	return true;
}

bool Effect::ParseText(std::string a_text, std::string& a_error)
{
	while (!a_text.empty() && a_text.back() == '\0')
		a_text.pop_back();
	auto rewrite = org::services::fx::RewriteForDxc(a_text);
	auto parsed = std::make_shared<org::services::fx::EffectDesc>(org::services::fx::Parse(rewrite.text));
	const auto error = std::ranges::find(parsed->diagnostics, org::services::fx::Severity::Error, &org::services::fx::Diagnostic::severity);
	if (error != parsed->diagnostics.end()) {
		a_error = fmt::format("line {}: {}", error->line, error->message);
		return false;
	}
	for (const auto& d : rewrite.diagnostics)
		logger::info("[EFFECTS11] {} line {}: {}", GetName(), d.line, d.message);
	preprocessedSource = std::move(rewrite.text);
	desc = std::move(parsed);
	return true;
}

void Effect::LoadTextureFiles()
{
	for (const auto* variable : EffectReflection::Globals(*desc)) {
		if (variable->type.cls != org::services::fx::TypeClass::Texture)
			continue;
		const auto file = EffectReflection::VariableAnnotation(variable->annotations, "ResourceName");
		if (file.empty() || textureFiles.contains(file))
			continue;

		const auto folder = PresetManager::GetSingleton().GetENBSeriesPath();
		const auto path = PresetPath::Inside(folder, folder, file);
		if (path.empty()) {
			logger::warn("[EFFECTS11] {}: texture file '{}' is outside the preset's folder and is not loaded", GetName(), file);
			continue;
		}
		auto image = std::make_shared<DirectX::ScratchImage>();
		HRESULT hr = DirectX::LoadFromDDSFile(path.c_str(), DirectX::DDS_FLAGS_NONE, nullptr, *image);
		// PNG color-space metadata must not add hardware sRGB decoding to preset LUT values.
		if (FAILED(hr))
			hr = DirectX::LoadFromWICFile(path.c_str(), DirectX::WIC_FLAGS_IGNORE_SRGB, nullptr, *image);
		if (FAILED(hr)) {
			logger::error("[EFFECTS11] Failed to load texture file: {} (HRESULT: 0x{:08X})", path.string(), static_cast<uint32_t>(hr));
			continue;
		}
		textureFiles.emplace(file, std::move(image));
	}
}

void Effect::LoadTechniques()
{
	for (const auto& group : EffectReflection::Groups(*desc)) {
		for (const auto index : group.techniques) {
			const auto& technique = desc->techniques[index];
			std::string key;
			if (group.group) {
				key = group.group->name;
			} else {
				// ENB convention: numbered follow-up techniques (Name1, Name2, ...) belong to the base technique (Name)
				std::string baseName = technique.name;
				while (!baseName.empty() && std::isdigit(static_cast<unsigned char>(baseName.back())))
					baseName.pop_back();

				if (!baseName.empty() && baseName != technique.name && techniques.contains(baseName))
					key = baseName;
				else
					key = technique.name;
			}

			TechniqueInfo info;
			info.name = technique.name;
			info.renderTargetName = EffectReflection::ObjectAnnotation(technique.annotations, "RenderTarget");

			for (int bi = 0; bi < 16; ++bi) {
				std::string bindVal = EffectReflection::ObjectAnnotation(technique.annotations, "UIBinding" + std::to_string(bi));
				if (!bindVal.empty())
					info.bindings.push_back({ bindVal, false });
				std::string invVal = EffectReflection::ObjectAnnotation(technique.annotations, "UIInvBinding" + std::to_string(bi));
				if (!invVal.empty())
					info.bindings.push_back({ invVal, true });
			}

			techniques[key].push_back(std::move(info));
		}
	}
}

void Effect::LoadUITechniques()
{
	uiTechniques.clear();
	selectedTechniqueIndex = 0;

	ENBExtender::LoadTechniqueDropdownMetadata(*this);

	uint32_t defaultIndex = 0;
	auto isDefault = [](const std::string& a_value) { return !a_value.empty() && a_value != "0" && a_value != "false"; };

	for (const auto& group : EffectReflection::Groups(*desc)) {
		if (group.group) {
			std::string uiName = EffectReflection::ObjectAnnotation(group.group->annotations, "UIName");
			if (uiName.empty())
				continue;
			if (isDefault(EffectReflection::ObjectAnnotation(group.group->annotations, "UIDefault")))
				defaultIndex = static_cast<uint32_t>(uiTechniques.size());
			uiTechniques.push_back({ group.group->name, uiName });
		} else {
			for (const auto index : group.techniques) {
				const auto& technique = desc->techniques[index];
				std::string uiName = EffectReflection::ObjectAnnotation(technique.annotations, "UIName");
				if (uiName.empty())
					continue;
				if (isDefault(EffectReflection::ObjectAnnotation(technique.annotations, "UIDefault")))
					defaultIndex = static_cast<uint32_t>(uiTechniques.size());
				uiTechniques.push_back({ technique.name, uiName });
			}
		}
	}

	if (defaultIndex < uiTechniques.size())
		selectedTechniqueIndex = defaultIndex;
}

void Effect::LoadUIVariables()
{
	uiVariables.clear();

	std::vector<std::string> groupStack;

	for (const auto* variable : EffectReflection::Globals(*desc)) {
		if (variable->type.cls == org::services::fx::TypeClass::String) {
			ENBExtender::ProcessExtenderStringVariable(*variable, groupStack, *this);
			continue;
		}

		auto externBinding = EffectReflection::VariableAnnotation(variable->annotations, "ExternBinding");
		if (!externBinding.empty()) {
			externBindings.push_back({ std::move(externBinding), GetValue(variable->name) });
			continue;
		}

		UIVariable uiVar = {};
		if (ENBExtender::CreateUIVariable(uiVar, *variable, GetValue(variable->name), groupStack, *this)) {
			LoadUIVariableValue(uiVar);
			CaptureDefaultValue(uiVar);
			uiVariables.push_back(std::move(uiVar));
		}
	}

	ENBExtender::InsertUIDefines(*this);

	logger::info("[EFFECTS11] Loaded {} UI variables for effect '{}'", uiVariables.size(), GetName());
}

bool Effect::IsPerComponentVector(const UIVariable& uiVar)
{
	return (uiVar.type == UIVariableType::Float2 || uiVar.type == UIVariableType::Float3 || uiVar.type == UIVariableType::Float4) &&
	       uiVar.widgetType != UIWidgetType::Color;
}

int Effect::GetComponentCount(UIVariableType type)
{
	return type == UIVariableType::Float ? 1 : type == UIVariableType::Float2 ? 2 :
	                                       type == UIVariableType::Float3     ? 3 :
	                                                                            4;
}

std::string Effect::GetVariableIniKey(const UIVariable& uiVar)
{
	if (!uiVar.uniqueName.empty())
		return uiVar.uniqueName;
	return uiVar.group.empty() ? uiVar.displayName : uiVar.group + "." + uiVar.displayName;
}

std::string Effect::NormalizeIniKey(std::string_view key)
{
	std::string normalized;
	normalized.reserve(key.size());
	for (size_t i = 0; i < key.size(); ++i) {
		if (key[i] == ' ' && i + 1 < key.size() && key[i + 1] == '.')
			continue;
		if (key[i] == '.' && i + 1 < key.size() && key[i + 1] == ' ') {
			normalized += '.';
			++i;
			continue;
		}
		normalized += static_cast<char>(std::toupper(static_cast<unsigned char>(key[i])));
	}
	return normalized;
}

void Effect::LoadUIVariableValue(UIVariable& uiVar)
{
	switch (uiVar.type) {
	case UIVariableType::Float:
		uiVar.value.GetFloat(uiVar.floatValue);
		break;
	case UIVariableType::Int:
		uiVar.value.GetInt(uiVar.intValue);
		break;
	case UIVariableType::Bool:
		uiVar.value.GetBool(uiVar.boolValue);
		break;
	case UIVariableType::Float2:
	case UIVariableType::Float3:
	case UIVariableType::Float4:
		uiVar.value.GetFloatVector(uiVar.vectorValue);
		break;
	}
}

void Effect::LoadVariableFromString(UIVariable& uiVar, const std::string& value)
{
	try {
		switch (uiVar.type) {
		case UIVariableType::Float:
			uiVar.floatValue = std::stof(value);
			uiVar.value.SetFloat(uiVar.floatValue);
			break;
		case UIVariableType::Int:
			uiVar.intValue = std::stoi(value);
			uiVar.value.SetInt(uiVar.intValue);
			break;
		case UIVariableType::Bool:
			{
				std::string lowerValue = value;
				std::transform(lowerValue.begin(), lowerValue.end(), lowerValue.begin(), ::tolower);
				if (lowerValue == "true" || lowerValue == "1" || lowerValue == "yes" || lowerValue == "on")
					uiVar.boolValue = true;
				else if (lowerValue == "false" || lowerValue == "0" || lowerValue == "no" || lowerValue == "off")
					uiVar.boolValue = false;
				else
					uiVar.boolValue = std::stoi(value) != 0;
				uiVar.value.SetBool(uiVar.boolValue);
			}
			break;
		case UIVariableType::Float2:
		case UIVariableType::Float3:
		case UIVariableType::Float4:
			{
				std::istringstream ss(value);
				int numComponents = (uiVar.type == UIVariableType::Float2) ? 2 : (uiVar.type == UIVariableType::Float3) ? 3 :
				                                                                                                          4;
				for (int i = 0; i < numComponents; ++i) {
					char sep;
					ss >> uiVar.vectorValue[i];
					if (ss.peek() == ',')
						ss >> sep;
				}
				uiVar.value.SetFloatVector(uiVar.vectorValue);
			}
			break;
		}
	} catch (const std::exception& e) {
		logger::warn("[EFFECTS11] Failed to parse value '{}' for variable '{}': {}", value, uiVar.name, e.what());
	}
}

void Effect::UpdateUIVariables()
{
	for (auto& uiVar : uiVariables) {
		if (!uiVar.value)
			continue;

		switch (uiVar.type) {
		case UIVariableType::Float:
			uiVar.value.SetFloat(uiVar.floatValue);
			break;
		case UIVariableType::Int:
			uiVar.value.SetInt(uiVar.intValue);
			break;
		case UIVariableType::Bool:
			uiVar.value.SetBool(uiVar.boolValue);
			break;
		case UIVariableType::Float2:
		case UIVariableType::Float3:
		case UIVariableType::Float4:
			uiVar.value.SetFloatVector(uiVar.vectorValue);
			break;
		}
	}
}

org::services::fx::ValueRef Effect::GetValue(const std::string& name)
{
	const auto [it, inserted] = valueCache.try_emplace(name);
	if (inserted && values)
		it->second = values->Find(name);
	return it->second;
}

bool Effect::SetVectorVariable(const std::string& variableName, const void* data, uint32_t size)
{
	return GetValue(variableName).SetRawValue(data, 0, size);
}

std::string Effect::GetSelectedTechnique() const
{
	if (selectedTechniqueIndex < uiTechniques.size())
		return uiTechniques[selectedTechniqueIndex].techniqueName;
	if (!techniques.empty())
		return techniques.begin()->first;
	return "";
}

void Effect::UpdateExternBindings()
{
	if (externBindings.empty())
		return;

	auto& fb = Snapshot::FrameCamera::Post();
	auto invView = fb.GetCameraViewInverse();
	auto wvp = fb.GetCameraViewProj();
	auto invWvp = fb.GetCameraViewProjInverse();

	for (auto& eb : externBindings) {
		auto* vec = &eb.variable;
		if (!*vec)
			continue;

		if (eb.bindingName == "InvCamRotMatColumn0")
			vec->SetFloatVector(reinterpret_cast<const float*>(&invView.m[0]));
		else if (eb.bindingName == "InvCamRotMatColumn1")
			vec->SetFloatVector(reinterpret_cast<const float*>(&invView.m[1]));
		else if (eb.bindingName == "InvCamRotMatColumn2")
			vec->SetFloatVector(reinterpret_cast<const float*>(&invView.m[2]));
		else if (eb.bindingName == "WVPMatColumn0")
			vec->SetFloatVector(reinterpret_cast<const float*>(&wvp.m[0]));
		else if (eb.bindingName == "WVPMatColumn1")
			vec->SetFloatVector(reinterpret_cast<const float*>(&wvp.m[1]));
		else if (eb.bindingName == "WVPMatColumn2")
			vec->SetFloatVector(reinterpret_cast<const float*>(&wvp.m[2]));
		else if (eb.bindingName == "WVPMatColumn3")
			vec->SetFloatVector(reinterpret_cast<const float*>(&wvp.m[3]));
		else if (eb.bindingName == "InvWVPMatColumn0")
			vec->SetFloatVector(reinterpret_cast<const float*>(&invWvp.m[0]));
		else if (eb.bindingName == "InvWVPMatColumn1")
			vec->SetFloatVector(reinterpret_cast<const float*>(&invWvp.m[1]));
		else if (eb.bindingName == "InvWVPMatColumn2")
			vec->SetFloatVector(reinterpret_cast<const float*>(&invWvp.m[2]));
		else if (eb.bindingName == "InvWVPMatColumn3")
			vec->SetFloatVector(reinterpret_cast<const float*>(&invWvp.m[3]));
	}
}
