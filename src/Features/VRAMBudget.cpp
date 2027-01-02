#include "VRAMBudget.h"
#include "Snapshot/EngineReads.h"

#include "Vram/Target.h"

#include "EnginePorts/MainTick.h"
#include "Globals.h"
#include "Menu.h"
#include "Utils/UI.h"

#define I18N_KEY_PREFIX "feature.vram_budget."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	VRAMBudget::Settings,
	ThresholdPercent)

namespace
{
	using namespace std::chrono_literals;

	/** @brief `uInterior Cell Buffer:General` and `uExterior Cell Buffer:General`, read each time, as the engine does. */
	std::uint32_t InteriorBufferSize()
	{
		static REL::Relocation<std::uint32_t*> value{ REL::RelocationID(500861, 358814) };
		return *value;
	}

	std::uint32_t ExteriorBufferSize()
	{
		static REL::Relocation<std::uint32_t*> value{ REL::RelocationID(500863, 358817) };
		return *value;
	}

	/** @brief What `pcb` passes to the IO pause and the purge. */
	void* MemoryLevelManager()
	{
		static REL::Relocation<void*> object{ REL::RelocationID(514175, 400323) };
		return object.get();
	}

	/** @brief The active worldspace's `BGSTerrainManager*` (distant terrain, object and tree LOD), or null. */
	void* ActiveTerrainManager()
	{
		static REL::Relocation<void**> manager{ REL::RelocationID(516111, 402262) };
		return *manager;
	}

	/** @brief `BeginMemoryFree(mlm, state, lockRenderer, pauseIO)`: waits for the IO tasks in flight. */
	void BeginMemoryFree(char a_state[2])
	{
		static REL::Relocation<void(void*, char*, bool, bool)> func{ REL::RelocationID(35844, 36815) };
		func(MemoryLevelManager(), a_state, false, true);
	}

	void EndMemoryFree(char a_state[2])
	{
		static REL::Relocation<void(void*, char*)> func{ REL::RelocationID(35845, 36816) };
		func(MemoryLevelManager(), a_state);
	}

	/** @brief `pcb`'s full purge: garbage, deferred releases, then the model and texture DBs' release queues. */
	void FreeAll()
	{
		static REL::Relocation<void(void*)> func{ REL::RelocationID(35842, 36813) };
		func(MemoryLevelManager());
	}

	/** @brief `TES::RemoveExteriorFromBuffer(tes, cell, unload)`. */
	void RemoveExteriorFromBuffer(RE::TES* a_tes, RE::TESObjectCELL* a_cell)
	{
		static REL::Relocation<void(RE::TES*, RE::TESObjectCELL*, bool)> func{ REL::RelocationID(13219, 13369) };
		func(a_tes, a_cell, true);
	}

	/** @brief `TES::RemoveInteriorFromBuffer(tes, cell)`. Given a cell that is not in the buffer, it clears the last slot without unloading it. */
	void RemoveInteriorFromBuffer(RE::TES* a_tes, RE::TESObjectCELL* a_cell)
	{
		static REL::Relocation<void(RE::TES*, RE::TESObjectCELL*)> func{ REL::RelocationID(13220, 13370) };
		func(a_tes, a_cell);
	}

	/** @brief `BGSTerrainManager::UnloadAll(mgr, false, false)`, as `pcb` calls it while the player is in an interior. */
	void UnloadDistantLand(void* a_manager)
	{
		static REL::Relocation<void(void*, bool, bool)> func{ REL::RelocationID(31026, 31812) };
		func(a_manager, false, false);
	}

	std::uint32_t BufferedCells(const RE::TES* a_tes)
	{
		const auto count = [](RE::TESObjectCELL* const* a_buffer, std::uint32_t a_slots) {
			return a_buffer ? static_cast<std::uint32_t>(std::count_if(a_buffer, a_buffer + a_slots, [](auto* a_cell) { return a_cell != nullptr; })) : 0u;
		};
		return count(a_tes->exteriorBuffer, ExteriorBufferSize()) + count(a_tes->interiorBuffer, InteriorBufferSize());
	}

	constexpr std::uint8_t kLoadedDetached = 4;        // TESObjectCELL::cellState of a buffered cell nobody is attaching
	constexpr std::uint32_t kStillLoading = 1u << 21;  // TESForm::formFlags: an IO thread is still building the cell

	constexpr auto kTickInterval = 250ms;
	constexpr auto kRelease = 500ms;  // from a step to the purge that frees what the render graph let go of
	constexpr std::uint32_t kMaxCellsPerStep = 16;
	constexpr double kMiB = 1024.0 * 1024.0;
	constexpr float kCellUnits = 4096.0f;

