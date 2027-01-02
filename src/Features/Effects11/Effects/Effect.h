#pragma once

#include <filesystem>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include <ORGModuleServices/Fx/FxModel.h>
#include <ORGModuleServices/Fx/FxValues.h>

namespace DirectX
{
	class ScratchImage;
}

class Effect
{
public:
	Effect() = default;
	virtual ~Effect() = default;

	// UI technique structure (defined early for use in method declarations)
	struct UITechnique
	{
		std::string techniqueName;  // Actual technique name
		std::string displayName;    // UIName annotation
	};

	// Settings methods
	bool Load();
	/** @brief Writes the values and weather overrides to the preset. @return False when a write failed. */
	bool Save();

	// Effect lifecycle
	virtual bool Apply();   // Unload, parse the file again, load its settings
	virtual void Unload();  // Drop everything the file gave

	bool IsCompiled() const { return filePresent && errors.empty(); }
	/** @brief For a file that loaded and turns out not to run: an error like those of loading it. Applying the effect again clears it. */
	void Fail(std::string a_reason) { errors.push_back(std::move(a_reason)); }
	bool IsFilePresent() const { return filePresent; }
	const std::vector<std::string>& GetErrors() const { return errors; }

	/** @brief Absolute path of this effect's .fx file inside the resolved preset folder. */
	std::filesystem::path GetFilePath() const;

	/** @brief Writes the values only this effect has. */
	virtual void UpdateEffectVariables() {}

	// UI System
	virtual void RenderImGui() {}
	void LoadUIVariables();
	void UpdateUIVariables();

	// Technique selection
	std::string GetSelectedTechnique() const;

	// Pure virtual methods for derived classes to implement
	virtual std::string GetName() const = 0;
	virtual bool IsRequired() const { return false; }

	struct TechniqueBinding
	{
		std::string variableName;
		bool inverted = false;
		int resolvedIndex = -1;
	};

	struct TechniqueInfo
	{
		std::uint32_t index = 0;  ///< In desc->techniques. Two groups can each have a technique of one name.
		std::string renderTargetName;
		std::vector<TechniqueBinding> bindings;
	};

	std::unordered_map<std::string, std::vector<TechniqueInfo>> techniques;

	/** @brief The ResourceName textures' pictures, by that name. The ORG FX runtime makes graph textures of them, then drops them. */
	std::unordered_map<std::string, std::shared_ptr<const DirectX::ScratchImage>> textureFiles;

	// UI Variable System
	enum class UIVariableType
	{
		Float,
		Float2,
		Int,
		Bool,
		Float3,
		Float4
	};

	enum class UIWidgetType
	{
		Default,
		Dropdown,
		Vector,
		Quality,
		Color
	};

	struct UIBindingInfo
	{
		std::string target;
		std::string file;
		std::string property;
		std::string condition;
		bool inverted = false;
	};

	struct UIVariable
	{
		UIVariableType type;
		UIWidgetType widgetType;
		std::string name;
		std::string displayName;
		std::string group;
		org::services::fx::ValueRef value;  // invalid for labels and #define-backed values

		// Value storage
		union
		{
			float floatValue;
			int intValue;
			bool boolValue;
		};

		float vectorValue[4] = { 0.0f, 0.0f, 0.0f, 0.0f };

		float baseFloatValue = 0.0f;
		float baseVectorValue[4] = { 0.0f, 0.0f, 0.0f, 0.0f };

		// The value the effect file gives, before the preset ini is applied ("Reset to default")
		float defaultFloatValue = 0.0f;
		int defaultIntValue = 0;
		bool defaultBoolValue = false;
		float defaultVectorValue[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
		bool hasDefaultValue = false;

		// UI properties
		float floatMin = 0.0f;
		float floatMax = 1.0f;
		int intMin = 0;
		int intMax = 100;
		int ordering = 0;
		int sourceOrder = INT_MAX;
		bool isLabel = false;
		bool isReadOnly = false;
		bool isPatched = false;
		bool isDefine = false;
		bool isHidden = false;
		bool isTopLevel = false;
		std::string uniqueName;
		std::vector<UIBindingInfo> uiBindings;
		bool ignorePerfMode = false;
		bool isWeatherString = false;
		bool isWeatherOnlyString = false;

		// Weather separation ("ExteriorWeather" or "Weather")
		std::string separation;
		// Parsed time period from UIName (e.g. "Dawn", "Day", "Night", "Interior")
		std::string timePeriod;

		std::vector<std::string> dropdownItems;
	};

	std::vector<UIVariable> uiVariables;

