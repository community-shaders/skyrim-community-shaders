#include "InteriorSunWindows.h"
#include "InteriorSun.h"

#include "Features/InteriorSunWindowEntries.h"

#include "I18n/I18n.h"
#include "Menu.h"
#include "Menu/ThemeManager.h"
#include "Snapshot/Holders.h"
#include "Utils/DebugSection.h"
#include "Utils/FileSystem.h"
#include "Utils/Format.h"

#define I18N_KEY_PREFIX "feature.interior_sun."

namespace
{
	struct WindowTextureRule
	{
		RE::NiSourceTexturePtr mask;
		bool useDiffuseMask{};
		bool transmitOnly{};
		std::uint8_t code{};  // InteriorSunWindows::RuleCode; 0 while its mask could not be loaded: the glass is no window
		std::optional<std::vector<std::string>> whitelist;
		std::vector<std::string> blacklist;

		bool Matches(const std::string& mesh) const
		{
			return (!whitelist || std::ranges::find(*whitelist, mesh) != whitelist->end()) &&
			       std::ranges::find(blacklist, mesh) == blacklist.end();
		}

		bool HasMask() const { return useDiffuseMask || (mask && mask->rendererTexture && mask->rendererTexture->resourceView); }
	};

	struct WindowState
	{
		std::unordered_map<std::string, WindowTextureRule> masks;
		// DCLF's view of the rules (IndexWindowRules). The diffuses are held so their views stay the ones materials bind.
		std::vector<RE::NiSourceTexturePtr> diffuses;
		std::unordered_map<const ID3D11ShaderResourceView*, InteriorSunWindows::PaneTexture> paneTextures;
		std::unordered_map<std::string, std::uint8_t> meshClasses;                                         // by mesh path; a mesh no list names is class 0
		std::array<std::bitset<InteriorSunWindows::kMeshClasses>, InteriorSunWindows::kRuleCodes> passes;  // by rule code, then mesh class
		std::bitset<InteriorSunWindows::kRuleCodes> transmitCodes;
		std::vector<std::string> inexactRules;
	};
	WindowState windows;

	std::string AssetPath(const char* path, std::string_view directory)
	{
		if (!path || !*path)
			return {};
		auto normalized = Util::FixFilePath(path);
		if (normalized.starts_with('/'))
			normalized.erase(0, 1);
		if (normalized.starts_with("data/"))
			normalized.erase(0, 5);
		if (!normalized.starts_with(directory))
			normalized.insert(0, directory);
		return normalized;
	}

	/** @brief A DDS file the game loads and keeps, or null. */
	RE::NiSourceTexturePtr LoadTexture(const std::string& path)
	{
		RE::NiPointer<RE::NiTexture> texture;
		if (RE::BSResourceNiBinaryStream(path).good())
			RE::BSShaderManager::GetTexture(path.c_str(), true, texture, false);
		return RE::NiSourceTexturePtr(texture && texture->GetRTTI() == globals::rtti::NiSourceTextureRTTI.get() ? static_cast<RE::NiSourceTexture*>(texture.get()) : nullptr);
	}

	bool ReadMeshList(const json& list, std::vector<std::string>& meshes)
	{
		if (!list.is_array())
			return false;
		for (const auto& item : list) {
			if (!item.is_string())
				return false;
			auto mesh = AssetPath(item.get_ref<const std::string&>().c_str(), "meshes/");
			if (!mesh.ends_with(".nif"))
				return false;
			meshes.push_back(std::move(mesh));
		}
		return true;
	}

	const WindowTextureRule* FindTextureRule(const char* path)
	{
		if (!path || !*path)
			return nullptr;
		thread_local std::map<std::string, const WindowTextureRule*, std::less<>> cache;
		if (const auto cached = cache.find(path); cached != cache.end())
			return cached->second;
		const auto key = AssetPath(path, "textures/");
		auto it = windows.masks.find(key);
		constexpr std::string_view pbr = "textures/pbr/";
		if (it == windows.masks.end() && key.starts_with(pbr))
			it = windows.masks.find("textures/" + key.substr(pbr.size()));
		const auto* rule = it != windows.masks.end() ? &it->second : nullptr;
		cache.emplace(path, rule);
		return rule;
	}

