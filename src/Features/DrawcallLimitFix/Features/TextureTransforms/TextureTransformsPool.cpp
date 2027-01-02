// The frame row set of the materials' texture transforms and frame variables. The game half reads the installed list's slots at each ticket's
// frame start: the texcoord records written since, and all frame variables, because plugins store an effect's colour into its material where
// no hook sees it. Each upload builds the rows of its own payload's list, never the newest one's: a repeated render keeps its ticket's
// payload while later tickets may install others, and a slot can hold another material there.

#include "Features/DrawcallLimitFix/Features/TextureTransforms/TextureTransforms.h"
#include "Features/DrawcallLimitFix/Features/Water/Scene/WaterScene.h"
#include "Features/DrawcallLimitFix/Integrations/LinearLighting/LinearLighting.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "RenderGraph/Fatal.h"
#include "SceneRenderer/Extensions/FrameRowSets.h"
#include "SceneRenderer/Extensions/MaterialPorts.h"
#include "SceneRenderer/Gpu/Blend/Kernels.h"
#include "SceneRenderer/Gpu/FrameValues.h"
#include "SceneRenderer/Gpu/TexcoordWrites.h"
#include "SceneRenderer/Runtime/KeptState.h"
#include "SceneRenderer/Scene/Model/Tables.h"
#include "SceneRenderer/Shading/FrameGlobals.h"
#include "Simulation/Publication.h"
#include "Simulation/Step.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/PresentationClock.h"
#include "Snapshot/Publication.h"
#include "Utils/SoleOwner.h"
#include "Utils/Switches.h"
#include "Utils/Zones.h"

#include <ORGModuleServices/Async/PublishedValue.h>
#include <algorithm>
#include <array>
#include <bit>
#include <cstring>

namespace DCLF::Features::TextureTransforms
{
	namespace
	{
		// The render thread's. The game half reads it through gameList.
		std::shared_ptr<const MaterialFrameList> installed;
		org::async::PublishedValue<const MaterialFrameList> gameList;
		Api::FrameRowSetId rowSet;

		/** @brief The game half's read of one list. */
		struct Values
		{
			std::shared_ptr<const MaterialFrameList> list;  // never null in one that is published
			std::vector<MaterialFrameRow> rows;             // by material slot
			std::uint64_t read = 0;                         // the frame start that filled it, since a Values is reused
			double time = 0.0;                              // PresentationClock::LaneTime of the values' write, 0 unknown

			/** @brief Whether the row is a_list's slot's. The slot may have held another material. */
			bool Has(const MaterialFrameList& a_list, std::size_t a_slot) const
			{
				return a_slot < list->slots.size() && list->slots[a_slot] == a_list.slots[a_slot];
			}
		};

		org::async::PublishedValue<const Values> published;
		/** @brief The last three. The newest is last and never null. The values step once a lane step, so a render lerps them, as the rows. */
		struct Reads
		{
			std::array<std::shared_ptr<const Values>, 3> reads;
		};
		org::async::PublishedValue<const Reads> publishedReads;
		// Game half: earlier reads, reused once nothing else holds them.
		std::array<std::shared_ptr<Values>, 6> spares;
		// A component that changed more than this in one step (a scroll's loop back, a switched value) draws the newest.
		constexpr float kTransformJump = 0.25f;
		std::uint64_t reads = 0;

		/** @brief The upload jobs', which run one at a time in frame order. */
		struct Built
		{
			KeptWholeArray<MaterialFrameRow> rows;
			std::shared_ptr<const MaterialFrameList> list;
			std::vector<std::uint32_t> wraps;        // list's four masks a value: texcoord offsets and scrolls repeat every whole unit
			std::vector<std::uint64_t> changed;      // a bit per value
			std::vector<MaterialFrameRow> from, to;  // a pair with slots one read lacks
		};
		Built built;

		/** @brief The kept values hold while all of it holds. Game half. */
		struct LastRead
		{
			std::shared_ptr<const MaterialFrameList> list;  // held, so a new list is never taken for a freed one
			const void* space = nullptr;
			std::size_t buffer = ~std::size_t{ 0 };
			std::uint64_t step = 0;
			std::shared_ptr<const Values> values;
		};
		LastRead lastRead;
		TexcoordFollower<MaterialFrameList, RE::BSShaderMaterial> follower;
		std::uint64_t checkEvery = 0;  // CS_DCLF_VALUE_CHECK, set at install: compares the kept texcoords at every so many reads

