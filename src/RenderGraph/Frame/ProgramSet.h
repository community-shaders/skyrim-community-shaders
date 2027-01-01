#pragma once

#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/Frame/Observed.h"
#include "RenderGraph/ProgramService.h"

#include <algorithm>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

/**
* @brief Programs for a set of keys that the frame meets, such as a renderer's draw states. Queue a key known at setup, and Want one met
* later: the next revision starts once its program is built. A client that reads the set depends on Var() and reads For(a_in), and
* the frame reads Adopted(). Both are null for a key with no program yet, which is then not drawn. A failed build is fatal.
*
* Render thread only. The set stays at one address, and its name must be unique in the session.
*/
namespace RenderGraph::Frame
{
	template <class Key, class P>
	class ProgramSet
	{
	public:
		using Desc = typename P::Desc;
		using Describe = std::function<Desc(const Key&)>;
		using Map = std::map<Key, std::shared_ptr<const P>>;

		ProgramSet(std::string_view a_name, Describe a_describe) :
			name(a_name), describe(std::move(a_describe)), wanted(a_name)
		{
			declared = DeclareProgram(
				name, DependsOn(wanted.Var()), [this](const Inputs& a_in) { return BatchFor(a_in); },
				[cache = cache](const Batch& a_batch) { return Build(cache, a_batch); });
		}

		ProgramSet(const ProgramSet&) = delete;
		ProgramSet& operator=(const ProgramSet&) = delete;

		/** @brief At setup it joins CS's setup batch; later it gates the next revision. */
		void Queue(const Key& a_key)
		{
			if (Wanted(a_key))
				return;
			if (auto fixed = Programs::Queue(name, describe(a_key)))
				queued.emplace(a_key, std::move(fixed));
		}

		/** @brief True when a_key was new. */
		bool Want(const Key& a_key)
		{
			if (Wanted(a_key))
				return false;
			latest.insert(std::lower_bound(latest.begin(), latest.end(), a_key), a_key);
			wanted.Observe(latest);
			return true;
		}

		bool Wanted(const Key& a_key) const { return queued.contains(a_key) || std::binary_search(latest.begin(), latest.end(), a_key); }

		/** @brief For a client that reads the set: DependsOn(set.Var(), ...). */
		auto Var() const { return wanted.Var(); }

		/** @brief In a client's key or make. */
		std::shared_ptr<const P> For(const Inputs& a_in, const Key& a_key) const
		{
			if (const auto found = queued.find(a_key); found != queued.end())
				return found->second.Ready() ? found->second.Get() : nullptr;
			return Lookup(declared.For(a_in), a_key);
		}

		/** @brief In the frame. */
		std::shared_ptr<const P> Adopted(const Key& a_key) const
		{
			if (const auto found = queued.find(a_key); found != queued.end())
				return found->second.Ready() ? found->second.Get() : nullptr;
			return Lookup(Revision::Adopted().Program(declared), a_key);
		}

	private:
		/** @brief Every program built so far. The programs lane runs several builds at once. */
		struct Cache
		{
			std::mutex mutex;
			Map built;
		};

		/** @brief A revision's keys, and the descriptions of those no build has yet. */
		struct Batch
		{
			std::vector<Key> keys;  // sorted
			std::vector<std::pair<Key, Desc>> missing;
			bool operator==(const Batch& a_other) const { return keys == a_other.keys; }
		};

		Batch BatchFor(const Inputs& a_in) const
		{
			Batch batch;
			if (const auto* keys = wanted.Get(a_in))
				batch.keys = *keys;
			for (const auto& key : batch.keys) {
				bool built = false;
				{
					const std::lock_guard lock(cache->mutex);
					built = cache->built.contains(key);
				}
				if (built)
					continue;
				Desc desc = describe(key);
				Programs::ResolveDefines(desc);
				batch.missing.emplace_back(key, std::move(desc));
			}
			return batch;
		}

		/** @brief On the programs lane. Null when a build failed. */
		static std::shared_ptr<const Map> Build(const std::shared_ptr<Cache>& a_cache, const Batch& a_batch)
		{
			for (const auto& [key, desc] : a_batch.missing) {
				{
					const std::lock_guard lock(a_cache->mutex);
					if (a_cache->built.contains(key))
						continue;
				}
				auto program = Programs::Load(desc);
				if (!program)
					return nullptr;
				const std::lock_guard lock(a_cache->mutex);
				a_cache->built.try_emplace(key, std::move(program));
			}
			auto map = std::make_shared<Map>();
			const std::lock_guard lock(a_cache->mutex);
			for (const auto& key : a_batch.keys) {
				const auto found = a_cache->built.find(key);
				if (found == a_cache->built.end())
					return nullptr;
				map->emplace(key, found->second);
			}
			return map;
		}

		static std::shared_ptr<const P> Lookup(const std::shared_ptr<const Map>& a_map, const Key& a_key)
		{
			if (!a_map)
				return nullptr;
			const auto found = a_map->find(a_key);
			return found == a_map->end() ? nullptr : found->second;
		}

		std::string name;
		Describe describe;
		std::shared_ptr<Cache> cache = std::make_shared<Cache>();
		Observed<std::vector<Key>> wanted;
		std::vector<Key> latest;  // sorted
		std::map<Key, Programs::Fixed<P>> queued;
		DeclaredProgram<Map> declared;
	};
}
