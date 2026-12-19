#include "PoseWatch.h"

#if !defined(CS_RELEASE_PROFILE)

#include "SceneRenderer/Gpu/WriterPublish.h"
#include "Utils/Switches.h"
#include "Utils/Hash.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <map>
#include <mutex>

namespace PoseWatch
{
	namespace
	{
		constexpr std::array<const char*, 3> kBones = { "NPC Head [Head]", "NPC Pelvis [Pelv]", "NPC R Hand [RHnd]" };
		constexpr auto kPoints = static_cast<std::size_t>(Point::kCount);
		constexpr const char* kPointNames[kPoints] = { "capture", "update end" };

		std::int64_t SteadyNs() noexcept
		{
			return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
		}

		bool Same(const RE::NiTransform& a_a, const RE::NiTransform& a_b) noexcept
		{
			return std::memcmp(&a_a.rotate, &a_b.rotate, sizeof(a_a.rotate)) == 0 && std::memcmp(&a_a.translate, &a_b.translate, sizeof(a_a.translate)) == 0;
		}

		/** @brief One actor's watched bones, held so a 3D change cannot free them under the watch. Main thread. */
		struct Watched
		{
			RE::ActorHandle handle;
			RE::NiPointer<RE::NiAVObject> root;
			std::array<RE::NiPointer<RE::NiAVObject>, kBones.size()> bones{};

			struct Last
			{
				std::array<RE::NiTransform, kBones.size()> local{}, relative{};
				bool valid = false;
				std::int64_t changedNs = 0;  // the last sample whose relative pose changed
			};
			std::array<Last, kPoints> last{};

			struct Second
			{
				std::uint32_t samples = 0, localChanged = 0, worldChanged = 0;
				std::uint32_t notVisible = 0, stamped = 0;  // the animation's visibility inputs (Actor::ModifyAnimationUpdateData)
				double maxGapMs = 0.0;                      // the longest time between two samples whose relative pose changed
				double sumHeadMove = 0.0;                   // the head's relative movement, summed over the samples
			};
			std::array<Second, kPoints> second{};

			void Bind(RE::Actor* a_actor, RE::NiAVObject* a_root)
			{
				handle = a_actor ? a_actor->GetHandle() : RE::ActorHandle{};
				root.reset(a_root);
				for (std::size_t b = 0; b < kBones.size(); ++b)
					bones[b].reset(a_root ? a_root->GetObjectByName(kBones[b]) : nullptr);
				for (auto& l : last)
					l = {};
			}

			bool Bound() const { return root && bones[0]; }

			void Sample(Point a_point, std::int64_t a_now)
			{
				if (!Bound())
					return;
				auto& l = last[static_cast<std::size_t>(a_point)];
				auto& s = second[static_cast<std::size_t>(a_point)];
				const auto inverse = root->world.Invert();
				bool localChanged = false, worldChanged = false;
				std::array<RE::NiTransform, kBones.size()> local{}, relative{};
				for (std::size_t b = 0; b < kBones.size(); ++b) {
					if (!bones[b])
						continue;
					local[b] = bones[b]->local;
					relative[b] = inverse * bones[b]->world;
					localChanged |= !l.valid || !Same(local[b], l.local[b]);
					worldChanged |= !l.valid || !Same(relative[b], l.relative[b]);
				}
				++s.samples;
				if (const auto actor = handle.get()) {
					// Actor::ModifyAnimationUpdateData (AE 0x1406a3750): an actor animates as visible unless its current 3D has the
					// pre-cull's kNotVisible (flag bit 20) and its skin property's lastAccumulatedFrameCount is not this gFrameCounter.
					if (const auto* current = actor->Get3D2(); current && ((current->GetFlags().underlying() >> 20) & 1))
						++s.notVisible;
					static REL::Relocation<const std::uint32_t*> frameCounter{ REL::RelocationID(525008, 411489) };
					const auto* process = actor->GetActorRuntimeData().currentProcess;
					const auto* middleHigh = process ? process->middleHigh : nullptr;
					const auto* property = middleHigh ? *reinterpret_cast<const std::byte* const*>(reinterpret_cast<const std::byte*>(middleHigh) + 0x178) : nullptr;
					if (property && *reinterpret_cast<const std::uint32_t*>(property + 0x80) == *frameCounter)
						++s.stamped;
				}
				if (l.valid) {
					s.localChanged += localChanged ? 1 : 0;
					s.worldChanged += worldChanged ? 1 : 0;
					s.sumHeadMove += relative[0].translate.GetDistance(l.relative[0].translate);
				}
				if (worldChanged) {
					if (l.changedNs)
						s.maxGapMs = std::max(s.maxGapMs, static_cast<double>(a_now - l.changedNs) / 1e6);
					l.changedNs = a_now;
				} else if (l.changedNs) {
					s.maxGapMs = std::max(s.maxGapMs, static_cast<double>(a_now - l.changedNs) / 1e6);
				}
				l.local = local;
				l.relative = relative;
				l.valid = true;
			}

