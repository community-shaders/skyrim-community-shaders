// The texture transforms' frame row set. The game half reads every installed entry's texcoord records and frame variables at
// each ticket's frame start. Each render's upload builds its rows from those values for the list its own payload installed, and sends
// the rows that moved. A second pool is the render's copy of the animated rows, written only by the GPU.
// The rows follow the render's list, never the newest: a repeated render keeps its ticket's payload while later tickets may install
// newer ones, and the draws point into the copy by their payload's animated slots.

#include "Features/DrawcallLimitFix/Features/TextureTransforms/TextureTransformsPool.h"
#include "SceneRenderer/Gpu/FrameValues.h"
#include "SceneRenderer/Gpu/Pipelines/DrawPipelines.h"
#include "SceneRenderer/Gpu/WriterPublish.h"
#include "SceneRenderer/Runtime/KeptState.h"
#include "SceneRenderer/Shading/FrameGlobals.h"
#include "Utils/Zones.h"
#include "RenderGraph/Fatal.h"
#include "Simulation/Publication.h"
#include "Simulation/Step.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/PresentationClock.h"
#include "Snapshot/Publication.h"
#include "StallProbe.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <ankerl/unordered_dense.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <functional>
#include <ORGModuleServices/Async/PublishedValue.h>

namespace DCLF::Features::TextureTransforms
{
	namespace
	{
		// The render thread's installed list. The game half reads it through gameList.
		std::shared_ptr<const TextureTransformList> installed;
		org::async::PublishedValue<const TextureTransformList> gameList;
		Api::FrameRowSetId pool;
		Api::FrameRowSetId copyPool;
		bool copyAvailable = false;
		// The animated rows the kicked frame's copy holds: its list's, which TextureTransformsCS copies. The version can be larger.
		std::uint64_t copyRows = 0;
		// Render thread: the installed list's rows in each pool, posted to the revisions. The list is built after its set seals, so
		// the set grows for it a revision later; until then the frame's versions may be too small for it (ListFits).
		std::uint32_t TransformRows(const TextureTransformList* a_list)
		{
			return static_cast<std::uint32_t>((a_list ? a_list->entries.size() + a_list->animatedSlots.size() : 0u) + 1u);
		}
		std::uint32_t AnimatedRows(const TextureTransformList* a_list) { return static_cast<std::uint32_t>(a_list ? a_list->animatedSlots.size() : 0u); }
		/**
		 * @brief Whether a_list fits versions of a_rows and a_copyRows rows. TextureTransformsCS trusts the header's counts and the draws
		 * the animated rows' count, so a list that does not fit patches nothing: the draws read their installed rows until the set grows.
		 */
		bool ListFits(const TextureTransformList* a_list, std::uint64_t a_rows, std::uint64_t a_copyRows)
		{
			return TransformRows(a_list) <= a_rows && AnimatedRows(a_list) <= a_copyRows;
		}

		/** @brief An entry's read: its material and which values it reads. */
		struct ValueKey
		{
			const RE::BSShaderMaterial* material = nullptr;
			const Api::MaterialFrameComponent* components = nullptr;
			bool workingColour = false;
			bool operator==(const ValueKey&) const = default;
		};
		struct ValueKeyHash
		{
			std::size_t operator()(const ValueKey& a_key) const
			{
				const std::size_t material = std::hash<const void*>{}(a_key.material);
				const std::size_t components = std::hash<const void*>{}(a_key.components);
				return material ^ (components * 31u) ^ (a_key.workingColour ? 0x9e3779b9u : 0u);
			}
		};
		/**
		 * @brief The game half's read of one list: values[i] is entry i's. A render whose list is this one indexes it directly; a render
		 * of another list looks its entries up by key (byKey, built once, by the upload jobs).
		 */
		struct Values
		{
			std::shared_ptr<const TextureTransformList> list;
			std::vector<std::array<float, 4>> values;
			std::uint64_t read = 0;  // the frame start that filled it: a reused Values is a new read
			double time = 0.0;       // the lane step's time (PresentationClock::LaneTime) the values were written in, 0 unknown
		};
		// The key lookup over one Values, for a render whose list differs from the game half's newest. A flat map: a node map's
		// allocations would cost most of the time.
		using ValueIndex = ankerl::unordered_dense::map<ValueKey, std::uint32_t, ValueKeyHash>;

		ValueKey KeyOf(const TextureTransformList::Entry& a_entry) { return { a_entry.material, a_entry.components, a_entry.workingColour }; }

