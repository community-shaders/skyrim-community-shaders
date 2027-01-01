// LOD gates. The swap thunks and detours run on the engine's LOD threads under the terrain manager's lock.
// Other threads read the vetoed nodes and push flips, both without a lock.
#include "Features/DrawcallLimitFix/Features/Lod/LodGates.h"
#include "Features/DrawcallLimitFix/Features/Lod/LodEngine.h"
#include "SceneRenderer/EngineAccess/Capture/SceneWriter.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/EngineAccess/HookSites.h"

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Extensions/EngineEvents.h"

#include <ORGModuleServices/Async/PublishedValue.h>
#include <Tracy/Tracy.hpp>
#include <ankerl/unordered_dense.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <map>
#include <memory>
#include <utility>
#include <vector>

#include <Render/Runtime/PushStack.h>

namespace DCLF::Features::Lod::LodGates
{
	namespace
	{
		// Engine layouts, the same on AE 1.6.1170 and SE 1.5.97. The addresses below are AE 1.6.1170's.
		// Quadtree node (0x50 bytes): +0x08 terrain handle, +0x10 object handle, +0x18 tree handle,
		// +0x20/+0x28 the map's fixed-level terrain/object handles, +0x30 four children, +0x40 flags.
		// Handle: +0x0C state (bits 0x70000000) and references, +0x28 the block.
		// Object block: +0x08 its NiNode, +0x11 attached.
		// Terrain block: +0x08 land node, +0x10 water node, +0x18 container, +0x21 attached, +0x22 water registered.
		using Engine::Offset;
		// Swap call sites. We hide at the attaches and steal at the retirement that follows.
		inline constexpr Offset kObjectUpgradeAttach{ { 31895, 0x7a }, { 31093, 0x69 } };     // BGSQueuedObjectUpgrade::Func2: AE 31581(child block), once per ready child
		inline constexpr Offset kObjectUpgradeRetire{ { 31895, 0xec }, { 31093, 0xbf } };     // ...: AE 31839(parent, 2)
		inline constexpr Offset kTerrainUpgradeAttach{ { 31875, 0x5b }, { 31083, 0x52 } };    // AE 31875 (terrain upgrade Func2): AE 31737(child block)
		inline constexpr Offset kTerrainUpgradeRetire{ { 31875, 0xc7 }, { 31083, 0x9e } };    // ...: AE 31839(parent, 1)
		inline constexpr Offset kObjectDowngradeAttach{ { 31904, 0x15 }, { 31097, 0x15 } };   // BGSQueuedObjectDowngrade::Func2: AE 31581(parent block)
		inline constexpr Offset kObjectDowngradeRetire{ { 31904, 0x71 }, { 31097, 0x84 } };   // ...: AE 31840(child, 2), once per child
		inline constexpr Offset kTerrainDowngradeAttach{ { 31884, 0x15 }, { 31087, 0x15 } };  // BGSQueuedTerrainDowngrade::Func2: AE 31737(parent block)
		inline constexpr Offset kTerrainDowngradeRetire{ { 31884, 0x71 }, { 31087, 0x81 } };  // ...: AE 31840(child, 1), once per child
		// InitialLoad swaps (vtables AE 204782 objects, AE 204776 terrain) load a node with nothing loaded above it.
		// They attach only and retire nothing.
		inline constexpr Offset kObjectInitialAttach{ { 31908, 0x49 }, { 31100, 0x5c } };   // BGSQueuedObjectInitialLoad::Func2: AE 31581(node's block)
		inline constexpr Offset kTerrainInitialAttach{ { 31888, 0x11 }, { 31090, 0x11 } };  // BGSQueuedTerrainInitialLoad::Func2: AE 31737(item's block)
		// Forced releases: AE 31802's early return with the LOD roots hidden (tail `jmp` to AE 31742) and its full rebuild.
		inline constexpr Offset kRootsHiddenReturn{ { 31802, 0xb4 }, { 31017, 0xb4 } };
		// AE calls AE 31828(manager, root, .., .., 1). SE inlines it, so the site is the inlined body's first call,
		// SE 31048 (AE 31835). See FullRebuildSE.
		inline constexpr Offset kFullRebuild{ { 31802, 0x37e }, { 31017, 0x381 } };
		inline constexpr Offset kObjectAttach{ { 31581 }, { 30741 } };       // attaches an object block, its argument
		inline constexpr Offset kTerrainAttach{ { 31737 }, { 30934 } };      // attaches a terrain block, its argument
		inline constexpr Offset kRetireRecurse{ { 31840 }, { 31053 } };      // AE 31840(node, bits): AE 31839 on the node and its subtree
		inline constexpr Offset kRootsHiddenTail{ { 31742 }, { 30939 } };    // where the function ends with the LOD roots hidden: see kRootsHiddenReturn
		inline constexpr Offset kFullRebuildCallee{ { 31828 }, { 31048 } };  // SE inlines AE 31828: see kFullRebuild
		// Detoured.
		inline constexpr Offset kLodDrain{ { 31915 }, { 31102 } };           // AE 31915: the swaps' drain (Func2s), from AE 31802 under the manager's lock
		inline constexpr Offset kRetire{ { 31839 }, { 31052 } };             // AE 31839(node, bits): a node's blocks detached and released (1 terrain, 2 objects)
		inline constexpr Offset kDeactivate{ { 31812 }, { 31026 } };         // AE 31812: manager deactivated (AE 31801, a worldspace unload, calls it first)
		inline constexpr Offset kMapHideAll{ { 31857 }, { 31065 } };         // AE 31857(node, show): the map's show or hide of every block
		inline constexpr Offset kMapEnter{ { 31853 }, { 31062 } };           // AE 31853: to the map's fixed levels
		inline constexpr Offset kMapExit{ { 31854 }, { 31063 } };            // AE 31854: back from them (also AE 31802's LOD-off branch)
		inline constexpr Offset kTerrainCacheFlush{ { 31743 }, { 30940 } };  // AE 31743(0): the terrain block cache flushed (LOD off, the map)
		inline constexpr Offset kObjectCacheFlush{ { 31586 }, { 30745 } };   // AE 31586(0): the object block cache flushed
		// The engine's own retirement, as AE 31839 runs it.
		inline constexpr Offset kDetachObject{ { 31577 }, { 30739 } };    // detaches an object block, its argument
		inline constexpr Offset kDetachTerrain{ { 31739 }, { 30936 } };   // AE 31739(block): unregisters its LOD water too
		inline constexpr Offset kReleaseObject{ { 31633 }, { 30811 } };   // AE 31633(handle): one reference (SE: (cache, handle), Release)
		inline constexpr Offset kReleaseTerrain{ { 31794 }, { 31007 } };  // AE 31794(handle) (SE: (cache, handle))
		// Block cache pointers, read only on SE, whose release takes (cache + 0xD0, handle).
		inline constexpr Offset kObjectCache{ { 402175 }, { 516081 } };
		inline constexpr Offset kTerrainCache{ { 402238 }, { 516106 } };

