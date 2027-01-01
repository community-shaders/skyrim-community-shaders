// Tree slots for residents that draw under a tree node, with their owned nodes and seed requests.

#include "Features/DrawcallLimitFix/Features/TreeWind/TreeWindTables.h"
#include "Features/DrawcallLimitFix/Features/TreeWind/TreeWindScene.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Extensions/CoordinatorComponents.h"
#include "SceneRenderer/Extensions/TableFamilies.h"
#include "SceneRenderer/Scene/Model/Publication.h"
#include "SceneRenderer/Scene/Model/Tables.h"

#include <ankerl/unordered_dense.h>

#include <memory>
#include <utility>
#include <vector>

namespace DCLF::Features::TreeWind
{
	namespace
	{
		Api::TableFamilyId treeFamily;          // install
		Api::CoordinatorComponentId component;  // install

		struct TreeComponent
		{
			/** @brief A listed tree's node, owned, and its members. A published version that names the slot keeps the node through the retirement chain. */
			struct Slot
			{
				RE::NiPointer<RE::NiAVObject> node;
				std::uint32_t members = 0;
			};
			std::vector<Slot> slots;
			std::vector<std::uint32_t> free;
			ankerl::unordered_dense::map<const void*, std::uint32_t> slotOf;  // by node
		};

		std::shared_ptr<void> MakeTrees() { return std::make_shared<TreeTables>(); }

		void AssignTrees(void* a_to, const void* a_from)
		{
			*static_cast<TreeTables*>(a_to) = *static_cast<const TreeTables*>(a_from);
		}

		void ClearTrees(void* a_columns) { static_cast<TreeTables*>(a_columns)->rows = 0; }

		// A revision's reuse witnesses these rows rather than every write of the family.
		std::uint32_t TreeRows(const void* a_columns) { return static_cast<const TreeTables*>(a_columns)->rows; }

		std::shared_ptr<void> MakeComponent() { return std::make_shared<TreeComponent>(); }

		/** @brief The tree's last member retires the slot. */
		void UnlistTree(const Api::CoordinatorComponentContext& a_context, std::uint32_t a_slot)
		{
			auto& family = a_context.tables.families.Mutable(treeFamily);
			if (a_slot >= family.objectRow.size())
				return;
			family.NoteWrite();
			auto& state = a_context.State<TreeComponent>();
			auto& current = family.objectRow[a_slot];
			if (current < state.slots.size() && --state.slots[current].members == 0) {
				auto& node = state.slots[current].node;
				state.slotOf.erase(node.get());
				a_context.HandBack(std::move(node));
				a_context.RetireRange(current, 1);
			}
			current = kNoTree;
		}

		/** @brief A tree slot for a tree member. Any other member gives its slot back. */
		void ListTree(const Api::CoordinatorComponentContext& a_context, std::uint32_t a_slot)
		{
			auto& tables = a_context.tables;
			auto& family = tables.families.Mutable(treeFamily);
			auto& state = a_context.State<TreeComponent>();
			const bool tree = a_slot < tables.objects.size() && (tables.objects[a_slot].flags & kObjectTreeAnim);
			const auto* geometry = a_slot < tables.objectGeometry.size() ? tables.objectGeometry[a_slot] : nullptr;
			// From the seed taken at frame start, since the scene work reads no engine memory.
			const void* node = nullptr;
			if (tree && geometry) {
				std::uint32_t kind = 0;
				if (const void* fadeNode = a_context.MirroredFadeNode(a_slot, kind); fadeNode && (kind & Api::kMirroredKindLeafAnim))
					node = fadeNode;
			}
			// Owned from the entry's pins, never from the key. Without one it stays nodeless.
			RE::NiPointer<RE::NiAVObject> owner;
			if (node && !state.slotOf.contains(node) && !(owner = a_context.HoldFadeNode(a_slot, node)))
				node = nullptr;
			if (family.objectRow.size() <= a_slot) {
				family.NoteWrite();
				family.objectRow.resize(std::size_t(a_slot) + 1, kNoTree);
			}
			auto& current = family.objectRow[a_slot];
			const std::uint32_t wanted = !tree ? kNoTree : !node ? kNodelessTree :
			                                                       kNoTree;
			if (node && current < state.slots.size() && state.slots[current].node.get() == node)
				return;
			if (!node && current == wanted)
				return;
			family.NoteWrite();
			UnlistTree(a_context, a_slot);
			if (!node) {
				current = wanted;
				return;
			}
			auto [it, inserted] = state.slotOf.try_emplace(node, 0u);
			if (inserted) {
				auto& trees = *static_cast<TreeTables*>(family.columns.get());
				std::uint32_t t;
				if (!state.free.empty()) {
					t = state.free.back();
					state.free.pop_back();
				} else {
					t = trees.rows++;
					state.slots.emplace_back();
					family.rowTag.push_back(0);
				}
				family.rowTag[t] = ++trees.generations;
				state.slots[t].node = std::move(owner);
				a_context.RequestSeed({ state.slots[t].node, t, trees.generations, t });
				it->second = t;
			}
			++state.slots[it->second].members;
			current = it->second;
		}

		void Reset(const Api::CoordinatorComponentContext& a_context)
		{
			auto& state = a_context.State<TreeComponent>();
			for (auto& slot : state.slots)
				a_context.HandBack(std::move(slot.node));
			state = {};
		}

		void Recycled(const Api::CoordinatorComponentContext& a_context, std::uint32_t a_first, std::uint32_t)
		{
			a_context.State<TreeComponent>().free.push_back(a_first);
		}
	}

	Api::TableFamilyId TreeFamilyId()
	{
		return treeFamily;
	}

	const TreeTables& TreesOf(const SceneTables& a_tables)
	{
		static const TreeTables kNone;
		const auto* trees = a_tables.families.Columns<TreeTables>(treeFamily);
		return trees ? *trees : kNone;
	}

	Api::CoordinatorComponentId ComponentId()
	{
		return component;
	}

	void RegisterTables(Api::InstallContext& a_context)
	{
		treeFamily = a_context.RegisterTableFamily({ .name = "trees", .make = &MakeTrees, .assign = &AssignTrees, .clear = &ClearTrees, .rowsEnd = kNodelessTree, .recordWord = kTreeRecordWord, .rows = &TreeRows });
		component = a_context.RegisterCoordinatorComponent(
			{ .name = "tree-wind",
				.make = &MakeComponent,
				.residency = { .resident = &ListTree, .left = &UnlistTree },
				.retirement = { .reset = &Reset, .recycled = &Recycled } });
	}
}