		// The game half's last reads. The upload jobs read the newest.
		org::async::PublishedValue<const Values> published;
		/**
		 * @brief The last three reads, newest last, for the presentation blend: the values
		 * step once a lane step, so natively a render draws them lerped to the lane clock's presentation time, as the rows.
		 */
		struct Reads
		{
			std::array<std::shared_ptr<const Values>, 3> reads;
		};
		org::async::PublishedValue<const Reads> publishedReads;
		// Game half: the reads it filled before, reused once nothing else holds them (no allocation per lane step).
		std::array<std::shared_ptr<Values>, 6> spares;
		// A component that changed more than this in one step (a scroll's loop back, a switched value) draws the newest.
		constexpr float kTransformJump = 0.25f;
		std::uint64_t reads = 0;

		// The upload jobs run one at a time in frame order.
		KeptWholeArray<TextureTransformRow> transforms;

		// The blend pair's key lookups, by pair place (0 from, 1 to), each over one read of another list than the newest's. Upload jobs.
		struct PairIndex
		{
			std::uint64_t read = 0;
			ValueIndex index;
		};
		std::array<PairIndex, 2> pairIndexes;

		/**
		* @brief Entry a_newestAt of a_newest (key a_key) in a_read, a blend pair's read: the same place when both are of one list, else
		* found by key. Null when a_read has no such entry (it came into the list since). Upload jobs.
		*/
		const std::array<float, 4>* PairValue(const Values& a_read, std::size_t a_place, const Values& a_newest, std::size_t a_newestAt, const ValueKey& a_key)
		{
			if (a_read.list == a_newest.list)
				return a_newestAt < a_read.values.size() ? &a_read.values[a_newestAt] : nullptr;
			auto& [read, index] = pairIndexes[a_place];
			if (read != a_read.read) {
				index.clear();
				index.reserve(a_read.values.size());
				for (std::size_t i = 0; i < a_read.values.size() && i < a_read.list->entries.size(); ++i)
					index.try_emplace(KeyOf(a_read.list->entries[i]), static_cast<std::uint32_t>(i));
				read = a_read.read;
			}
			const auto it = index.find(a_key);
			return it != index.end() ? &a_read.values[it->second] : nullptr;
		}

		/** @brief What the last frame start read with: kept values hold while all of it holds. Game half. */
		struct LastRead
		{
			std::shared_ptr<const TextureTransformList> list;  // held, so a new list is never taken for a freed one
			const void* space = nullptr;
			std::size_t buffer = ~std::size_t{ 0 };
			std::uint64_t step = 0;
		};
		LastRead lastRead;

		/** @brief Game half, at each ticket's frame start: the values of every entry the installed list names. */
		void FrameStart(const Api::FrameRowSetFrameStart& a_start)
		{
			DCLF_ZONE("CS.DCLF.FV.FrameStart.TextureTransforms");
			const auto list = gameList.Load();
			if (!list)
				return;
			// Main::Update flips the TexcoordOffset buffer and the controllers write the other one. The frame variables are read as the
			// frame start finds them.
			const std::size_t buffer = a_start.globals ? a_start.globals->material.vanilla.textureTransformBuffer & 1u : 0u;
			const auto* space = Integrations::LinearLighting::LiveWorkingSpace();
			TextureTransformStats::frameStarts.fetch_add(1, std::memory_order_relaxed);
			// The controllers and the frame variables' writers run in the simulation lane's step, and the buffer flips once a step when it
			// is decoupled: between two steps every entry reads the same, so the last values are kept.
			LastRead now{ list, space, buffer, Simulation::TextureFlips() };
			if (now.list == lastRead.list && now.space == lastRead.space && now.buffer == lastRead.buffer && now.step == lastRead.step &&
				published.Load()) {
				TextureTransformStats::frameStartsKept.fetch_add(1, std::memory_order_relaxed);
				return;
			}
			lastRead = std::move(now);
			TextureTransformStats::entriesRead.fetch_add(list->entries.size(), std::memory_order_relaxed);
			std::shared_ptr<Values> values;
			for (auto& spare : spares) {
				if (!spare)
					spare = std::make_shared<Values>();
				if (spare.use_count() == 1) {
					values = spare;
					break;
				}
			}
			if (!values)
				values = std::make_shared<Values>();
			values->list = list;
			values->read = ++reads;
			values->values.resize(list->entries.size());
			// TexcoordOffset comes from the material's records, taken at the flip count captured with the buffer.
			const std::uint64_t flips = a_start.globals ? a_start.globals->material.vanilla.textureFlips : 0u;
			for (std::size_t i = 0; i < list->entries.size(); ++i) {
				const auto& entry = list->entries[i];
				if (!entry.components) {
					if (!WriterPublish::TexcoordsAt(entry.material, static_cast<std::uint32_t>(buffer), flips, values->values[i]))
						::RenderGraph::Fatal("Drawcall Limit Fix", fmt::format("no texcoord record for material {:p}, which the installed list names", static_cast<const void*>(entry.material)));
					continue;
				}
				float read[4];
				ReadVariable(entry, space, read);
				values->values[i] = { read[0], read[1], read[2], read[3] };
			}
			if (const auto& building = Snapshot::Building(); building && building->sim)
				values->time = Snapshot::PresentationClock::LaneTime(*building->sim);
			std::shared_ptr<const Values> made(std::move(values));
			if (const auto& building = Snapshot::Building(); building && building->motionInterp) {
				auto ring = std::make_shared<Reads>();
				// A read in the same lane step as the newest (a new list or working space, no new values) replaces it: a pair needs two
				// steps' values.
				if (const auto last = publishedReads.Load())
					ring->reads = last->reads[2] && last->reads[2]->time >= made->time ? last->reads : Reads{ { last->reads[1], last->reads[2], nullptr } }.reads;
				ring->reads[2] = made;
				publishedReads.Publish(std::shared_ptr<const Reads>(std::move(ring)));
			} else if (publishedReads.Load())
				// Motion Interpolation off: no reads are kept, so turning it back on starts from fresh pairs.
				publishedReads.Publish(nullptr);
			published.Publish(std::move(made));
		}

