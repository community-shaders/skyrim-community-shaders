#pragma once

#include <filesystem>
#include <memory>
#include <string_view>

namespace org::services
{
	class ShaderStore;
}

/// The plugin's one shader store. FXC and DXC builds share it, and a cache folder can only have one owner.
namespace Util
{
	/// The folder of everything this build caches on disk. Not Data/ShaderCache: builds without the render graph keep their cache
	/// there and delete what they don't know, so a user who switches between the two would compile everything at each switch.
	inline constexpr std::wstring_view kShaderCacheRoot = L"Data/ShaderCacheORG";

	/// The store's folder, with the pipeline caches and manifests beside the packs. v3 is the pack-file layout.
	inline std::filesystem::path ShaderStoreFolder() { return std::filesystem::path(kShaderCacheRoot) / L"v3"; }

	/// What the package ships, read-only: DCLF's pipeline and engine draw program manifests, and a store of compiled shaders for
	/// each backend. The mod installs them, so deleting the disk cache leaves them alone.
	inline std::filesystem::path ShippedCacheFolder() { return std::filesystem::path(kShaderCacheRoot) / L"pack"; }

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
