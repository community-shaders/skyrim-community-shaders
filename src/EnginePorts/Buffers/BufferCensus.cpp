// The engine buffers' thread census (CS_ORG_BUFFER_CENSUS=1). See BufferBacking.h.

#include "EnginePorts/Buffers/BufferBacking.h"
#include "EnginePorts/Buffers/EngineBuffers.h"
#include "EnginePorts/Tripwire/Tripwire.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "Utils/Switches.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace RenderGraph::Engine::Buffers::detail
{
	const char* CreatorName(Creator a_creator)
	{
		static constexpr const char* kNames[kCreators] = { "CreateTriShape", "CreateTriShapeFromMemory", "CreateTriShapeWithIndexBuffer",
			"CreateTriShapeSharedVertices", "CreateDynamicTriShapeData", "CreateDynamicTriShapeDataFromMemory", "CreateSharedVertexBuffer",
			"CreateIndexBuffer", "plugin CreateBuffer", "SkinMesh" };
		return a_creator < Creator::kCount ? kNames[static_cast<std::size_t>(a_creator)] : "none";
	}

	namespace
	{
		// The engine's releases of what the creators made.
		enum class Release : std::uint8_t
		{
			TriShape,            // SE 75480 / AE 77267: refcount +0x18, VB +0x00, IB +0x08
			DynamicData,         // SE 75492 / AE 77280: refcount +0x20, VB +0x00, IB +0x08
			SharedVertexBuffer,  // SE 75506 / AE 77297: drops the set source's VB reference (+0x00); the partitions keep theirs
			kCount
		};
		constexpr std::size_t kReleases = static_cast<std::size_t>(Release::kCount);
		constexpr const char* kReleaseNames[kReleases] = { "ReleaseTriShape", "ReleaseDynamicTriShapeData", "ReleaseSharedVertexBuffer" };

		enum ThreadClass : std::uint8_t
		{
			kMain,
			kRender,
			kOther,
			kClasses
		};
		constexpr const char* kClassNames[kClasses] = { "main", "render", "other" };

		struct ThreadRow
		{
			std::string name;
			ThreadClass cls = kOther;
			std::array<std::uint64_t, kCreators> calls{};
			std::uint64_t served = 0, fellBack = 0;
			std::array<std::uint64_t, kReleases> releases{};
			std::array<std::uint64_t, kReleases> lastRefs{};       // the call dropped the shape's last reference
			std::array<std::uint64_t, kReleases> ownedLastRefs{};  // ... and ORG owns one of its buffers
		};

		struct Census
		{
			std::mutex lock;
			std::unordered_map<DWORD, ThreadRow> threads;
			std::uint64_t changes = 0, reported = 0;
			std::uint32_t frames = 0;
		};
		Census& GetCensus()
		{
			static auto* census = new Census;  // never destroyed: releases run during shutdown
			return *census;
		}

		std::string ThreadDescription()
		{
			PWSTR wide = nullptr;
			std::string name;
			if (SUCCEEDED(::GetThreadDescription(::GetCurrentThread(), &wide)) && wide) {
				for (const wchar_t* c = wide; *c; ++c)
					name.push_back(*c < 0x80 ? static_cast<char>(*c) : '?');
				::LocalFree(wide);
			}
			if (!name.empty())
				return name;
			// Engine threads have no description: their start address names them.
			using Query = LONG(NTAPI*)(HANDLE, int, PVOID, ULONG, PULONG);
			static const auto query = reinterpret_cast<Query>(::GetProcAddress(::GetModuleHandleA("ntdll.dll"), "NtQueryInformationThread"));
			void* start = nullptr;
			constexpr int kThreadQuerySetWin32StartAddress = 9;
			if (query && query(::GetCurrentThread(), kThreadQuerySetWin32StartAddress, &start, sizeof(start), nullptr) == 0 && start)
				return "start " + Tripwire::DescribeCaller(start);
			return name;
		}

		/** @brief Classified on each call, since the render owner can change hands (loading screens). */
		ThreadClass Classify()
		{
			if (FrameAnchors::IsMainThread())
				return kMain;
			return FrameAnchors::IsRenderOwner() ? kRender : kOther;
		}

		/** @brief This thread's row, under the lock. */
		ThreadRow& Row(Census& a_census)
		{
			const DWORD id = ::GetCurrentThreadId();
			auto [it, added] = a_census.threads.try_emplace(id);
			if (added)
				it->second.name = ThreadDescription();
			it->second.cls = Classify();
			++a_census.changes;
			return it->second;
		}

		bool OwnsAny(const void* a_vb, const void* a_ib)
		{
			return Owns(static_cast<ID3D11Buffer*>(const_cast<void*>(a_vb))) || Owns(static_cast<ID3D11Buffer*>(const_cast<void*>(a_ib)));
		}

		void NoteRelease(Release a_kind, const void* a_object)
		{
			if (!a_object)
				return;
			const auto* bytes = static_cast<const std::uint8_t*>(a_object);
			const auto* vb = *reinterpret_cast<void* const*>(bytes);
			const void* ib = nullptr;
			bool last = false;
			// The caller holds a reference, so the object is alive. The count is read before the engine's decrement.
			switch (a_kind) {
			case Release::TriShape:
				ib = *reinterpret_cast<void* const*>(bytes + 0x08);
				last = reinterpret_cast<const std::atomic<std::int32_t>*>(bytes + 0x18)->load(std::memory_order_relaxed) == 1;
				break;
			case Release::DynamicData:
				ib = *reinterpret_cast<void* const*>(bytes + 0x08);
				last = reinterpret_cast<const std::atomic<std::int32_t>*>(bytes + 0x20)->load(std::memory_order_relaxed) == 1;
				break;
			default:
				// Only the set's source dies here. Its partitions keep the VB, and their own ReleaseTriShape drops the last reference.
				break;
			}
			const bool owned = last && OwnsAny(vb, ib);
			auto& census = GetCensus();
			std::lock_guard guard(census.lock);
			auto& row = Row(census);
			const auto i = static_cast<std::size_t>(a_kind);
			++row.releases[i];
			row.lastRefs[i] += last ? 1 : 0;
			row.ownedLastRefs[i] += owned ? 1 : 0;
		}

		template <Release Kind>
		struct ReleaseHook
		{
			static void thunk(void* a_renderer, void* a_object)
			{
				NoteRelease(Kind, a_object);
				func(a_renderer, a_object);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		void Report()
		{
			auto& census = GetCensus();
			std::vector<std::pair<DWORD, ThreadRow>> rows;
			{
				std::lock_guard guard(census.lock);
				if (census.changes == census.reported)
					return;
				census.reported = census.changes;
				rows.assign(census.threads.begin(), census.threads.end());
			}
			std::array<std::uint64_t, kClasses> created{}, served{}, released{}, owned{};
			for (const auto& [id, row] : rows) {
				for (auto calls : row.calls)
					created[row.cls] += calls;
				served[row.cls] += row.served;
				for (std::size_t i = 0; i < kReleases; ++i) {
					released[row.cls] += row.releases[i];
					owned[row.cls] += row.ownedLastRefs[i];
				}
			}
			const auto stats = GetStats();
			logger::info(
				"[ORG] engine buffers census: creator calls main {} / render {} / other {}; served main {} / render {} / other {}; engine releases "
				"main {} / render {} / other {}; last refs of ORG-owned shapes main {} / render {} / other {}; totals: {} ORG buffers, {:.1f} MB, {} fallbacks",
				created[kMain], created[kRender], created[kOther], served[kMain], served[kRender], served[kOther], released[kMain], released[kRender],
				released[kOther], owned[kMain], owned[kRender], owned[kOther], stats.created, stats.createdBytes / (1024.0 * 1024.0), stats.fallbacks);
			const auto& counters = GetCounters();
			std::string perCreator;
			for (std::size_t i = 0; i < kCreators; ++i) {
				std::uint64_t calls = 0;
				for (const auto& [id, row] : rows)
					calls += row.calls[i];
				perCreator += fmt::format("{}{} {} calls / {} served", i ? ", " : "", CreatorName(static_cast<Creator>(i)), calls,
					counters.servedBy[i].load(std::memory_order_relaxed));
			}
			logger::info("[ORG] engine buffers census: {}", perCreator);
			std::ranges::sort(rows, [](const auto& a_left, const auto& a_right) { return a_left.first < a_right.first; });
			for (const auto& [id, row] : rows) {
				std::string calls, releases;
				for (std::size_t i = 0; i < kCreators; ++i)
					if (row.calls[i])
						calls += fmt::format(" {}={}", CreatorName(static_cast<Creator>(i)), row.calls[i]);
				for (std::size_t i = 0; i < kReleases; ++i)
					if (row.releases[i])
						releases += fmt::format(" {}={} (last {}, ORG {})", kReleaseNames[i], row.releases[i], row.lastRefs[i], row.ownedLastRefs[i]);
				logger::info("[ORG] engine buffers census: thread {} '{}' ({}): served {}, fell back {};{}{}", id, row.name, kClassNames[row.cls],
					row.served, row.fellBack, calls, releases);
			}
		}
	}

	bool CensusOn()
	{
		static const bool on = Switches::On("CS_ORG_BUFFER_CENSUS");
		return on;
	}

	void InstallCensusHooks()
	{
		if (!CensusOn())
			return;
		logger::info("[ORG] engine buffers census: on (creator and release threads, logged every 600 frames when changed)");
		stl::detour_thunk<ReleaseHook<Release::TriShape>>(REL::RelocationID(75480, 77267));
		stl::detour_thunk<ReleaseHook<Release::DynamicData>>(REL::RelocationID(75492, 77280));
		stl::detour_thunk<ReleaseHook<Release::SharedVertexBuffer>>(REL::RelocationID(75506, 77297));
	}

	void CensusCreate(Creator a_creator)
	{
		if (!CensusOn())
			return;
		auto& census = GetCensus();
		std::lock_guard guard(census.lock);
		++Row(census).calls[static_cast<std::size_t>(a_creator)];
	}

	void CensusBuffer(Creator, bool a_served)
	{
		if (!CensusOn())
			return;
		auto& census = GetCensus();
		std::lock_guard guard(census.lock);
		auto& row = Row(census);
		(a_served ? row.served : row.fellBack) += 1;
	}

	void CensusFrame()
	{
		if (!CensusOn())
			return;
		auto& census = GetCensus();
		{
			std::lock_guard guard(census.lock);
			if (++census.frames % 600 != 0)
				return;
		}
		Report();
	}
}
