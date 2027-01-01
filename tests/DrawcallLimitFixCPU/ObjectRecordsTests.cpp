// The object records (ObjectRecords.h) with the repeats left out against the same records with every one of them sent: whatever the threads do
// between each other's steps, each table gives its readers the same values, and the readers that go by the list of changes miss none.
#include "Check.h"
// The engine types the records' billboard rows name.
namespace RE
{
	struct NiPoint3
	{
		float x = 0, y = 0, z = 0;
	};
	struct NiMatrix3
	{
		float entry[3][3]{};
	};
}

#include "SceneRenderer/Gpu/ObjectRecords.h"

#include <array>
#include <cstdio>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <vector>

namespace
{
	using namespace SceneRenderer::WriterPublish;
	using Clock = Simulation::Publication::Clock;
	using Geometry = const RE::BSGeometry*;

	// The rows of a geometry under one billboard. What they hold doesn't matter here.
	const SceneRenderer::PlacementRows::Turn kTurn = std::make_shared<const SceneRenderer::PlacementRows::TurnRows>(8);

	/** @brief What a row takes of a record. */
	struct Values
	{
		std::array<float, 28> transform{};
		bool turned = false, drawnIsWorld = false;
		bool operator==(const Values&) const = default;
	};
	Values ValuesOf(const ObjectRecord& a_record)
	{
		Values out{ {}, a_record.turn != nullptr, a_record.drawnIsWorld };
		std::memcpy(out.transform.data(), a_record.transform, sizeof(a_record.transform));
		return out;
	}

	class Game
	{
	public:
		explicit Game(unsigned a_seed) :
			random(a_seed) {}

		std::uint64_t Run()
		{
			for (std::size_t step = 0; step < 4000; ++step) {
				auto& thread = threads[Pick(kThreads)];
				if (thread.empty())
					NextProgram(static_cast<std::size_t>(&thread - threads.data()));
				Step(thread);
			}
			for (bool busy = true; busy;) {
				busy = false;
				for (auto& thread : threads)
					if (!thread.empty())
						Step(thread), busy = true;
			}
			Take(true);
			for (std::size_t g = 0; g < kGeometries; ++g)
				if (index[g] && published[g]) {
					const auto* record = tables[0]->Find(KeyOf(g));
					Require(record && ValuesOf(*record) == engine[g], "the last table hasn't the engine's values");
				}
			return records[0]->counts.leftOut.load() * 100 / (records[0]->counts.sent.load() + records[0]->counts.leftOut.load());
		}

	private:
		static constexpr std::size_t kMain = 0, kChain = 1, kThreads = 5, kGeometries = 4;
		using Program = std::deque<std::function<bool()>>;  // a step that answers no is asked again

		std::size_t Pick(std::size_t a_count) { return random() % a_count; }
		static Geometry KeyOf(std::size_t a_geometry) { return reinterpret_cast<Geometry>((a_geometry + 1) * 0x1230); }
		static void Step(Program& a_thread)
		{
			if (a_thread.front()())
				a_thread.pop_front();
		}

		/** @brief One part of a value alone, among few values: a hook often finds what the last one found. */
		void Write(std::size_t a_geometry)
		{
			auto& at = engine[a_geometry];
			switch (Pick(5)) {
			case 0:
				at.transform[Pick(12)] = static_cast<float>(Pick(2));
				break;
			case 1:
				at.transform[12 + Pick(12)] = static_cast<float>(Pick(2));
				break;
			case 2:
				at.transform[24 + Pick(4)] = static_cast<float>(Pick(2));
				break;
			case 3:
				at.turned = Pick(2) != 0;
				break;
			default:
				at.drawnIsWorld = Pick(2) != 0;
				break;
			}
		}

		void Hook(std::size_t a_thread)
		{
			struct Read
			{
				std::size_t geometry = 0;
				std::uint64_t serial = 0;
				std::array<ObjectRecord, 2> found;
			};
			struct State
			{
				std::vector<Read> reads;
				std::array<std::vector<ObjectRecords::Sent>, 2> sent;
				std::uint64_t seq[2]{};
			};
			const auto then = [&thread = threads[a_thread]](auto a_step) {
				thread.push_back([a_step] {
					a_step();
					return true;
				});
			};
			const bool main = a_thread == kMain;
			const auto state = std::make_shared<State>();
			std::vector<std::size_t> geometries{ Pick(kGeometries) };
			if (!Pick(3))
				geometries.push_back(Pick(kGeometries));  // the same one twice: two sources have it
			for (const auto g : geometries)
				if (Pick(3) == 0)
					then([this, g] { Write(g); });
			then([this, state, geometries] {
				++lookers;
				for (const auto g : geometries)
					if (index[g])
						state->reads.push_back({ g, *index[g] });
				for (std::size_t s = 0; s < 2; ++s)
					state->seq[s] = records[s]->NextPublish();
			});
			for (std::size_t r = 0; r < geometries.size(); ++r) {
				then([this, state, r, main] {
					if (r < state->reads.size())
						for (std::size_t s = 0; s < 2; ++s) {
							auto& record = state->reads[r].found[s];
							record.seq = state->seq[s];
							record.clock = main && mainOnly ? Clock::Main : Clock::Lane;
							record.order = records[s]->NextRead(KeyOf(state->reads[r].geometry));
						}
				});
				then([this, state, r] {
					if (r < state->reads.size())
						for (auto& record : state->reads[r].found) {
							const auto& from = engine[state->reads[r].geometry];
							std::memcpy(record.transform, from.transform.data(), sizeof(record.transform));
							record.turn = from.turned ? kTurn : nullptr, record.drawnIsWorld = from.drawnIsWorld;
						}
				});
				then([this, state, r, main] {
					if (r < state->reads.size()) {
						const auto& read = state->reads[r];
						records[0]->Found(KeyOf(read.geometry), read.found[0], read.serial, main, state->sent[0]);
						state->sent[1].push_back({ KeyOf(read.geometry), read.found[1] });
					}
				});
			}
			then([this, state, main] {
				--lookers;
				for (std::size_t s = 0; s < 2; ++s)
					records[s]->Send(state->sent[s], main);
				for (const auto& read : state->reads)
					if (index[read.geometry] == read.serial)
						published[read.geometry] = true;
			});
		}