		/** @brief Game half: the publication the render installed holds the material. a_space is null while Linear Lighting is off. */
		std::array<float, 4> ReadVariable(const Api::MaterialFrameVariable& a_variable, const MaterialFrameList::Slot& a_slot,
			const Integrations::LinearLighting::WorkingSpace* a_space)
		{
			const auto* bytes = reinterpret_cast<const std::byte*>(a_slot.material);
			return a_variable.Value(
				a_slot.pass,
				[&](std::uint16_t a_offset) {
					float value;
					std::memcpy(&value, bytes + a_offset, sizeof(value));
					return value;
				},
				[&](float* a_rgb) {
					if (a_space)
						Integrations::LinearLighting::ToWorking(*a_space, a_rgb);
				});
		}

		/** @brief Calls a_take(slot, index in its row, value) for every frame variable of the list until it returns false. Returns whether none did. */
		template <class Take>
		bool ReadVariables(const MaterialFrameList& a_list, const Integrations::LinearLighting::WorkingSpace* a_space, const Take& a_take)
		{
			for (const std::uint32_t s : a_list.variables) {
				const auto& slot = a_list.slots[s];
				const auto variables = Extensions::FrameVariablesOf(slot.kind);
				for (std::size_t i = 0; i < variables.size(); ++i)
					if (((slot.reads >> (1 + i)) & 1) && !a_take(s, 1 + i, ReadVariable(variables[i], slot, a_space)))
						return false;
			}
			return true;
		}

		/** @brief Game half. By bits, since a plugin may store a NaN. */
		bool VariablesKept(const Values& a_values, const Integrations::LinearLighting::WorkingSpace* a_space)
		{
			return ReadVariables(*a_values.list, a_space, [&](std::uint32_t a_slot, std::size_t a_index, const std::array<float, 4>& a_value) {
				return std::memcmp(&a_values.rows[a_slot][a_index], a_value.data(), sizeof(a_value)) == 0;
			});
		}

		void CheckKept(const Values& a_values, std::uint32_t a_buffer, std::uint64_t a_flips)
		{
			const auto& records = TexcoordWrites::Records();
			const auto& slots = a_values.list->slots;
			std::uint64_t checked = 0, stale = 0;
			std::size_t firstStale = 0;
			for (std::size_t s = 0; s < slots.size(); ++s) {
				std::array<float, 4> found{};
				if (!slots[s].Texcoord() || !records.AtForCheck(SceneRenderer::TexcoordRecords::Follower::MainRows, slots[s].material, a_buffer, a_flips, found))
					continue;
				++checked;
				if (std::memcmp(found.data(), a_values.rows[s][0].data(), sizeof(found)) != 0 && stale++ == 0)
					firstStale = s;
			}
			static std::uint64_t reports = 0;
			if (stale && reports++ < 60) {
				const auto& kept = a_values.rows[firstStale][0];
				logger::error("[DCLF] value check: {} of {} kept texcoord values are not their records', first material {:p}: kept {} {} {} {}", stale, checked,
					static_cast<const void*>(slots[firstStale].material), kept[0], kept[1], kept[2], kept[3]);
			}
			static bool logged = false;
			if (checked && !std::exchange(logged, true))
				logger::info("[DCLF] value check: comparing the kept texcoord values, {} at the first check", checked);
		}

		/** @brief Game half. */
		void FrameStart(const Api::FrameRowSetFrameStart& a_start)
		{
			DCLF_ZONE("CS.DCLF.FV.FrameStart.TextureTransforms");
			const auto list = gameList.Load();
			if (!list)
				return;
			// Main::Update flips the TexcoordOffset buffer, and the controllers write the other one.
			const std::size_t buffer = a_start.globals ? a_start.globals->material.vanilla.textureTransformBuffer & 1u : 0u;
			const auto* space = Integrations::LinearLighting::LiveWorkingSpace();
			// The writers run in the simulation lane's step, so the last values are kept between two steps. A plugin can write a material at any
			// time, and in a paused game no step follows. So a written record is read at once, and no hook sees a write of a variable, so a paused
			// game compares them all.
			const auto& snapshot = Snapshot::Building();
			const bool stepFollows = snapshot && snapshot->gameRan;
			LastRead now{ list, space, buffer, Simulation::TextureFlips(), nullptr };
			if (now.list == lastRead.list && now.space == lastRead.space && now.buffer == lastRead.buffer && now.step == lastRead.step &&
				lastRead.values && !follower.Written(TexcoordWrites::Records()) && (stepFollows || VariablesKept(*lastRead.values, space)))
				return;
			std::shared_ptr<Values> values;
			for (auto& spare : spares) {
				if (!spare)
					spare = std::make_shared<Values>();
				if (Util::SoleOwner(spare)) {
					values = spare;
					break;
				}
			}
			if (!values)
				values = std::make_shared<Values>();
			values->list = list;
			values->read = ++reads;
			const std::uint64_t flips = a_start.globals ? a_start.globals->material.vanilla.textureFlips : 0u;
			static const std::vector<MaterialFrameRow> none;
			const std::size_t read = follower.Read(*list, lastRead.list.get(), lastRead.values ? lastRead.values->rows : none, values->rows,
				TexcoordWrites::Records(), static_cast<std::uint32_t>(buffer), flips);
			if (read == follower.kMissing)
				::RenderGraph::Fatal("Drawcall Limit Fix", fmt::format("no texcoord record for material {:p}, which the installed list names", static_cast<const void*>(follower.missing)));
			ReadVariables(*list, space, [&](std::uint32_t a_slot, std::size_t a_index, const std::array<float, 4>& a_value) {
				values->rows[a_slot][a_index] = a_value;
				return true;
			});
			if (checkEvery && values->read % checkEvery == 0)
				CheckKept(*values, static_cast<std::uint32_t>(buffer), flips);
			if (const auto& building = Snapshot::Building(); building && building->sim)
				values->time = Snapshot::PresentationClock::LaneTime(*building->sim);
			std::shared_ptr<const Values> made(std::move(values));
			lastRead = std::move(now);
			lastRead.values = made;
			if (const auto& building = Snapshot::Building(); building && building->motionInterp) {
				auto ring = std::make_shared<Reads>();
				// A read in the newest one's lane step replaces it: a pair needs two steps' values.
				if (const auto last = publishedReads.Load())
					ring->reads = last->reads[2] && last->reads[2]->time >= made->time ? last->reads : Reads{ { last->reads[1], last->reads[2], nullptr } }.reads;
				ring->reads[2] = made;
				publishedReads.Publish(std::shared_ptr<const Reads>(std::move(ring)));
			} else if (publishedReads.Load())
				// Without Motion Interpolation no reads are kept, so turning it back on starts from fresh pairs.
				publishedReads.Publish(nullptr);
			published.Publish(std::move(made));
		}

