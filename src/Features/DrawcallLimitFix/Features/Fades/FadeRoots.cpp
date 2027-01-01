// The coordinator component that lists the fade roots, on the scene lane. It holds each root's node and updates its row on engine events.

#include "Features/DrawcallLimitFix/Features/Fades/FadeRoots.h"
#include "Features/DrawcallLimitFix/Features/Fades/FadeNodeFields.h"
#include "Features/DrawcallLimitFix/Features/Fades/FadeScene.h"
#include "Features/DrawcallLimitFix/Features/Fades/FadeWriters.h"
#include "Features/DrawcallLimitFix/Features/Fades/FadesInternal.h"

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/Extensions/CoordinatorComponents.h"
#include "SceneRenderer/Extensions/RootStates.h"
#include "SceneRenderer/Observe/SoleHolds.h"
#include "SceneRenderer/Render/Direct/Cull.h"
#include "SceneRenderer/Scene/Coordinator/Coordinator.h"
#include "SceneRenderer/Scene/Model/Publication.h"
#include "SceneRenderer/Scene/Model/SceneMirror.h"
#include "SceneRenderer/Scene/Model/Tables.h"
#include "SceneRenderer/Shading/LightingConstants.h"

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <type_traits>
#include <utility>

namespace SceneRenderer::Scene
{
	namespace
	{
		struct FadeRootState
		{
			// By root slot. Retirement keeps the nodes alive while a published version still names the root.
			std::vector<RE::NiPointer<RE::NiAVObject>> owners;
			// Each tree root's key in fadeRootSwitch, by root slot.
			std::vector<const void*> treeSwitch;
			// By root slot: listed while the mirror had no record of its node.
			std::vector<std::uint8_t> unrecorded;
		};

		struct LiveRoots
		{
			Extensions::TableFamilyColumns& family;
			FadeRootTables& roots;
		};
		LiveRoots LiveRootsOf(const Api::CoordinatorComponentContext& a_context)
		{
			auto& family = a_context.tables.families.Mutable(FadeRootFamilyId());
			return { family, *static_cast<FadeRootTables*>(family.columns.get()) };
		}

		std::shared_ptr<void> MakeComponent()
		{
			return std::make_shared<FadeRootState>();
		}

		FadeRootStatic FadeRootFromMirror(const Api::CoordinatorComponentContext& a_context, const void* a_node)
		{
			// The builds use these values until the seed arrives. The plan bits are a guess.
			FadeRootStatic row;
			const auto& mirror = a_context.Mirror();
			const auto* node = mirror.Node(a_node);
			// The mirror lags by a frame, or the node is outside the world.
			if (!node)
				return row;
			row.initial.currentFade = node->currentFade;
			row.initial.flags = node->fadeFlags;
			row.initial.levels = node->fadeLevel | (std::uint32_t(node->fadeType) << 8);
			row.fadeAmount = node->fadeAmount;
			row.nearDistance = node->fadeNear;
			row.farDistance = node->fadeFar;
			row.bits = (std::uint32_t(node->fade109) << kFadeRootBitsShift) |
			           ((node->kind & SceneCapture::kKindTree) ? (kFadeRootTree | kFadeRootTreeThresholds) : kFadeRootFade);
			if (node->treeLodSwitch)
				if (const auto* lodSwitch = mirror.Node(node->treeLodSwitch); lodSwitch && lodSwitch->switchIndex > 0)
					row.bits |= kFadeRootTreeLod;
			return row;
		}

		/** @brief Starts a new generation, seeded into the other seed row. */
		void RequestFadeSeed(const Api::CoordinatorComponentContext& a_context, FadeRootTables& a_roots, std::uint32_t a_root, FadeRootStatic& a_row)
		{
			const auto& owners = a_context.State<FadeRootState>().owners;
			a_row.bits ^= kFadeRootSeedOdd;
			a_row.generation = ++a_roots.fadeRootGenerations;
			if (a_root < owners.size() && owners[a_root])
				a_context.RequestSeed({ owners[a_root], a_root, a_row.generation, static_cast<std::uint32_t>(FadeSeedRow(a_root, a_row.bits)) });
		}

