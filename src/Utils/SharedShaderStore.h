#pragma once

#include <memory>
#include <string_view>

namespace org::services
{
	class ShaderStore;
}

/// The plugin's one shader store. FXC and DXC builds share it, and a cache folder can only have one owner.
namespace Util
{
	/// Subdirectory of Data/ShaderCache holding the store. v3 is the pack-file layout. A start deletes every other
	/// entry of Data/ShaderCache except kShippedCacheDirName, so the v2 folder of loose artifact files goes once, and v3 is rebuilt.
	inline constexpr std::wstring_view kShaderStoreDirName = L"v3";

	/// Subdirectory of Data/ShaderCache with the read-only lists the package ships (DCLF's pipeline and engine draw program
	/// manifests). The mod installs it, so neither the start's cleanup nor deleting the disk cache may touch it.
	inline constexpr std::wstring_view kShippedCacheDirName = L"pack";

	/// Whether a_name, an entry directly under Data/ShaderCache, is one the cache sweeps keep.
	inline bool KeptShaderCacheEntry(std::wstring_view a_name) { return a_name == kShaderStoreDirName || a_name == kShippedCacheDirName; }

	/// The store, opened on first use. Settings must be loaded by then: the disk cache setting decides whether it saves anything.
	std::shared_ptr<org::services::ShaderStore> SharedShaderStore();

	/// Whether the store saves what it builds (the disk cache is on), so a build it already made can be read back instead of kept
	/// in memory. Opens the store.
	bool ShaderStoreSaves();

	/// Source files may have changed, so the store must read them again. Does nothing before the store is opened, so this
	/// is safe at any time: ShaderCache::Clear also runs at exit, when it is too late to open the store.
	void BeginShaderStoreGeneration();

	/// Call when a batch of builds ends: saves the index now and logs what the batch cost.
	void FinishShaderStoreBatch(std::string_view a_batch);
}
