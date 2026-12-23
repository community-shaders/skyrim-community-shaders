// Particle shader snapshots: a thunk on the quad writer captures each followed geometry, and the palette rows producer takes the
// snapshots on DCLF's pool.

#include "Features/DrawcallLimitFix/Features/ParticleShader/ParticleShaderSnapshots.h"
#include "Snapshot/Holders.h"

#include "SceneRenderer/Api/Feature.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/EngineAccess/HookSites.h"
#include "SceneRenderer/Extensions/EngineEvents.h"
#include "SceneRenderer/EngineAccess/Capture/SceneEvents.h"
#include "SceneRenderer/Shading/MaterialPort.h"
#include "Features/DrawcallLimitFix/Features/ParticleShader/ParticleShader.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <algorithm>
#include <bit>
#include <cstring>

namespace DCLF::Features::ParticleShader
{
	namespace
	{
		// BSParticleShaderGeometry's UpdateDownwardPass: BSGeometry's, then the quad writer, which grows the dynamic data when the
		// live particles outgrow it (AE 70953) and writes the quads under the geometry's lock. Slot 0x2D writes no quads.
		constexpr std::size_t kUpdateDownwardSlot = 0x2C;
		constexpr Engine::Offset kUpdateDownward{ { 107058 }, { 100342 } };
		// A record no run named for this many runs leaves the table.
		constexpr std::uint32_t kPruneRuns = 8;
		// latest: the slot in bits 0-1, whether the reader has not taken it, and the snapshot's quads from bit 3. The reader decides
		// whether a snapshot fits its block from this word alone, so it never reads a slot the writer may take back.
		constexpr std::uint32_t kSlotMask = 3;
		constexpr std::uint32_t kFresh = 4;
		constexpr std::uint32_t kQuadsShift = 3;

