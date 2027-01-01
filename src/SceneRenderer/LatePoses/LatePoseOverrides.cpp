#include "SceneRenderer/LatePoses/LatePoseOverrides.h"

#include "SceneRenderer/Api/LatePoses.h"
#include "SceneRenderer/EngineAccess/SkinPalettes.h"
#include "SceneRenderer/Scene/FrameView/FrameView.h"
#include "Snapshot/Holders.h"
#include "Snapshot/Retire.h"

#include "SceneRenderer/EngineAccess/Walkers.h"
#include "Snapshot/EngineReads.h"
#include <algorithm>
#include <ankerl/unordered_dense.h>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <iterator>
#include <limits>
#include <utility>

namespace SceneRenderer::LatePoses
{
	namespace
	{
		// A node whose world scale is below this share of its parent's is hidden. Improved Camera uses 0.001.
		constexpr float kHiddenRatio = 0.01f;
		// Above this the node was already as small at the frame's start, so the sampled rows are already shrunk.
		constexpr float kNoShrink = 0.5f;
		// A plan's scale index is 16 bits, with 0 for none.
		constexpr std::size_t kMaxHidden = std::numeric_limits<std::uint16_t>::max();
		using BoneEntry = RE::BSFlattenedBoneTree::BoneEntry;

		// It holds the engine objects it names. The engine lane releases a replaced one.
		struct Search
		{
			// Per hidden bone: the node holding it, its world transform, and its world scale as found. A bone without a node, only an entry in a
			// flattened bone tree, uses the tree node and the entry's transform.
			std::vector<RE::NiPointer<RE::NiAVObject>> nodes;
			std::vector<const RE::NiTransform*> worlds;
			std::vector<float> worldScales;
			// The tree entry array its world points into, or null for a node. The plan holds the tree, not the array, so the pointer is only used
			// while the tree still has that array.
			std::vector<const BoneEntry*> entryArrays;
			struct Skin
			{
				RE::NiPointer<RE::BSGeometry> geometry;
				std::vector<std::uint16_t> scaleOf;
			};
			std::vector<Skin> skins;
			std::vector<std::pair<RE::NiPointer<RE::BSGeometry>, std::uint16_t>> rigid;

			bool Empty() const { return nodes.empty(); }
		};

		struct State
		{
			std::uint64_t frame = 0;  // PrepareFrame's count
			Search last;
			std::uint64_t lastFrame = 0;  // when it was taken
			Search inUse;                 // what the frame's plan came from. Its objects outlive the frame's producer
			std::shared_ptr<const FramePlan> plan;
			std::vector<std::uint16_t> scaleOf;  // per node of inUse, its scale's index + 1 in the plan, or 0
		};
		State& S()
		{
			static State state;
			return state;
		}

		bool Hidden(const RE::NiAVObject& a_node)
		{
			const auto* parent = a_node.parent;
			return parent && parent->world.scale > 1e-4f && a_node.world.scale < kHiddenRatio * parent->world.scale;
		}

