#pragma once

#include <Effects11/d3dx11effect.h>
#include <filesystem>
#include <memory>
#include <winrt/base.h>

#include <ORGModuleServices/Fx/FxModel.h>
#include <ORGModuleServices/Fx/FxValues.h>

#include "../TextureManager.h"
#include "EffectValue.h"
#include "Profiler.h"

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
	virtual bool Apply();   // Clear resources, load settings, recompile, create resources
	virtual void Unload();  // Clear all resources

	bool IsCompiled() const { return filePresent && errors.empty(); }
	bool IsFilePresent() const { return filePresent; }
	const std::vector<std::string>& GetErrors() const { return errors; }

	/** @brief Absolute path of this effect's .fx file inside the resolved preset folder. */
	std::filesystem::path GetFilePath() const;

	virtual void Execute() = 0;
	virtual void UpdateEffectVariables() {}

	// Virtual texture creation function for derived classes to override
	virtual void CreateEffectTextures() {}

	// UI System
	virtual void RenderImGui();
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
		std::string name;
		ID3DX11EffectTechnique* fx11 = nullptr;  // the D3D11 path's technique; null in graph mode
		std::string renderTargetName;
		std::vector<TechniqueBinding> bindings;
		uint32_t passCount = 0;
	};

	Profiler* profiler = nullptr;

	winrt::com_ptr<ID3DX11Effect> effect;
	std::unordered_map<std::string, std::vector<TechniqueInfo>> techniques;

	std::unordered_map<std::string, TextureManager::Texture> effectTextureCache;
	std::unordered_map<std::string, winrt::com_ptr<ID3D11ShaderResourceView>> customTextureCache;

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
		EffectValue value;  // invalid for labels and #define-backed values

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

		// Value compiled into the shader, before the preset ini is applied ("Reset to default")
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
		bool hasRootAlias = false;   ///< Unambiguous ungrouped address for weather files and overlays after group recovery.
		std::string componentAlias;  ///< Legacy component prefix for base INI reads only.
		std::string legacyKey;       ///< Previous double-prefixed address, when unambiguous.
		bool useLegacyKey[4]{};      ///< Keep existing base edits at their original keys, per component.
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

	/**
	 * @brief Graph mode: the preprocessed text (patches, extender syntax, includes, stringify macros, #line stripped) after the
	 * DXC rewrites (FxRewrite.h), which desc was parsed from and the ORG FX runtime lowers. Empty on the D3D11 path.
	 */
	std::string preprocessedSource;

	/**
	 * @brief What the effect declares: parsed from preprocessedSource in graph mode, FX11's reflection on the D3D11 path
	 * (EffectReflection.h). The UI, techniques and bindings read it on both paths. Null until the effect loads.
	 */
	std::shared_ptr<const org::services::fx::EffectDesc> desc;

	/**
	 * @brief Graph mode's uniform values, in place of FX11's: the UI, the common variables and the effect's own write them, and
	 * the ORG FX runtime copies them into each pass's region. A reload makes a new one. Null on the D3D11 path.
	 */
	std::shared_ptr<org::services::fx::Values> values;

	// Source-parsed group map and declaration order (compiled effect reorders variable types)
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
		EffectValue variable;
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

	struct TechniqueSequenceResult
	{
		bool executed = false;  ///< At least one technique wrote the chain output (a_output or a_temp)
		bool inOutput = false;  ///< The chain result is in a_output
		bool inTemp = false;    ///< The chain result is in a_temp
	};

	// Execute a technique sequence with ping-pong rendering
	TechniqueSequenceResult ExecuteTechniqueSequence(const std::string& a_baseTechniqueName, ID3D11ShaderResourceView* a_input, TextureManager::Texture& a_output, TextureManager::Texture& a_temp);

	/** @brief Renders a single technique into output. @return False when the effect or technique is missing or invalid and nothing was rendered. */
	bool ExecuteTechnique(const std::string& techniqueName, TextureManager::Texture& output);

	/** @brief FX11's effect, on the D3D11 path; null in graph mode, where FX11 never compiles the effect. */
	ID3DX11Effect* GetEffect() const { return effect.get(); }

	/** @brief Binds a texture to FX11's variable. Graph mode binds textures by name in the ORG FX runtime, so there it does nothing. */
	bool SetShaderResourceVariable(const std::string& variableName, ID3D11ShaderResourceView* resource);

	// Texture creation helper
	static TextureManager::Texture CreateTexture(uint32_t width, uint32_t height, DXGI_FORMAT format, const std::string& debugName);

	/** @brief Copies a_size bytes into the uniform of that name, as FX11's SetRawValue. False when it has none of that size. */
	bool SetVectorVariable(const std::string& variableName, const void* data, uint32_t size);

	void UpdateExternBindings();
	bool RenderPasses(ID3DX11EffectTechnique* technique, ID3D11RenderTargetView* outputRTV, uint32_t passOffset = 0);

	/** @brief The uniform of that name, on either path; invalid when the effect has none. */
	EffectValue GetValue(const std::string& name);
	TextureManager::Texture* GetCachedCommonTexture(const std::string& name);
	void ClearVariableCache();

	virtual bool IsTechniqueEnabled(TechniqueInfo&) { return true; }

private:
	bool LoadFXFile();
	/** @brief Builds variable, texture, technique and UI state from the created effect. */
	void ReflectCompiledEffect();

	std::unordered_map<std::string, EffectValue> valueCache;
	std::unordered_map<std::string, TextureManager::Texture*> commonTexturePointerCache;
	std::unordered_map<ID3D11RenderTargetView*, std::pair<uint32_t, uint32_t>> rtvDimensionCache;

	void SetupCustomTextures();
	ID3D11ShaderResourceView* LoadTextureFromFile(const std::string& filename);

	void LoadTechniques();
	void LoadUITechniques();
	TextureManager::Texture* GetRenderTarget(const std::string& renderTargetName, TextureManager::Texture* fallback);
	ID3D11ShaderResourceView* CopyPassInput(const TextureManager::Texture& input);
	TextureManager::Texture passInputCopy;

	void LoadUIVariableValue(UIVariable& uiVar);
	/** @brief Graph mode: rewrites and parses one preprocessed text. False, with the parse error, when it does not parse. */
	bool ParseForGraph(std::string a_text, std::string& a_error);
	void LoadVariableFromString(UIVariable& uiVar, const std::string& value);

	/** @brief Each ini key once, with the last value written to it, in first-write order. */
	std::vector<std::pair<std::string, std::string>> SerializeValues() const;
	/** @brief Records the current values as the ones on disk. */
	void CaptureSavedValues();

	/// Ini values as last loaded or saved, so Save writes only edited keys and an unedited preset needs no write access.
	std::unordered_map<std::string, std::string> savedValues;
};