			std::string TakeLine(Point a_point)
			{
				auto& s = second[static_cast<std::size_t>(a_point)];
				auto line = fmt::format(
					"{} samples, local changed {}, world changed {}, longest unchanged {:.1f} ms, head moved {:.2f}, not visible {}, "
					"stamped {}",
					s.samples, s.localChanged, s.worldChanged, s.maxGapMs, s.sumHeadMove, s.notVisible, s.stamped);
				s = {};
				return line;
			}
		};

		/** @brief A watched actor's palette samples (DCLF's frame values), written by the sampling jobs. */
		struct PaletteWatch
		{
			std::atomic<const void*> root{ nullptr };      // the actor's 3D root, set on the main thread
			std::atomic<const void*> geometry{ nullptr };  // the first skin sampled under it
			std::atomic<std::uint64_t> hash{ 0 };
			std::atomic<std::uint32_t> samples{ 0 }, changed{ 0 };
			std::atomic<const void*> reference{ nullptr };  // the actor, the move events' key
			std::array<std::atomic<std::uint32_t>, static_cast<std::size_t>(KeyStep::kCount)> keys{};
			std::array<std::atomic<std::uint32_t>, static_cast<std::size_t>(ItemStep::kCount)> items{};

			void Watch(const void* a_root)
			{
				if (root.exchange(a_root, std::memory_order_acq_rel) != a_root)
					geometry.store(nullptr, std::memory_order_release);
			}

			std::string TakeLine()
			{
				return fmt::format("palette sampled {}, changed {}; move keys pushed {}, drained {}, mapped {}", samples.exchange(0, std::memory_order_relaxed),
						   changed.exchange(0, std::memory_order_relaxed), keys[0].exchange(0, std::memory_order_relaxed), keys[1].exchange(0, std::memory_order_relaxed),
						   keys[2].exchange(0, std::memory_order_relaxed)) +
				       fmt::format("; skinned items: due mover {}, written {}, slot taken {}, no palette {}, sampled {}",
						   items[0].exchange(0, std::memory_order_relaxed), items[1].exchange(0, std::memory_order_relaxed),
						   items[2].exchange(0, std::memory_order_relaxed), items[3].exchange(0, std::memory_order_relaxed),
						   items[4].exchange(0, std::memory_order_relaxed));
			}
		};
		std::array<PaletteWatch, 2> palettes;  // the player's, the NPC's

		/** @brief The player's newest record against its bones at each point (WriterPublish::AuditRecordLag), over a second. */
		struct LagStats
		{
			std::uint32_t samples = 0, lagging = 0, bones = 0;
			float maxDelta = 0.0f;
			std::map<std::string, std::uint32_t> worst;  // the worst bone per lagging sample

			void Add(const SceneRenderer::WriterPublish::RecordLag& a_lag)
			{
				++samples;
				bones = a_lag.bones;
				if (!a_lag.differing)
					return;
				++lagging;
				maxDelta = (std::max)(maxDelta, a_lag.maxDelta);
				++worst[a_lag.worstBone];
			}

