// Tree wind's seeds: a frame row set of the listed trees' nodes as the frame's start had them, two rows per tree slot.
// Read on the render thread at frame start, sent by FrameValues' producer, and read by TreeWindCS through the depth commit's frame row.

#include "Features/DrawcallLimitFix/Features/TreeWind/TreeWind.h"
#include "Features/DrawcallLimitFix/Features/TreeWind/TreeWindScene.h"
#include "Features/DrawcallLimitFix/Features/TreeWind/TreeWindTables.h"
#include "Utils/Zones.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/EngineAccess/LiveReads.h"
#include "SceneRenderer/Extensions/FrameRowSets.h"
#include "SceneRenderer/Extensions/TableFamilies.h"
#include "SceneRenderer/Gpu/FrameValues.h"
#include "SceneRenderer/Runtime/KeptState.h"
#include "SceneRenderer/Scene/FrameView/FrameView.h"
#include "SceneRenderer/Shading/FrameGlobals.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <atomic>
#include <cstring>
#include <memory>
#include <utility>
#include <vector>

namespace DCLF::Features::TreeWind
{
	namespace
	{
		float SeedNodeFloat(const void* a_node, std::size_t a_offset)
		{
			return *reinterpret_cast<const float*>(static_cast<const std::byte*>(a_node) + a_offset);
		}

		// FUN_14147d640(node): the node's object (+0x118, via vfunc 0x30). FUN_140437e50 takes a tree into the near list when
		// object+0x128 -> +0x18 -> int at +0x10 == 1.
		REL::Relocation<std::uintptr_t (*)(const void*)> treeObjectOf{ REL::Offset(Address::kTreeFirstMultiBound) };

		bool NearListSelectable(const void* a_node)
		{
			const std::uintptr_t object = treeObjectOf(a_node);
			if (!object)
				return false;
			const auto first = *reinterpret_cast<const std::uintptr_t*>(object + 0x128);
			if (!first)
				return false;
			const auto second = *reinterpret_cast<const std::uintptr_t*>(first + 0x18);
			return second && *reinterpret_cast<const std::int32_t*>(second + 0x10) == 1;
		}

		/** @brief A BSLeafAnimNode's or BSTreeNode's static row into a_out. */
		void TreeStaticOfNode(const void* a_node, TreeStatic& a_out)
		{
			a_out = {};
			const void* node = a_node;
			const auto* bytes = static_cast<const std::byte*>(node);
			std::memcpy(a_out.position, bytes + 0xA0, sizeof(a_out.position));
			a_out.leafFrequency = SeedNodeFloat(node, 0x160);
			a_out.timer = SeedNodeFloat(node, 0x164);
			// The engine's SetupGeometry writes +0x168 on the render thread when it draws the tree itself. An aligned float under a held
			// node: a read racing it gets the old value or the new.
			a_out.previousTimer = SeedNodeFloat(node, 0x168);
			a_out.amplitude = SeedNodeFloat(node, 0x15c);
			// Only a tree form's reference (+0xF8, base form +0x40) loads through QueuedTree, which alone puts nodes on the tree manager's
			// lists. Other forms can use the same models. The engine never advances those nodes, and their forms end before +0xB0, so a read
			// there would return another allocation's bytes as the sway's size.
			// The manager picks the list by exact class. A BSTreeNode goes on the tree list and is advanced only in the near loop, when
			// its form has bones (+0xB8); the near list's count cap is not replicated. A BSLeafAnimNode goes on the animation list. The
			// engine also wants it accumulated by the last main cull, which nothing sets on a tree, so its clock runs while hidden
			// too: that only shifts its phase. A node not advanced keeps its clock and amplitude.
			const auto* holder = *reinterpret_cast<const std::byte* const*>(bytes + 0xF8);
			const auto* form = holder ? *reinterpret_cast<const RE::TESForm* const*>(holder + 0x40) : nullptr;
			if (!form || form->GetFormType() != RE::FormType::Tree)
				return;
			const auto* tree = reinterpret_cast<const std::byte*>(form);
			if (Engine::RttiIs(node, "BSTreeNode"))
				a_out.animated = *reinterpret_cast<const void* const*>(tree + 0xB8) && NearListSelectable(node) ? 1u : 0u;
			else
				a_out.animated = Engine::RttiIs(node, "BSLeafAnimNode") ? 1u : 0u;
			if (a_out.animated)
				a_out.modelAmplitude = *reinterpret_cast<const float*>(tree + 0xB0);
		}

