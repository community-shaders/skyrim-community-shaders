#include "SceneRenderer/EngineAccess/Capture/HiddenSweep.h"

#include "EnginePorts/MainTick.h"
#include "SceneRenderer/EngineAccess/Capture/GeometryRoots.h"
#include "SceneRenderer/EngineAccess/Capture/HiddenSweepRules.h"
#include "SceneRenderer/EngineAccess/Capture/SceneCapture.h"
#include "SceneRenderer/EngineAccess/Walkers.h"
#include "SceneRenderer/Gpu/SceneLightLane.h"
#include "SceneRenderer/Scene/FrameView/FrameView.h"
#include "SceneRenderer/Shading/FrameGlobals.h"
#include "Utils/Zones.h"

#include <Render/Runtime/PushStack.h>
#include <ankerl/unordered_dense.h>

#include <atomic>

namespace SceneRenderer::HiddenSweep
{
	namespace
	{
		/** @brief For the cursor. Main thread, where nothing else changes it. */
		struct LiveTree
		{
			using Object = RE::NiAVObject;
			static std::uint32_t Slots(RE::NiAVObject& a_object)
			{
				const auto* node = a_object.AsNode();
				return node ? static_cast<std::uint32_t>(Engine::Children(*node).size()) : 0u;
			}
			static RE::NiAVObject* Child(RE::NiAVObject& a_object, std::uint32_t a_slot)
			{
				return Engine::Children(*a_object.AsNode())[a_slot].get();
			}
		};
		using Cursor = TreeCursor<LiveTree, Engine::kMaxParentDepth>;

		std::atomic<bool> g_many{ false };  // the last batch judged had many wrong bits

		// Leaked with the process: the scene lane may still hold one at its end.
		using Batches = org::runtime::IntrusiveStack<Batch, &Batch::next, org::runtime::QueueTeardown::Leak>;
		constexpr std::size_t kBatches = 8;
		std::array<Batch, kBatches> g_batches;
		Batches g_read;      // to the lane
		Batches g_returned;  // to the main thread

		org::runtime::IntrusiveStack<Asked, &Asked::next, org::runtime::QueueTeardown::Leak> g_asked;  // to the lane

		// The lane's: taken and not judged yet, oldest first.
		Batch* g_waiting = nullptr;
		std::vector<std::unique_ptr<Asked>> g_askedWaiting;

		// The main thread's.

		/** @brief One round over a list of trees: which one it is at. */
		struct Round
		{
			Cursor cursor;
			std::uint32_t at = 0;
		};
		Round g_player, g_actors, g_world;
		Batch* g_free = nullptr;

		Batch* FreeBatch()
		{
			if (!g_free)
				g_free = g_returned.TakeAll();
			auto* batch = g_free;
			if (batch)
				g_free = std::exchange(batch->next, nullptr);
			return batch;
		}

		class Reader
		{
		public:
			explicit Reader(Batch& a_batch) :
				batch(a_batch) {}

			void Read(RE::NiAVObject& a_object, bool a_firstPerson)
			{
				const bool hidden = a_object.GetFlags().any(RE::NiAVObject::Flag::kHidden);
				batch.samples[batch.count++] = Sample(&a_object, hidden);
				// Three lists on this side keep bits of their own, beside the mirror's.
				if (a_firstPerson)
					FrameGlobals::NoteFirstPersonBit(a_object, hidden);
				if (const auto* geometry = a_object.AsGeometry())
					GeometryRoots::Recheck(*geometry);
				else if (!a_object.AsNode())
					ScenePublish::LightLane::Recheck(a_object, hidden);
			}

		private:
			Batch& batch;
		};

		/** @brief The third-person and first-person trees. Returns the slots read. */
		std::uint32_t ReadPlayer(RE::PlayerCharacter& a_player, Reader& a_reader, std::uint32_t a_most)
		{
			std::uint32_t used = 0;
			while (used < a_most) {
				const bool first = g_player.at != 0;
				auto* root = a_player.Get3D1(first);
				const auto step = g_player.cursor.Walk(root, a_most - used, [&](RE::NiAVObject& a_object) {
					// The first-person root's bit says whether the view is on. The frame's capture carries it.
					if (!first || &a_object != root)
						a_reader.Read(a_object, first);
				});
				used += step.slots;
				if (!step.ended)
					break;
				if (first) {
					g_player.at = 0;
					break;
				}
				g_player.at = 1;
			}
			return used;
		}

		/** @brief The other actors near the player. An actor without 3D counts as a slot. */
		std::uint32_t ReadActors(Reader& a_reader, std::uint32_t a_most)
		{
			const auto* lists = RE::ProcessLists::GetSingleton();  // engine-read: the sweep, on the main thread
			if (!lists)
				return 0;
			const auto& handles = lists->highActorHandles;
			std::uint32_t used = 0;
			while (used < a_most) {
				if (g_actors.at >= handles.size()) {
					g_actors.at = 0;
					break;
				}
				const auto actor = handles[g_actors.at].get();
				const auto step = g_actors.cursor.Walk(actor ? actor->Get3D() : nullptr, a_most - used, [&](RE::NiAVObject& a_object) { a_reader.Read(a_object, false); });
				used += std::max(step.slots, 1u);
				if (step.ended)
					++g_actors.at;
			}
			return used;
		}