			std::string TakeLine()
			{
				std::vector<std::pair<std::uint32_t, std::string>> top;
				for (const auto& [name, count] : worst)
					top.emplace_back(count, name);
				std::ranges::sort(top, std::greater{});
				std::string names;
				for (std::size_t i = 0; i < top.size() && i < 4; ++i)
					names += fmt::format("{}{} x{}", i ? ", " : "", top[i].second, top[i].first);
				auto line = fmt::format("record lag: {} of {} samples ({} bones), max {:.2f} units, worst bones: {}", lagging, samples, bones, maxDelta, names);
				*this = {};
				return line;
			}
		};

		// The renders' skin seams over a second (OnSkinSeams).
		struct SeamStats
		{
			std::mutex lock;
			std::uint32_t renders = 0, gapped = 0, blocks = 0, blending = 0, shared = 0;
			SkinSeams worst;

			std::string TakeLine()
			{
				std::scoped_lock guard(lock);
				auto line = fmt::format(
					"skin seams: {} renders, {} with a shared bone apart by over 0.05 units; last {} blocks ({} blending), {} shared bones; "
					"widest {:.3f} units between blocks of {} and {} rows (blending {} and {})",
					renders, gapped, blocks, blending, shared, worst.maxGap, worst.rowsA, worst.rowsB, worst.blendingA, worst.blendingB);
				renders = gapped = 0;
				worst = {};
				return line;
			}
		};
		SeamStats seams;

		struct State
		{
			std::array<LagStats, kPoints> lag;
			Watched player, npc;
			std::int64_t secondStartNs = 0;
			std::uint32_t updates = 0;
		};

		State& Get()
		{
			static State state;
			return state;
		}

		/** @brief The nearest loaded actor in high process, other than the player, within 4000 units. */
		RE::Actor* NearestNpc(const RE::PlayerCharacter* a_player)
		{
			auto* lists = RE::ProcessLists::GetSingleton();
			if (!lists)
				return nullptr;
			RE::Actor* best = nullptr;
			float bestDistance = 4000.0f;
			for (auto& handle : lists->highActorHandles) {
				auto actor = handle.get();
				if (!actor || actor.get() == a_player || !actor->Get3D(false))
					continue;
				const float distance = actor->GetPosition().GetDistance(a_player->GetPosition());
				if (distance < bestDistance) {
					bestDistance = distance;
					best = actor.get();
				}
			}
			return best;
		}

		void Rebind(State& a_state)
		{
			auto* player = RE::PlayerCharacter::GetSingleton();
			if (!player)
				return;
			auto* third = player->Get3D(false);
			if (third != a_state.player.root.get())
				a_state.player.Bind(player, third);
			palettes[0].Watch(third);
			palettes[0].reference.store(player, std::memory_order_release);
			auto npc = a_state.npc.handle.get();
			auto* npcRoot = npc ? npc->Get3D(false) : nullptr;
			if (!npc || !npcRoot || npcRoot != a_state.npc.root.get()) {
				auto* nearest = NearestNpc(player);
				a_state.npc.Bind(nearest, nearest ? nearest->Get3D(false) : nullptr);
			}
			palettes[1].Watch(a_state.npc.root.get());
			palettes[1].reference.store(a_state.npc.handle.get().get(), std::memory_order_release);
		}
	}

	bool On() noexcept
	{
		static const bool on = [] {
			if (!Switches::On("CS_POSE_WATCH"))
				return false;
			logger::info("[PoseWatch] on: each second logs how many game updates changed the player's and a nearby NPC's pose");
			return true;
		}();
		return on;
	}