		/** @brief A render's kick: its list, and natively its presentation values. */
		struct KickInput
		{
			std::shared_ptr<const TextureTransformList> list;
			Snapshot::PresentationClock::Frame present;
			bool blend = false;
			bool fits = false;  // ListFits for the frame's versions
		};

		/** @brief Render thread, with each upload: the list the render's payload installed. */
		Api::FrameValueInput Kick(const Api::FrameRowSetKick&)
		{
			DCLF_ZONE("CS.DCLF.FV.Kick.TextureTransforms");
			auto input = std::make_shared<KickInput>();
			input->list = installed;
			// The frame's versions are adopted before Kick, so the upload's sample sees the same ones.
			input->fits = ListFits(installed.get(), FrameValues::Get().RowSetRows(pool), FrameValues::Get().RowSetRows(copyPool));
			// The render's presentation clocks begin at the frame camera's take.
			if (Snapshot::PresentationClock::Available()) {
				(void)Snapshot::FrameCamera::View();
				input->present = Snapshot::PresentationClock::Current();
				input->blend = input->present.active;
			}
			return { std::shared_ptr<const void>(std::move(input)) };
		}

		// Nothing is sampled or sent. TextureTransformsCS writes every row the render's draws point at before any of them reads it.
		Api::FrameValueInput KickCopy(const Api::FrameRowSetKick&)
		{
			copyRows = ListFits(installed.get(), FrameValues::Get().RowSetRows(pool), FrameValues::Get().RowSetRows(copyPool)) ? AnimatedRows(installed.get()) : 0u;
			return { installed };
		}