		void ToIndex(std::size_t a_geometry)
		{
			index[a_geometry] = ++serials;
			published[a_geometry] = false;
			for (std::size_t s = 0; s < 2; ++s)
				since[s][a_geometry] = records[s]->LastPublish();
		}

		void Edit()
		{
			auto& thread = threads[kChain];
			const bool all = !Pick(12);  // a clear, or one that leaves and comes back
			const std::size_t first = all ? 0 : Pick(kGeometries), end = all ? kGeometries : first + 1;
			const auto last = std::make_shared<std::array<std::uint64_t, 2>>();
			thread.push_back([this, first, end, last] {
				if (lookers)
					return false;
				std::fill(index.begin() + first, index.begin() + end, std::nullopt);
				for (std::size_t s = 0; s < 2; ++s)
					(*last)[s] = records[s]->LastPublish();
				return true;
			});
			thread.push_back([this, all, first, last] {
				for (std::size_t s = 0; s < 2; ++s)
					if (all)
						records[s]->Clear(cleared[s] = (*last)[s]);
					else
						records[s]->Remove(KeyOf(first), (*last)[s]);
				return true;
			});
			for (std::size_t g = first; g < end; ++g)
				thread.push_back([this, g] { return !lookers && (ToIndex(g), true); });
		}

		void Take(bool a_seal)
		{
			for (std::size_t s = 0; s < 2; ++s) {
				tables[s] = records[s]->Take(a_seal);
				tables[s]->ForEach([&](Geometry a_key) {
					const auto* record = tables[s]->Find(a_key);
					Require(!record || record->seq > cleared[s], "a record sent after a clear is of before it");
				});
			}
			// A reader that takes some of the tables: what isn't listed has the values it had.
			const bool reads = Pick(4) != 0;
			if (reads && tables[0]->version != seen) {
				const auto note = [&](Geometry a_key) {
					if (const auto* record = tables[0]->Find(a_key))
						rows[a_key] = ValuesOf(*record);
				};
				if (tables[0]->after != seen)
					tables[0]->ForEach(note);
				else
					for (const auto key : *tables[0]->changed)
						note(key);
				seen = tables[0]->version;
			}
			for (std::size_t g = 0; g < kGeometries; ++g) {
				if (!index[g])
					continue;
				const auto of = [&](std::size_t a_store) {
					const auto* record = tables[a_store]->Find(KeyOf(g));
					Require(!record || record->seq > since[a_store][g], "a record of an earlier stay in the index came back");
					return record;
				};
				const auto *record = of(0), *every = of(1);
				Require(!record == !every, "a table lacks a geometry's record");
				if (!record)
					continue;
				Require(ValuesOf(*record) == ValuesOf(*every), "a table has older values");
				Require(record->clock == every->clock, "a table has an older clock");
				if (reads)
					Require(rows[KeyOf(g)] == ValuesOf(*record), "a change isn't listed");
			}
		}

		void NextProgram(std::size_t a_thread)
		{
			if (a_thread == kChain && Pick(3)) {
				Edit();
				return;
			}
			if (a_thread == kMain && Pick(3)) {
				const bool seal = Pick(2) != 0;
				threads[kMain].push_back([this, seal] {
					Take(seal);
					mainOnly = Pick(2) != 0;
					return true;
				});
				return;
			}
			Hook(a_thread);
		}

		std::mt19937 random;
		std::array<Program, kThreads> threads;
		std::array<Values, kGeometries> engine{};
		std::array<std::optional<std::uint64_t>, kGeometries> index{ 1, 2, 3, 4 };  // each one's serial
		std::array<std::array<std::uint64_t, kGeometries>, 2> since{};              // the newest publish when it came
		std::array<bool, kGeometries> published{};                                  // by a hook that is over, since then
		std::array<std::uint64_t, 2> cleared{};                                     // the newest publish at the last clear
		std::uint64_t serials = kGeometries;
		std::size_t lookers = 0;  // hooks with the index held
		bool mainOnly = false;
		// The records with the repeats left out, and with every one sent.
		std::array<std::unique_ptr<ObjectRecords>, 2> records{ std::make_unique<ObjectRecords>(), std::make_unique<ObjectRecords>() };
		std::array<std::shared_ptr<const ObjectTable>, 2> tables;
		std::uint64_t seen = 0;
		std::map<Geometry, Values> rows;
	};
}

int main()
{
	std::uint64_t leftOut = 0;
	constexpr unsigned kRuns = 400;
	for (unsigned seed = 1; seed <= kRuns; ++seed) {
		g_case = "seed " + std::to_string(seed);
		leftOut += Game(seed).Run();
	}
	Require(leftOut / kRuns > 20, "too few repeats to tell anything");
	std::printf("ObjectRecordsTests: passed, %llu%% of the records left out\n", static_cast<unsigned long long>(leftOut / kRuns));
}