		RE::BSPortalGraph* PortalGraph(const RE::TES& a_tes)
		{
			if (auto* cell = a_tes.interiorCell) {
				const auto* loaded = cell->IsAttached() ? cell->GetRuntimeData().loadedData : nullptr;
				return loaded ? loaded->portalGraph.get() : nullptr;
			}
			const auto* world = a_tes.GetRuntimeData2().worldSpace;
			return world ? world->portalGraph.get() : nullptr;
		}

		/**
		 * @brief The attached cells, all under TES::objRoot, then the parentless roots that the portal graph draws. The sky's bits are captured each
		 * frame, and the LOD's gates write theirs.
		 */
		void ReadWorld(const RE::TES& a_tes, Reader& a_reader, std::uint32_t a_most)
		{
			const auto* graph = PortalGraph(a_tes);
			const std::uint32_t roots = 1 + (graph ? static_cast<std::uint32_t>(graph->alwaysRenderChildren.size()) : 0u);
			std::uint32_t used = 0;
			while (used < a_most) {
				if (g_world.at >= roots) {
					g_world.at = 0;
					break;
				}
				auto* root = g_world.at ? graph->alwaysRenderChildren[g_world.at - 1].get() : a_tes.objRoot;
				if (g_world.at && root && root->parent)  // lifetime-ok: the graph's list holds it, on the main thread
					root = nullptr;                      // it is under objRoot
				const auto step = g_world.cursor.Walk(root, a_most - used, [&](RE::NiAVObject& a_object) { a_reader.Read(a_object, false); });
				used += std::max(step.slots, 1u);
				if (step.ended)
					++g_world.at;
			}
		}

		/** @brief The main tick's idle point, also of a paused update: no engine job runs beside this thread. Every root is looked up again each time. */
		void Sweep()
		{
			auto* player = RE::PlayerCharacter::GetSingleton();  // engine-read: the sweep, on the main thread
			const auto* tes = RE::TES::GetSingleton();           // engine-read: the sweep, on the main thread
			// A load replaces the world and captures all of it.
			if (!player || !tes || !player->GetParentCell() || Scene::FrameView::LoadingMenuOpen())
				return;
			DCLF_ZONE("CS.DCLF.HiddenSweep");
			// None is free while the lane is behind: the next update reads on from here.
			auto* batch = FreeBatch();
			if (!batch)
				return;
			batch->count = 0;
			// Before the reads: a store that is numbered after this may have come after them, and wins.
			batch->sequence = SceneCapture::NextSequence();
			Reader reader(*batch);
			std::uint32_t slots = ReadPlayer(*player, reader, kPlayerSlots);
			slots += ReadActors(reader, kActorSlots);
			ReadWorld(*tes, reader, (g_many.load(std::memory_order_relaxed) ? kManySlots : kSlots) - slots);
			g_read.Push(batch);
		}
	}

	void Install()
	{
		for (auto& batch : g_batches)
			g_returned.Push(&batch);
		::RenderGraph::Engine::MainTick::AddIdle("DCLF's hidden bit reads", &Sweep);
	}

	Batch* Take(std::uint64_t a_floor)
	{
		auto** end = &g_waiting;
		while (*end)
			end = &(*end)->next;
		*end = g_read.TakeInOrder();
		if (!g_waiting || g_waiting->sequence >= a_floor)
			return nullptr;
		auto* batch = g_waiting;
		g_waiting = std::exchange(batch->next, nullptr);
		return batch;
	}

	void Return(Batch* a_batch) { g_returned.Push(a_batch); }

	void Ask(const RE::NiAVObject& a_object)
	{
		auto asked = std::make_unique<Asked>();
		// Before the read, as a batch's.
		asked->sequence = SceneCapture::NextSequence();
		asked->sample = Sample(&a_object, a_object.GetFlags().any(RE::NiAVObject::Flag::kHidden));
		g_asked.Push(asked.release());
	}

	void TakeAsked(std::uint64_t a_floor, std::vector<std::unique_ptr<Asked>>& a_out)
	{
		for (auto* asked = g_asked.TakeInOrder(); asked;)
			asked = std::exchange(g_askedWaiting.emplace_back(asked)->next, nullptr);
		// Two threads may push in another order than they took their numbers.
		const auto late = std::ranges::stable_partition(g_askedWaiting, [&](const auto& a_asked) { return a_asked->sequence < a_floor; });
		a_out.insert(a_out.end(), std::make_move_iterator(g_askedWaiting.begin()), std::make_move_iterator(late.begin()));
		g_askedWaiting.erase(g_askedWaiting.begin(), late.begin());
	}

	void NoteMismatch(const Mismatch& a_mismatch)
	{
		// One line for each object, so one that a mod writes again and again gets no more. The addresses are compared only.
		constexpr std::size_t kLines = 64;
		static ankerl::unordered_dense::set<const void*> named;
		if (named.size() >= kLines || !named.insert(a_mismatch.key).second)
			return;
		logger::info("[DCLF] hidden sweep: '{}' of reference {:08X} was {} by a store that no hook saw{}", a_mismatch.name, a_mismatch.form, a_mismatch.hidden ? "hidden" : "shown",
			named.size() == kLines ? "; no more of these lines" : "");
	}

	void NoteShare(std::uint32_t a_differ, std::uint32_t a_count) { g_many.store(ManyDiffer(a_differ, a_count), std::memory_order_relaxed); }
}
