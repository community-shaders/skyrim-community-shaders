// The diagnostic capture's water record. See WaterTrace.h.

#include "Features/DrawcallLimitFix/Features/Water/Diagnostics/WaterTrace.h"

#include "Features/DrawcallLimitFix/Features/Water/Port/WaterPort.h"
#include "Features/UnifiedWater.h"
#include "Globals.h"
#include "RenderGraph/Native/EngineAccess.h"
#include "Snapshot/PresentationClock.h"
#include "Snapshot/Publication.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <iterator>
#include <mutex>
#include <string_view>
#include <unordered_map>

namespace DCLF::Features::Water::Trace
{
	namespace
	{
		using ::RenderGraph::Engine::Native::Access::Global;

		// A capture's rows: ten seconds at several thousand a second fits.
		constexpr std::size_t kMaxRows = std::size_t(1) << 16;
		constexpr std::size_t kMaxMaterials = 1024;

		constexpr const char* kOutcomeNames[] = { "no water system", "water effects off", "water off or none here", "updated" };
		static_assert(std::size(kOutcomeNames) == static_cast<std::size_t>(Outcome::Count));

		// TESWaterForm: the three noise layers' speeds, as TESWaterNormals::Update reads them.
		constexpr std::size_t kFormSpeeds = 0x140;
		// TESWaterForm: set until every noise texture is in the material. TESWaterNormals::Update retries while it is.
		constexpr std::size_t kFormTexturesPending = 0x23C;

		/** @brief What TESWaterSystem::Update decides by, and the clock it steps. */
		struct EngineState
		{
			bool enabled = false, skipNext = false;
			std::uint32_t frameCounter = 0, lastUpdateFrame = 0;
			float delta = 0.0f;  // what the clock steps by
			double clock = 0.0;
		};

		struct UpdateRow
		{
			std::int64_t at = 0;
			std::uint64_t snapshot = 0;
			double gameTime = 0.0;
			Outcome outcome = Outcome::NoSystem;
			EngineState before;
			double clockAfter = 0.0;
			std::uint32_t objects = 0, visible = 0, normals = 0, displacementSteps = 0;
		};

		struct KickRow
		{
			std::int64_t at = 0;
			double gameTime = 0.0, clock = 0.0;
			float timer = 0.0f;
			std::uint32_t materials = 0, moved = 0;  // the pool's materials, and those whose scroll changed since the last kick
		};

		struct RenderRow
		{
			std::int64_t at = 0;
			std::uint64_t snapshot = 0;
			double gameTime = 0.0;
			float timer = 0.0f, toPresent = 0.0f;
			bool active = false;
		};

		/** @brief How often a scroll was seen, and how often it had changed. */
		struct Changes
		{
			std::uint32_t seen = 0, moved = 0;
			Scroll last{};

			bool Add(const Scroll& a_value)
			{
				const bool changed = seen && a_value != last;
				++seen;
				moved += changed ? 1u : 0u;
				last = a_value;
				return changed;
			}
		};

		struct MaterialRecord
		{
			std::uint32_t row = 0, members = 0, flowMembers = 0, tileMembers = 0;
			Changes engine, produced;
			Scroll first{};
			std::uint32_t entryKicks = 0;  // kicks at which a normals entry pointed at this material
			std::uint32_t form = 0;        // that entry's water form
			std::array<float, 3> speeds{}, amplitudes{};
			bool texturesPending = false;
			std::array<std::string, 4> textures;  // at the last kick
			bool firstMissing = false;            // the first normal map is the engine's stand-in or missing
		};

		struct State
		{
			std::mutex mutex;
			std::int64_t start = 0;
			EngineState before;  // game thread: BeforeUpdate's
			bool haveBefore = false;
			std::vector<UpdateRow> updates;
			std::vector<KickRow> kicks;
			std::vector<RenderRow> renders;
			std::unordered_map<const void*, MaterialRecord> materials;
			std::unordered_map<std::uint32_t, const void*> byRow;
			std::uint64_t dropped = 0;
			std::string flow;
		};

		State& Get()
		{
			static State state;
			return state;
		}

		std::int64_t Now()
		{
			return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
		}

		// With the state's mutex held.
		template <class Row>
		void Add(State& a_state, std::vector<Row>& a_rows, const Row& a_row)
		{
			if (a_rows.size() < kMaxRows)
				a_rows.push_back(a_row);
			else
				++a_state.dropped;
		}

		double WaterClock() { return Global<double>(516230, 402394); }