		struct CallSite
		{
			Offset offset;
			std::uint8_t opcode;  // 0xE8 call, 0xE9 jmp
			Offset target;
		};
		constexpr std::array<CallSite, 12> kCallSites{ {
			{ kObjectUpgradeAttach, 0xE8, kObjectAttach },
			{ kObjectUpgradeRetire, 0xE8, kRetire },
			{ kTerrainUpgradeAttach, 0xE8, kTerrainAttach },
			{ kTerrainUpgradeRetire, 0xE8, kRetire },
			{ kObjectDowngradeAttach, 0xE8, kObjectAttach },
			{ kObjectDowngradeRetire, 0xE8, kRetireRecurse },
			{ kTerrainDowngradeAttach, 0xE8, kTerrainAttach },
			{ kTerrainDowngradeRetire, 0xE8, kRetireRecurse },
			{ kObjectInitialAttach, 0xE8, kObjectAttach },
			{ kTerrainInitialAttach, 0xE8, kTerrainAttach },
			{ kRootsHiddenReturn, 0xE9, kRootsHiddenTail },
			{ kFullRebuild, 0xE8, kFullRebuildCallee },
		} };
		constexpr std::array<Offset, 14> kFunctions{ { kLodDrain, kRetire, kDeactivate, kMapHideAll, kMapEnter, kMapExit, kTerrainCacheFlush,
			kObjectCacheFlush, kDetachObject, kDetachTerrain, kReleaseObject, kReleaseTerrain,
			kObjectCache, kTerrainCache } };

