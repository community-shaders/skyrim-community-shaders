#pragma once

// Interior Sun's window rules (InteriorSunWindows.json), as Drawcall Limit Fix's integration reads them
// (DCLF::Integrations::InteriorSun). The rules are loaded once, at DataLoaded, and never change after that.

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
	 * @brief Any thread. Whether the window shadows' hooks, passes and shader code (INTERIOR_SUN_WINDOWS) are there: with the
	 * feature. Settings::WindowShadows turns them on and off while the game runs, and off they draw and hold nothing.
	 */
	bool Wanted();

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

	/** @brief Any thread after DataLoaded. The rule code of a_property's material by its diffuse texture, as the D3D11 path's scan matches it. */
	std::uint32_t RuleCode(const RE::BSShaderProperty& a_property);

	/** @brief Any thread after DataLoaded. Whether a rule code's panes are transmitOnly. */
	bool TransmitOnly(std::uint32_t a_code);

	/** @brief Any thread after DataLoaded. a_reference's mesh class. Runs in a copy group member. */
	std::uint32_t MeshClassOf(const RE::TESObjectREFR& a_reference);

	/** @brief Any thread after DataLoaded. Whether a pane of rule code a_code on a mesh of class a_class passes its rule's mesh lists. */
	bool Passes(std::uint32_t a_code, std::uint32_t a_class);

	/** @brief A rule's diffuse texture's view, and what draws its pane into the entry maps: the mask's view, and transmit-only. */
	struct PaneTexture
	{
		ID3D11ShaderResourceView* mask = nullptr;  // the rule's mask, or the diffuse itself
		bool transmitOnly = false;
	};

	/** @brief Any thread after DataLoaded. The rule whose source diffuse texture is a_diffuse (a material record's t0), or null. */
	const PaneTexture* PaneTextureOf(const ID3D11ShaderResourceView* a_diffuse);

	/** @brief Any thread after DataLoaded. Whether any rule was loaded. */
	bool HasRules();

	/**
	 * @brief Any thread after DataLoaded. The rules whose mesh lists Drawcall Limit Fix applies inexactly: the listed rules past
	 * code 29, and the rules of meshes past the last mesh class. Their panes pass when the mesh passes any rule sharing the code
	 * or class. Empty for an exact load.
	 */
	const std::vector<std::string>& InexactRules();
}