		struct KickInput
		{
			std::shared_ptr<const MaterialFrameList> list;  // null without a scene's buffers
			Snapshot::PresentationClock::Frame present;
		};

		/** @brief Render thread. */
		Api::FrameValueInput Kick(const Api::FrameRowSetKick&)
		{
			DCLF_ZONE("CS.DCLF.FV.Kick.TextureTransforms");
			auto input = std::make_shared<KickInput>();
			// The frame's versions are adopted before Kick, so the upload sees the same ones. A scene's set has room for the list of its payload.
			if (const std::uint64_t rows = FrameValues::Get().RowSetRows(rowSet); rows && installed) {
				if (installed->slots.size() > rows)
					::RenderGraph::Fatal("Drawcall Limit Fix", fmt::format("the scene's materials need {} frame rows, and its buffer holds {}", installed->slots.size(), rows));
				input->list = installed;
			}
			// The render's presentation clocks begin at the frame camera's take.
			(void)Snapshot::FrameCamera::View();
			input->present = Snapshot::PresentationClock::Current();
			return { std::shared_ptr<const void>(std::move(input)) };
		}

		/** @brief from is null when the render draws the newest. */
		struct Pair
		{
			const Values* from = nullptr;
			const Values* to = nullptr;
			float alpha = 1.0f;
		};

		// The pair whose start is at or before the presentation time.
		Pair PairAround(const Reads& a_ring, double a_present)
		{
			const auto& r = a_ring.reads;
			const auto before = [&](std::size_t a_read) { return r[a_read] && r[a_read]->time > 0.0 && r[a_read]->time < r[a_read + 1]->time; };
			if (!before(1))
				return {};
			std::array<double, 3> times{};
			const std::size_t oldest = before(0) ? 0 : 1;
			for (std::size_t k = oldest; k < times.size(); ++k)
				times[k] = r[k]->time;
			const std::size_t first = oldest + Snapshot::PairStart(times.data() + oldest, times.size() - oldest, a_present);
			return { r[first].get(), r[first + 1].get(), Snapshot::PairAlpha(a_present, times[first], times[first + 1]) };
		}

		/** @brief A slot that reads no frame variable keeps its old masks, because its variables are zero. */
		void TakeWraps(const std::shared_ptr<const MaterialFrameList>& a_list)
		{
			constexpr std::size_t kRowMasks = std::tuple_size_v<MaterialFrameRow> * 4;
			for (std::size_t at = built.wraps.size(); at < a_list->slots.size() * kRowMasks; at += kRowMasks) {
				built.wraps.resize(at + kRowMasks, 0u);
				built.wraps[at] = built.wraps[at + 1] = ~0u;
			}
			if (built.list == a_list)
				return;
			for (const std::uint32_t s : a_list->variables) {
				const auto variables = Extensions::FrameVariablesOf(a_list->slots[s].kind);
				for (std::size_t i = 0; i < variables.size(); ++i)
					std::fill_n(built.wraps.data() + s * kRowMasks + (1 + i) * 4, 4, variables[i].wraps ? ~0u : 0u);
			}
			built.list = a_list;
		}