		std::uintptr_t Base()
		{
			static const std::uintptr_t base = REL::Module::get().base();
			return base;
		}

		using EngineFn = void (*)(std::uintptr_t);
		EngineFn EngineCall(std::uintptr_t a_offset)
		{
			return reinterpret_cast<EngineFn>(Base() + a_offset);
		}

		// Releases one handle reference, as AE 31839 does. SE has no handle-only form, so we pass the cache too.
		void Release(bool a_object, std::uintptr_t a_handle)
		{
			const Offset release = a_object ? kReleaseObject : kReleaseTerrain;
			if (!REL::Module::IsSE()) {
				EngineCall(release)(a_handle);
				return;
			}
			const auto cache = *reinterpret_cast<const std::uintptr_t*>(Base() + (a_object ? kObjectCache : kTerrainCache)) + 0xD0;
			reinterpret_cast<void (*)(std::uintptr_t, std::uintptr_t)>(Base() + release)(cache, a_handle);
		}

		enum class Kind : std::uint8_t
		{
			Object,
			Terrain
		};

		template <class T>
		T& At(std::uintptr_t a_address, std::uintptr_t a_offset)
		{
			return *reinterpret_cast<T*>(a_address + a_offset);
		}

		std::uintptr_t HandleSlot(Kind a_kind) { return a_kind == Kind::Object ? 0x10 : 0x08; }

		// AE 31839's test before a detach.
		bool HandleReady(std::uintptr_t a_handle) { return HandleLoaded(*reinterpret_cast<const volatile std::uint32_t*>(a_handle + 0x0C)); }

		bool Attached(std::uintptr_t a_block, Kind a_kind)
		{
			return At<const volatile std::uint8_t>(a_block, a_kind == Kind::Object ? 0x11 : 0x21) != 0;
		}

		// AE 31839's terrain detach also wants the node's level field at most 8 (every LOD level, 4 to 32).
		bool TerrainLevelDetaches(std::uintptr_t a_node)
		{
			return (At<const volatile std::uint32_t>(a_node, 0x40) & 0x7F800000u) <= 0x4000000u;
		}

		std::array<RE::NiAVObject*, 2> BlockNodes(std::uintptr_t a_block, Kind a_kind)
		{
			if (a_kind == Kind::Object)
				return { At<RE::NiAVObject*>(a_block, 0x08), nullptr };
			return { At<RE::NiAVObject*>(a_block, 0x08), At<RE::NiAVObject*>(a_block, 0x10) };
		}

		// NiAVObject::flags (+0xF4) bit 0, app-cull: what every LOD show/hide stores. Atomic: the engine may write other bits at once.
		// Returns whether the bit changed.
		bool SetHidden(RE::NiAVObject* a_object, bool a_hidden)
		{
			std::atomic_ref<std::uint32_t> flags(At<std::uint32_t>(reinterpret_cast<std::uintptr_t>(a_object), 0xF4));
			const auto before = a_hidden ? flags.fetch_or(1u, std::memory_order_relaxed) : flags.fetch_and(~1u, std::memory_order_relaxed);
			return ((before & 1u) != 0) != a_hidden;
		}

		struct Block
		{
			std::uintptr_t block = 0;   // the handle's +0x28
			std::uintptr_t handle = 0;  // the stolen handle, whose reference we own. 0 for incoming blocks
			std::uintptr_t node = 0;    // the quadtree node it was taken from, to spot reuse
			Kind kind = Kind::Object;
			std::array<RE::NiAVObject*, 2> nodes{};  // the app-cull nodes
		};

		struct Gate
		{
			std::vector<Block> incoming;  // attached and hidden
			std::vector<Block> outgoing;  // taken from their nodes, so the engine neither detaches nor releases them
		};

		// Only touched under the manager's lock.
		struct EngineSide
		{
			std::map<std::uint64_t, Gate> gates;  // by token, so oldest first
			// Pending blocks of a gate that a swap ended. They stay hidden until the swap is through, since it may retire them too.
			std::vector<Block> orphans;
			std::uint64_t nextToken = 0;
			bool vetoesMoved = false;
		};
		EngineSide& Side()
		{
			static EngineSide side;
			return side;
		}

