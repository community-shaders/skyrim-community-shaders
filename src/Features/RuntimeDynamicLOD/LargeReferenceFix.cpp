#include "LargeReferenceFix.h"

#include <span>

namespace
{
	// A large reference's 3D is never queued with one of these set.
	constexpr std::uint32_t kNeverShown = RE::TESForm::RecordFlags::kDeleted | RE::TESForm::RecordFlags::kDisabled;
	constexpr std::int8_t kModelLoaded = 2;
	constexpr float kCellSize = 4096.0f;

	constexpr std::size_t kCallSize = 5;

	// The count in the function that loads a cell's large references: "if (ref->modelState != 2) ++count".
	constexpr auto CountSE = REL::make_pattern<"80 BB 92 00 00 00 02 74 03 41 FF C6">();
	constexpr std::size_t kCountSizeSE = 12;
	constexpr auto CountAE = REL::make_pattern<"41 8D 46 01 80 BB 9A 00 00 00 02 41 0F 44 C6 44 8B F0">();
	constexpr std::size_t kCountSizeAE = 18;
	constexpr std::size_t kLoadCellSize = 0x400;

	// The test in the task that loads the others, counting down what stays without 3D: "if (ref->formFlags & 0x820)".
	constexpr auto TestSE = REL::make_pattern<"F7 43 10 20 08 00 00 74">();
	constexpr auto TestAE = REL::make_pattern<"F7 47 10 20 08 00 00 0F 84">();
	constexpr std::size_t kTestSize = 7;
	constexpr std::size_t kPromoteSize = 0x200;

	constexpr auto RemovePrologue = REL::make_pattern<"48 89 5C 24 ?? 48 89 74 24 ?? 57 48 83 EC 20 44 8B 05">();
	constexpr auto AddPrologue = REL::make_pattern<"40 53 55 56 57 41 54 41 56 41 57 48 83 EC 50 48 C7 44 24 20 FE FF FF FF 48 8B FA 4C 8B E1">();
	constexpr auto QualifiesPrologue = REL::make_pattern<"48 89 5C 24 ?? 57 48 83 EC 30 40 32 FF 48 8B D9 48 85 C9 0F 84">();

	bool QualifiesAsLargeRef(RE::TESObjectREFR* a_ref)
	{
		static REL::Relocation<bool(RE::TESObjectREFR*)> func{ REL::RelocationID(17807, 18219) };
		return func(a_ref);
	}

	bool NeverLoads(RE::TESObjectREFR* a_ref)
	{
		return (a_ref->GetFormFlags() & kNeverShown) != 0 || !QualifiesAsLargeRef(a_ref);
	}

	std::uint32_t CountToLoad(RE::TESObjectREFR* a_ref)
	{
		return a_ref->GetReferenceRuntimeData().modelState != kModelLoaded && !NeverLoads(a_ref) ? 1 : 0;
	}

	// A cell's references, with their number as the first element.
	std::span<RE::FormID> References(RE::FormID* a_list)
	{
		return a_list ? std::span(a_list + 1, a_list[0]) : std::span<RE::FormID>();
	}

	// The game's own leaves the number as it was, so that a slot without a reference is waited for.
	void Remove(RE::BSTHashMap<RE::CellID, RE::FormID*>& a_cells, RE::FormID a_id)
	{
		for (auto& cell : a_cells) {
			const auto removed = std::ranges::remove(References(cell.second), a_id);
			if (removed.empty())
				continue;
			std::ranges::fill(removed, 0);
			cell.second[0] -= static_cast<RE::FormID>(removed.size());
		}
	}

	bool IsListedWhereItIs(RE::BGSLargeRefData& a_data, const RE::TESObjectREFR& a_ref)
	{
		const auto position = a_ref.GetPosition();
		const RE::CellID cell(static_cast<std::int16_t>(std::floor(position.y / kCellSize)), static_cast<std::int16_t>(std::floor(position.x / kCellSize)));
		const auto found = a_data.cellFormIDMapFiltered.find(cell);
		return found != a_data.cellFormIDMapFiltered.end() && std::ranges::contains(References(found->second), a_ref.GetFormID());
	}