		EngineState ReadEngine(const RE::TESWaterSystem* a_system)
		{
			EngineState out;
			out.clock = WaterClock();
			out.frameCounter = Global<std::uint32_t>(508776, 380737);
			out.delta = Global<float>(513214, 390954);
			if (a_system) {
				out.enabled = a_system->enabled;
				out.skipNext = a_system->skipNextUpdate;
				out.lastUpdateFrame = a_system->lastUpdateFrame;
			}
			return out;
		}

		std::string NameOf(const RE::NiSourceTexture* a_texture)
		{
			if (!a_texture)
				return "none";
			const char* name = a_texture->name.c_str();
			return name && *name ? name : "unnamed";
		}

		/** @brief a_text as a quoted CSV field. */
		std::string Quoted(std::string_view a_text)
		{
			std::string out = "\"";
			for (const char c : a_text) {
				if (c == '"')
					out += '"';
				out += c;
			}
			return out + '"';
		}

		/** @brief The flow map and who set it, for summary.txt. Game thread. */
		std::string FlowText()
		{
			const auto offset = Port::Address::kFlowmapSource.Get();
			const auto* source = offset ? reinterpret_cast<const RE::NiPointer<RE::NiSourceTexture>*>(REL::Module::get().base() + offset)->get() : nullptr;
			const auto& unifiedWater = globals::features::unifiedWater;
			const auto rewrite = unifiedWater.GetFlowRewrite();
			return fmt::format("Flow map: {}{}. Unified Water: {}, its flow map {} ({}x{}).", NameOf(source), source && !source->rendererTexture ? " (no GPU texture)" : "",
				unifiedWater.loaded ? "loaded" : "not loaded", rewrite.active ? "in use" : "not in use here", rewrite.width, rewrite.height);
		}

		/** @brief How far a column ran over the rows, and how often it changed from one to the next. */
		struct Run
		{
			std::size_t rows = 0, moved = 0;
			double first = 0.0, last = 0.0;
		};

		template <class Row, class Value>
		Run RunOf(const std::vector<Row>& a_rows, Value a_value)
		{
			Run out;
			for (const auto& row : a_rows) {
				const double value = a_value(row);
				if (out.rows == 0)
					out.first = value;
				else if (value != out.last)
					++out.moved;
				out.last = value;
				++out.rows;
			}
			return out;
		}

		std::string RunText(std::string_view a_name, const Run& a_run)
		{
			return fmt::format("{}: {:.4f} to {:.4f}, changed {} times in {} rows.\n", a_name, a_run.first, a_run.last, a_run.moved, a_run.rows);
		}

		std::string ScrollText(const Scroll& a_scroll)
		{
			return fmt::format("{:.5f} {:.5f} {:.5f} {:.5f} {:.5f} {:.5f}", a_scroll[0][0], a_scroll[0][1], a_scroll[0][2], a_scroll[0][3], a_scroll[1][0], a_scroll[1][1]);
		}

		/** @brief Why a drawn material's water stood still or looks still. Empty when nothing is wrong with it. */
		std::string Finding(const MaterialRecord& a_material, bool a_clockMoved)
		{
			constexpr auto isZero = [](float a_value) { return a_value == 0.0f; };
			if (a_material.engine.seen < 2)
				return {};
			const bool scrolls = a_material.members > a_material.flowMembers;
			if (scrolls && !a_material.engine.moved) {
				if (!a_material.entryKicks && a_material.tileMembers >= a_material.members)
					return "still: only distant water tiles use it, and no loaded water shares it to have its scroll written. Near water is not affected";
				if (!a_material.entryKicks)
					return "still: no normals entry of the water system points at this material, so the engine never writes its scroll";
				if (std::ranges::all_of(a_material.speeds, isZero))
					return "still: its water form's noise speeds are all zero";
				return a_clockMoved ? "still: the water clock ran and an entry points at it, yet its scroll did not change" : "still: the water clock stood";
			}
			if (scrolls && a_material.produced.seen > 1 && !a_material.produced.moved)
				return "still as drawn: the engine's scroll moved, but the rows DCLF sent did not";
			// The stand-in is one flat colour, so its movement cannot be seen.
			if (a_material.firstMissing)
				return fmt::format("looks still: its first normal map is the engine's stand-in or missing{}",
					a_material.texturesPending ? " (the engine is still waiting for the form's textures)" : "");
			if (std::ranges::all_of(a_material.amplitudes, isZero))
				return "looks still: its normal amplitudes are all zero";
			return {};
		}
	}