		using NodeSet = ankerl::unordered_dense::set<const void*>;
		org::async::PublishedValue<const NodeSet> vetoed;  // the hidden nodes of every gate and orphan
		std::atomic<std::uint32_t> engineWork{ 0 };        // gates + orphans. At 0 the hooks take no lock and nothing is vetoed
		Api::EngineChannelId gatesChannel;

		org::runtime::PushStack<Outcome, org::runtime::QueueTeardown::Leak> outcomes;
		org::runtime::PushStack<std::uint64_t, org::runtime::QueueTeardown::Leak> flips;

		// Posted after the gate's own event, so the coordinator sees it in that batch or later. Idempotent.
		void PostKept(std::uint64_t a_token, const Block& a_block)
		{
			if (!a_block.nodes[0])
				return;
			outcomes.Push({ a_token, false, { a_block.nodes[0], a_block.nodes[1] } });
			Extensions::WakeComponents();
		}

		void Publish(EngineSide& a_side)
		{
			if (std::exchange(a_side.vetoesMoved, false)) {
				auto nodes = std::make_shared<NodeSet>();
				auto add = [&](const std::vector<Block>& a_blocks) {
					for (const auto& block : a_blocks)
						for (const auto* node : block.nodes)
							if (node)
								nodes->insert(node);
				};
				for (const auto& [token, gate] : a_side.gates)
					add(gate.incoming);
				add(a_side.orphans);
				vetoed.Publish(std::move(nodes));
			}
			engineWork.store(static_cast<std::uint32_t>(a_side.gates.size() + a_side.orphans.size()), std::memory_order_release);
		}

		auto Find(std::vector<Block>& a_blocks, std::uintptr_t a_block)
		{
			return std::ranges::find(a_blocks, a_block, &Block::block);
		}

		thread_local struct Build
		{
			std::uint32_t expected = 0;  // retirement calls still to come. Upgrades make 1, downgrades 4 (one per child)
			bool retiring = false;       // the retire detour steals only while this is set
			std::vector<Block> incoming, outgoing;
			void Reset()
			{
				expected = 0;
				retiring = false;
				incoming.clear();
				outgoing.clear();
			}
		} build;

		void Unhide(const Block& a_block)
		{
			if (!Attached(a_block.block, a_block.kind))
				return;
			for (auto* node : a_block.nodes)
				if (node && SetHidden(node, false))
					Extensions::PushReservedHidden(node);
		}

		// Whether the engine made a held block its node's current one again. The map's slot does not count: it shares the handle of
		// every block of the map's level, and AE 31839 detaches such a block all the same.
		bool Reused(const Block& a_block) { return At<std::uintptr_t>(a_block.node, HandleSlot(a_block.kind)) == a_block.handle; }

		// Releases a held block the way AE 31839 would have. Blocks are cached per node, so if the node points at
		// the handle again we only drop our reference.
		void ReleaseHeld(std::uint64_t a_token, const Block& a_block)
		{
			// AE 31839's memory context, so the engine's allocation accounting treats this release as its own.
			const Engine::ScopedMemoryContext context(0x55);
			if (Reused(a_block)) {
				// A reattach no thunk saw.
				PostKept(a_token, a_block);
			} else if (HandleReady(a_block.handle) && At<std::uintptr_t>(a_block.handle, 0x28) == a_block.block && Attached(a_block.block, a_block.kind)) {
				if (a_block.kind == Kind::Object)
					EngineCall(kDetachObject)(a_block.block);
				else if (TerrainLevelDetaches(a_block.node))
					EngineCall(kDetachTerrain)(a_block.block);
			}
			Release(a_block.kind == Kind::Object, a_block.handle);
		}

		// Shows a gate's new blocks and releases its old ones.
		void End(EngineSide& a_side, std::uint64_t a_token, const Gate& a_gate, bool a_forced)
		{
			for (const auto& block : a_gate.incoming)
				Unhide(block);
			for (const auto& block : a_gate.outgoing)
				ReleaseHeld(a_token, block);
			a_side.vetoesMoved = true;
			// After the hidden and detach events, so the scene takes it with them or later.
			outcomes.Push({ a_token, a_forced });
			Extensions::WakeComponents();
		}