		// The outermost hidden nodes under a_root, and the skins and unskinned geometry under them.
		void SearchRoot(RE::NiAVObject* a_root, Search& a_out)
		{
			// Each node's hidden ancestor as index + 1.
			ankerl::unordered_dense::map<const RE::NiAVObject*, std::uint16_t> hiddenOf;
			std::vector<std::pair<RE::BSGeometry*, std::uint16_t>> geometry;
			// Flattened bone trees, such as an actor's skeleton. Most of their bones have no node, so the node walk cannot see them hidden.
			struct Tree
			{
				RE::BSFlattenedBoneTree* node = nullptr;
				const BoneEntry* entries = nullptr;
				std::uint32_t count = 0;
				std::uint16_t hidden = 0;             // the tree node's own hidden ancestor
				std::vector<std::uint16_t> hiddenOf;  // per entry
			};
			std::vector<Tree> trees;
			std::vector<std::pair<RE::NiAVObject*, std::uint16_t>> stack{ { a_root, std::uint16_t{ 0 } } };
			while (!stack.empty()) {
				auto [object, hidden] = stack.back();
				stack.pop_back();
				if (!object)
					continue;
				if (auto* shape = object->AsGeometry()) {
					geometry.emplace_back(shape, hidden);
					continue;
				}
				auto* node = object->AsNode();
				if (!node)
					continue;
				if (!hidden && object != a_root && a_out.nodes.size() < kMaxHidden)
					if (Hidden(*object)) {
						a_out.nodes.emplace_back(object);
						a_out.worlds.push_back(&object->world);
						a_out.entryArrays.push_back(nullptr);
						a_out.worldScales.push_back(object->world.scale);
						hidden = static_cast<std::uint16_t>(a_out.nodes.size());
					}
				if (hidden)
					hiddenOf.emplace(object, hidden);
				if (auto* tree = netimmerse_cast<RE::BSFlattenedBoneTree*>(object)) {
					// numBones is the entry array's length. What numPopulatedBones counts is unconfirmed.
					const auto& data = tree->GetRuntimeData();
					if (data.boneEntries && data.numBones)
						trees.push_back({ tree, data.boneEntries, data.numBones, hidden, {} });
				}
				for (auto& child : Engine::Children(*node))
					stack.emplace_back(child.get(), hidden);
			}
			bool anyTreeHidden = false;
			for (auto& tree : trees) {
				tree.hiddenOf.assign(tree.count, 0);
				// Entries are in parent-first order, as the tree's update needs. A parent index not below the entry's own marks a top bone.
				for (std::uint32_t i = 0; i < tree.count; ++i) {
					const auto& entry = tree.entries[i];
					const std::int16_t parent = entry.parentIndex;
					const bool parentEntry = parent >= 0 && static_cast<std::uint32_t>(parent) < i;
					const std::uint16_t inherited = parentEntry ? tree.hiddenOf[parent] : tree.hidden;
					const float parentScale = parentEntry ? tree.entries[parent].world.scale : tree.node->world.scale;
					std::uint16_t hidden = inherited;
					if (!hidden && parentScale > 1e-4f && entry.world.scale < kHiddenRatio * parentScale) {
						const auto* node = entry.node;
						const auto known = std::ranges::find_if(a_out.nodes, [&](const auto& a_node) { return node && a_node.get() == node; });
						if (known != a_out.nodes.end())
							hidden = static_cast<std::uint16_t>(known - a_out.nodes.begin() + 1);
						else if (a_out.nodes.size() < kMaxHidden) {
							a_out.nodes.emplace_back(tree.node);
							a_out.worlds.push_back(&entry.world);
							a_out.worldScales.push_back(entry.world.scale);
							a_out.entryArrays.push_back(tree.entries);
							hidden = static_cast<std::uint16_t>(a_out.nodes.size());
						}
					}
					tree.hiddenOf[i] = hidden;
					anyTreeHidden |= hidden != 0;
				}
			}
			if (hiddenOf.empty() && !anyTreeHidden)
				return;
			// A skin by its bones, since any skin may have bones in a hidden subtree, and the rest whole.
			for (auto [shape, hidden] : geometry) {
				auto* skin = shape->GetGeometryRuntimeData().skinInstance.get();
				const auto* data = skin ? skin->skinData.get() : nullptr;
				if (!skin || !data || !skin->bones) {
					if (hidden && !skin)
						a_out.rigid.emplace_back(RE::NiPointer<RE::BSGeometry>(shape), hidden);
					continue;
				}
				const std::uint32_t bones = data->GetBoneCount();
				std::vector<std::uint16_t> scaleOf(bones, 0);
				bool any = false;
				// Skin bone pointers point into the tree's entries, so a tree bone is known by its world transform's address, any other by its node.
				const auto* const* worlds = skin->boneWorldTransforms;
				for (std::uint32_t b = 0; b < bones; ++b) {
					const auto* world = reinterpret_cast<const std::byte*>(worlds ? worlds[b] : nullptr);
					std::size_t entry = 0;
					const auto tree = std::ranges::find_if(trees, [&](const Tree& a_tree) {
						const auto* first = reinterpret_cast<const std::byte*>(&a_tree.entries[0].world);
						if (world < first || world >= first + std::size_t(a_tree.count) * sizeof(BoneEntry) || std::size_t(world - first) % sizeof(BoneEntry))
							return false;
						entry = std::size_t(world - first) / sizeof(BoneEntry);
						return true;
					});
					if (tree != trees.end())
						scaleOf[b] = tree->hiddenOf[entry];
					else if (const auto it = hiddenOf.find(skin->bones[b]); it != hiddenOf.end())
						scaleOf[b] = it->second;
					any |= scaleOf[b] != 0;
				}
				if (any)
					a_out.skins.push_back({ RE::NiPointer<RE::BSGeometry>(shape), std::move(scaleOf) });
			}
		}

