#include "Vram/Attribution.h"

#include "Feature.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "Utils/Format.h"

#include <algorithm>
#include <cctype>
#include <mutex>
#include <unordered_map>

namespace Vram
{
	namespace
	{
		// Name prefixes that are not a feature's short name, by the owner they name.
		const std::unordered_map<std::string, std::string>& Aliases()
		{
			static const std::unordered_map<std::string, std::string> aliases = {
				// D3D11 "Prefix::" names
				{ "ssgi", "ScreenSpaceGI" },
				{ "llf", "LightLimitFix" },
				{ "sss", "SubsurfaceScattering" },
				{ "hdr", "HDRDisplay" },
				{ "ibl", "ImageBasedLighting" },
				{ "state", "Core" },
				{ "dof", "PostProcessing" },
				{ "physicalglare", "PostProcessing" },
				{ "motionblur", "PostProcessing" },
				{ "lensflare", "PostProcessing" },
				{ "texturemanager", "Effects11" },
				{ "enbdepthoffield", "Effects11" },
				{ "enbadaptation", "Effects11" },
				{ "enbeffectpostpass", "Effects11" },
				// Render-graph "cs.<x>." names
				{ "dclf", "DrawcallLimitFix" },
				{ "org", "RenderGraph" },
			};
			return aliases;
		}

		// The feature a prefix names, by short name or alias, else the prefix (CS's subsystems: Main, Deferred, Menu, ...).
		std::string Resolve(std::string_view a_prefix)
		{
			const std::string lower = Util::ToLower(std::string(a_prefix));
			if (const auto alias = Aliases().find(lower); alias != Aliases().end())
				return "CS/" + alias->second;
			for (auto* feature : Feature::GetFeatureList())
				if (Util::ToLower(feature->GetShortName()) == lower)
					return "CS/" + feature->GetShortName();
			return "CS/" + std::string(a_prefix);
		}
	}

	std::string OwnerFromD3DName(std::string_view a_name)
	{
		const auto separator = a_name.find("::");
		if (separator == std::string_view::npos || separator == 0)
			return {};
		const auto prefix = a_name.substr(0, separator);
		for (char c : prefix)
			if (!std::isalnum(static_cast<unsigned char>(c)) && c != '_')
				return {};
		return Resolve(prefix);
	}

	std::string OwnerFromResourceName(std::string_view a_name)
	{
		// The graph's own ("org.staged-uploads", "ORG frame arena", "UploadManager page").
		if (a_name.starts_with("org.") || a_name.starts_with("ORG ") || a_name.starts_with("UploadManager"))
			return "ORG/Internal";
		// "Engine::TriShape VB", "Engine::Skin bones": by the name's first word.
		if (constexpr std::string_view kEngine = "Engine::"; a_name.starts_with(kEngine)) {
			const auto rest = a_name.substr(kEngine.size());
			const auto kind = rest.substr(0, rest.find(' '));
			return kind.empty() ? std::string("Game/Engine") : "Game/Engine/" + std::string(kind);
		}
		if (!a_name.starts_with("cs."))
			return {};
		if (const char* feature = RenderGraphRuntime::FeatureOf(a_name))
			return std::string("CS/") + feature;
		const auto rest = a_name.substr(3);
		const auto end = rest.find('.');
		const auto prefix = rest.substr(0, end);
		return prefix.empty() ? std::string() : Resolve(prefix);
	}

	const char* GameTextureOwner(std::string_view a_path)
	{
		// "textures\landscape\dirt02.dds" (or "data\textures\...") -> "Game/Textures/landscape"
		std::string path = Util::ToLower(std::string(a_path));
		std::ranges::replace(path, '/', '\\');
		for (std::string_view prefix : { "data\\", "textures\\" })
			if (path.starts_with(prefix))
				path.erase(0, prefix.size());
		const auto slash = path.find('\\');
		const std::string folder = slash == std::string::npos ? "(root)" : path.substr(0, slash);

		static std::mutex mutex;
		static std::unordered_map<std::string, std::string> owners;
		std::lock_guard lock(mutex);
		auto& owner = owners[folder];
		if (owner.empty())
			owner = "Game/Textures/" + folder;
		return owner.c_str();
	}
}