		// Ends the gates that flipped. A gate that was forced since is gone, and its flip means nothing.
		void TakeFlips(EngineSide& a_side)
		{
			flips.Drain([&](std::uint64_t a_token) {
				if (auto gate = a_side.gates.extract(a_token))
					End(a_side, a_token, gate.mapped(), false);
			});
		}

		void SweepOrphans(EngineSide& a_side)
		{
			if (a_side.orphans.empty())
				return;
			for (const auto& block : std::exchange(a_side.orphans, {}))
				Unhide(block);
			a_side.vetoesMoved = true;
		}

		// A swap is retiring a_block, which this gate still waits for. Held blocks move to the new gate when there is one,
		// otherwise they are released now.
		void Supersede(EngineSide& a_side, std::uint64_t a_token, std::uintptr_t a_block, Build* a_into)
		{
			const auto ended = a_side.gates.extract(a_token);
			const Gate& gate = ended.mapped();
			for (const auto& block : gate.incoming)
				if (block.block != a_block)
					a_side.orphans.push_back(block);
			for (const auto& block : gate.outgoing) {
				if (a_into && !Reused(block))
					a_into->outgoing.push_back(block);
				else
					ReleaseHeld(a_token, block);
			}
			a_side.vetoesMoved = true;
			outcomes.Push({ a_token, true });
			Extensions::WakeComponents();
		}

		// Takes a block that a gate waits for, or that a superseded gate left, out of the gates. False when it is neither.
		bool RetirePending(EngineSide& a_side, std::uintptr_t a_block, Build* a_into)
		{
			for (auto& [token, gate] : a_side.gates)
				if (Find(gate.incoming, a_block) != gate.incoming.end()) {
					Supersede(a_side, token, a_block, a_into);
					return true;
				}
			const auto orphan = Find(a_side.orphans, a_block);
			if (orphan == a_side.orphans.end())
				return false;
			a_side.orphans.erase(orphan);
			a_side.vetoesMoved = true;
			return true;
		}

		// Takes a block back from the gate that holds it, with the gate's reference. Returns the gate's token, 0 for none.
		std::uint64_t LetGo(EngineSide& a_side, std::uintptr_t a_block)
		{
			for (auto& [token, gate] : a_side.gates)
				if (const auto held = Find(gate.outgoing, a_block); held != gate.outgoing.end()) {
					const Engine::ScopedMemoryContext context(0x55);
					Release(held->kind == Kind::Object, held->handle);
					gate.outgoing.erase(held);
					return token;
				}
			return 0;
		}

		// Ends every gate now.
		void FlushAll()
		{
			if (engineWork.load(std::memory_order_acquire) == 0)
				return;
			TerrainLock lock;
			auto& side = Side();
			TakeFlips(side);
			for (const auto& [token, gate] : std::exchange(side.gates, {}))
				End(side, token, gate, true);
			SweepOrphans(side);
			Publish(side);
		}

		// Hides a block before its attach, unless it is already attached, since a shown block must not go dark.
		// AE 31737 attaches only a loaded terrain block, so the hide is undone when the attach did nothing.
		template <class F>
		void OnAttach(std::uintptr_t a_block, Kind a_kind, std::uint32_t a_retireCalls, F&& a_original)
		{
			TerrainLock lock;
			auto& side = Side();
			TakeFlips(side);
			auto& b = build;
			if (!b.expected)
				b.Reset();
			b.expected = a_retireCalls;
			const auto nodes = BlockNodes(a_block, a_kind);
			const bool wasAttached = Attached(a_block, a_kind);
			std::array<bool, 2> preHidden{};
			if (!wasAttached)
				for (std::size_t i = 0; i < nodes.size(); ++i)
					preHidden[i] = nodes[i] && SetHidden(nodes[i], true);
			a_original(a_block);
			Block incoming;
			incoming.block = a_block;
			incoming.kind = a_kind;
			incoming.nodes = nodes;
			if (wasAttached) {
				// The engine made a block current again that a gate holds.
				if (const auto token = LetGo(side, a_block))
					PostKept(token, incoming);
			} else if (Attached(a_block, a_kind)) {
				b.incoming.push_back(incoming);
			} else {
				for (std::size_t i = 0; i < nodes.size(); ++i)
					if (preHidden[i])
						SetHidden(nodes[i], false);
			}
			Publish(side);
		}

