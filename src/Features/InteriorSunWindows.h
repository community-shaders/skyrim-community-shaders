#pragma once

// Interior Sun's window rules (InteriorSunWindows.json), as Drawcall Limit Fix's integration reads them.
// They are loaded once, at DataLoaded, and never change after that, so any thread may read them from then on.

#include <cstdint>
#include <string>
#include <vector>

struct ID3D11ShaderResourceView;

namespace RE
{
	class BSShaderProperty;
	class TESObjectREFR;
}

namespace InteriorSunWindows
{
	/**
	 * @brief A property's rule code, 5 bits: 0 for no rule, 1 and 2 for any rule without mesh lists (2 is transmitOnly), 3 to 29
	 * for one rule with mesh lists each, and 30 and 31 for the listed rules past those (31 is transmitOnly), which share a code.
	 */
	inline constexpr std::uint32_t kRuleCodes = 32;
	inline constexpr std::uint32_t kRuleCodeTransmitUnlisted = 2;
	inline constexpr std::uint32_t kRuleCodeFirstListed = 3;
	inline constexpr std::uint32_t kRuleCodeShared = 30;
	inline constexpr std::uint32_t kRuleCodeSharedTransmit = 31;
	/** @brief Mesh classes: meshes that pass the same listed rules share one. 0 is every mesh no list names. */
	inline constexpr std::uint32_t kMeshClassBits = 8;
	inline constexpr std::uint32_t kMeshClasses = 1u << kMeshClassBits;

	/** @brief By the diffuse texture, 0 for null. The caller holds the material. */
	std::uint32_t RuleCode(const RE::BSShaderMaterial* a_material);

	/**
	 * The integer extra data on a geometry whose property was authored with both External Emittance and Own Emit. The engine clears the
	 * Own Emit flag when it binds an outside colour, so the flag alone does not tell.
	 */
	inline constexpr const char* kOwnEmitExtra = "CommunityShadersExternalOwnEmit";

	/** @brief At PostPostLoad. */
	void InstallHooks();

	bool TransmitOnly(std::uint32_t a_code);

	std::uint32_t MeshClassOf(const RE::TESObjectREFR& a_reference);

	/** @brief Whether a pane of rule code a_code on a mesh of class a_class passes its rule's mesh lists. */
	bool Passes(std::uint32_t a_code, std::uint32_t a_class);

	/** @brief What draws a rule's pane into the entry maps. */
	struct PaneTexture
	{
		ID3D11ShaderResourceView* mask = nullptr;  // the rule's mask, or the diffuse itself
		bool transmitOnly = false;
	};

	/** @brief The rule whose source diffuse texture is a_diffuse (a material record's t0), or null. */
	const PaneTexture* PaneTextureOf(const ID3D11ShaderResourceView* a_diffuse);

	bool HasRules();

	/**
	 * @brief The rules whose mesh lists Drawcall Limit Fix applies inexactly: the listed rules past code 29, and the rules of meshes
	 * past the last mesh class. Their panes pass when the mesh passes any rule sharing the code or class.
	 */
	const std::vector<std::string>& InexactRules();
}
