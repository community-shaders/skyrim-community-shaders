#pragma once

// The keys that earlier sessions built pipelines for (ORGModuleServices' KeyList), in the shader cache's folders. A start builds them ahead.

#include <ORGModuleServices/KeyList.h>

#include <string>
#include <string_view>

namespace SceneRenderer
{
	/** @brief So a broken file cannot make startup build without bound. */
	inline constexpr std::size_t kMaxKeysPerTag = 4096;

	/** @brief Data/ShaderCacheORG/v3/<a_file>. Lives until the process ends, since a build may record a key during teardown. a_label is for the log. */
	org::services::KeyList& MakeKeyList(std::wstring_view a_file, std::string a_label, std::string a_version = {});

	/** @brief Data/ShaderCacheORG/pack/<a_file>, the read-only list the package ships. */
	org::services::KeyLines ShippedKeys(std::wstring_view a_file, std::string_view a_label, std::string_view a_version = {});
}