	void Sample(Point a_point) noexcept
	{
		if (!On())
			return;
		auto& state = Get();
		if (auto* ui = RE::UI::GetSingleton(); ui && (ui->GameIsPaused() || ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME)))
			return;
		const auto now = SteadyNs();
		if (a_point == Point::UpdateEnd) {
			++state.updates;
			if (!state.secondStartNs)
				state.secondStartNs = now;
			if (now - state.secondStartNs >= 1'000'000'000) {
				const auto npc = state.npc.handle.get();
				for (std::size_t p = 0; p < kPoints; ++p) {
					const auto point = static_cast<Point>(p);
					if (!state.player.second[p].samples)
						continue;
					logger::info("[PoseWatch] {:.2f} s, {} updates, at {}: player: {}; NPC {:08X} {}: {}", static_cast<double>(now - state.secondStartNs) / 1e9,
						state.updates, kPointNames[p], state.player.TakeLine(point), npc ? npc->GetFormID() : 0u, npc ? npc->GetName() : "none",
						state.npc.TakeLine(point));
					logger::info("[PoseWatch] at {}: player {}", kPointNames[p], state.lag[p].TakeLine());
				}
				logger::info("[PoseWatch] {:.2f} s, {} updates, frame values: player: {}; NPC: {}", static_cast<double>(now - state.secondStartNs) / 1e9,
					state.updates, palettes[0].TakeLine(), palettes[1].TakeLine());
				logger::info("[PoseWatch] player {}", seams.TakeLine());
				logger::info("[PoseWatch] {}", SceneRenderer::WriterPublish::TakeMixedRecordLine());
				state.updates = 0;
				state.secondStartNs = now;
			}
			Rebind(state);
		}
		state.player.Sample(a_point, now);
		state.npc.Sample(a_point, now);
		if (auto* player = RE::PlayerCharacter::GetSingleton(); player && player->Get3D(false))
			state.lag[static_cast<std::size_t>(a_point)].Add(SceneRenderer::WriterPublish::AuditRecordLag(*player));
	}

	void OnPaletteSampled(const RE::BSGeometry& a_geometry, const float* a_current, std::uint32_t a_rows) noexcept
	{
		if (!On() || !a_current)
			return;
		const auto* skin = a_geometry.GetGeometryRuntimeData().skinInstance.get();
		if (!skin)
			return;
		for (auto& watch : palettes) {
			const void* root = watch.root.load(std::memory_order_acquire);
			if (!root)
				continue;
			bool under = false;
			std::uint32_t depth = 0;
			for (const RE::NiAVObject* at = &a_geometry; at && depth < 16 && !under; at = at->parent, ++depth)
				under = at == root;
			if (!under)
				continue;
			const void* expected = nullptr;
			if (!watch.geometry.compare_exchange_strong(expected, &a_geometry, std::memory_order_acq_rel) && expected != &a_geometry)
				return;
			const auto hash = Util::Fnv1a{}.Bytes(a_current, std::size_t(a_rows) * 16).Value();
			watch.samples.fetch_add(1, std::memory_order_relaxed);
			if (watch.hash.exchange(hash, std::memory_order_relaxed) != hash)
				watch.changed.fetch_add(1, std::memory_order_relaxed);
			return;
		}
	}

	void OnSkinSeams(const SkinSeams& a_seams) noexcept
	{
		if (!On())
			return;
		std::scoped_lock guard(seams.lock);
		++seams.renders;
		seams.gapped += a_seams.maxGap > 0.05f ? 1 : 0;
		seams.blocks = a_seams.blocks;
		seams.blending = a_seams.blending;
		seams.shared = a_seams.shared;
		if (a_seams.maxGap > seams.worst.maxGap)
			seams.worst = a_seams;
	}

	void OnMoveKey(const void* a_key, KeyStep a_step) noexcept
	{
		if (!On() || !a_key)
			return;
		for (auto& watch : palettes)
			if (watch.reference.load(std::memory_order_acquire) == a_key)
				watch.keys[static_cast<std::size_t>(a_step)].fetch_add(1, std::memory_order_relaxed);
	}

	void OnItem(const RE::NiAVObject* a_geometry, ItemStep a_step) noexcept
	{
		if (!On() || !a_geometry)
			return;
		for (auto& watch : palettes) {
			const void* root = watch.root.load(std::memory_order_acquire);
			std::uint32_t depth = 0;
			for (const RE::NiAVObject* at = a_geometry; root && at && depth < 16; at = at->parent, ++depth)
				if (at == root) {
					watch.items[static_cast<std::size_t>(a_step)].fetch_add(1, std::memory_order_relaxed);
					return;
				}
		}
	}
}

#endif