	// The two below are only called one after the other, for a large reference that a plugin which isn't a master overrides.
	// The game takes it off the list that large references load from, so it'd only load with the near cells while its LOD is
	// hidden with the large references'.
	struct RemoveReference
	{
		static void thunk(RE::BGSLargeRefData*, RE::FormID) {}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct AddReference
	{
		static void thunk(RE::BGSLargeRefData* a_data, RE::TESObjectREFR* a_ref)
		{
			if (a_ref) {
				Remove(a_data->cellFormIDMap, a_ref->GetFormID());
				if (a_ref->IsDeleted() || !IsListedWhereItIs(*a_data, *a_ref))
					Remove(a_data->cellFormIDMapFiltered, a_ref->GetFormID());
			}
			func(a_data, a_ref);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	// BGSTerrainNode::nodeState: the node has no object LOD file. CommonLib has no name for it.
	constexpr std::uint32_t kNoObjects = 0x100;
	constexpr std::uint32_t kInLargeRefGrid = static_cast<std::uint32_t>(RE::BGSTerrainNode::Flag::kInLargeRefGrid);
	constexpr std::uint32_t kMaxObjectLevel = 32;

	// The world map loads object LOD of its own level (uLockedObjectMapLOD, 32) and marks the nodes that have none. The update
	// that hides LOD under loaded cells goes no further down than a marked node, which would freeze the LOD of every block
	// below. It goes on through those the game always splits, as it does through them unmarked: they show no objects anyway.
	struct UpdateObjectLayer
	{
		static bool thunk(RE::BGSTerrainNode* a_node, const RE::NiPoint3& a_viewPos, bool a_centerVisible, bool a_visible, bool a_load, bool a_segments)
		{
			const bool split = func(a_node, a_viewPos, a_centerVisible, a_visible, a_load, a_segments);
			if (split || !a_load || (a_node->nodeState.underlying() & kNoObjects) == 0)
				return split;
			const auto level = a_node->GetLODLevel();
			return level == kMaxObjectLevel ||
			       (level > a_node->manager->segmentedBlockLevel && (a_node->nodeState.underlying() & kInLargeRefGrid) != 0);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	// Calls NeverLoads with the reference, and leaves the zero flag as the test it replaces does.
	struct NeverLoadsTest : Xbyak::CodeGenerator
	{
		NeverLoadsTest(const Xbyak::Reg64& a_ref)
		{
			mov(rcx, a_ref);
			mov(rax, reinterpret_cast<std::uintptr_t>(&NeverLoads));
			sub(rsp, 0x28);
			call(rax);
			add(rsp, 0x28);
			test(al, al);
			ret();
		}
	};

	/** @brief The address of the code in a function, or 0 unless it's there exactly once. */
	template <class Pattern>
	std::uintptr_t FindOnce(std::uintptr_t a_function, std::size_t a_size, const Pattern& a_pattern)
	{
		std::uintptr_t found = 0;
		for (auto address = a_function; address < a_function + a_size; ++address) {
			if (!a_pattern.match(address))
				continue;
			if (found)
				return 0;
			found = address;
		}
		return found;
	}
}

bool LargeReferenceFix::Install()
{
	const bool ae = REL::Module::IsAE();
	const auto loadCell = REL::RelocationID(17821, 18236).address();
	const auto promote = REL::RelocationID(17865, 18269).address();
	const auto remove = REL::RelocationID(17804, 18216).address();
	const auto add = REL::RelocationID(17806, 18218).address();
	const auto updateObjects = REL::RelocationID(31050, 31837).address();

	const auto count = ae ? FindOnce(loadCell, kLoadCellSize, CountAE) : FindOnce(loadCell, kLoadCellSize, CountSE);
	const auto test = ae ? FindOnce(promote, kPromoteSize, TestAE) : FindOnce(promote, kPromoteSize, TestSE);
	if (!count || !test || !REL::verify_code(remove, RemovePrologue) || !REL::verify_code(add, AddPrologue) ||
		!REL::verify_code(REL::RelocationID(17807, 18219).address(), QualifiesPrologue))
		return false;

	// Before the patches below, which can't fail, so that a failure leaves the game's code as it was. All or none: with only
	// one of the first two, the references would be on neither list.
	if (!stl::detour_thunks<AddReference, RemoveReference, UpdateObjectLayer>({ add, remove, updateObjects }))
		return false;

	// Room for the test's code and both calls' jumps, apart from the trampoline the hooks share.
	static SKSE::Trampoline trampoline("Runtime Dynamic LOD"sv);
	trampoline.create(128);

	// mov rcx, rbx; call CountToLoad; add r14d, eax
	constexpr std::array<std::uint8_t, 3> passReference{ 0x48, 0x8B, 0xCB };
	constexpr std::array<std::uint8_t, 3> addCount{ 0x44, 0x03, 0xF0 };
	REL::safe_fill(count, REL::NOP, ae ? kCountSizeAE : kCountSizeSE);
	REL::safe_write(count, passReference.data(), passReference.size());
	trampoline.write_call<kCallSize>(count + passReference.size(), &CountToLoad);
	REL::safe_write(count + passReference.size() + kCallSize, addCount.data(), addCount.size());

	NeverLoadsTest code(ae ? Xbyak::util::rdi : Xbyak::util::rbx);
	REL::safe_fill(test, REL::NOP, kTestSize);
	trampoline.write_call<kCallSize>(test, reinterpret_cast<std::uintptr_t>(trampoline.allocate(code)));
	return true;
}