		std::uint64_t Mix(const void* a_pointer)
		{
			auto value = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(a_pointer));
			value ^= value >> 33;
			value *= 0xff51afd7ed558ccdull;
			value ^= value >> 33;
			return value;
		}
	}

	std::uint32_t AllocatedQuads(const RE::BSGeometry& a_geometry)
	{
		const auto& dynamic = static_cast<const RE::BSDynamicTriShape&>(a_geometry).GetDynamicTrishapeRuntimeData();
		return dynamic.dynamicData ? dynamic.dataSize / kQuadBytes : 0u;
	}

	class Snapshots::Record
	{
	public:
		explicit Record(const void* a_key) :
			key(a_key) {}

		const void* key;
		std::array<Slot, 3> slots;
		std::atomic<std::uint32_t> latest{ 1 };
		std::uint32_t writeSlot = 0;  // the writer's
		std::uint32_t readSlot = 2;   // the reader's
		std::atomic<bool> writing{ false };
		std::uint64_t written = 0;  // the writer's sequence
		// The block's quads, which the reader tells the writer, and the allocation the writer last asked a bigger block for.
		std::atomic<std::uint32_t> blockQuads{ 0 };
		std::uint32_t askedQuads = 0;  // the writer's
		std::uint32_t listedRun = 0;
		// The property state the material record was derived from, as the writer last saw it.
		const void* seenProperty = nullptr;
		std::uint32_t seenTechnique = 0;
		std::array<const void*, 2> seenTextures{};
		const void* seenAlpha = nullptr;
		std::uint16_t seenAlphaFlags = 0;
	};

	struct Snapshots::Table
	{
		std::vector<std::pair<const void*, Record*>> entries;  // a power of two, at most half full
		Record* Find(const void* a_key) const
		{
			if (entries.empty())
				return nullptr;
			const std::size_t mask = entries.size() - 1;
			for (std::size_t i = Mix(a_key) & mask;; i = (i + 1) & mask) {
				const auto& [key, record] = entries[i];
				if (key == a_key)
					return record;
				if (!key)
					return nullptr;
			}
		}
	};

	struct Snapshots::UpdateHook
	{
		static void thunk(RE::BSGeometry* a_geometry, RE::NiUpdateData* a_data, std::uint32_t a_arg)
		{
			func(a_geometry, a_data, a_arg);
			if (a_geometry)
				Get().Capture(*a_geometry);
		}
		static inline REL::Relocation<decltype(thunk)> func;
		static constexpr std::size_t size = kUpdateDownwardSlot;
	};

	Snapshots::Snapshots() = default;
	Snapshots::~Snapshots() = default;

	Snapshots& Snapshots::Get()
	{
		static Snapshots snapshots;
		return snapshots;
	}

	void Snapshots::Install(Api::InstallContext&)
	{
		if (installed)
			return;
		// The thunk calls what the slot held first, so another plugin's hook there is chained.
		REL::Relocation<std::uintptr_t> vtable{ RE::VTABLE_BSParticleShaderGeometry[0] };
		const auto* slots = reinterpret_cast<const std::uintptr_t*>(vtable.address());
		if (slots[kUpdateDownwardSlot] != REL::Offset(kUpdateDownward).address())
			logger::info("[DCLF] particle shader snapshots: BSParticleShaderGeometry::UpdateDownwardPass is hooked by {}; DCLF's thunk chains onto it",
				HookSites::ModuleOf(slots[kUpdateDownwardSlot]));
		stl::write_vfunc<kUpdateDownwardSlot, UpdateHook>(RE::VTABLE_BSParticleShaderGeometry[0]);
		installed = true;
		logger::info("[DCLF] particle shader snapshots installed on BSParticleShaderGeometry's update");
	}

	const Snapshots::Table* Snapshots::PinTable() const
	{
		// Count in before reading the table. A replaced table is not freed until EndRun sees the count at zero.
		writersInside.fetch_add(1, std::memory_order_seq_cst);
		return current.load(std::memory_order_seq_cst);
	}

	namespace
	{
		/** @brief The geometry's state now, under its lock: the quad writer has returned, so the count and allocation agree. */
		void FillSlot(const RE::BSGeometry& a_geometry, Snapshots::Slot& a_slot)
		{
			auto& shape = const_cast<RE::BSDynamicTriShape&>(static_cast<const RE::BSDynamicTriShape&>(a_geometry));
			const std::uint32_t vertices = static_cast<const RE::BSTriShape&>(a_geometry).GetTrishapeRuntimeData().vertexCount;
			auto& dynamic = shape.GetDynamicTrishapeRuntimeData();
			{
				RE::BSSpinLockGuard guard(dynamic.lock);
				const std::uint32_t allocated = dynamic.dynamicData ? dynamic.dataSize / kQuadBytes : 0u;
				a_slot.quads = std::min(vertices / 4, allocated);
				a_slot.vertices.resize(std::size_t(a_slot.quads) * kQuadBytes);
				if (a_slot.quads)
					std::memcpy(a_slot.vertices.data(), dynamic.dynamicData, a_slot.vertices.size());
			}
			if (const auto* property = a_geometry.GetGeometryRuntimeData().shaderProperty.get())
				std::memcpy(a_slot.property.data(), reinterpret_cast<const std::byte*>(property) + kPropertyStart, a_slot.property.size());
			const auto& w = a_geometry.world;
			const auto& r = w.rotate.entry;
			for (int row = 0; row < 3; ++row) {
				a_slot.world[row * 4 + 0] = r[row][0] * w.scale;
				a_slot.world[row * 4 + 1] = r[row][1] * w.scale;
				a_slot.world[row * 4 + 2] = r[row][2] * w.scale;
			}
			a_slot.world[3] = w.translate.x;
			a_slot.world[7] = w.translate.y;
			a_slot.world[11] = w.translate.z;
			a_slot.scale = w.scale;
			const auto& bound = a_geometry.worldBound;
			a_slot.bound[0] = bound.center.x;
			a_slot.bound[1] = bound.center.y;
			a_slot.bound[2] = bound.center.z;
			a_slot.bound[3] = bound.radius;
		}
	}

	void Snapshots::NoteProperty(const RE::BSGeometry& a_geometry, Record& a_record)
	{
		// Core captures a property at the attach or the property swap, before TESEffectShader's first update sets its textures,
		// technique and alpha blend pair, and that update can switch them again later. The writer sees them here, after the update, so
		// an alpha property it has not seen yet, or whose flags changed, recaptures the alpha record (the blend mode), and a property it
		// has not seen yet, or one whose technique or textures changed, recaptures the property record (the technique) and the port's
		// snapshot (the textures). The alpha goes first, so the derivation the property update asks for reads the new blend pair.
		const auto& data = a_geometry.GetGeometryRuntimeData();
		if (const auto* alpha = data.alphaProperty.get()) {
			const std::uint16_t alphaFlags = alpha->alphaFlags;
			if (a_record.seenAlpha != alpha || a_record.seenAlphaFlags != alphaFlags) {
				a_record.seenAlpha = alpha;
				a_record.seenAlphaFlags = alphaFlags;
				Scene::PushAlphaUpdate(alpha, SceneCapture::AlphaRecord::kFlags);
			}
		}
		const auto* property = data.shaderProperty.get();
		if (!property)
			return;
		const auto* bytes = reinterpret_cast<const std::byte*>(property);
		const std::uint32_t technique = TechniqueBitsOf(property);
		const std::array<const void*, 2> textures{ *reinterpret_cast<const void* const*>(bytes + kSourceTexture),
			*reinterpret_cast<const void* const*>(bytes + kGreyscaleTexture) };
		const bool changed = a_record.seenProperty != property || a_record.seenTechnique != technique || a_record.seenTextures != textures;
		a_record.seenProperty = property;
		a_record.seenTechnique = technique;
		a_record.seenTextures = textures;
		if (!changed)
			return;
		// Its port captures the property itself in place of a material.
		LoadedCapture::NoteWrite(property);
		if (LoadedCheck::On())
			LoadedCheck::NoteMaterial(property);
		Scene::PushPropertyUpdate(property, SceneCapture::PropertyRecord::kMaterialOther);
		MaterialPort::PushCaptureOf(*property);
		recaptured.fetch_add(1, std::memory_order_relaxed);
	}

	void Snapshots::NoteUnfollowed(const RE::BSGeometry& a_geometry)
	{
		// The engine attaches an effect's particle shader geometry before it sets the geometry's shader property, and sets it with no
		// event Core captures. Core's capture then holds no property, and the geometry stays ineligible, so no record follows it.
		// The writer sees the property here and pushes the geometry again, as a property swap is pushed. Rain and snow (a property with
		// an emitter) stay with the precipitation family.
		const auto* property = a_geometry.GetGeometryRuntimeData().shaderProperty.get();
		if (!property || *reinterpret_cast<const void* const*>(reinterpret_cast<const std::byte*>(property) + kEmitter))
			return;
		{
			std::scoped_lock lock(unfollowedLock);
			auto& entry = unfollowed[&a_geometry];
			entry.run = runClock.load(std::memory_order_relaxed);
			if (entry.property == property)
				return;
			entry.property = property;
		}
		Scene::PushLeafUpdate(a_geometry);
		leafRecaptured.fetch_add(1, std::memory_order_relaxed);
	}

	void Snapshots::NoteCaptured(const RE::BSGeometry& a_geometry)
	{
		// The pushed recapture itself holds the property, so it never ends its own entry.
		if (a_geometry.GetGeometryRuntimeData().shaderProperty)
			return;
		std::scoped_lock lock(unfollowedLock);
		unfollowed.erase(&a_geometry);
	}

	void Snapshots::Capture(const RE::BSGeometry& a_geometry)
	{
		thunks.fetch_add(1, std::memory_order_relaxed);
		const Table* table = PinTable();
		Record* record = table ? table->Find(&a_geometry) : nullptr;
		if (record) {
			if (record->writing.exchange(true, std::memory_order_acquire)) {
				// Another thread is writing it because the engine updated it twice at once. That capture stands.
				contended.fetch_add(1, std::memory_order_relaxed);
			} else {
				auto& slot = record->slots[record->writeSlot];
				FillSlot(a_geometry, slot);
				slot.sequence = ++record->written;
				const std::uint32_t quads = slot.quads;
				const std::uint32_t previous = record->latest.exchange(record->writeSlot | kFresh | (quads << kQuadsShift), std::memory_order_acq_rel);
				record->writeSlot = previous & kSlotMask;
				// The allocation outgrew the block: a re-capture sizes a new block from it. Asked once per allocation.
				const std::uint32_t block = record->blockQuads.load(std::memory_order_relaxed);
				const std::uint32_t allocated = AllocatedQuads(a_geometry);
				if (block && allocated > block && allocated > record->askedQuads) {
					record->askedQuads = allocated;
					Extensions::PushPaletteUnitsUpdate(&a_geometry);
					grown.fetch_add(1, std::memory_order_relaxed);
				}
				NoteProperty(a_geometry, *record);
				record->writing.store(false, std::memory_order_release);
				captures.fetch_add(1, std::memory_order_relaxed);
				for (std::uint32_t seen = peakQuads.load(std::memory_order_relaxed); quads > seen && !peakQuads.compare_exchange_weak(seen, quads);) {}
			}
		} else {
			NoteUnfollowed(a_geometry);
		}
		writersInside.fetch_sub(1, std::memory_order_seq_cst);
	}

	Snapshots::Record* Snapshots::Follow(const void* a_geometry)
	{
		if (!a_geometry)
			return nullptr;
		auto& record = records[a_geometry];
		if (!record) {
			record = std::make_unique<Record>(a_geometry);
			dirty = true;
		}
		record->listedRun = runs + 1;
		return record.get();
	}

	const Snapshots::Slot* Snapshots::Take(Record& a_record, std::uint32_t a_blockQuads)
	{
		a_record.blockQuads.store(a_blockQuads, std::memory_order_relaxed);
		const std::uint32_t latest = a_record.latest.load(std::memory_order_acquire);
		if (latest & kFresh) {
			if ((latest >> kQuadsShift) <= a_blockQuads)
				a_record.readSlot = a_record.latest.exchange(a_record.readSlot, std::memory_order_acq_rel) & kSlotMask;
			else
				unfit.fetch_add(1, std::memory_order_relaxed);
		}
		const auto& slot = a_record.slots[a_record.readSlot];
		if (!slot.sequence) {
			withoutSnapshot.fetch_add(1, std::memory_order_relaxed);
			return nullptr;
		}
		taken.fetch_add(1, std::memory_order_relaxed);
		return &slot;
	}

	void Snapshots::EndRun()
	{
		const std::uint32_t run = runs + 1;
		for (auto it = records.begin(); it != records.end();) {
			if (run - it->second->listedRun > kPruneRuns) {
				retired.push_back(std::move(it->second));
				it = records.erase(it);
				dirty = true;
				pruned.fetch_add(1, std::memory_order_relaxed);
			} else {
				++it;
			}
		}
		bool replaced = false;
		if (dirty) {
			auto table = std::make_unique<Table>();
			if (!records.empty()) {
				table->entries.resize(std::bit_ceil(records.size() * 2));
				const std::size_t mask = table->entries.size() - 1;
				for (const auto& [key, record] : records) {
					std::size_t i = Mix(key) & mask;
					while (table->entries[i].first)
						i = (i + 1) & mask;
					table->entries[i] = { key, record.get() };
				}
			}
			current.store(table.get(), std::memory_order_seq_cst);
			tables.push_back(std::move(table));
			dirty = false;
			replaced = true;
			published.fetch_add(1, std::memory_order_relaxed);
		}
		// With no writer inside after the store, every later writer reads the newest table, so older tables and retired records are free.
		if ((replaced || tables.size() > 1 || !retired.empty()) && writersInside.load(std::memory_order_seq_cst) == 0) {
			if (tables.size() > 1)
				tables.erase(tables.begin(), tables.end() - 1);
			retired.clear();
		}
		followed.store(static_cast<std::uint32_t>(records.size()), std::memory_order_relaxed);
		waiting.store(static_cast<std::uint32_t>(retired.size() + (tables.empty() ? 0 : tables.size() - 1)), std::memory_order_relaxed);
		runs = run;
		runClock.store(run, std::memory_order_relaxed);
		// A geometry the writer has not seen for as long as a record lasts unlisted was detached or is followed now.
		{
			std::scoped_lock lock(unfollowedLock);
			std::erase_if(unfollowed, [&](const auto& a_entry) { return run - a_entry.second.run > kPruneRuns; });
		}
	}

	Snapshots::Counters Snapshots::TakeCounters()
	{
		Counters c;
		c.thunks = thunks.exchange(0), c.captures = captures.exchange(0), c.contended = contended.exchange(0), c.grown = grown.exchange(0);
		c.unfit = unfit.exchange(0), c.withoutSnapshot = withoutSnapshot.exchange(0), c.taken = taken.exchange(0), c.recaptured = recaptured.exchange(0);
		c.published = published.exchange(0), c.pruned = pruned.exchange(0), c.leafRecaptured = leafRecaptured.exchange(0);
		c.followed = followed.load(std::memory_order_relaxed);
		c.peakQuads = peakQuads.exchange(0);
		return c;
	}

	bool Snapshots::RegisterHolders()
	{
		Snapshot::Holders::Register({ .name = "DCLF.ParticleShader.Records", .bound = Snapshot::Holders::Bound::Process, .side = Snapshot::Holders::Side::Any,
			.count = [] { return Snapshot::Holders::Count{ .items = Get().followed.load(std::memory_order_relaxed) }; },
			.limit = "the systems listed in the last 8 runs: an unlisted one is pruned after them; out of the world, at the next world's first runs", .varies = "the systems the last runs listed",
			.holds = "a followed particle system's record (keys and values, no references), as the last run left them" });
		Snapshot::Holders::Register({ .name = "DCLF.ParticleShader.Retired", .bound = Snapshot::Holders::Bound::Frame, .side = Snapshot::Holders::Side::Any,
			.count = [] { return Snapshot::Holders::Count{ .items = Get().waiting.load(std::memory_order_relaxed) }; },
			.holds = "a retired record or replaced table waiting for no writer inside, as the last run left them" });
		return true;
	}

	namespace
	{
		[[maybe_unused]] const bool g_particleShaderHolders = Snapshots::RegisterHolders();
	}
}