		/** @brief The render's upload: its list's rows from the game half's newest values. Reads no engine memory. */
		void Sample(Api::FrameRowSetProducer& a_producer)
		{
			DCLF_ZONE("CS.DCLF.FrameValues.TextureTransforms");
			a_producer.BeginBuild(transforms);
			auto& out = transforms.Mutable();
			const auto* input = a_producer.Input<KickInput>();
			const auto* list = input && input->fits ? input->list.get() : nullptr;
			const std::size_t count = list ? list->entries.size() : 0;
			const std::size_t animated = list ? list->animatedSlots.size() : 0;
			if (out.size() < count + animated + 1) {
				const std::size_t first = out.size();
				out.resize(count + animated + 1, TextureTransformRow{});
				transforms.MarkRange(first, count + animated + 1 - first);
			}
			if (out[0].rowOffset != count || out[0].mask != animated) {
				out[0] = TextureTransformRow{};
				out[0].rowOffset = static_cast<std::uint32_t>(count);
				out[0].mask = static_cast<std::uint32_t>(animated);
				transforms.Mark(0);
			}
			for (std::size_t k = 0; k < animated; ++k) {
				const std::uint32_t slot = list->animatedSlots[k];
				TextureTransformRow next{};
				next.rowOffset = slot == ~0u ? ~0u : slot * kMaterialRowBytes;
				if (std::memcmp(&next, &out[count + 1 + k], sizeof(next)) != 0) {
					out[count + 1 + k] = next;
					transforms.Mark(count + 1 + k);
				}
			}
			// Natively the newest read is the reads' ring's, so the pair and the newest are of one publish.
			const auto ring = input && input->blend ? publishedReads.Load() : nullptr;
			const auto values = ring && ring->reads[2] ? ring->reads[2] : published.Load();
			// Natively, the pair of reads around the lane clock's presentation time (the rows' rule: the pair whose start is at or before
			// it). A read of another list than the newest's finds its entries by key (PairValue).
			const Values* from = nullptr;
			const Values* to = nullptr;
			float alpha = 1.0f;
			if (ring && values && values->time > 0.0)
				if (ring->reads[2] == values) {
					using Clock = Snapshot::PresentationClock::Clock;
					const auto& r = ring->reads;
					const auto usable = [&](const std::shared_ptr<const Values>& a_read, const Values& a_next) {
						return a_read && a_read->list && a_read->time > 0.0 && a_read->time < a_next.time;
					};
					const double present = input->present.present[static_cast<std::size_t>(Clock::Lane)];
					if (usable(r[1], *values)) {
						// The usable reads oldest first, then the shared pair rule (Snapshot/Presented.h).
						std::array<const Values*, 3> samples{};
						std::array<double, 3> times{};
						std::size_t n = 0;
						if (usable(r[0], *r[1]))
							samples[n++] = r[0].get();
						samples[n++] = r[1].get();
						samples[n++] = values.get();
						for (std::size_t k = 0; k < n; ++k)
							times[k] = samples[k]->time;
						const std::size_t first = Snapshot::PairStart(times.data(), n, present);
						from = samples[first];
						to = samples[first + 1];
						alpha = Snapshot::PairAlpha(present, from->time, to->time);
					}
				}
			// The same list as the game half's read: entry i is values[i]. Another list: by key, through an index built once per read.
			const bool sameList = values && values->list.get() == list;
			static std::uint64_t indexed = 0;
			static ValueIndex index;
			if (values && !sameList && indexed != values->read) {
				index.clear();
				index.reserve(values->values.size());
				for (std::size_t i = 0; i < values->values.size(); ++i)
					index.try_emplace(KeyOf(values->list->entries[i]), static_cast<std::uint32_t>(i));
				indexed = values->read;
			}
			std::uint64_t changed = 0, unread = 0, variablesChanged = 0, lerped = 0;
			// The stall probe's watched entry: the first texcoord entry seen scrolling, by material.
			static std::uintptr_t watched = 0;
			const bool probe = StallProbe::On();
			StallProbe::TextureWatch watch;
			std::uint32_t jumps = 0;
			for (std::size_t i = 0; i < count; ++i) {
				const auto& entry = list->entries[i];
				auto& row = out[i + 1];
				TextureTransformRow next = row;
				next.rowOffset = entry.rowOffset;
				next.mask = entry.mask;
				const std::array<float, 4>* found = nullptr;
				if (sameList)
					found = &values->values[i];
				else if (values)
					if (const auto it = index.find(KeyOf(entry)); it != index.end())
						found = &values->values[it->second];
				const std::array<float, 4>* pairFrom = nullptr;
				const std::array<float, 4>* pairTo = nullptr;
				if (found && from) {
					const std::size_t k = static_cast<std::size_t>(found - values->values.data());
					const auto key = KeyOf(values->list->entries[k]);
					pairFrom = PairValue(*from, 0, *values, k, key);
					pairTo = PairValue(*to, 1, *values, k, key);
				}
				if (pairFrom && pairTo) {
					const auto& a = *pairFrom;
					const auto& b = *pairTo;
					// A texcoord offset (components 0 and 1) repeats every whole unit, so a scroll's loop back by whole units is no jump:
					// it lerps by the step left over. A frame variable's components have no such period.
					float step[4];
					bool jump = false;
					for (std::size_t c = 0; c < 4; ++c) {
						step[c] = b[c] - a[c];
						if (!entry.components && c < 2)
							step[c] -= std::round(step[c]);
						jump = jump || std::abs(step[c]) > kTransformJump;
					}
					for (std::size_t c = 0; c < 4; ++c)
						next.values[c] = jump ? b[c] : a[c] + step[c] * alpha;
					lerped += jump ? 0u : 1u;
					jumps += jump ? 1u : 0u;
					if (probe && !entry.components) {
						const auto key = reinterpret_cast<std::uintptr_t>(entry.material);
						if (!watched && !jump && (a[0] != b[0] || a[1] != b[1]))
							watched = key;
						if (key == watched)
							watch = StallProbe::TextureWatch{ .ns = StallProbe::ClockNs(), .present = input->present.present[static_cast<std::size_t>(Snapshot::PresentationClock::Clock::Lane)],
								.fromTime = from->time, .toTime = to->time, .newestTime = values->time, .alpha = alpha, .u = next.values[0], .v = next.values[1],
								.newestU = (*found)[0], .newestV = (*found)[1], .blend = true, .jump = jump, .key = key };
					}
				} else if (found) {
					std::memcpy(next.values, found->data(), sizeof(next.values));
					if (probe && watched && reinterpret_cast<std::uintptr_t>(entry.material) == watched && !entry.components)
						watch = StallProbe::TextureWatch{ .ns = StallProbe::ClockNs(), .present = input ? input->present.present[static_cast<std::size_t>(Snapshot::PresentationClock::Clock::Lane)] : 0.0,
							.newestTime = values->time, .u = next.values[0], .v = next.values[1], .newestU = (*found)[0], .newestV = (*found)[1], .key = watched };
				} else {
					// Not read yet (a list newer than the game half's last frame start): the row keeps the installed values.
					++unread;
					next.mask = 0;
				}
				if (std::memcmp(&next, &row, sizeof(row)) != 0) {
					row = next;
					transforms.Mark(i + 1);
					++changed;
					variablesChanged += entry.components ? 1u : 0u;
				}
			}
			// A watched entry the list no longer names gives the watch up.
			if (probe && !watch.key)
				watched = 0;
			if (probe && watch.key) {
				watch.jumps = jumps;
				watch.lerps = static_cast<std::uint32_t>(lerped);
				StallProbe::OnTextureWatch(watch);
			}
			CountPoolLine(count, changed, unread, list ? list->variables : 0u, variablesChanged);
			Snapshot::PresentationClock::NoteHeld(Snapshot::PresentationClock::Held::TextureTransforms, lerped);
		}