		/** @brief a_from and a_to into the kept rows, blended at a_alpha, and marks the rows that changed. */
		void BlendRows(const MaterialFrameRow* a_from, const MaterialFrameRow* a_to, float a_alpha, std::size_t a_slots, std::uint64_t& a_changed)
		{
			constexpr std::size_t kRowValues = std::tuple_size_v<MaterialFrameRow>;
			static_assert(64 % kRowValues == 0);
			const std::size_t values = a_slots * kRowValues;
			built.changed.resize((values + 63) / 64);
			// A scroll's loop back by whole units is no jump: it lerps by the step left over.
			::SceneRenderer::Blend::Active().transforms({ .a = a_from->front().data(), .b = a_to->front().data(), .wraps = built.wraps.data(), .alpha = a_alpha, .jump = kTransformJump, .entries = static_cast<std::uint32_t>(values), .values = built.rows.Mutable().front().front().data(), .changed = built.changed.data() });
			for (std::size_t w = 0; w < built.changed.size(); ++w)
				for (std::uint64_t left = built.changed[w]; left;) {
					const std::size_t row = std::size_t(std::countr_zero(left)) / kRowValues;
					built.rows.Mark(w * (64 / kRowValues) + row);
					++a_changed;
					left &= ~(((std::uint64_t{ 1 } << kRowValues) - 1) << (row * kRowValues));
				}
		}

		/** @brief Reads no engine memory. */
		void Sample(Api::FrameRowSetProducer& a_producer)
		{
			DCLF_ZONE("CS.DCLF.FrameValues.TextureTransforms");
			a_producer.BeginBuild(built.rows);
			const auto* input = a_producer.Input<KickInput>();
			const auto list = input ? input->list : nullptr;
			const std::size_t count = list ? list->slots.size() : 0;
			if (const std::size_t kept = built.rows.Size(); kept < count) {
				built.rows.Mutable().resize(count, MaterialFrameRow{});
				built.rows.MarkRange(kept, count - kept);
			}
			std::uint64_t changed = 0, unread = 0;
			if (count) {
				TakeWraps(list);
				// The newest read is the ring's, so the pair and the newest are of one publish.
				const auto ring = input->present.active ? publishedReads.Load() : nullptr;
				const auto newest = ring ? ring->reads[2] : published.Load();
				const auto pair = ring ? PairAround(*ring, input->present.present[static_cast<std::size_t>(Snapshot::PresentationClock::Clock::Lane)]) : Pair{};
				const auto ofList = [&](const Values* a_read) { return a_read && a_read->list == list; };
				if (pair.from ? ofList(pair.from) && ofList(pair.to) : ofList(newest.get())) {
					const auto& from = pair.from ? *pair.from : *newest;
					const auto& to = pair.from ? *pair.to : *newest;
					BlendRows(from.rows.data(), to.rows.data(), pair.alpha, count, changed);
				} else {
					// A slot missing from one of the pair draws the newest. One that no frame start read yet draws what its record had.
					built.from.resize(count);
					built.to.resize(count);
					for (std::size_t s = 0; s < count; ++s) {
						const bool paired = pair.from && pair.from->Has(*list, s) && pair.to->Has(*list, s);
						const bool found = paired || (newest && newest->Has(*list, s));
						built.from[s] = paired ? pair.from->rows[s] : found ? newest->rows[s] :
						                                                      list->first[s];
						built.to[s] = paired ? pair.to->rows[s] : built.from[s];
						unread += !found;
					}
					BlendRows(built.from.data(), built.to.data(), pair.alpha, count, changed);
				}
			}
			CountPoolLine(count, changed, unread);
		}
	}

	void RegisterRows(Api::InstallContext& a_context)
	{
		checkEvery = Switches::Number("CS_DCLF_VALUE_CHECK");
		rowSet = a_context.RegisterFrameRowSet({ .name = "texture-transforms",
			.stride = sizeof(MaterialFrameRow),
			.perRender = true,
			.frameStart = &FrameStart,
			.kick = &Kick,
			.sample = &Sample,
			.send = [](Api::FrameRowSetProducer& a_producer) { a_producer.Send(built.rows); },
			.require = [](const Api::FrameRowSetRequirements& a_requirements) -> std::uint64_t { return a_requirements.tables.materials.size(); },
			.textureRegister = kMaterialFrameRegister });
	}

	std::uint32_t RowsIndex()
	{
		return Extensions::FrameRowSetIndex(rowSet);
	}

	// Before Kick. Render thread.
	void InstallList(std::shared_ptr<const void> a_list)
	{
		auto list = std::static_pointer_cast<const MaterialFrameList>(std::move(a_list));
		gameList.Publish(list);
		installed = std::move(list);
	}
}
