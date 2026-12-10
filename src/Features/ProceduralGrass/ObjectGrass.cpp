#include "Features/ProceduralGrass.h"

#include "Globals.h"
#include "TopDownOcclusion.h"
#include "Utils/Format.h"

namespace
{
	std::string ObjectTextureKey(std::string_view path)
	{
		std::string key = Util::FixFilePath(std::string(path));
		if (key.starts_with("data/"))
			key.erase(0, 5);
		if (key.starts_with("textures/"))
			key.erase(0, 9);
		return key;
	}
}

void ProceduralGrass::RebuildObjectGrassRules()
{
	objectGrassTextureRules.clear();
	// Paths that name the same texture resolve in sorted order, so the first spelling wins.
	std::vector<const std::string*> paths;
	paths.reserve(settings.objectGrassTextures.size());
	for (const auto& [path, rule] : settings.objectGrassTextures)
		paths.push_back(&path);
	std::sort(paths.begin(), paths.end(), [](const auto* a, const auto* b) { return *a < *b; });
	for (const auto* path : paths) {
		if (!objectGrassTextureRules.try_emplace(ObjectTextureKey(*path), settings.objectGrassTextures.at(*path)).second)
			logger::warn("[Procedural Grass] Object grass rule {} names a texture that already has a rule; ignoring it", *path);
	}
	globals::topDownOcclusion->Invalidate();
}

const ProceduralGrass::Settings::ObjectGrassRule* ProceduralGrass::GetObjectGrassRule(std::string_view texturePath) const
{
	const auto found = objectGrassTextureRules.find(ObjectTextureKey(texturePath));
	return found != objectGrassTextureRules.end() ? &found->second : nullptr;
}

uint8_t ProceduralGrass::GetObjectGrassType(const Settings::ObjectGrassRule& rule) const
{
	if (rule.LandTexture.empty())
		return 1u;
	const auto found = textureSelection.find(rule.LandTexture);
	if (found == textureSelection.end() || rule.Variant >= found->second.ids.size())
		return 0u;
	return found->second.ids[rule.Variant];
}