	static bool IsWeatherSeparated(const UIVariable& uiVar) { return !uiVar.separation.empty() && uiVar.separation != "None"; }
	/** @brief True for a vector saved as one key per component (KeyX, KeyY, ...). */
	static bool IsPerComponentVector(const UIVariable& uiVar);
	/** @brief Ini key suffixes of a per-component vector's components. */
	static constexpr const char* kComponentSuffixes[] = { "X", "Y", "Z", "W" };
	/** @brief Component count of a Float or FloatN variable. */
	static int GetComponentCount(UIVariableType type);
	/** @brief The ini key a variable is saved under: its UniqueName, else Group.UIName. */
	static std::string GetVariableIniKey(const UIVariable& uiVar);
	/** @brief Matches INI keys regardless of case and spaces around dots. */
	static std::string NormalizeIniKey(std::string_view key);
	static void CaptureBaseValue(UIVariable& uiVar);
	/** @brief Records the current value as the shader default. Only meaningful before the ini is applied. */
	static void CaptureDefaultValue(UIVariable& uiVar);
	/** @brief Restores the shader default captured by CaptureDefaultValue. @return False when none was captured. */
	static bool RestoreDefaultValue(UIVariable& uiVar);
	void CaptureBaseValues();
	/** @brief Writes edited weather values to their files. @return False when a write failed. */
	virtual bool SaveWeatherOverrides() { return true; }

	struct GroupMeta
	{
		std::string displayName;
		int ordering = 0;
		bool defaultOpen = false;
		bool hasOrdering = false;
		bool isTopLevel = false;
	};
	std::unordered_map<std::string, GroupMeta> groupMeta;

	struct TechniqueDropdownMeta
	{
		std::string name = "Technique";
		std::string group;
		std::string groupName;
		bool groupOpen = false;
		bool visible = true;
		bool topLevel = false;
		int ordering = 1;
	};
	TechniqueDropdownMeta techniqueDropdown;

	// UI technique selection (indexed by uint, only includes annotated techniques)
	std::vector<UITechnique> uiTechniques;
	uint32_t selectedTechniqueIndex = 0;

	// Error tracking
	bool filePresent = false;
	std::vector<std::string> errors;
	/** @brief Why the render graph cannot run the loaded file, else empty. Not one of errors, which mean that the file did not load. */
	std::string graphError;

	/** @brief The preprocessed text after the DXC rewrites (FxRewrite.h), which the ORG FX runtime lowers. */
	std::string preprocessedSource;

	/** @brief What the effect declares, parsed from preprocessedSource. Null until the effect loads. */
	std::shared_ptr<const org::services::fx::EffectDesc> desc;

	/** @brief The uniforms' values, which the ORG FX runtime copies into each pass's region. A reload makes a new object. */
	std::shared_ptr<org::services::fx::Values> values;

	// Source-parsed group map and declaration order (the parsed effect lists its variables by kind)
	std::unordered_map<std::string, std::string> sourceGroupMap;
	std::unordered_map<std::string, int> sourceOrderMap;

	// Separators stored separately from UI variables (first-class tree nodes)
	struct SeparatorInfo
	{
		std::string name;
		std::string group;
		int sourceOrder = INT_MAX;
		int ordering = 0;
		bool hasOrdering = false;
		bool isTopLevel = false;
	};
	std::vector<SeparatorInfo> separators;

	// Extern bindings (camera matrices etc. updated per-frame)
	struct ExternBindingInfo
	{
		std::string bindingName;
		org::services::fx::ValueRef variable;
	};
	std::vector<ExternBindingInfo> externBindings;

	struct UIDefineInfo
	{
		std::string defineName;
		std::string displayName;
		std::string group;
		std::string type;
		std::string value;
		std::string widget;
		std::string list;
		std::string annotations;
		int intMin = 0;
		int intMax = 100;
		float floatMin = 0.0f;
		float floatMax = 1.0f;
		int ordering = 0;
		bool hasExplicitOrdering = false;
	};

	std::vector<UIDefineInfo> uiDefines;

	/** @brief Copies a_size bytes into the uniform of that name. False when it has none of that size. */
	bool SetVectorVariable(const std::string& variableName, const void* data, uint32_t size);

	void UpdateExternBindings();

	/** @brief The uniform of that name; invalid when the effect has none. */
	org::services::fx::ValueRef GetValue(const std::string& name);

	virtual bool IsTechniqueEnabled(TechniqueInfo&) { return true; }

private:
	bool LoadFXFile();
	std::unordered_map<std::string, org::services::fx::ValueRef> valueCache;

	/** @brief A file that cannot be read is logged, and its texture is black. */
	void LoadTextureFiles();

	void LoadTechniques();
	void LoadUITechniques();

	void LoadUIVariableValue(UIVariable& uiVar);
	/** @brief Rewrites and parses one preprocessed text. False, with the parse error, when it does not parse. */
	bool ParseText(std::string a_text, std::string& a_error);
	void LoadVariableFromString(UIVariable& uiVar, const std::string& value);

	/** @brief Each ini key once, with the last value written to it, in first-write order. */
	std::vector<std::pair<std::string, std::string>> SerializeValues() const;
	/** @brief Records the current values as the ones on disk. */
	void CaptureSavedValues();

	/// Ini values as last loaded or saved, so Save writes only edited keys and an unedited preset needs no write access.
	std::unordered_map<std::string, std::string> savedValues;
};