		void ForgetTreeSwitch(FadeRootState& a_state, FadeRootTables& a_roots, std::uint32_t a_root)
		{
			if (a_root >= a_state.treeSwitch.size())
				return;
			// Another root may have taken the switch since.
			const auto it = a_roots.fadeRootSwitch.find(std::exchange(a_state.treeSwitch[a_root], nullptr));
			if (it != a_roots.fadeRootSwitch.end() && it->second == a_root)
				a_roots.fadeRootSwitch.erase(it);
		}

		/** @brief The last member leaving retires the root. */
		void UnlistFadeRoot(const Api::CoordinatorComponentContext& a_context, std::uint32_t a_slot)
		{
			auto [family, roots] = LiveRootsOf(a_context);
			if (a_slot >= family.objectRow.size() || family.objectRow[a_slot] == kNoFadeRoot)
				return;
			family.NoteWrite();
			auto& state = a_context.State<FadeRootState>();
			auto& current = family.objectRow[a_slot];
			if (current < roots.fadeRootRefs.size() && --roots.fadeRootRefs[current] == 0) {
				const auto* node = static_cast<const RE::NiAVObject*>(roots.fadeRootNode[current]);
				ForgetTreeSwitch(state, roots, current);
				roots.fadeRootIndex.erase(node);
				roots.fadeRootNode[current] = nullptr;
				if (current < state.owners.size())
					a_context.HandBack(std::move(state.owners[current]));
				roots.fadeRoots[current] = FadeRootStatic{};
				a_context.tables.Retire(LiveTables::kRetiredFamilyRow, current, FadeRootFamilyId().index);
				family.Mark(current);
			}
			current = kNoFadeRoot;
		}

		/** @brief Lets a tree's LOD switch refresh its root's row. The mirror can get the node's record after the listing. */
		void FollowTreeSwitch(const Api::CoordinatorComponentContext& a_context, const LiveRoots& a_live, const void* a_node, std::uint32_t a_root)
		{
			auto& state = a_context.State<FadeRootState>();
			if (state.unrecorded.size() <= a_root)
				state.unrecorded.resize(std::size_t(a_root) + 1);
			const auto* record = a_context.Mirror().Node(a_node);
			state.unrecorded[a_root] = !record;
			if (!record || !record->treeLodSwitch)
				return;
			auto& switches = a_live.roots.fadeRootSwitch;
			if (const auto it = switches.find(record->treeLodSwitch); it != switches.end() && it->second == a_root)
				return;
			a_live.family.NoteWrite();
			ForgetTreeSwitch(state, a_live.roots, a_root);
			if (state.treeSwitch.size() <= a_root)
				state.treeSwitch.resize(std::size_t(a_root) + 1);
			state.treeSwitch[a_root] = record->treeLodSwitch;
			switches.insert_or_assign(record->treeLodSwitch, a_root);
		}

		/** @brief All of a root's members are below the same node, so any member's kObjectMapHidden has it right. */
		void MarkMapHidden(const Api::CoordinatorComponentContext& a_context, const LiveRoots& a_live, std::uint32_t a_root, std::uint32_t a_slot)
		{
			const auto& flags = a_context.tables.sceneFlags;
			const bool hidden = a_slot < flags.size() && (flags[a_slot] & kObjectMapHidden);
			auto& row = a_live.roots.fadeRoots[a_root];
			const std::uint32_t bits = (row.bits & ~kFadeRootMapHidden) | (hidden ? kFadeRootMapHidden : 0u);
			if (bits == row.bits)
				return;
			row.bits = bits;
			a_live.family.Mark(a_root);
		}