	void Begin()
	{
		auto& state = Get();
		std::scoped_lock lock(state.mutex);
		state.updates.clear();
		state.kicks.clear();
		state.renders.clear();
		state.updates.reserve(1024);
		state.kicks.reserve(1024);
		state.renders.reserve(4096);
		state.materials.clear();
		state.byRow.clear();
		state.dropped = 0;
		state.flow.clear();
		state.start = Now();
		Detail::recording.store(true, std::memory_order_release);
	}

	void BeforeUpdate()
	{
		auto& state = Get();
		state.haveBefore = Active();
		if (state.haveBefore)
			state.before = ReadEngine(RE::TESWaterSystem::GetSingleton());
	}

	void AfterUpdate(std::uint64_t a_snapshot, double a_gameTime, Outcome a_outcome, std::size_t a_displacementSteps)
	{
		// A window that started during the update has no values from before it.
		auto& state = Get();
		if (!Active() || !state.haveBefore)
			return;
		UpdateRow row;
		row.at = Now();
		row.snapshot = a_snapshot;
		row.gameTime = a_gameTime;
		row.outcome = a_outcome;
		row.before = state.before;
		row.clockAfter = WaterClock();
		row.displacementSteps = static_cast<std::uint32_t>(a_displacementSteps);
		if (auto* system = RE::TESWaterSystem::GetSingleton()) {
			// Cells that load add and remove waters on other threads under this lock.
			RE::BSSpinLockGuard guard(system->lock);
			row.objects = static_cast<std::uint32_t>(system->waterObjects.size());
			row.normals = static_cast<std::uint32_t>(system->waterNormals.size());
			for (const auto& object : system->waterObjects)
				row.visible += object && (object->flags & 1) ? 1u : 0u;
		}
		std::scoped_lock lock(state.mutex);
		if (Active())
			Add(state, state.updates, row);
	}

	void OnKick(double a_gameTime, float a_timer, std::span<const KickMaterial> a_materials)
	{
		if (!Active())
			return;
		struct Entry
		{
			std::uint32_t form = 0;
			std::array<float, 3> speeds{};
			bool pending = false;
		};
		std::unordered_map<const void*, Entry> entries;
		if (auto* system = RE::TESWaterSystem::GetSingleton()) {
			RE::BSSpinLockGuard guard(system->lock);
			for (const auto& normals : system->waterNormals) {
				if (!normals || !normals->waterMaterial)
					continue;
				Entry entry;
				if (const auto* form = normals->waterType) {
					const auto* bytes = reinterpret_cast<const std::byte*>(form);
					entry.form = form->GetFormID();
					std::memcpy(entry.speeds.data(), bytes + kFormSpeeds, sizeof(entry.speeds));
					entry.pending = std::to_integer<std::uint8_t>(bytes[kFormTexturesPending]) != 0;
				}
				entries.insert_or_assign(static_cast<const void*>(normals->waterMaterial), entry);
			}
		}
		const auto* standIn = Global<const RE::NiSourceTexture*>(525021, 411503);
		auto& state = Get();
		std::scoped_lock lock(state.mutex);
		if (!Active())
			return;
		if (state.flow.empty())
			state.flow = FlowText();
		KickRow row;
		row.at = Now();
		row.gameTime = a_gameTime;
		row.clock = WaterClock();
		row.timer = a_timer;
		row.materials = static_cast<std::uint32_t>(a_materials.size());
		state.byRow.clear();
		for (const auto& kick : a_materials) {
			if (!state.materials.contains(kick.material) && state.materials.size() >= kMaxMaterials) {
				++state.dropped;
				continue;
			}
			auto& record = state.materials[kick.material];
			state.byRow[kick.row] = kick.material;
			record.row = kick.row;
			record.members = std::max(record.members, kick.members);
			record.flowMembers = std::max(record.flowMembers, kick.flowMembers);
			record.tileMembers = std::max(record.tileMembers, kick.tileMembers);
			if (!record.engine.seen)
				record.first = kick.scroll;
			row.moved += record.engine.Add(kick.scroll) ? 1u : 0u;
			if (const auto found = entries.find(kick.material); found != entries.end()) {
				++record.entryKicks;
				record.form = found->second.form;
				record.speeds = found->second.speeds;
				record.texturesPending = found->second.pending;
			}
			const auto& material = *kick.material;
			std::ranges::copy(material.amplitudeA, record.amplitudes.begin());
			const RE::NiSourceTexture* textures[] = { material.normalTexture1.get(), material.normalTexture2.get(), material.normalTexture3.get(),
				material.normalTexture4.get() };
			record.firstMissing = !textures[0] || textures[0] == standIn;
			for (std::size_t i = 0; i < std::size(textures); ++i)
				record.textures[i] = textures[i] && textures[i] == standIn ? "stand-in" : NameOf(textures[i]);
		}
		Add(state, state.kicks, row);
	}