		Search SearchRoots()
		{
			Search search;
			// A load rebuilds the actors' 3D, so a walk can read a freed child and crash, and the player sees none of those frames.
			if (Scene::FrameView::LoadPhaseNow() != Scene::LoadPhase::None)
				return search;
			if (const void* root = Api::LatePoseRoot()) {
				CS_ENGINE_READ_MARK(Scene);
				SearchRoot(const_cast<RE::NiAVObject*>(static_cast<const RE::NiAVObject*>(root)), search);
			}
			return search;
		}

		/**
		 * @brief Shrinks drawn matrices as their sample's node shrinks. A drawn matrix is blended to the render's presentation time, so the
		 * center goes into the sampled matrix's own space, and each drawn matrix puts it where the part is drawn. All are 3x4 with the
		 * translation in w.
		 */
		class Shrink
		{
		public:
			Shrink(const float* a_sampled, const FramePlan::Scale& a_scale) :
				factor(a_scale.factor)
			{
				const auto at = [&](int a_row, int a_column) { return double(a_sampled[a_row * 4 + a_column]); };
				const double to[3]{ a_scale.center[0] - at(0, 3), a_scale.center[1] - at(1, 3), a_scale.center[2] - at(2, 3) };
				double determinant = 0.0, size = 0.0;
				for (int c = 0; c < 3; ++c) {
					const int c1 = (c + 1) % 3, c2 = (c + 2) % 3;
					determinant += at(0, c) * (at(1, c1) * at(2, c2) - at(1, c2) * at(2, c1));
					size += at(0, c) * at(0, c) + at(1, c) * at(1, c) + at(2, c) * at(2, c);
				}
				// A sample the plugin already shrank has no space to take the center into.
				if (!(size > 3.0 * kHiddenRatio * kHiddenRatio) || std::abs(determinant) < 1e-12)
					return;
				for (int c = 0; c < 3; ++c) {
					const int c1 = (c + 1) % 3, c2 = (c + 2) % 3;
					for (int r = 0; r < 3; ++r) {
						const int r1 = (r + 1) % 3, r2 = (r + 2) % 3;
						center[c] += (at(r1, c1) * at(r2, c2) - at(r1, c2) * at(r2, c1)) * to[r] / determinant;
					}
				}
				valid = true;
			}

			void Apply(float* a_rows) const
			{
				if (!valid)
					return;
				for (int row = 0; row < 3; ++row) {
					float* r = a_rows + row * 4;
					const auto about = static_cast<float>(r[0] * center[0] + r[1] * center[1] + r[2] * center[2] + r[3]);
					r[0] *= factor;
					r[1] *= factor;
					r[2] *= factor;
					r[3] = about + factor * (r[3] - about);
				}
			}

		private:
			double center[3]{};
			float factor;
			bool valid = false;
		};
	}