	const WindowTextureRule* FindWindowTexture(RE::BSShaderMaterial* material, RE::NiSourceTexture*& diffuse)
	{
		const char* path{};
		if (material->GetType() == RE::BSShaderMaterial::Type::kLighting) {
			auto lighting = static_cast<RE::BSLightingShaderMaterialBase*>(material);
			diffuse = lighting->diffuseTexture.get();
			path = lighting->textureSet ? lighting->textureSet->GetTexturePath(RE::BSTextureSet::Texture::kDiffuse) : nullptr;
		} else if (material->GetType() == RE::BSShaderMaterial::Type::kEffect) {
			auto effect = static_cast<RE::BSEffectShaderMaterial*>(material);
			diffuse = effect->sourceTexture.get();
			path = effect->sourceTexturePath.c_str();
		}
		for (const char* candidate : { diffuse ? diffuse->name.c_str() : nullptr, path }) {
			if (const auto* rule = FindTextureRule(candidate))
				return rule;
		}
		return nullptr;
	}

	std::string MeshPath(RE::TESObjectREFR* ref)
	{
		auto* base = ref ? ref->GetBaseObject() : nullptr;
		auto* model = base ? base->As<RE::TESModel>() : nullptr;
		return AssetPath(model ? model->GetModel() : nullptr, "meshes/");
	}
}

void InteriorSun::LoadWindowTextures()
{
	auto path = Util::PathHelpers::GetCommunityShaderPath() / "InteriorSun" / "InteriorSunWindows.json";
	std::error_code ec;
	if (!std::filesystem::exists(path, ec))
		return;
	auto config = Util::FileHelpers::ReadJsonObject(path, "Interior Sun window textures");
	if (!config)
		return;
	for (const auto& [source, value] : config->items()) {
		auto key = AssetPath(source.c_str(), "textures/");
		auto original = std::filesystem::path(key);
		if (original.has_root_path() || std::ranges::find(original, "..") != original.end() || original.extension() != ".dds")
			continue;
		WindowTextureRule rule;
		const json* mask = &value;
		if (value.is_object()) {
			if ((value.contains("whitelist") && !ReadMeshList(value.at("whitelist"), rule.whitelist.emplace())) ||
				(value.contains("blacklist") && !ReadMeshList(value.at("blacklist"), rule.blacklist))) {
				logger::warn("[Interior Sun] Invalid mesh list for {}", source);
				continue;
			}
			if (const auto it = value.find("transmitOnly"); it != value.end()) {
				if (!it->is_boolean()) {
					logger::warn("[Interior Sun] Invalid transmitOnly value for {}", source);
					continue;
				}
				rule.transmitOnly = it->get<bool>();
			}
			mask = value.contains("mask") ? &value.at("mask") : nullptr;
		}
		if (!mask || mask->is_null()) {
			rule.useDiffuseMask = true;
			windows.masks.emplace(key, std::move(rule));
			continue;
		}
		if (!mask->is_string())
			continue;
		auto file = std::filesystem::path(mask->get<std::string>());
		if (!file.has_filename() || file != file.filename() || Util::FixFilePath(file.extension().string()) != ".dds") {
			logger::warn("[Interior Sun] Invalid sibling DDS mapping for {}", source);
			continue;
		}
		auto replacement = (original.parent_path() / file).make_preferred().string();
		rule.mask = LoadTexture(replacement);
		if (!rule.mask)
			logger::warn("[Interior Sun] Could not load window shadow texture {}", replacement);
		windows.masks.emplace(key, std::move(rule));
	}
	logger::info("[Interior Sun] Loaded {} window texture mappings", windows.masks.size());
	IndexWindowRules();
}

void InteriorSun::SetupResources()
{
	DCLF::Integrations::InteriorSun::WindowEntries::Setup();
}

