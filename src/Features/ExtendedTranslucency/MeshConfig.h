#pragma once

#include "../ExtendedTranslucency.h"

#include <cstdint>
#include <string>

/**
 * @brief Per-mesh Extended Translucency configuration.
 *
 * Meshes are identified by "<nif path>|<shape name>" (lower case, forward slashes, no "meshes/" prefix).
 * A mesh can be left Automatic (NIF extra data, then the global default), forced to the global Default,
 * Disabled, assigned a named Preset shared with other meshes, or given its own Custom parameters.
 * Overrides and presets are stored in Data/SKSE/Plugins/CommunityShaders/ExtendedTranslucency/MeshOverrides.json.
 */
namespace ETMeshConfig
{
	using Params = ExtendedTranslucency::MaterialParams;

	enum class Category : int
	{
		Armor,
		Weapon,
		HeadHair,
		ActorOther,
		World,
		Effect,
		Unknown,
		Count
	};

	enum class Mode : int
	{
		Automatic,  ///< No entry: NIF extra data, then the global default (with its filters).
		Default,    ///< Always use the global default settings, ignoring the default's filters.
		Disabled,   ///< Never apply the effect.
		Preset,     ///< Use a named, shared parameter set.
		Custom      ///< Use parameters owned by this mesh only.
	};

	struct MeshOverride
	{
		Mode mode = Mode::Automatic;
		std::string preset;
		Params custom;
	};

	enum class LookupKind : int
	{
		None,        ///< No override: fall back to NIF extra data / the global default.
		Disabled,    ///< Effect disabled for this mesh.
		UseDefault,  ///< Use the global default parameters unconditionally.
		Params       ///< Use LookupResult::params.
	};

	struct LookupResult
	{
		LookupKind kind = LookupKind::None;
		Params params;
		bool highlight = false;  ///< Tint this mesh in the scene (scene browser selection).
	};

	/// Everything the UI shows about a drawn mesh.
	struct MeshInfo
	{
		std::string key;
		std::string nifPath;
		std::string shapeName;
		std::string owner;  ///< Actor or reference name.
		std::string item;   ///< Worn armor / weapon name.
		Category category = Category::Unknown;
		bool skinned = false;
		bool additive = false;
		uint32_t nifModel = 0;  ///< Material model from NIF extra data, 0 when absent.
		const void* geometry = nullptr;
	};

	/// Loads MeshOverrides.json (missing file = empty configuration). Discards unsaved edits.
	void Load();
	/// Writes MeshOverrides.json. @return false on I/O failure.
	bool Save();
	bool IsDirty();

	/// Render-thread hot path. Cached per geometry; re-resolved only when the configuration changes.
	LookupResult Lookup(RE::BSGeometry* a_geometry);

	/// Builds the key and display info for a geometry.
	MeshInfo Describe(RE::BSGeometry* a_geometry);

	/// Records a drawn translucent geometry while a scene capture is running.
	void Record(RE::BSGeometry* a_geometry, bool a_additive, uint32_t a_nifModel);
	/// Per-frame bookkeeping (capture countdown). Called from ExtendedTranslucency::Reset.
	void OnFrame();

	/// Drops cached lookups and captured geometry pointers (cell change, shader cache clear).
	void ClearCaches();

	/// Draws the presets editor and the scene mesh browser.
	void DrawUI();
}