		Api::FrameRowSetId pool;  // install

		struct SeedInput
		{
			std::vector<std::pair<std::uint32_t, TreeStatic>> values;
			std::uint32_t rows = 0;
		};

		// Game half: seeds no kick handed over yet, and the most rows named. The rows never shrink.
		std::vector<std::pair<std::uint32_t, TreeStatic>> unsent;
		std::uint32_t seedRows = 0;
		std::shared_ptr<const SeedInput> idle;

		// The producers run one at a time in frame order.
		KeptWholeArray<TreeStatic> seeds;
		// The producers' too, for StillListings.
		std::vector<std::uint32_t> still;
		bool stillChanged = false;
		std::atomic<std::shared_ptr<const std::vector<std::uint32_t>>> stillShared;

		/**
		 * Game half, every ticket's start: the seeds the installed publications asked for (the component's listings: FrameView). The
		 * trees' write point: the main thread's tree manager and culls write these fields, and none runs now, so the held nodes are read.
		 */
		void FrameStart(const Api::FrameRowSetFrameStart& a_start)
		{
			const Engine::LiveReads::HookScope hook;
			FrameGlobals::Scope scope(a_start.globals);
			// Read here, not by the producer, because the near-list test reads a cull result that this frame's culls write.
			for (const auto& seed : Scene::FrameView::Get().TakeComponentSeeds(ComponentId())) {
				if (!seed.node)
					continue;
				TreeStatic row;
				TreeStaticOfNode(seed.node.get(), row);
				row.generation = seed.generation;
				row.seedOdd = seed.row & 1u;
				unsent.emplace_back(seed.row, row);
				seedRows = std::max(seedRows, seed.row + 1);
			}
		}

		// Game half, at the sampling kick: every seed read since the last kick, for its sampling job.
		Api::FrameValueInput Kick(const Api::FrameRowSetKick&)
		{
			DCLF_ZONE("CS.DCLF.FV.Kick.TreeSeeds");
			if (!unsent.empty())
				return { std::make_shared<const SeedInput>(SeedInput{ std::exchange(unsent, {}), seedRows }) };
			if (!idle || idle->rows != seedRows)
				idle = std::make_shared<const SeedInput>(SeedInput{ {}, seedRows });
			return { idle };
		}

		void Sample(Api::FrameRowSetProducer& a_producer)
		{
			a_producer.BeginBuild(seeds);
			auto& trees = seeds.Mutable();
			const auto* input = a_producer.Input<SeedInput>();
			const std::uint32_t rows = input ? input->rows : 0u;
			if (trees.size() < rows) {
				const std::size_t first = trees.size();
				trees.resize(rows, TreeStatic{});
				seeds.MarkRange(first, rows - first);
			}
			std::uint64_t seeded = 0;
			if (input)
				for (const auto& [at, row] : input->values) {
					if (at >= trees.size())
						continue;
					trees[at] = row;
					seeds.Mark(at);
					still.resize(trees.size());
					if (const std::uint32_t listing = row.animated ? 0u : row.generation; still[at] != listing) {
						still[at] = listing;
						stillChanged = true;
					}
					++seeded;
				}
			a_producer.NoteSeeded(seeded);
		}

		void Send(Api::FrameRowSetProducer& a_producer)
		{
			a_producer.Send(seeds);
			if (std::exchange(stillChanged, false))
				stillShared.store(std::make_shared<const std::vector<std::uint32_t>>(still), std::memory_order_release);
		}
	}

	void RegisterSeeds(Api::InstallContext& a_context)
	{
		// Two seed rows per tree: a seed's row is 2 * tree + odd.
		pool = a_context.RegisterFrameRowSet({ .name = "tree-seeds", .stride = sizeof(TreeStatic), .frameStart = &FrameStart, .kick = &Kick, .sample = &Sample,
			.send = &Send,
			.require = [](const Api::FrameRowSetRequirements& a_requirements) -> std::uint64_t {
				return 2ull * Extensions::TableFamilyRows(a_requirements.tables.families, TreeFamilyId());
			} });
	}

	std::shared_ptr<const std::vector<std::uint32_t>> StillListings() { return stillShared.load(std::memory_order_acquire); }

	std::uint32_t SeedsIndex()
	{
		return Extensions::FrameRowSetIndex(pool);
	}
}