		// Inside a gated swap, steals the node's attached blocks so the engine skips their detach and release.
		// Retiring a pending block supersedes its gate. Trees (bit 4) and the map's handles (0x10) pass through.
		template <class F>
		void Retire(std::uintptr_t a_node, std::uint32_t a_bits, F&& a_original)
		{
			auto& b = build;
			if (!b.retiring && engineWork.load(std::memory_order_acquire) == 0) {
				a_original(a_node, a_bits);
				return;
			}
			TerrainLock lock;
			auto& side = Side();
			TakeFlips(side);
			constexpr std::array<std::pair<std::uint32_t, Kind>, 2> kSlots{ { { 1u, Kind::Terrain }, { 2u, Kind::Object } } };
			for (const auto& [bit, kind] : kSlots) {
				if (!(a_bits & bit))
					continue;
				auto& slot = At<std::uintptr_t>(a_node, HandleSlot(kind));
				const auto handle = slot;
				if (!handle || !HandleReady(handle))
					continue;
				const auto block = At<std::uintptr_t>(handle, 0x28);
				if (!block)
					continue;
				if (RetirePending(side, block, b.retiring ? &b : nullptr) || !b.retiring)
					continue;
				if (!Attached(block, kind) || (kind == Kind::Terrain && !TerrainLevelDetaches(a_node)))
					continue;
				Block held;
				held.block = block;
				held.handle = handle;
				held.node = a_node;
				held.kind = kind;
				held.nodes = BlockNodes(block, kind);
				LetGo(side, block);  // stolen again, so the earlier gate no longer holds it
				slot = 0;            // AE 31839 now skips the detach and release, and the reference is ours
				b.outgoing.push_back(held);
			}
			a_original(a_node, a_bits);
			Publish(side);
		}

		// Runs at the swap's last retirement call.
		void Emit(Build& a_build)
		{
			TerrainLock lock;
			auto& side = Side();
			SweepOrphans(side);
			if (a_build.incoming.empty()) {
				// Nothing is stolen without incoming blocks.
				a_build.Reset();
				Publish(side);
				return;
			}
			const auto token = ++side.nextToken;
			auto& gate = side.gates[token];
			gate.incoming = std::move(a_build.incoming);
			gate.outgoing = std::move(a_build.outgoing);
			side.vetoesMoved = true;
			const auto nodesOf = [](const std::vector<Block>& a_blocks) {
				std::vector<RE::NiAVObject*> nodes;
				for (const auto& block : a_blocks)
					for (auto* node : block.nodes)
						if (node)
							nodes.push_back(node);
				return nodes;
			};
			// Pushed on the swapping thread's stack so it lands after the attaches.
			Extensions::PushStacked(gatesChannel, token, nodesOf(gate.incoming), nodesOf(gate.outgoing));
			a_build.Reset();
			Publish(side);
		}

		template <class F>
		void OnSwapRetire(std::uintptr_t a_node, std::uint32_t a_bits, F&& a_original)
		{
			auto& b = build;
			if (!b.expected) {
				a_original(a_node, a_bits);
				return;
			}
			b.retiring = !b.incoming.empty();
			a_original(a_node, a_bits);  // reaches the Retire detour, directly or through AE 31840
			b.retiring = false;
			if (--b.expected == 0)
				Emit(b);
		}

		// Runs at the head of the LOD drain, under the manager's lock.
		void DrainHead()
		{
			if (engineWork.load(std::memory_order_acquire) == 0)
				return;
			TerrainLock lock;
			auto& side = Side();
			TakeFlips(side);
			SweepOrphans(side);
			Publish(side);
		}