	std::shared_ptr<const FramePlan> PrepareFrame()
	{
		auto& s = S();
		const std::uint64_t previous = s.frame++;
		s.plan = nullptr;
		// The last references run the engine's destructors, so they go through the engine lane.
		const auto release = [](Search& a_search) {
			if (!a_search.nodes.empty() || !a_search.skins.empty() || !a_search.rigid.empty())
				Snapshot::Retire::PushOwner(std::make_shared<Search>(std::exchange(a_search, {})));
			else
				a_search = {};
		};
		release(s.inUse);
		if (s.last.Empty() || s.lastFrame != previous) {
			release(s.last);
			return nullptr;
		}
		s.inUse = std::move(s.last);
		s.last = {};
		// About each hidden node's world position at the frame's start, by the share of its current world scale it was hidden to.
		auto plan = std::make_shared<FramePlan>();
		std::vector<std::uint16_t> index(s.inUse.nodes.size() + 1, 0);  // by the search's index + 1
		for (std::size_t i = 0; i < s.inUse.nodes.size(); ++i) {
			// A rebuilt skeleton gets a new entry array.
			if (const auto* entries = s.inUse.entryArrays[i]) {
				const auto* tree = netimmerse_cast<RE::BSFlattenedBoneTree*>(s.inUse.nodes[i].get());
				if (!tree || tree->GetRuntimeData().boneEntries != entries)
					continue;
			}
			const auto& world = *s.inUse.worlds[i];
			const float factor = world.scale > 1e-6f ? s.inUse.worldScales[i] / world.scale : 1.0f;
			if (!(factor < kNoShrink))
				continue;
			const auto& at = world.translate;
			plan->scales.push_back({ { at.x, at.y, at.z }, factor });
			index[i + 1] = static_cast<std::uint16_t>(plan->scales.size());
		}
		for (const auto& skin : s.inUse.skins) {
			FramePlan::Skin planned{ skin.geometry.get(), static_cast<std::uint32_t>(skin.scaleOf.size() * SkinPalettes::kRowsPerBone), skin.scaleOf };
			bool any = false;
			for (auto& scale : planned.scaleOf)
				any |= (scale = index[scale]) != 0;
			if (any)
				plan->skins.push_back(std::move(planned));
		}
		for (const auto& [shape, scale] : s.inUse.rigid)
			if (index[scale])
				plan->rigid.push_back({ shape.get(), index[scale] });
		if (plan->skins.empty() && plan->rigid.empty())
			return nullptr;
		s.plan = plan;
		s.scaleOf.assign(index.begin() + 1, index.end());
		return plan;
	}

	namespace
	{
		/** @brief a_plan with only the scales marked in a_holds, or null when that leaves nothing. */
		std::shared_ptr<const FramePlan> PlanOf(const FramePlan& a_plan, const std::vector<bool>& a_holds)
		{
			const auto holds = [&](std::uint16_t a_index) { return a_index && a_holds[a_index - 1]; };
			auto plan = std::make_shared<FramePlan>();
			plan->scales = a_plan.scales;
			for (auto skin : a_plan.skins) {
				bool any = false;
				for (auto& scale : skin.scaleOf)
					any |= (scale = holds(scale) ? scale : std::uint16_t{ 0 }) != 0;
				if (any)
					plan->skins.push_back(std::move(skin));
			}
			std::ranges::copy_if(a_plan.rigid, std::back_inserter(plan->rigid), holds, &FramePlan::Rigid::scale);
			return plan->skins.empty() && plan->rigid.empty() ? nullptr : plan;
		}
	}

	std::shared_ptr<const FramePlan> ConfirmFrame()
	{
		auto& s = S();
		auto search = SearchRoots();
		auto plan = std::exchange(s.plan, nullptr);
		if (plan) {
			// What the plugin no longer hides draws its own rows, and the rest stays shrunk.
			std::vector<bool> holds(plan->scales.size(), false);
			for (std::size_t i = 0; i < s.scaleOf.size(); ++i)
				if (s.scaleOf[i])
					holds[s.scaleOf[i] - 1] = std::ranges::contains(search.worlds, s.inUse.worlds[i]);
			if (std::ranges::contains(holds, false))
				plan = PlanOf(*plan, holds);
		}
		s.last = std::move(search);
		s.lastFrame = s.frame;
		return plan;
	}