void InteriorSun::IndexWindowRules()
{
	namespace W = InteriorSunWindows;
	std::vector<std::pair<const std::string*, WindowTextureRule*>> rules;
	for (auto& [key, rule] : windows.masks)
		rules.emplace_back(&key, &rule);
	std::ranges::sort(rules, [](const auto& a, const auto& b) { return *a.first < *b.first; });

	// Codes: listed rules take one each in path order until the shared codes.
	std::vector<std::pair<const std::string*, WindowTextureRule*>> listed;
	std::uint32_t nextCode = W::kRuleCodeFirstListed;
	for (auto& [key, rule] : rules) {
		if (!rule->HasMask())
			continue;
		if (!rule->whitelist && rule->blacklist.empty()) {
			rule->code = static_cast<std::uint8_t>(rule->transmitOnly ? W::kRuleCodeTransmitUnlisted : 1u);
			continue;
		}
		listed.emplace_back(key, rule);
		if (nextCode < W::kRuleCodeShared) {
			rule->code = static_cast<std::uint8_t>(nextCode++);
		} else {
			rule->code = static_cast<std::uint8_t>(rule->transmitOnly ? W::kRuleCodeSharedTransmit : W::kRuleCodeShared);
			windows.inexactRules.push_back(*key);
		}
		windows.transmitCodes[rule->code] = rule->transmitOnly;
	}
	windows.transmitCodes[W::kRuleCodeTransmitUnlisted] = true;
	windows.transmitCodes[W::kRuleCodeSharedTransmit] = true;

	// Mesh classes: meshes that pass the same listed rules share a class. Class 0 is what a mesh no list names passes.
	const auto passesOf = [&](const std::string& a_mesh) {
		std::vector<bool> passes(listed.size());
		for (std::size_t r = 0; r < listed.size(); ++r)
			passes[r] = listed[r].second->Matches(a_mesh);
		return passes;
	};
	std::set<std::string> named;
	for (const auto& [key, rule] : listed) {
		if (rule->whitelist)
			named.insert(rule->whitelist->begin(), rule->whitelist->end());
		named.insert(rule->blacklist.begin(), rule->blacklist.end());
	}
	std::map<std::vector<bool>, std::uint8_t> classes{ { passesOf({}), std::uint8_t(0) } };
	std::vector<std::vector<bool>> classPasses{ passesOf({}) };
	for (const auto& mesh : named) {
		auto passes = passesOf(mesh);
		auto it = classes.find(passes);
		if (it == classes.end()) {
			if (classPasses.size() == W::kMeshClasses) {
				// Past the last class, the last class passes what any of its meshes passes.
				auto& last = classPasses.back();
				for (std::size_t r = 0; r < passes.size(); ++r)
					if (passes[r] != last[r]) {
						last[r] = true;
						windows.inexactRules.push_back(*listed[r].first);
					}
				windows.meshClasses.emplace(mesh, std::uint8_t(W::kMeshClasses - 1));
				continue;
			}
			it = classes.emplace(passes, static_cast<std::uint8_t>(classPasses.size())).first;
			classPasses.push_back(std::move(passes));
		}
		if (it->second != 0)
			windows.meshClasses.emplace(mesh, it->second);
	}
	windows.passes[1].set();
	windows.passes[W::kRuleCodeTransmitUnlisted].set();
	for (std::size_t c = 0; c < classPasses.size(); ++c)
		for (std::size_t r = 0; r < listed.size(); ++r)
			if (classPasses[c][r])
				windows.passes[listed[r].second->code][c] = true;
	std::ranges::sort(windows.inexactRules);
	windows.inexactRules.erase(std::ranges::unique(windows.inexactRules).begin(), windows.inexactRules.end());
	if (!windows.inexactRules.empty())
		logger::warn("[Interior Sun] Drawcall Limit Fix applies the mesh lists of {} window rules inexactly: a pane passes when its mesh passes any rule sharing its code or class",
			windows.inexactRules.size());

	// A material binds the texture at a rule's path or its PBR twin.
	for (auto& [key, rule] : rules) {
		constexpr std::string_view textures = "textures/";
		for (const auto& path : { *key, "textures/pbr/" + key->substr(textures.size()) }) {
			// The twin can have a rule of its own.
			if (path != *key && windows.masks.contains(path))
				continue;
			const auto texture = LoadTexture(std::filesystem::path(path).make_preferred().string());
			auto* diffuse = texture.get();
			if (!diffuse)
				continue;
			auto* mask = rule->useDiffuseMask ? diffuse : rule->mask.get();
			auto* diffuseView = diffuse->rendererTexture ? REX::W32::AsReal(diffuse->rendererTexture->resourceView) : nullptr;
			auto* maskView = mask && mask->rendererTexture ? REX::W32::AsReal(mask->rendererTexture->resourceView) : nullptr;
			if (!diffuseView || !maskView)
				continue;
			windows.diffuses.push_back(texture);
			windows.paneTextures.emplace(diffuseView, InteriorSunWindows::PaneTexture{ .mask = maskView, .transmitOnly = rule->transmitOnly });
		}
	}
}