		std::uint32_t ListNewRoot(const Api::CoordinatorComponentContext& a_context, const LiveRoots& a_live, const void* a_node, RE::NiPointer<RE::NiAVObject>&& a_owner)
		{
			auto& [family, roots] = a_live;
			auto& state = a_context.State<FadeRootState>();
			std::uint32_t r;
			if (!roots.fadeRootFree.empty()) {
				r = roots.fadeRootFree.back();
				roots.fadeRootFree.pop_back();
			} else {
				r = static_cast<std::uint32_t>(roots.fadeRoots.size());
				roots.fadeRoots.emplace_back();
				roots.fadeRootRefs.push_back(0);
				roots.fadeRootNode.push_back(nullptr);
			}
			// The node's real values come from the seed in the frame that first draws this generation.
			auto row = FadeRootFromMirror(a_context, a_node);
			roots.fadeRootNode[r] = a_node;
			if (state.owners.size() <= r)
				state.owners.resize(std::size_t(r) + 1);
			state.owners[r] = std::move(a_owner);
			RequestFadeSeed(a_context, roots, r, row);
			roots.fadeRoots[r] = row;
			FollowTreeSwitch(a_context, a_live, a_node, r);
			family.Mark(r);
			return r;
		}

		void RefreshFadeInputs(const Api::CoordinatorComponentContext& a_context, const void* a_node);
		void RefreshFadeRootSwitch(const Api::CoordinatorComponentContext& a_context, const void* a_switch);

		/** @brief For a root listed before its node's record: the attach that brings the record writes the root's slots again. */
		void TakeLateRecord(const Api::CoordinatorComponentContext& a_context, const LiveRoots& a_live, const void* a_node, std::uint32_t a_root)
		{
			const auto& state = a_context.State<FadeRootState>();
			if (a_root >= state.unrecorded.size() || !state.unrecorded[a_root])
				return;
			FollowTreeSwitch(a_context, a_live, a_node, a_root);
			if (state.unrecorded[a_root])
				return;
			RefreshFadeInputs(a_context, a_node);
			if (a_root < state.treeSwitch.size() && state.treeSwitch[a_root])
				RefreshFadeRootSwitch(a_context, state.treeSwitch[a_root]);
		}

		/** @brief Lists the fade node a written slot names, or unlists the slot. */
		void ListFadeRoot(const Api::CoordinatorComponentContext& a_context, std::uint32_t a_slot)
		{
			const auto* geometry = a_context.ObjectGeometry(a_slot);
			const auto* property = geometry ? a_context.Mirror().Leaf(geometry).property : nullptr;
			const auto* node = property ? static_cast<const RE::NiAVObject*>(property->fadeNode) : nullptr;
			// The engine's empty fade node serves thousands of geometries. As a root it would have the write-back store to a static engine node.
			if (node == Engine::EmptyFadeNode())
				node = nullptr;
			const auto live = LiveRootsOf(a_context);
			auto& [family, roots] = live;
			// A new root needs the entry's pinned reference, never the raw key.
			RE::NiPointer<RE::NiAVObject> owner;
			if (node && !roots.fadeRootIndex.contains(node) && !(owner = a_context.HoldFadeNode(a_slot, node)))
				node = nullptr;
			if (family.objectRow.size() <= a_slot) {
				family.NoteWrite();
				family.objectRow.resize(std::size_t(a_slot) + 1, kNoFadeRoot);
			}
			if (const std::uint32_t current = family.objectRow[a_slot]; node && current < roots.fadeRootNode.size() && roots.fadeRootNode[current] == node) {
				TakeLateRecord(a_context, live, node, current);
				MarkMapHidden(a_context, live, current, a_slot);
				return;
			}
			if (!node && family.objectRow[a_slot] == kNoFadeRoot)
				return;
			family.NoteWrite();
			UnlistFadeRoot(a_context, a_slot);
			// The main and shadow inputs keep the root's row, and the table diff has no fade root column.
			a_context.tables.NoteChange(a_slot, kChangeBindings);
			if (!node)
				return;
			auto [it, inserted] = roots.fadeRootIndex.try_emplace(node, 0u);
			if (inserted)
				it->second = ListNewRoot(a_context, live, node, std::move(owner));
			++roots.fadeRootRefs[it->second];
			family.objectRow[a_slot] = it->second;
			MarkMapHidden(a_context, live, it->second, a_slot);
		}

