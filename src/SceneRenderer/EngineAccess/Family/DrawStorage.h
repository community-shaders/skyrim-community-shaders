#pragma once

// What an engine draw family's draws read when they are recorded: their constants and their draw counts.
// The draws of a run are known when it is committed, and the passes record after that. So the commit takes storage that
// holds the whole run, and a family has no draw limit.

#include "RenderGraph/FrameStaging.h"
#include "RenderGraph/RunGate.h"

#include <Render/LatchBlock.h>

#include <algorithm>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string_view>
#include <utility>

namespace SceneRenderer::Family
{
	/** @brief Constants and draw counts, a region of each per run. Never resized: recordings name its regions. */
	struct DrawStorage
	{
		std::uint64_t serial = 0;  // differs between storages, for what depends on where the regions are
		std::uint32_t draws = 0;
		std::uint32_t bytes = 0;
		std::shared_ptr<org::LatchBlock> latch;
		std::shared_ptr<::RenderGraph::RunGate> gate;  // an entry per draw, opened by the commit of the run that draws it
	};

	/** @brief Storage for at least a_draws draws with a_bytes bytes of constants. a_client names it, and the log line when a_previous was too small. */
	std::shared_ptr<const DrawStorage> MakeDrawStorage(std::string_view a_client, std::size_t a_draws, std::size_t a_bytes, const DrawStorage* a_previous);

	/**
	 * @brief The runs a client's commits stored, each with the storage its draws are in. Commits run on the render thread. Find and Skips
	 * are for the pass that records the run, on any thread.
	 */
	template <class Run>
	class RunDraws
	{
	public:
		struct Entry
		{
			std::shared_ptr<const Run> run;
			std::shared_ptr<const DrawStorage> storage;
		};

		/**
		 * @brief In the commit of stage run a_at: stores a_run and returns storage for its draws and a_bytes bytes of constants. A null
		 * a_run draws nothing and gets null.
		 */
		std::shared_ptr<const DrawStorage> Store(std::string_view a_client, const org::RunRef& a_at, std::shared_ptr<const Run> a_run, std::size_t a_bytes)
		{
			if (!a_run) {
				entries.Store(a_at, nullptr);
				return nullptr;
			}
			if (!storage || storage->draws < a_run->draws.size() || storage->bytes < a_bytes)
				storage = MakeDrawStorage(a_client, a_run->draws.size(), a_bytes, storage.get());
			entries.Store(a_at, std::make_shared<const Entry>(Entry{ std::move(a_run), storage }));
			return storage;
		}

		/**
		 * @brief Store, then writes every draw's constants, a_constants(draw), one after the other, and opens the entries of those with a
		 * program. a_written: how many draws at the front an earlier commit of the same stage run wrote.
		 */
		template <class Constants>
		void Commit(std::string_view a_client, const org::RunRef& a_at, const std::shared_ptr<const Run>& a_run, Constants&& a_constants, std::size_t a_written = 0)
		{
			using Value = std::remove_cvref_t<decltype(a_constants(a_run->draws.front()))>;
			const auto previous = storage;
			const auto held = Store(a_client, a_at, a_run, a_run ? a_run->draws.size() * sizeof(Value) : 0);
			if (!held)
				return;
			for (std::size_t i = held == previous ? a_written : 0; i < a_run->draws.size(); ++i) {
				const auto& draw = a_run->draws[i];
				held->latch->WriteValue(a_at, static_cast<std::uint32_t>(i * sizeof(Value)), a_constants(draw));
				if (draw.program)
					held->gate->OpenDraw(a_at, static_cast<std::uint32_t>(i), draw.indexCount, 1);
			}
		}

		/** @brief What was committed for a_at, or null. */
		std::shared_ptr<const Entry> Find(const org::RunRef& a_at) const { return entries.Find(a_at); }

		/** @brief Whether a_at's commit opened no draw. */
		bool Skips(const org::RunRef& a_at) const
		{
			const auto entry = Find(a_at);
			if (!entry)
				return true;
			for (std::uint32_t i = 0; i < entry->run->draws.size(); ++i)
				if (entry->storage->gate->IsOpen(a_at, i))
					return false;
			return true;
		}

	private:
		std::shared_ptr<const DrawStorage> storage;  // what the next commit writes in, when it is large enough
		::RenderGraph::RunSlots<Entry> entries;
	};
}