namespace
{
	using ShaderFlag = RE::BSShaderProperty::EShaderPropertyFlag;

	/**
	 * Runs as a mesh loads, on the loading thread, before a reference can bind an outside colour, which
	 * clears Own Emit. A copy of a bound property lacks the flag too, but the engine copies extra data with the geometry, so the tag is
	 * on every copy. The tag is on the geometry, not the property: plugins add extra data to the properties of glowing meshes from
	 * threads of their own, without the engine's lock.
	 */
	struct BSLightingShaderProperty_SetupGeometry
	{
		static bool thunk(RE::BSLightingShaderProperty* a_property, RE::BSGeometry* a_geometry)
		{
			static const RE::BSFixedString key{ InteriorSunWindows::kOwnEmitExtra };
			if (a_geometry && a_property->flags.all(ShaderFlag::kExternalEmittance, ShaderFlag::kOwnEmit) && !a_geometry->HasExtraData(key))
				if (const RE::NiPointer tag{ RE::NiIntegerExtraData::Create(key, 1) })
					a_geometry->AddExtraData(tag.get());
			return func(a_property, a_geometry);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
}

namespace InteriorSunWindows
{
	void InstallHooks()
	{
		stl::write_vfunc<0x27, BSLightingShaderProperty_SetupGeometry>(RE::VTABLE_BSLightingShaderProperty[0]);
	}

	std::uint32_t RuleCode(const RE::BSShaderMaterial* a_material)
	{
		if (windows.masks.empty() || !a_material)
			return 0;
		RE::NiSourceTexture* diffuse{};
		const auto* rule = FindWindowTexture(const_cast<RE::BSShaderMaterial*>(a_material), diffuse);
		return rule ? rule->code : 0u;
	}

	bool TransmitOnly(std::uint32_t a_code) { return a_code < kRuleCodes && windows.transmitCodes[a_code]; }

	std::uint32_t MeshClassOf(const RE::TESObjectREFR& a_reference)
	{
		if (windows.meshClasses.empty())
			return 0;
		const auto it = windows.meshClasses.find(MeshPath(const_cast<RE::TESObjectREFR*>(&a_reference)));
		return it != windows.meshClasses.end() ? it->second : 0u;
	}

	bool Passes(std::uint32_t a_code, std::uint32_t a_class) { return a_code < kRuleCodes && a_class < kMeshClasses && windows.passes[a_code][a_class]; }

	const PaneTexture* PaneTextureOf(const ID3D11ShaderResourceView* a_diffuse)
	{
		const auto it = windows.paneTextures.find(a_diffuse);
		return it != windows.paneTextures.end() ? &it->second : nullptr;
	}

	bool HasRules() { return !windows.masks.empty(); }

	const std::vector<std::string>& InexactRules() { return windows.inexactRules; }
}

namespace
{
	namespace H = ::Snapshot::Holders;
	[[maybe_unused]] const bool g_windowRuleHolders = H::Register({ .name = "InteriorSun.WindowRules", .bound = H::Bound::Process, .side = H::Side::Any, .count = [] { return H::Count{ .items = static_cast<std::uint32_t>(windows.masks.size() + windows.diffuses.size()) }; }, .limit = "fixed: a mask and up to two diffuses per rule, loaded once", .holds = "the window rules' mask and diffuse textures" });
}

void InteriorSun::DrawDebugSection()
{
	Util::DebugSection section;
	if (!section)
		return;
	if (const auto& inexact = InteriorSunWindows::InexactRules(); !inexact.empty()) {
		const auto& theme = Menu::GetSingleton()->GetTheme();
		ImGui::TextColored(theme.StatusPalette.Warning, T(TKEY("inexact_mesh_lists"), "Drawcall Limit Fix applies the mesh lists of %u window rules inexactly: their panes pass when the mesh passes any rule sharing their code or class."),
			unsigned(inexact.size()));
		for (const auto& rule : inexact)
			ImGui::BulletText("%s", rule.c_str());
	} else {
		ImGui::TextDisabled("%s", T(TKEY("no_inexact_mesh_lists"), "Drawcall Limit Fix applies every window rule exactly."));
	}
}
#undef I18N_KEY_PREFIX