	// The cell loader preloads the ring just outside the grid, and the grid moves a cell before the player's position says so.
	constexpr int kKeepRing = 1;

	// Above this share of the target, the engine unloads the old place before a load, which otherwise needs room for both.
	constexpr double kLoadShare = 0.75;

	/** @brief An exterior cell's place relative to the player's, in cells. */
	struct CellOffset
	{
		int x = 0, y = 0;

		int Ring() const { return std::max(std::abs(x), std::abs(y)); }
		int Squared() const { return x * x + y * y; }
	};

	CellOffset OffsetFrom(const RE::PlayerCharacter& a_player, const RE::TESObjectCELL& a_cell)
	{
		const auto* coordinates = const_cast<RE::TESObjectCELL&>(a_cell).GetCoordinates();  // GetCoordinates is not const
		if (!coordinates)
			return { 1000, 1000 };  // nowhere near the grid
		const auto position = a_player.GetPosition();
		return { coordinates->cellX - static_cast<int>(std::floor(position.x / kCellUnits)), coordinates->cellY - static_cast<int>(std::floor(position.y / kCellUnits)) };
	}

	/** @brief Non-zero while some code holds the cell. */
	std::uint32_t LockCount(const RE::TESObjectCELL* a_cell)
	{
		return reinterpret_cast<const volatile std::uint32_t*>(&a_cell->GetRuntimeData().spinLock)[1];
	}

	std::int64_t Ticks(std::chrono::steady_clock::duration a_duration) { return a_duration.count(); }
	std::int64_t Now() { return Ticks(std::chrono::steady_clock::now().time_since_epoch()); }
}

VRAMBudget::VRAMBudget()
{
	CS_BIND_SETTINGS("VRAMBudget", settings, ThresholdPercent);
}

void VRAMBudget::DrawSettings()
{
	Util::SliderFloat(T(TKEY("threshold"), "Threshold"), settings.ThresholdPercent, 50.0f, 100.0f, "%.0f%%", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("threshold_tooltip"),
							  "Share of the GPU's VRAM budget the game keeps to. Above it, the farthest cached cells are unloaded, "
							  "Texture Streaming gives up detail, starting away from the camera, and free space inside memory blocks is given back. "
							  "Above 92% it counts as 92%, and 100% also leaves the game's own cell caching alone."));
	}

	ImGui::Text(T(TKEY("usage"), "VRAM use: %.0f of %.0f MiB"), usage.load() / kMiB, budget.load() / kMiB);
	ImGui::Text(T(TKEY("unloaded"), "Cells unloaded: %u"), cellsUnloaded.load());
	if (exhausted)
		ImGui::Text("%s", T(TKEY("exhausted"), "Over the threshold with no cached cells left to unload."));
}

void VRAMBudget::LoadSettings(json& o_json)
{
	settings = o_json;
	settings.ThresholdPercent = std::clamp(settings.ThresholdPercent.Get(), 50.0f, 100.0f);
	Vram::Target().SetPercent(settings.ThresholdPercent);
}

void VRAMBudget::SaveSettings(json& o_json)
{
	o_json = settings;
}

void VRAMBudget::RestoreDefaultSettings()
{
	settings = {};
}

void VRAMBudget::PostPostLoad()
{
	// The AI job and its queued 3D attaches are done too, and the engine is back to one thread.
	if (!RenderGraph::Engine::MainTick::AddIdle("VRAM Budget", [] {
			if (globals::features::vramBudget.loaded)
				globals::features::vramBudget.OnFrameJobsDone();
		}))
		logger::error("[VRAM Budget] could not hook the frame-job wait; cells will not be unloaded");
}

void VRAMBudget::OnFrameJobsDone()
{
	const std::int64_t now = Now();
	if (now < nextTick)
		return;
	nextTick = now + Ticks(kTickInterval);
	Tick();
}

bool VRAMBudget::Sample()
{
	const auto menu = Menu::GetSingleton();
	const auto adapter = menu ? menu->GetDXGIAdapter3() : nullptr;
	DXGI_QUERY_VIDEO_MEMORY_INFO info{};
	if (!adapter || FAILED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info)) || !info.Budget)
		return false;
	// Memory that is waiting to be freed is about to go.
	const std::uint64_t pending = Vram::Target().PendingFrees();
	usage = info.CurrentUsage > pending ? info.CurrentUsage - pending : 0;
	budget = Vram::Target().Budget(info.Budget);
	return true;
}

