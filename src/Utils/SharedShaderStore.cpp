#include "Utils/SharedShaderStore.h"

#include <ORGModuleServices/ShaderStore.h>

#include "Globals.h"
#include "RenderGraph/Async/Lanes.h"
#include "ShaderCache.h"
#include "State.h"

namespace Util
{
	namespace
	{
		std::atomic<org::services::ShaderStore*> g_openedStore{ nullptr };
	}

	std::shared_ptr<org::services::ShaderStore> SharedShaderStore()
	{
		// Never destroyed. ~ShaderCache runs among the static destructors and still uses the store, and the
		// index is saved as it changes, so nothing is lost at exit. Windows releases the store's mutex.
		static const auto* store = new std::shared_ptr<org::services::ShaderStore>([] {
			org::services::ShaderStoreOptions options;
			options.sourceRoot = L"Data";
			options.cacheDirectory = ShaderStoreFolder();
			options.shippedDirectory = ShippedCacheFolder() / L"shaders";
			options.persistent = SIE::ShaderCache::Instance().IsDiskCache();
			options.maxBytes = static_cast<uint64_t>(globals::state->shaderStoreMaxMB.load(std::memory_order_relaxed)) << 20;
			// The periodic index save writes a file: the blocking lane.
			options.scheduleAfter = [](std::chrono::milliseconds a_delay, std::function<void()> a_save) {
				return RenderGraph::Frame::DetachAfter(a_delay, RenderGraph::Frame::Executor::Streaming, "shader store save", std::move(a_save));
			};
			const bool persistent = options.persistent;
			auto created = std::make_shared<org::services::ShaderStore>(std::move(options));
			if (!created->OwnsIndex())
				logger::warn("Another game instance owns the shader cache: this one uses it but will not save its index");
			if (persistent) {
				const auto info = created->IndexInfo();
				logger::info(
					"Shader store opened: {} variants, {} artifacts, {} MB stored ({} MB before compression), {} packs, {} MB on disk, {} recovered, {} lost, "
					"{} orphan variants removed, {} evicted, {} packs compacted ({} MB copied, {} MB freed). Index {:.1f} ms, packs {:.1f} ms, compaction {:.1f} ms.",
					info.variants, info.artifactsAtStart, info.storedBytes >> 20, info.rawBytes >> 20, info.packsAtStart, info.packBytesAtStart >> 20,
					info.recoveredAtStart, info.droppedAtStart, info.orphanVariantsAtStart, info.artifactsEvicted, info.packsCompacted, info.compactedBytes >> 20, info.reclaimedBytes >> 20,
					info.indexLoadMicroseconds / 1000.0, info.packScanMicroseconds / 1000.0, info.compactMicroseconds / 1000.0);
				logger::info("Shipped shader stores: {} variants, {} artifacts", info.shippedVariants, info.shippedArtifacts);
				if (info.overCapBytes)
					logger::warn("Shader store is {} MB over its size limit, because recent starts used all of it. Raise the limit in Advanced settings if you switch between builds or feature sets.", info.overCapBytes >> 20);
			}
			g_openedStore = created.get();
			return created;
		}());
		return *store;
	}

	void BeginShaderStoreGeneration()
	{
		if (auto* store = g_openedStore.load())
			store->BeginGeneration();
	}

	void FinishShaderStoreBatch(std::string_view a_batch)
	{
		const auto store = SharedShaderStore();
		store->Flush();
		const auto info = store->IndexInfo();
		logger::info("Shader store after {}: {} Index: {} variants, {} dependency sets, {} entries, {} files, {} KB saved.", a_batch, store->Summary(), info.variants, info.dependencySets,
			info.dependencyEntries, info.files, info.savedBytes >> 10);
	}
}
