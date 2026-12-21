// The texture transforms' frame row set. The game half reads every installed entry's texcoord records and frame variables at
// each ticket's frame start. Each render's upload builds its rows from those values for the list its own payload installed, and sends
// the rows that moved. A second pool is the render's copy of the animated rows, written only by the GPU.
// The rows follow the render's list, never the newest: a repeated render keeps its ticket's payload while later tickets may install
// newer ones, and the draws point into the copy by their payload's animated slots.

#include "Features/DrawcallLimitFix/Features/TextureTransforms/TextureTransformsPool.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "RenderGraph/Fatal.h"
#include "SceneRenderer/Gpu/Blend/Kernels.h"
#include "SceneRenderer/Gpu/FrameValues.h"
#include "SceneRenderer/Gpu/Pipelines/DrawPipelines.h"
#include "SceneRenderer/Gpu/WriterPublish.h"
#include "SceneRenderer/Runtime/KeptState.h"
#include "SceneRenderer/Shading/FrameGlobals.h"
#include "Simulation/Publication.h"
#include "Simulation/Step.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/PresentationClock.h"
#include "Snapshot/Publication.h"
#include "StallProbe.h"
#include "Utils/Zones.h"

#include <ankerl/unordered_dense.h>

#include <ORGModuleServices/Async/PublishedValue.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstring>
#include <functional>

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
		/** @brief The game half's read of one list: values[i] is entry i's. A render of another list joins the two by key (Join). */
		struct Values
		{
			std::shared_ptr<const TextureTransformList> list;
			std::vector<std::array<float, 4>> values;
			std::uint64_t read = 0;  // the frame start that filled it: a reused Values is a new read
			double time = 0.0;       // the lane step's time (PresentationClock::LaneTime) the values were written in, 0 unknown
		};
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

		constexpr std::uint32_t kNoValue = ~0u;
		/** @brief Where each entry of a render's list is in a read's list, by key. Upload jobs. */
		struct Join
		{
			std::shared_ptr<const TextureTransformList> of, in;  // held, so a new list is never taken for a freed one
			std::vector<std::uint32_t> at;                       // by entry of of: its place in in, or kNoValue
			std::uint32_t missing = 0;

			void Make(std::shared_ptr<const TextureTransformList> a_of, std::shared_ptr<const TextureTransformList> a_in)
			{
				of = std::move(a_of);
				in = std::move(a_in);
				missing = 0;
				const auto& entries = of->entries;
				const auto& read = in->entries;
				at.resize(entries.size());
				// One list follows the other with a few entries put in or taken out, so an entry is mostly right after the last one's
				// place. The lookup is made when one is not.
				ankerl::unordered_dense::map<ValueKey, std::uint32_t, ValueKeyHash> index;
				std::size_t next = 0;
				for (std::size_t i = 0; i < entries.size(); ++i) {
					const auto key = KeyOf(entries[i]);
					if (next >= read.size() || KeyOf(read[next]) != key) {
						if (index.empty()) {
							index.reserve(read.size());
							for (std::size_t k = 0; k < read.size(); ++k)
								index.try_emplace(KeyOf(read[k]), static_cast<std::uint32_t>(k));
						}
						const auto it = index.find(key);
						if (it == index.end()) {
							at[i] = kNoValue;
							++missing;
							continue;
						}
						next = it->second;
					}
					at[i] = static_cast<std::uint32_t>(next++);
				}
			}
		};
		/** @brief A read's values in the order of a render's list, as the blend kernel takes them. Upload jobs. */
		struct Lined
		{
			std::uint64_t read = 0;
			std::uint64_t used = 0;  // the last use, by linedUses
			Join join;
			std::vector<std::array<float, 4>> values;
		};
		/** @brief A read lined up with a render's list. */
		struct LinedView
		{
			const std::array<float, 4>* values = nullptr;
			const Join* join = nullptr;  // set when entries are missing from the read

			bool Has(std::size_t a_entry) const { return values && (!join || join->at[a_entry] != kNoValue); }
		};
		// A render takes at most three reads. The least recently used place makes room, which is never one the render already took.
		std::array<Lined, 4> lined;
		std::uint64_t linedUses = 0;

		LinedView LineUp(const Values* a_read, const std::shared_ptr<const TextureTransformList>& a_list)
		{
			if (!a_read || !a_read->list)
				return {};
			if (a_read->list == a_list)
				return { a_read->values.data() };
			auto it = std::ranges::find_if(lined, [&](const Lined& a_lined) { return a_lined.read == a_read->read && a_lined.join.of == a_list; });
			if (it == lined.end()) {
				it = std::ranges::min_element(lined, {}, &Lined::used);
				if (it->join.of != a_list || it->join.in != a_read->list) {
					const auto same = std::ranges::find_if(lined, [&](const Lined& a_lined) { return a_lined.join.of == a_list && a_lined.join.in == a_read->list; });
					if (same != lined.end())
						it->join = same->join;
					else
						it->join.Make(a_list, a_read->list);
				}
				it->read = a_read->read;
				it->values.resize(a_list->entries.size());
				for (std::size_t i = 0; i < it->values.size(); ++i)
					it->values[i] = it->join.at[i] != kNoValue ? a_read->values[it->join.at[i]] : std::array<float, 4>{};
			}
			it->used = ++linedUses;
			return { it->values.data(), it->join.missing ? &it->join : nullptr };
		}

		/** @brief The rows as last built. Upload jobs. */
		struct Built
		{
			std::shared_ptr<const TextureTransformList> list;
			std::vector<std::array<float, 4>> values;    // each entry's drawn values, as its row's
			std::vector<std::uint32_t> wraps;            // four masks an entry: a texcoord offset (components 0 and 1) repeats every whole unit
			std::vector<std::uint64_t> changed;          // a bit per entry
			std::vector<std::array<float, 4>> from, to;  // a pair with entries one read lacks
			std::uint32_t unread = 0;
		};
		Built built;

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

		/** @brief The reads a render draws between. from is null when it draws the newest. */
		struct Pair
		{
			const Values* from = nullptr;
			const Values* to = nullptr;
			float alpha = 1.0f;
		};

		// Natively, the pair of reads around the lane clock's presentation time (the rows' rule: the pair whose start is at or before
		// it). A read of another list than the render's is lined up with it (LineUp).
		Pair PairAround(const Reads* a_ring, const std::shared_ptr<const Values>& a_values, const KickInput* a_input)
		{
			using Clock = Snapshot::PresentationClock::Clock;
			if (!a_ring || !a_values || a_values->time <= 0.0 || a_ring->reads[2] != a_values)
				return {};
			const auto& r = a_ring->reads;
			const auto usable = [&](const std::shared_ptr<const Values>& a_read, const Values& a_next) {
				return a_read && a_read->list && a_read->time > 0.0 && a_read->time < a_next.time;
			};
			if (!usable(r[1], *a_values))
				return {};
			// The usable reads oldest first, then the shared pair rule (Snapshot/Presented.h).
			std::array<const Values*, 3> samples{};
			std::array<double, 3> times{};
			std::size_t n = 0;
			if (usable(r[0], *r[1]))
				samples[n++] = r[0].get();
			samples[n++] = r[1].get();
			samples[n++] = a_values.get();
			for (std::size_t k = 0; k < n; ++k)
				times[k] = samples[k]->time;
			const double present = a_input->present.present[static_cast<std::size_t>(Clock::Lane)];
			const std::size_t first = Snapshot::PairStart(times.data(), n, present);
			return { samples[first], samples[first + 1], Snapshot::PairAlpha(present, times[first], times[first + 1]) };
		}

		/** @brief Starts the built rows over for a new list, from what its rows hold. */
		void Relist(const std::shared_ptr<const TextureTransformList>& a_list, const std::vector<TextureTransformRow>& a_rows)
		{
			const std::size_t count = a_list ? a_list->entries.size() : 0;
			built.list = a_list;
			built.values.resize(count);
			built.wraps.assign(count * 4, 0u);
			built.changed.resize((count + 63) / 64);
			for (std::size_t i = 0; i < count; ++i) {
				std::memcpy(built.values[i].data(), a_rows[i + 1].values, sizeof(a_rows[i + 1].values));
				if (!a_list->entries[i].components)
					built.wraps[i * 4] = built.wraps[i * 4 + 1] = ~0u;
			}
		}

		/** @brief Writes and marks the rows whose values the blend changed. The rows' places and masks move only with the list, or with what no read has. */
		void PutRows(const TextureTransformList& a_list, const LinedView& a_newest, bool a_relisted, std::uint32_t a_unread, std::vector<TextureTransformRow>& a_rows,
			std::uint64_t& a_changed, std::uint64_t& a_variablesChanged)
		{
			for (std::size_t w = 0; w < built.changed.size(); ++w)
				for (std::uint64_t left = built.changed[w]; left; left &= left - 1) {
					const std::size_t i = w * 64 + static_cast<std::size_t>(std::countr_zero(left));
					std::memcpy(a_rows[i + 1].values, built.values[i].data(), sizeof(a_rows[i + 1].values));
					transforms.Mark(i + 1);
					++a_changed;
					a_variablesChanged += a_list.entries[i].components ? 1u : 0u;
				}
			if (a_relisted || a_unread || built.unread)
				for (std::size_t i = 0; i < a_list.entries.size(); ++i) {
					const auto& entry = a_list.entries[i];
					auto& row = a_rows[i + 1];
					const std::uint32_t mask = a_newest.Has(i) ? entry.mask : 0u;
					if (row.rowOffset == entry.rowOffset && row.mask == mask)
						continue;
					row.rowOffset = entry.rowOffset;
					row.mask = mask;
					transforms.Mark(i + 1);
					a_changed += built.changed[i / 64] >> (i % 64) & 1 ? 0u : 1u;
				}
			built.unread = a_unread;
		}

		/** @brief The stall probe's watched entry: the first texcoord entry seen scrolling, by material. a_a is null without a pair. */
		void Watch(const KickInput& a_input, const TextureTransformList& a_list, const std::array<float, 4>* a_a, const std::array<float, 4>* a_b, const Pair& a_pair, const LinedView& a_newest, const Values* a_values, std::uint32_t a_jumps, std::uint32_t a_lerps)
		{
			static std::uintptr_t watched = 0;
			static std::size_t place = 0;
			const auto keyOf = [&](std::size_t a_entry) { return reinterpret_cast<std::uintptr_t>(a_list.entries[a_entry].material); };
			const auto jumped = [&](std::size_t a_entry) {
				bool jump = false;
				for (std::size_t c = 0; c < 4; ++c) {
					const float step = a_b[a_entry][c] - a_a[a_entry][c];
					jump = jump || std::abs(c < 2 ? step - std::round(step) : step) > kTransformJump;
				}
				return jump;
			};
			const auto& entries = a_list.entries;
			if (!watched && a_a) {
				for (place = 0; place < entries.size(); ++place)
					if (!entries[place].components && (a_a[place][0] != a_b[place][0] || a_a[place][1] != a_b[place][1]) && !jumped(place)) {
						watched = keyOf(place);
						break;
					}
			} else if (watched && (place >= entries.size() || entries[place].components || keyOf(place) != watched)) {
				for (place = 0; place < entries.size() && (entries[place].components || keyOf(place) != watched);)
					++place;
				// A watched entry the list no longer names gives the watch up.
				if (place == entries.size())
					watched = 0;
			}
			if (!watched || !a_newest.Has(place))
				return;
			const auto& drawn = built.values[place];
			const auto& newest = a_newest.values[place];
			StallProbe::TextureWatch watch{ .ns = StallProbe::ClockNs(),
				.present = a_input.present.present[static_cast<std::size_t>(Snapshot::PresentationClock::Clock::Lane)],
				.newestTime = a_values->time,
				.u = drawn[0],
				.v = drawn[1],
				.newestU = newest[0],
				.newestV = newest[1],
				.key = watched,
				.jumps = a_jumps,
				.lerps = a_lerps };
			if (a_a) {
				watch.fromTime = a_pair.from->time;
				watch.toTime = a_pair.to->time;
				watch.alpha = a_pair.alpha;
				watch.blend = true;
				watch.jump = jumped(place);
			}
			StallProbe::OnTextureWatch(watch);
		}

		/** @brief The render's upload: its list's rows from the game half's newest values. Reads no engine memory. */
		void Sample(Api::FrameRowSetProducer& a_producer)
		{
			DCLF_ZONE("CS.DCLF.FrameValues.TextureTransforms");
			a_producer.BeginBuild(transforms);
			auto& out = transforms.Mutable();
			const auto* input = a_producer.Input<KickInput>();
			const auto list = input && input->fits ? input->list : nullptr;
			const bool relisted = built.list != list;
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
			for (std::size_t k = 0; k < animated && relisted; ++k) {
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
			const auto pair = PairAround(ring.get(), values, input);
			if (relisted)
				Relist(list, out);
			std::uint64_t changed = 0, lerped = 0, variablesChanged = 0;
			std::uint32_t unread = 0, jumps = 0;
			if (count) {
				const auto newest = LineUp(values.get(), list);
				const auto first = LineUp(pair.from, list), second = LineUp(pair.to, list);
				const std::array<float, 4>*a = pair.from ? first.values : newest.values, *b = pair.from ? second.values : newest.values;
				lerped = pair.from ? count : 0;
				if (!newest.values || newest.join || first.join || second.join) {
					// An entry one of the pair's reads lacks draws the newest. One no frame start read yet (a list newer than the last one's) keeps
					// the values it has, and patches nothing.
					built.from.resize(count);
					built.to.resize(count);
					for (std::size_t i = 0; i < count; ++i) {
						const bool found = newest.Has(i), paired = found && pair.from && first.Has(i) && second.Has(i);
						built.from[i] = paired ? a[i] : found ? newest.values[i] :
						                                        built.values[i];
						built.to[i] = paired ? b[i] : built.from[i];
						unread += !found;
						lerped -= pair.from && !paired;
					}
					a = built.from.data();
					b = built.to.data();
				}
				// A scroll's loop back by whole units is no jump: it lerps by the step left over. A frame variable's components have no such period.
				jumps = ::SceneRenderer::Blend::Active().transforms({ .a = a->data(), .b = b->data(), .wraps = built.wraps.data(), .alpha = pair.alpha, .jump = kTransformJump, .entries = static_cast<std::uint32_t>(count), .values = built.values.front().data(), .changed = built.changed.data() });
				lerped -= jumps;
				PutRows(*list, newest, relisted, unread, out, changed, variablesChanged);
				if (StallProbe::On())
					Watch(*input, *list, pair.from ? a : nullptr, b, pair, newest, values.get(), jumps, static_cast<std::uint32_t>(lerped));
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
