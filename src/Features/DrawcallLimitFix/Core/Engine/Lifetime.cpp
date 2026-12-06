// Engine object lifetimes. Lifetime.h describes the rules.

#include "Features/DrawcallLimitFix/Core/Engine/Lifetime.h"

#include "Features/DrawcallLimitFix/Core/Engine/EngineAccess.h"
#include "Features/DrawcallLimitFix/Core/Engine/Walkers.h"

#include <mutex>
#include <utility>

namespace DCLF::Engine::Lifetime
{
	namespace
	{
		std::atomic<std::uint64_t> g_offChainFadeNodes{ 0 }, g_freedFadeNodes{ 0 };
		std::atomic<std::uint64_t> g_unreadableSkins{ 0 }, g_freedSkins{ 0 };

		// The check's freed addresses: a lossy table indexed by the address's hash. Null until EnableCheck.
		constexpr std::size_t kFreedSlots = std::size_t(1) << 20;
		std::atomic<std::uintptr_t>* g_freed = nullptr;

		std::size_t SlotOf(std::uintptr_t a_address)
		{
			return static_cast<std::size_t>((a_address >> 4) * 0x9E3779B97F4A7C15ull >> 44) & (kFreedSlots - 1);
		}

		bool SeenFreed(const void* a_object)
		{
			const auto address = reinterpret_cast<std::uintptr_t>(a_object);
			return g_freed && address && g_freed[SlotOf(address)].load(std::memory_order_relaxed) == address;
		}

		std::mutex g_examplesLock;
		std::string g_examples;
		std::uint32_t g_exampleCount = 0;

		void Example(const char* a_what, const RE::NiAVObject& a_geometry, const void* a_pointer)
		{
			const std::scoped_lock lock(g_examplesLock);
			if (g_exampleCount >= 8)
				return;
			++g_exampleCount;
			const char* name = a_geometry.name.c_str();
			g_examples += fmt::format("{}{} {} of '{}' ({})", g_examples.empty() ? "" : "; ", a_what, a_pointer, name ? name : "", static_cast<const void*>(&a_geometry));
		}
	}

	void EnableCheck()
	{
		if (!g_freed)
			g_freed = new std::atomic<std::uintptr_t>[kFreedSlots]{};
	}

	bool CheckEnabled()
	{
		return g_freed != nullptr;
	}

	void NoteFreed(const void* a_object)
	{
		if (const auto address = reinterpret_cast<std::uintptr_t>(a_object); g_freed && address)
			g_freed[SlotOf(address)].store(address, std::memory_order_relaxed);
	}

	bool OnChain(const RE::NiAVObject& a_object, const void* a_node)
	{
		if (!a_node)
			return false;
		std::uint32_t depth = 0;
		for (const RE::NiAVObject* at = a_object.parent; at && depth < kMaxParentDepth; at = at->parent, ++depth)
			if (at == a_node)
				return true;
		return false;
	}

	RE::BSFadeNode* FadeNodeOf(const RE::NiAVObject& a_geometry, const RE::BSShaderProperty* a_property)
	{
		auto* fadeNode = a_property ? a_property->fadeNode : nullptr;  // lifetime-ok: the accessor
		if (!fadeNode)
			return nullptr;
		// The engine's shared empty fade node lives for the process and sits outside every scene graph.
		if (fadeNode == EmptyFadeNode() || OnChain(a_geometry, fadeNode))
			return fadeNode;
		g_offChainFadeNodes.fetch_add(1, std::memory_order_relaxed);
		if (SeenFreed(fadeNode)) {
			g_freedFadeNodes.fetch_add(1, std::memory_order_relaxed);
			Example("freed fade node", a_geometry, fadeNode);
		}
		return nullptr;
	}

	EngineKey<RE::BSFadeNode> FadeNodeKeyOf(const RE::BSShaderProperty* a_property)
	{
		return EngineKey<RE::BSFadeNode>(a_property ? a_property->fadeNode : nullptr);  // lifetime-ok: the accessor, a key
	}

	RE::TESObjectREFR* ReferenceOf(const RE::NiAVObject& a_node)
	{
		return a_node.parent ? a_node.GetUserData() : nullptr;  // lifetime-ok: the accessor
	}

	RE::TESObjectREFR* ReferenceAtHook(const RE::NiAVObject& a_node)
	{
		return a_node.GetUserData();  // lifetime-ok: the accessor
	}

	bool SkinBonesReadable(const RE::BSGeometry& a_geometry, const RE::TESObjectREFR& a_reference)
	{
		const auto* thirdPerson = a_reference.Get3D(false);
		const auto* firstPerson = a_reference.Get3D(true);
		if ((thirdPerson && OnChain(a_geometry, thirdPerson)) || (firstPerson && firstPerson != thirdPerson && OnChain(a_geometry, firstPerson)))
			return true;
		g_unreadableSkins.fetch_add(1, std::memory_order_relaxed);
		if (CheckEnabled()) {
			// The bone pointers are only compared with the freed table, never followed.
			const auto* skin = a_geometry.GetGeometryRuntimeData().skinInstance.get();
			const void* bone = skin && skin->bones && skin->numMatrices ? skin->bones[0] : nullptr;  // lifetime-ok: compared, not followed
			if (SeenFreed(bone)) {
				g_freedSkins.fetch_add(1, std::memory_order_relaxed);
				Example("skin with a freed bone", a_geometry, bone);
			}
		}
		return false;
	}

	Counts TakeCounts()
	{
		Counts c;
		c.offChainFadeNodes = g_offChainFadeNodes.exchange(0, std::memory_order_relaxed);
		c.freedFadeNodes = g_freedFadeNodes.exchange(0, std::memory_order_relaxed);
		c.unreadableSkins = g_unreadableSkins.exchange(0, std::memory_order_relaxed);
		c.freedSkins = g_freedSkins.exchange(0, std::memory_order_relaxed);
		const std::scoped_lock lock(g_examplesLock);
		c.examples = std::exchange(g_examples, {});
		g_exampleCount = 0;
		return c;
	}
}