		template <Kind K, std::uint32_t RetireCalls>
		struct Attach
		{
			static void thunk(std::uintptr_t a_block)
			{
				OnAttach(a_block, K, RetireCalls, [](std::uintptr_t a_at) { func(a_at); });
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
		using ObjectUpgradeAttach = Attach<Kind::Object, 1>;
		using TerrainUpgradeAttach = Attach<Kind::Terrain, 1>;
		using ObjectDowngradeAttach = Attach<Kind::Object, 4>;
		using TerrainDowngradeAttach = Attach<Kind::Terrain, 4>;

		// Nothing is retired here, so the gate opens right after the attach. A load screen ends in a full rebuild, which flushes every gate.
		template <Kind K>
		struct InitialAttach
		{
			static void thunk(std::uintptr_t a_block)
			{
				if (LoadScreenUp()) {
					func(a_block);
					return;
				}
				OnAttach(a_block, K, 0, [](std::uintptr_t a_at) { func(a_at); });
				auto& b = build;
				if (b.expected || b.incoming.empty())
					return;
				Emit(b);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
		using ObjectInitialAttach = InitialAttach<Kind::Object>;
		using TerrainInitialAttach = InitialAttach<Kind::Terrain>;

		// AE 31839(parent, bits) in an upgrade, AE 31840(child, bits) per child in a downgrade.
		template <int Site>
		struct SwapRetire
		{
			static void thunk(std::uintptr_t a_node, std::uint32_t a_bits)
			{
				OnSwapRetire(a_node, a_bits, [](std::uintptr_t a_at, std::uint32_t a_which) { func(a_at, a_which); });
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct LodDrain
		{
			static void thunk(std::uintptr_t a_queue)
			{
				DrainHead();
				func(a_queue);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct LodRetire
		{
			static void thunk(std::uintptr_t a_node, std::uint32_t a_bits)
			{
				Retire(a_node, a_bits, [](std::uintptr_t a_at, std::uint32_t a_which) { func(a_at, a_which); });
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		// Forced paths flush every gate before the engine runs. Two sites can have the same signature, so Site gives each its own func.
		template <int Site, class Result, class... Args>
		struct FlushBefore
		{
			static Result thunk(Args... a_args)
			{
				FlushAll();
				return func(a_args...);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
		using Deactivate = FlushBefore<0, void, std::uintptr_t, std::uint64_t, std::uint64_t>;  // manager, unload, bits
		using MapHideAll = FlushBefore<1, void, std::uintptr_t, std::uint64_t>;                 // node, show
		using MapEnter = FlushBefore<2, void, std::uintptr_t>;
		using MapExit = FlushBefore<3, void, std::uintptr_t>;
		using TerrainCacheFlush = FlushBefore<4, void, std::uint64_t>;
		using ObjectCacheFlush = FlushBefore<5, void, std::uint64_t>;
		// AE 31802 returns early in an interior or with the roots hidden. The drain does not run, so we flush here.
		using RootsHidden = FlushBefore<6, std::uint64_t, std::uint64_t>;
		// Hooks only the full rebuild call at AE 31802+0x37e. The round-robin update also passes 1 to AE 31828 near the player.
		// Its arguments: manager, root, cell, player, full.
		using FullRebuild = FlushBefore<7, void, std::uintptr_t, std::uintptr_t, std::uintptr_t, std::uintptr_t, std::uint8_t>;
		// SE inlines AE 31828, so we hook its first call (root, position, player, flags). The flush still runs before the rebuild's work.
		using FullRebuildSE = FlushBefore<8, void, std::uintptr_t, std::uintptr_t, std::uintptr_t, std::uint32_t>;

		// One that does not attach is fatal: only the detours give stolen LOD handles back.
		template <class T>
		void Detour(const Offset& a_function, const char* a_name)
		{
			stl::detour_thunk<T>(Base() + a_function);
			HookSites::NoteDetour(a_name, T::func.address());
		}

		bool BranchesTo(std::uintptr_t a_site, std::uint8_t a_opcode, std::uintptr_t a_target)
		{
			const auto* bytes = reinterpret_cast<const std::uint8_t*>(a_site);
			std::int32_t displacement = 0;
			std::memcpy(&displacement, bytes + 1, sizeof(displacement));
			return bytes[0] == a_opcode && a_site + 5 + static_cast<std::intptr_t>(displacement) == a_target;
		}
	}

	void Preflight()
	{
		HookSites::RequireKnown("the LOD gates' functions", std::ranges::all_of(kFunctions, [](const Offset& a_function) { return a_function.Known(); }));
		for (const auto& site : kCallSites) {
			if (!site.offset.Known() || !site.target.Known()) {
				HookSites::RequireKnown("a LOD gate call site", false);
				continue;
			}
			if (site.opcode == 0xE9)
				HookSites::RequireJump("the LOD release's early return", Base() + site.offset);
			else
				HookSites::RequireCall("a LOD swap's call", Base() + site.offset);
		}
	}

	void Install()
	{
		// A vetoed store does not run and sends no event.
		SceneWriter::AddFilter(SWF_FILTER_SHOW, [](const SWF_EventHeader* a_event, void*) -> std::int32_t {
			return Vetoes(reinterpret_cast<const SWF_ShowFilterEvent*>(a_event)->object) ? 1 : 0;
		});
		for (const auto& site : kCallSites)
			if (!BranchesTo(Base() + site.offset, site.opcode, Base() + site.target))
				logger::info("[DCLF] LOD gates: the {} at {:#x} is hooked by {}; DCLF's thunk chains onto it", site.opcode == 0xE9 ? "jump" : "call", 0x140000000 + site.offset.Get(),
					HookSites::BranchTargetModule(Base() + site.offset));
		Detour<LodDrain>(kLodDrain, "the LOD gates' drain detour");
		Detour<LodRetire>(kRetire, "the LOD gates' retirement detour");
		stl::write_thunk_call<ObjectUpgradeAttach>(Base() + kObjectUpgradeAttach);
		stl::write_thunk_call<TerrainUpgradeAttach>(Base() + kTerrainUpgradeAttach);
		stl::write_thunk_call<ObjectDowngradeAttach>(Base() + kObjectDowngradeAttach);
		stl::write_thunk_call<TerrainDowngradeAttach>(Base() + kTerrainDowngradeAttach);
		stl::write_thunk_call<ObjectInitialAttach>(Base() + kObjectInitialAttach);
		stl::write_thunk_call<TerrainInitialAttach>(Base() + kTerrainInitialAttach);
		stl::write_thunk_call<SwapRetire<0>>(Base() + kObjectUpgradeRetire);
		stl::write_thunk_call<SwapRetire<1>>(Base() + kTerrainUpgradeRetire);
		stl::write_thunk_call<SwapRetire<2>>(Base() + kObjectDowngradeRetire);
		stl::write_thunk_call<SwapRetire<3>>(Base() + kTerrainDowngradeRetire);
		stl::write_thunk_jmp<RootsHidden>(Base() + kRootsHiddenReturn);
		if (REL::Module::IsSE())
			stl::write_thunk_call<FullRebuildSE>(Base() + kFullRebuild);
		else
			stl::write_thunk_call<FullRebuild>(Base() + kFullRebuild);
		Detour<Deactivate>(kDeactivate, "the LOD gates' deactivation detour");
		Detour<MapHideAll>(kMapHideAll, "the LOD gates' map hide detour");
		Detour<MapEnter>(kMapEnter, "the LOD gates' map enter detour");
		Detour<MapExit>(kMapExit, "the LOD gates' map exit detour");
		Detour<TerrainCacheFlush>(kTerrainCacheFlush, "the LOD gates' terrain cache flush detour");
		Detour<ObjectCacheFlush>(kObjectCacheFlush, "the LOD gates' object cache flush detour");
		logger::info("[DCLF] LOD gates: {} call sites (the swaps', the initial loads', the early return's, the full rebuild's), the drain, the retirement and 6 forced paths' functions hooked", kCallSites.size());
	}

	void NoteRegistered(Api::EngineChannelId a_channel)
	{
		gatesChannel = a_channel;
	}

	bool Vetoes(const void* a_object)
	{
		// The count keeps the common case to a single load.
		if (engineWork.load(std::memory_order_relaxed) == 0)
			return false;
		const auto nodes = vetoed.Read();
		return nodes && nodes->contains(a_object);
	}

	void Flip(std::uint64_t a_token) { flips.Push(a_token); }

	void DrainOutcomes(std::vector<Outcome>& a_out)
	{
		outcomes.Drain([&](Outcome&& a_outcome) { a_out.push_back(a_outcome); });
	}
}