		/** @brief A placement snap. The new generation restarts the GPU state from the node. */
		void ReseedFadeRoot(const Api::CoordinatorComponentContext& a_context, const void* a_node)
		{
			const auto live = LiveRootsOf(a_context);
			auto& [family, roots] = live;
			const auto it = roots.fadeRootIndex.find(a_node);
			if (it == roots.fadeRootIndex.end())
				return;
			FollowTreeSwitch(a_context, live, a_node, it->second);
			auto& row = roots.fadeRoots[it->second];
			const std::uint32_t kept = row.bits & (kFadeRootMapHidden | kFadeRootSeedOdd);
			row = FadeRootFromMirror(a_context, a_node);
			row.bits |= kept;
			RequestFadeSeed(a_context, roots, it->second, row);
			family.Mark(it->second);
		}

		/** @brief The node's fadeAmount or LOD type was stored. */
		void RefreshFadeInputs(const Api::CoordinatorComponentContext& a_context, const void* a_node)
		{
			auto [family, roots] = LiveRootsOf(a_context);
			const auto it = roots.fadeRootIndex.find(a_node);
			if (it == roots.fadeRootIndex.end())
				return;
			auto& row = roots.fadeRoots[it->second];
			// The mirror took the value before this batch's structural events.
			const auto* record = a_context.Mirror().Node(a_node);
			if (!record)
				return;
			const float amount = record->fadeAmount;
			const std::uint32_t bits = (row.bits & ~kFadeRootTypeMask) | kFadeRootTyped | (std::uint32_t(record->fadeType) << kFadeRootTypeShift);
			if (bits == row.bits && std::memcmp(&amount, &row.fadeAmount, sizeof(amount)) == 0)
				return;
			// Inputs, so the GPU state is kept: FadeStateCS steps toward the amount, and a new type fades from the current value.
			row.fadeAmount = amount;
			row.bits = bits;
			family.Mark(it->second);
		}

		void ApplyFadeKeys(const Api::CoordinatorComponentContext& a_context, Api::EngineChannelId a_channel, std::span<const void* const> a_keys)
		{
			if (a_channel == FadeSnapsChannelId()) {
				for (const void* node : a_keys)
					ReseedFadeRoot(a_context, node);
			} else if (a_channel == FadeAmountsChannelId()) {
				for (const void* node : a_keys)
					RefreshFadeInputs(a_context, node);
			}
		}

		void RefreshFadeRootSwitch(const Api::CoordinatorComponentContext& a_context, const void* a_switch)
		{
			auto [family, roots] = LiveRootsOf(a_context);
			const auto it = roots.fadeRootSwitch.find(a_switch);
			if (it == roots.fadeRootSwitch.end() || it->second >= roots.fadeRoots.size() || !roots.fadeRootNode[it->second])
				return;
			auto& row = roots.fadeRoots[it->second];
			const auto* lodSwitch = a_context.Mirror().Node(a_switch);
			const bool selected = lodSwitch && lodSwitch->switchIndex > 0;
			if (selected == ((row.bits & kFadeRootTreeLod) != 0))
				return;
			// An input, so the GPU state is kept.
			row.bits = selected ? (row.bits | kFadeRootTreeLod) : (row.bits & ~kFadeRootTreeLod);
			family.Mark(it->second);
		}

		// Fades registers last, so this runs after every other component's reset.
		void Reset(const Api::CoordinatorComponentContext& a_context)
		{
			auto& state = a_context.State<FadeRootState>();
			a_context.HandBack(state.owners);
			state.treeSwitch.clear();
			state.unrecorded.clear();
		}

		Api::TableFamilyId fadeRootFamily;
		Api::CoordinatorComponentId fadeRootComponent;

		// The record holds root + 1.
		constexpr std::uint32_t kFadeRootRecordWord = static_cast<std::uint32_t>(offsetof(BindlessObject, recordFlags) / 4);
		static_assert(kRecordFadeRootShift == 9, "the fade roots' record reference is bits 9-31 of recordFlags");
	}

	Api::TableFamilyId FadeRootFamilyId()
	{
		return fadeRootFamily;
	}

	Api::CoordinatorComponentId FadeRootComponentId()
	{
		return fadeRootComponent;
	}

