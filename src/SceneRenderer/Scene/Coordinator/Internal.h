#pragma once

// Shared by this folder's files only. Runs on the scene lane and the pass's pool workers.

// Later headers use names from earlier ones, so the order is kept by hand.
// clang-format off
#include "SceneRenderer/EngineAccess/Capture/SceneEvents.h"
#include "SceneRenderer/EngineAccess/Capture/SceneTracker.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/EngineAccess/Walkers.h"
#include "SceneRenderer/Extensions/EngineEvents.h"
#include "SceneRenderer/Gpu/GpuResources.h"
#include "SceneRenderer/Gpu/Pipelines/EngineStates.h"
#include "SceneRenderer/Handoff/ShadowViews.h"
#include "SceneRenderer/Scene/Coordinator/Coordinator.h"
#include "SceneRenderer/Scene/EntryRoots.h"
#include "SceneRenderer/Scene/Model/MapHide.h"
#include "SceneRenderer/Settings/Switches.h"
#include "SceneRenderer/Settings/Toggles.h"
#include "SceneRenderer/Shading/FrameGlobals.h"
#include "SceneRenderer/Shading/LightingConstants.h"
#include "SceneRenderer/Shading/MaterialSources.h"
#include "SceneRenderer/Shading/MaterialWrites.h"
#include "SceneRenderer/Shading/VertexInput.h"
#include "SceneRenderer/Observe/ReleaseGuard.h"
#include "SceneRenderer/Observe/Hooks.h"
#include "SceneRenderer/Observe/Observation.h"
#include "SceneRenderer/Observe/SceneEvents.h"
#include "Utils/Zones.h"
#include "RenderGraph/Async/EventQueue.h"
#include "Snapshot/Retire.h"
#include "State.h"
#include "Utils/Hash.h"
#include <bit>
#include <cassert>
#include <chrono>
#include <exception>
#include <optional>
#include <xbyak/xbyak.h>
// clang-format on

namespace SceneRenderer
{
	namespace Scene
	{
		using Engine::kMaxParentDepth;
		constexpr std::uint32_t kIndexFormatR16 = 57;
		// The property records hold this view too.
		constexpr std::size_t kDiffuseTextureField = offsetof(RE::BSLightingShaderMaterialBase, diffuseTexture);

		template <class T>
		void SortUnique(std::vector<T>& a_values)
		{
			std::sort(a_values.begin(), a_values.end());
			a_values.erase(std::unique(a_values.begin(), a_values.end()), a_values.end());
		}

		/** @brief Runs a_function on each slot set in a_used but not in a_seen, which becomes a_used. */
		template <class F>
		void ForEachAddedBit(std::vector<std::uint64_t>& a_seen, const std::vector<std::uint64_t>& a_used, F&& a_function)
		{
			a_seen.resize(a_used.size(), 0);
			for (std::size_t word = 0; word < a_used.size(); ++word) {
				for (std::uint64_t added = a_used[word] & ~a_seen[word]; added; added &= added - 1)
					a_function(static_cast<std::uint32_t>(word * 64 + std::countr_zero(added)));
				a_seen[word] = a_used[word];
			}
		}

		/** @brief Drops up to two entries of a_map that a_expired names, going on from a_at, so the clean-up is spread over the calls. */
		template <class Map, class Expired>
		void SweepExpired(Map& a_map, std::size_t& a_at, Expired&& a_expired)
		{
			for (std::uint32_t i = 0; i < 2 && !a_map.empty(); ++i) {
				a_at = (a_at + 1) % a_map.size();
				if (const auto swept = a_map.begin() + static_cast<std::ptrdiff_t>(a_at); a_expired(swept->second))
					a_map.erase(swept);
			}
		}

		inline ObjectRecord FreeObjectRecord()
		{
			ObjectRecord record{};
			record.flags = kObjectFree | kObjectNoBindings | kObjectNoShadow;
			return record;
		}

		inline constexpr auto kGrowColumn = [](auto& a_column, auto&&... a_initial) { a_column.emplace_back(a_initial...); };

	}

	using namespace Scene;

	/** @brief A pass's events. ApplyEvents moves the references they hold, attached subtrees among them, to the retirement chain. */
	struct Scene::Coordinator::EventBatch
	{
		SceneTracker::Event* head = nullptr;  // and the game half's mirror-only captures
		std::vector<const void*> properties;
		std::vector<RE::NiPointer<RE::NiAVObject>> nodes;
		std::array<std::vector<const void*>, Extensions::kEngineChannelSlots> channelKeys;
		std::uint64_t heldDetachRounds = 0;  // before the drains
		std::uint64_t floor = 0;             // SceneCapture::SequenceFloor before the drains: every older event is in this batch or an earlier one

		EventBatch() = default;
		EventBatch(const EventBatch&) = delete;
		EventBatch& operator=(const EventBatch&) = delete;
		~EventBatch()
		{
			SceneTracker::FreeEvents(head);
		}
	};

	/** @brief Hands the batch to the engine lane when the pass unwinds, since the engine's destructors must never run on the pump. */
	struct Scene::Coordinator::BatchUnwindGuard
	{
		explicit BatchUnwindGuard(std::shared_ptr<EventBatch>& a_batch) :
			batch(a_batch) {}
		~BatchUnwindGuard()
		{
			if (batch && std::uncaught_exceptions() > exceptions)
				Snapshot::Retire::PushOwner(std::move(batch));
		}
		BatchUnwindGuard(const BatchUnwindGuard&) = delete;
		BatchUnwindGuard& operator=(const BatchUnwindGuard&) = delete;

	private:
		std::shared_ptr<EventBatch>& batch;
		int exceptions = std::uncaught_exceptions();
	};

	/**
	 * @brief The pass's snapshot of the classify inputs, on whichever thread evaluates. A pool worker also takes the frame globals
	 * and scene work flags, which are per thread. An engine read there without a lease is counted.
	 */
	struct Scene::Coordinator::ShardScope
	{
		ShardScope(const Coordinator& a_store, bool a_worker) :
			inputs(&a_store.passClassifyInputs),
			worker(a_worker)
		{
			if (!worker)
				return;
			globalsScope.emplace(a_store.passGlobals);
			marked = std::exchange(sceneWorkThread, true);
		}
		~ShardScope()
		{
			if (worker)
				sceneWorkThread = marked;
		}
		ShardScope(const ShardScope&) = delete;
		ShardScope& operator=(const ShardScope&) = delete;

	private:
		Extensions::ClassifyInputsScope inputs;
		std::optional<FrameGlobals::Scope> globalsScope;
		bool worker = false;
		bool marked = false;
	};
}