void VRAMBudget::SetUnloadBeforeLoads(bool a_tight)
{
	auto* preempt = CS_ENGINE_READ(Ini, RE::GetINISetting("bPreemptivelyUnloadCells:General"));
	auto* references = CS_ENGINE_READ(Ini, RE::GetINISetting("iLargeIntRefCount:General"));
	if (!preempt || !references) {
		static bool s_logged = false;
		if (!std::exchange(s_logged, true))
			logger::warn("[VRAM Budget] the engine's settings for unloading cells before a load are missing: loads keep the old place's cells");
		return;
	}
	if (!iniLoadSettings)
		iniLoadSettings = { preempt->data.b, references->data.i };
	if (a_tight == unloadsBeforeLoads)
		return;
	unloadsBeforeLoads = a_tight;
	preempt->data.b = a_tight || iniLoadSettings->preempt;
	// Any interior counts as a large one.
	references->data.i = a_tight ? -1 : iniLoadSettings->references;
	logger::info("[VRAM Budget] {:.0f} of {:.0f} MiB: a load {}", usage.load() / kMiB, budget.load() / kMiB,
		a_tight ? "unloads the place the player leaves before it brings in the new one" : "keeps the cells the player leaves, as the game's settings say");
}

void VRAMBudget::Tick()
{
	const auto tes = CS_ENGINE_READ(TES, RE::TES::GetSingleton());
	if (tes && tes->interiorCell != emptiedIn)
		emptiedIn = nullptr;
	const float threshold = settings.ThresholdPercent.Adopted();
	Vram::Target().SetPercent(threshold);
	if (!Sample())
		return;
	const std::int64_t now = Now();
	const double usageMiB = usage.load() / kMiB;
	const double budgetMiB = budget.load() / kMiB;

	const auto ui = CS_ENGINE_READ(UI, RE::UI::GetSingleton());
	const bool loading = !ui || ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME);
	if (purgeAt) {
		// A load keeps its memory calls to itself. The purge runs after it.
		if (now < purgeAt || loading)
			return;
		purgeAt = 0;
		char state[2]{};
		BeginMemoryFree(state);
		FreeAll();
		EndMemoryFree(state);
		return;
	}

	// At 100% the cells are the game's own business.
	const double targetMiB = Vram::Target().Aim(budget.load()) / kMiB;
	// The gap between the two edges keeps it from switching back and forth.
	const double loadLimitMiB = targetMiB * (unloadsBeforeLoads ? kLoadShare - 0.05 : kLoadShare);
	// A load in progress keeps the settings it started with.
	if (!loading)
		SetUnloadBeforeLoads(threshold < 100.0f && usageMiB > loadLimitMiB);
	if (threshold >= 100.0f) {
		exhausted = false;
		return;
	}
	if (usage.load() <= Vram::Target().Limit(budget.load())) {
		exhausted = false;
		return;
	}
	const auto player = CS_ENGINE_READ(Player, RE::PlayerCharacter::GetSingleton());
	if (!tes || !tes->gridCells || loading || !player || !player->GetParentCell())
		return;

	const auto start = std::chrono::steady_clock::now();
	std::string what;
	const auto unloaded = Unload(tes, what);
	if (!unloaded) {
		if (!exhausted.exchange(true))
			logger::info("[VRAM Budget] {:.0f} of {:.0f} MiB: over the threshold with no cached cells left to unload", usageMiB, budgetMiB);
		return;
	}
	if (what.empty())
		return;
	const float ms = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - start).count();

	exhausted = false;
	cellsUnloaded += *unloaded;
	purgeAt = Now() + Ticks(kRelease);
	logger::info("[VRAM Budget] {:.0f} of {:.0f} MiB, target {:.0f}: {} in {:.1f} ms", usageMiB, budgetMiB, targetMiB, what, ms);
}