		void Send(Api::FrameRowSetProducer& a_producer)
		{
			a_producer.Send(transforms);
		}
	}

	void RegisterPool(Api::InstallContext& a_context)
	{
		pool = a_context.RegisterFrameRowSet({ .name = "texture-transforms",
			.stride = sizeof(TextureTransformRow),
			.perRender = true,
			.frameStart = &FrameStart,
			.kick = &Kick,
			.sample = &Sample,
			.send = &Send,
			.require = [](const Api::FrameRowSetRequirements& a_requirements) -> std::uint64_t { return a_requirements.posted; },
			.postRows = [] { return TransformRows(installed.get()); } });
		copyPool = a_context.RegisterFrameRowSet({ .name = "animated-material-rows",
			.stride = kMaterialRowBytes,
			.perRender = true,
			.gpuWritten = true,
			.kick = &KickCopy,
			.require = [](const Api::FrameRowSetRequirements& a_requirements) -> std::uint64_t { return a_requirements.posted; },
			.postRows = [] { return AnimatedRows(installed.get()); } });
	}

	// Installs the main material rows that carry TexcoordOffset, before Kick. Render thread.
	void InstallList(std::shared_ptr<const void> a_list)
	{
		auto list = std::static_pointer_cast<const TextureTransformList>(std::move(a_list));
		if (list) {
			TextureTransformStats::adopted.fetch_add(1, std::memory_order_relaxed);
			TextureTransformStats::adoptedEntries.fetch_add(list->entries.size(), std::memory_order_relaxed);
		} else {
			TextureTransformStats::adoptedNone.fetch_add(1, std::memory_order_relaxed);
		}
		gameList.Publish(list);
		installed = std::move(list);
	}

	std::uint32_t RowsIndex()
	{
		return Extensions::FrameRowSetIndex(pool);
	}

	Api::FrameRows AnimatedRowsAddress()
	{
		// Without a producer the frame has neither backing, so the pass stores nothing and the draws read the installed rows.
		if (!copyAvailable || !RowsIndex())
			return {};
		const auto& values = FrameValues::Get();
		// The rows TextureTransformsCS writes this frame (none when the list does not fit). Rows past them hold no copy.
		const std::uint64_t rows = std::min(copyRows, values.RowSetRows(copyPool));
		return { values.RowSetAddress(copyPool), values.RowSetRef(copyPool), static_cast<std::uint32_t>(rows) };
	}

	Api::FrameRowSetId CopyPool()
	{
		return copyPool;
	}

	void SetCopyAvailable(bool a_available)
	{
		copyAvailable = a_available;
	}
}