	void OnProduced(std::uint32_t a_row, const Scroll& a_scroll)
	{
		if (!Active())
			return;
		auto& state = Get();
		std::scoped_lock lock(state.mutex);
		const auto found = state.byRow.find(a_row);
		if (found == state.byRow.end())
			return;
		if (const auto record = state.materials.find(found->second); record != state.materials.end())
			record->second.produced.Add(a_scroll);
	}

	void OnRender(float a_timer, float a_toPresent)
	{
		if (!Active())
			return;
		const auto& clock = Snapshot::PresentationClock::Current();
		RenderRow row;
		row.at = Now();
		row.snapshot = Snapshot::CurrentId();
		row.gameTime = clock.gameTime;
		row.timer = a_timer;
		row.toPresent = a_toPresent;
		row.active = clock.active;
		auto& state = Get();
		std::scoped_lock lock(state.mutex);
		if (Active())
			Add(state, state.renders, row);
	}

	std::vector<std::pair<std::string, std::string>> End()
	{
		auto& state = Get();
		std::scoped_lock lock(state.mutex);
		if (!Detail::recording.exchange(false, std::memory_order_acq_rel))
			return {};
		const auto ms = [&](std::int64_t a_at) { return static_cast<double>(a_at - state.start) * 1e-6; };

		std::string updates =
			"ms,snapshot,game_time_s,outcome,enabled,skip_next,frame_counter,last_update_frame,delta_s,clock_before,clock_after,water_objects,visible_objects,"
			"normals_entries,displacement_steps\n";
		std::array<std::uint32_t, static_cast<std::size_t>(Outcome::Count)> outcomes{};
		std::uint32_t skipped = 0, disabled = 0, counterStood = 0, zeroDelta = 0, otherStood = 0;
		for (const auto& u : state.updates) {
			const auto& b = u.before;
			updates += fmt::format("{:.3f},{},{:.6f},{},{:d},{:d},{},{},{:.6f},{:.6f},{:.6f},{},{},{},{}\n", ms(u.at), u.snapshot, u.gameTime,
				kOutcomeNames[static_cast<std::size_t>(u.outcome)], b.enabled, b.skipNext, b.frameCounter, b.lastUpdateFrame, b.delta, b.clock, u.clockAfter, u.objects,
				u.visible, u.normals, u.displacementSteps);
			++outcomes[static_cast<std::size_t>(u.outcome)];
			if (u.outcome != Outcome::Updated || u.clockAfter != b.clock)
				continue;
			// In the order the engine tests them.
			if (b.skipNext)
				++skipped;
			else if (!b.enabled)
				++disabled;
			else if (b.frameCounter == b.lastUpdateFrame)
				++counterStood;
			else if (b.delta == 0.0f)
				++zeroDelta;
			else
				++otherStood;
		}

		std::string kicks = "ms,game_time_s,water_clock,reflection_timer,materials,materials_moved\n";
		for (const auto& k : state.kicks)
			kicks += fmt::format("{:.3f},{:.6f},{:.6f},{:.6f},{},{}\n", ms(k.at), k.gameTime, k.clock, k.timer, k.materials, k.moved);

		std::string renders = "ms,snapshot,presentation_active,game_time_s,to_present_s,reflection_timer\n";
		for (const auto& r : state.renders)
			renders += fmt::format("{:.3f},{},{:d},{:.6f},{:.6f},{:.6f}\n", ms(r.at), r.snapshot, r.active, r.gameTime, r.toPresent, r.timer);

		const auto gameTime = RunOf(state.kicks, [](const KickRow& a_row) { return a_row.gameTime; });
		const auto clock = RunOf(state.kicks, [](const KickRow& a_row) { return a_row.clock; });
		const auto timer = RunOf(state.kicks, [](const KickRow& a_row) { return static_cast<double>(a_row.timer); });
		const auto shown = RunOf(state.renders, [](const RenderRow& a_row) { return static_cast<double>(a_row.timer); });

		std::vector<std::pair<const void*, const MaterialRecord*>> sorted;
		for (const auto& [material, record] : state.materials)
			sorted.emplace_back(material, &record);
		std::ranges::sort(sorted, [](const auto& a_left, const auto& a_right) {
			return a_left.second->members != a_right.second->members ? a_left.second->members > a_right.second->members : a_left.second->row < a_right.second->row;
		});
		std::string materials =
			"row,material,water_form,objects,flow_objects,tile_objects,kicks,kicks_moved,kicks_with_entry,sent,sent_moved,speed_1,speed_2,speed_3,amplitude_1,amplitude_2,amplitude_3,"
			"textures_pending,normal_1,normal_2,normal_3,flow_normal,first_scroll,last_scroll,finding\n";
		std::string findings;
		std::uint32_t flowObjects = 0;
		for (const auto& [material, m] : sorted) {
			const auto finding = Finding(*m, clock.moved != 0);
			flowObjects += m->flowMembers;
			materials += fmt::format("{},{},{:08X},{},{},{},{},{},{},{},{},", m->row, material, m->form, m->members, m->flowMembers, m->tileMembers, m->engine.seen, m->engine.moved,
				m->entryKicks, m->produced.seen, m->produced.moved);
			materials += fmt::format("{:g},{:g},{:g},{:g},{:g},{:g},{:d},", m->speeds[0], m->speeds[1], m->speeds[2], m->amplitudes[0], m->amplitudes[1], m->amplitudes[2],
				m->texturesPending);
			for (const auto& texture : m->textures)
				materials += Quoted(texture) + ",";
			materials += fmt::format("{},{},{}\n", ScrollText(m->first), ScrollText(m->engine.last), Quoted(finding));
			if (!finding.empty())
				findings += fmt::format("- Material row {} (form {:08X}, {} objects, {} of them flowing, {} distant tiles): {}.\n", m->row, m->form, m->members, m->flowMembers, m->tileMembers, finding);
		}

		std::string general;
		if (state.kicks.empty())
			general += "- DCLF read no water materials in the window: its scene work did not run.\n";
		else if (state.materials.empty())
			general += "- DCLF had no water to draw in the window. Take the capture with the water on the screen.\n";
		if (gameTime.rows > 1 && !gameTime.moved)
			general += "- Game time stood: the game was paused, so nothing here says why the water is still.\n";
		else {
			if (clock.rows > 1 && !clock.moved)
				general += "- The water clock stood, so no normal map scrolls. In native, updates.csv says what each water update did.\n";
			if (timer.rows > 1 && !timer.moved)
				general += "- The engine's reflection timer stood, so flowing water does not move.\n";
			else if (shown.rows > 1 && !shown.moved)
				general += "- The reflection timer ran, but every render drew the same one: the presentation clock stood (renders.csv).\n";
		}
		if (state.renders.empty())
			general += "- No render took a water frame row: DCLF's depth epoch did not run.\n";

		std::string summary = "Water animation over the capture's window. Each finding names what stood still.\n\nFindings:\n";
		if (general.empty() && findings.empty())
			summary += "- None: every value that moves the water moved, up to the rows DCLF gives the GPU. This record does not read the GPU back.\n";
		else
			summary += general + findings;
		summary += "\n" + RunText("Game time (s)", gameTime) + RunText("Water clock (s), moves the normal maps", clock) +
		           RunText("Reflection timer, moves flowing water", timer) + RunText("Reflection timer as drawn", shown);
		summary += fmt::format("{} materials, {} flowing objects. {}\n", state.materials.size(), flowObjects, state.flow);
		if (state.updates.empty())
			summary += "Water updates: none recorded. Only native records them; in the other modes the engine runs them itself.\n";
		else {
			summary += "Water updates:";
			for (std::size_t i = 0; i < outcomes.size(); ++i)
				summary += fmt::format("{} {} {}", i ? "," : "", outcomes[i], kOutcomeNames[i]);
			summary += fmt::format(
				".\nUpdates that left the clock as it was: {} told to skip, {} with the water system disabled, {} with the engine's frame counter unchanged, {} with a "
				"zero time step, {} for another reason.\n",
				skipped, disabled, counterStood, zeroDelta, otherStood);
		}
		if (state.dropped)
			summary += fmt::format("{} rows past capacity were left out.\n", state.dropped);

		std::vector<std::pair<std::string, std::string>> out;
		out.emplace_back("summary.txt", std::move(summary));
		out.emplace_back("materials.csv", std::move(materials));
		out.emplace_back("updates.csv", std::move(updates));
		out.emplace_back("kicks.csv", std::move(kicks));
		out.emplace_back("renders.csv", std::move(renders));
		return out;
	}
}