std::vector<RE::TESObjectCELL*> VRAMBudget::PickVictims(RE::TES* a_tes) const
{
	const auto player = CS_ENGINE_READ(Player, RE::PlayerCharacter::GetSingleton());
	const RE::TESObjectCELL* playerCell = player ? player->GetParentCell() : nullptr;
	const auto grid = a_tes->gridCells;
	const std::uint32_t gridSlots = grid->cells ? grid->length * grid->length : 0;
	const int keep = static_cast<int>(grid->length) / 2 + kKeepRing;
	const bool outside = !a_tes->interiorCell && playerCell && playerCell->IsExteriorCell();

	const auto unloadable = [&](const RE::TESObjectCELL* a_cell) {
		if (!a_cell || a_cell == a_tes->interiorCell || a_cell == playerCell)
			return false;
		if (a_cell->cellState.underlying() != kLoadedDetached || (a_cell->formFlags & kStillLoading) || LockCount(a_cell))
			return false;
		if (outside && a_cell->IsExteriorCell() && OffsetFrom(*player, *a_cell).Ring() <= keep)
			return false;
		return std::find(grid->cells, grid->cells + gridSlots, a_cell) == grid->cells + gridSlots;
	};

	// Both buffers are most-recently-used lists by slot, so the highest occupied slot is the oldest.
	std::vector<RE::TESObjectCELL*> exteriors;
	std::vector<RE::TESObjectCELL*> interiors;
	if (a_tes->exteriorBuffer) {
		const std::uint32_t slots = ExteriorBufferSize();
		const auto occupied = static_cast<size_t>(std::count_if(a_tes->exteriorBuffer, a_tes->exteriorBuffer + slots, [](auto* a_cell) { return a_cell != nullptr; }));
		for (std::uint32_t i = slots; i-- > 0;)
			if (unloadable(a_tes->exteriorBuffer[i]))
				exteriors.push_back(a_tes->exteriorBuffer[i]);
		// The farthest first, so the last to go is a cell the player is about to enter. Inside, the player's position says nothing about them.
		if (outside)
			std::ranges::stable_sort(exteriors, std::greater{}, [&](const RE::TESObjectCELL* a_cell) { return OffsetFrom(*player, *a_cell).Squared(); });
		// Never the last one: only the engine's own eviction releases the worldspace once the exterior buffer is empty.
		if (!exteriors.empty() && exteriors.size() == occupied)
			exteriors.pop_back();
	}
	if (a_tes->interiorBuffer) {
		for (std::uint32_t i = InteriorBufferSize(); i-- > 0;)
			if (unloadable(a_tes->interiorBuffer[i]))
				interiors.push_back(a_tes->interiorBuffer[i]);
	}

	// The other space's cells first (exteriors while inside, interiors while outside), as the engine's own eviction does.
	auto victims = a_tes->interiorCell ? std::move(exteriors) : std::move(interiors);
	const auto& rest = a_tes->interiorCell ? interiors : exteriors;
	victims.insert(victims.end(), rest.begin(), rest.end());
	if (victims.size() > kMaxCellsPerStep)
		victims.resize(kMaxCellsPerStep);
	return victims;
}

std::optional<std::uint32_t> VRAMBudget::Unload(RE::TES* a_tes, std::string& o_what)
{
	const auto grid = a_tes->gridCells;
	const bool gridAttached = grid->cells && std::any_of(grid->cells, grid->cells + grid->length * grid->length, [](auto* a_cell) { return a_cell != nullptr; });
	void* terrainManager = ActiveTerrainManager();

	// Inside, the order is: buffered exteriors, then pcb (which drops the exterior grid the engine keeps attached), the distant land, and
	// the other interiors.
	const auto victims = PickVictims(a_tes);
	const bool exteriorsGone = a_tes->interiorCell && (victims.empty() || victims.front()->IsInteriorCell());
	const bool distantLand = exteriorsGone && !gridAttached && !emptiedIn && terrainManager;

	if (exteriorsGone && gridAttached && !emptiedIn) {
		// The whole of pcb, never a part of it. Detaching the grid unloads the worldspace's portal graph, and an actor left in a detached
		// exterior cell crashes the next time the engine attaches its 3D there (19165 reads the null graph). pcb unloads those cells too.
		const std::uint32_t before = BufferedCells(a_tes);
		a_tes->PurgeBufferedCells();
		const std::uint32_t after = BufferedCells(a_tes);
		const std::uint32_t count = before > after ? before - after : 0;
		emptiedIn = a_tes->interiorCell;  // pcb unloads the distant land too while inside
		o_what = std::format("purged the cell buffers as pcb does: the exterior grid, the distant land and {} cells ({} left)", count, after);
		return count;
	}
	if (!distantLand && victims.empty())
		return std::nullopt;

	char state[2]{};
	BeginMemoryFree(state);

	std::uint32_t count = 0;
	if (distantLand) {
		UnloadDistantLand(terrainManager);
		emptiedIn = a_tes->interiorCell;
		o_what = "unloaded the distant land";
	} else {
		// Picked again with IO paused, since IO threads write the buffers.
		for (auto* cell : PickVictims(a_tes)) {
			++count;
			if (cell->IsInteriorCell())
				RemoveInteriorFromBuffer(a_tes, cell);
			else
				RemoveExteriorFromBuffer(a_tes, cell);
		}
		if (count)
			o_what = std::format("unloaded {} cells", count);
	}
	if (!o_what.empty())
		FreeAll();
	EndMemoryFree(state);
	return count;
}

#undef I18N_KEY_PREFIX