	void BuildRows(const FramePlan& a_plan, const std::function<bool(const void*, Location&)>& a_find, const std::vector<BindlessPlacement>& a_rows,
		const std::vector<FrameValues::PaletteRow>& a_palettes, Rows& a_out)
	{
		a_out.Clear();
		const auto scaleOf = [&](std::uint16_t a_index) -> const FramePlan::Scale* {
			return a_index && a_index <= a_plan.scales.size() ? &a_plan.scales[a_index - 1] : nullptr;
		};
		for (const auto& skin : a_plan.skins) {
			Location at;
			if (!a_find(skin.geometry, at) || at.boneRows != skin.boneRows) {
				continue;
			}
			const auto block = PaletteRowsOf(at.boneOffset, at.boneRows);
			if (std::size_t(block.current) + 2ull * at.boneRows > a_palettes.size()) {
				continue;
			}
			// Current then previous.
			const std::size_t first = a_out.palettes.size();
			a_out.palettes.insert(a_out.palettes.end(), a_palettes.begin() + block.current, a_palettes.begin() + block.current + 2ull * at.boneRows);
			for (std::size_t b = 0; b < skin.scaleOf.size(); ++b)
				if (const auto* scale = scaleOf(skin.scaleOf[b])) {
					const std::size_t row = b * SkinPalettes::kRowsPerBone;
					const Shrink shrink(at.sampledPalette ? at.sampledPalette + row * 4 : a_palettes[block.current + row].v, *scale);
					shrink.Apply(a_out.palettes[first + row].v);
					shrink.Apply(a_out.palettes[first + at.boneRows + row].v);
				}
			a_out.paletteRuns.emplace_back(block.current, 2 * at.boneRows);
		}
		for (const auto& rigid : a_plan.rigid) {
			Location at;
			const auto* scale = scaleOf(rigid.scale);
			if (!scale || !a_find(rigid.geometry, at)) {
				continue;
			}
			for (const auto& [slot, sampled] : { std::pair{ at.slot, at.sampledWorld }, std::pair{ at.layerSlot, at.sampledLayerWorld } }) {
				if (slot == kNoObjectSlot || slot >= a_rows.size())
					continue;
				auto row = a_rows[slot];
				const Shrink shrink(sampled ? sampled : row.world, *scale);
				shrink.Apply(row.world);
				shrink.Apply(row.previousWorld);
				a_out.placements.push_back(row);
				a_out.placementSlots.push_back(slot);
			}
		}
	}

	namespace
	{
		[[maybe_unused]] const bool g_latePosesHolders = Snapshot::Holders::Register({ .name = "DCLF.LatePoses", .bound = Snapshot::Holders::Bound::World, .side = Snapshot::Holders::Side::Game, .count = [] {
				const auto& s = S();
				const auto refs = [](const Search& a_search) { return a_search.nodes.size() + a_search.skins.size() + a_search.rigid.size(); };
				return Snapshot::Holders::Count{ .items = refs(s.last) + refs(s.inUse) }; }, .holds = "a hidden bone's node, a skin or a rigid geometry the late-pose search found",
			// The last plan's producer may still read its search.
			.end = [] {
				auto& s = S();
				// Made from inUse. A world that ends inside a game half must leave nothing for its ConfirmFrame.
				s.plan = nullptr;
				s.scaleOf.clear();
				for (auto* search : { &s.last, &s.inUse })
					Snapshot::Retire::PushOwner(std::make_shared<Search>(std::exchange(*search, {}))); },
			.order = Snapshot::Holders::EndOrder::LatePoses });
	}
}