	void ViewFadeRoots(const void* a_columns, Api::RootListView& a_out)
	{
		const auto& roots = *static_cast<const FadeRootTables*>(a_columns);
		a_out.rows = roots.fadeRoots;
		a_out.nodes = roots.fadeRootNode;
		a_out.index = &roots.fadeRootIndex;
	}

	namespace
	{
		std::shared_ptr<void> MakeFadeRoots()
		{
			return std::make_shared<FadeRootTables>();
		}

		void AssignFadeRoots(void* a_to, const void* a_from)
		{
			*static_cast<FadeRootTables*>(a_to) = *static_cast<const FadeRootTables*>(a_from);
		}

		void AssignFadeRootRow(void* a_to, const void* a_from, std::uint32_t a_row)
		{
			// The other columns change under NoteWrite, which copies the whole family.
			auto& to = *static_cast<FadeRootTables*>(a_to);
			const auto& from = *static_cast<const FadeRootTables*>(a_from);
			if (a_row < to.fadeRoots.size() && a_row < from.fadeRoots.size())
				to.fadeRoots[a_row] = from.fadeRoots[a_row];
			to.fadeRootGenerations = from.fadeRootGenerations;
		}

		void ClearFadeRoots(void* a_columns)
		{
			// Generations keep counting, because seeds are told apart by generation.
			auto& roots = *static_cast<FadeRootTables*>(a_columns);
			roots.fadeRoots.clear();
			roots.fadeRootRefs.clear();
			roots.fadeRootFree.clear();
			roots.fadeRootNode.clear();
			roots.fadeRootIndex.clear();
			roots.fadeRootSwitch.clear();
		}

		void RecycleFadeRoot(void* a_columns, std::uint32_t a_row)
		{
			static_cast<FadeRootTables*>(a_columns)->fadeRootFree.push_back(a_row);
		}

		std::uint32_t FadeRootRows(const void* a_columns)
		{
			return static_cast<std::uint32_t>(static_cast<const FadeRootTables*>(a_columns)->fadeRoots.size());
		}

		void OwnerLines(const Api::CoordinatorComponentContext& a_context, std::string& a_text)
		{
			DCLF::Diagnostics::SoleHolds owners;
			for (const auto& owner : a_context.State<FadeRootState>().owners)
				owners.Add(owner.get());
			const auto& roots = LiveRootsOf(a_context).roots;
			a_text += fmt::format("[DCLF] fade roots: {}; {} listed by node, {} rows ({} free)\n", owners.Text("owners"), roots.fadeRootIndex.size(), roots.fadeRoots.size(),
				roots.fadeRootFree.size());
		}

	}
}

namespace DCLF::Features::Fades
{
	void RegisterScene(Api::InstallContext& a_context)
	{
		// No tag, since each row carries its generation.
		Scene::fadeRootFamily = a_context.RegisterTableFamily({ .name = "fade roots",
			.make = &Scene::MakeFadeRoots,
			.assign = &Scene::AssignFadeRoots,
			.assignRow = &Scene::AssignFadeRootRow,
			.clear = &Scene::ClearFadeRoots,
			.recycle = &Scene::RecycleFadeRoot,
			.recordWord = Scene::kFadeRootRecordWord,
			.recordShift = kRecordFadeRootShift,
			.recordBias = 1,
			.recordTag = false,
			.journaled = true,
			.rows = &Scene::FadeRootRows });
		// Last, so its reset hands owners back after every other reset.
		Scene::fadeRootComponent = a_context.RegisterCoordinatorComponent({ .name = "fade roots",
			.make = &Scene::MakeComponent,
			.slots = { .written = &Scene::ListFadeRoot, .released = &Scene::UnlistFadeRoot },
			.retirement = { .reset = &Scene::Reset },
			.events = { .keys = &Scene::ApplyFadeKeys, .switched = &Scene::RefreshFadeRootSwitch } });
		a_context.RegisterReportLines({ .name = "fade root owners", .point = Api::ReportPoint::Coordinator, .component = Scene::fadeRootComponent, .componentText = &Scene::OwnerLines });
	}
}
