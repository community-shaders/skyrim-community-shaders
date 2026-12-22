// Fade seeds, the "fade-seeds" frame row set. A seed is a root's node as it was at the start of the frame.
// The render thread copies the node's bytes, and the producer turns the copy into a row. FadeStateCS and the builds read the rows.

#include "Features/DrawcallLimitFix/Features/Fades/FadeScene.h"
#include "SceneRenderer/EngineAccess/Lifetime.h"
#include "SceneRenderer/EngineAccess/LiveReads.h"
#include "Utils/Zones.h"
#include "Features/DrawcallLimitFix/Features/Fades/FadesInternal.h"
#include "Features/DrawcallLimitFix/Features/Fades/FadeRoots.h"
#include "Features/DrawcallLimitFix/Features/Fades/FadeState.h"
#include "SceneRenderer/EngineAccess/EngineReleases.h"
#include "SceneRenderer/Extensions/FrameRowSets.h"
#include "SceneRenderer/Gpu/FrameValues.h"
#include "SceneRenderer/Runtime/KeptState.h"
#include "SceneRenderer/Scene/FrameView/FrameView.h"
#include "SceneRenderer/Shading/FrameGlobals.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <cstring>
#include <utility>

namespace DCLF::Features::Fades
{
	namespace
	{
		/**
		 * @brief A copy of the node's bytes taken before the frame's culls change it, with what the copy can't answer: whether its tree
		 * LOD switch, a child it points at, selects past child 0. The producer reads only the copy.
		 */
		struct SeedCopy
		{
			alignas(16) std::array<std::byte, FadeState::kMaxNodeBytes> bytes{};
			std::shared_ptr<const FrameGlobals> globals;  // for StaticOf's LOD scale
			std::uint32_t row = 0, generation = 0;
			bool treeLod = false;
			// The node's fade and flags after its first OnVisible (FadeState::FirstUpdate), when it changes them.
			bool updated = false;
			float fade = 0.0f;
			std::uint32_t flags = 0;
			std::uint32_t verdict = 0;  // whether that OnVisible drew it: a node at fadeAmount 0 fades in unseen
		};

		/** @brief Copies taken since the last kick, in request order. */
		struct SeedInput
		{
			std::vector<SeedCopy> values;
			std::uint32_t rows = 0;
		};

		Api::FrameRowSetId fadeSeedsPool;

		// Game half. idleSeeds is reused while nothing is new, to avoid an allocation every frame.
		std::vector<SeedCopy> unsentSeeds;
		std::uint32_t seedRows = 0;
		std::shared_ptr<const SeedInput> idleSeeds;

		// Producer only, one at a time in frame order.
		KeptWholeArray<FadeRootStatic> fadeSeeds;

		// For the diagnostic capture.
		std::atomic<std::size_t> unsentSeedCount{ 0 };

		/**
		 * Game half, before this frame's culls update the nodes. FadeStateCS's first update is this frame's. The fade state's write
		 * point: the main thread's culls and fade updates write it, and none runs now, so the held nodes are read here.
		 */
		void FadeSeedsFrameStart(const Api::FrameRowSetFrameStart& a_start)
		{
			const SceneRenderer::Engine::LiveReads::HookScope hook;
			auto seeds = Scene::FrameView::Get().TakeComponentSeeds(Scene::FadeRootComponentId());
			// A seed is drawn before FadeStateCS has stepped its generation, so it takes what the engine's OnVisible does before the
			// node's first draw: a node last visible more than a frame ago goes straight to 1 or 0 by its fade value, and a tree or plant
			// takes its first step. A fade of 0 would hide it for that render, when its LOD is already gone. FadeStateCS's first update,
			// drawn by the next render, continues from the seed.
			const FadeFrame frame = seeds.empty() ? FadeFrame{} : FadeState::FrameNow();
			for (auto& seed : seeds) {
				if (!seed.node)
					continue;
				// A detached node can outlive its reference: ReferenceOf gives it only while the node is attached.
				if (const auto* reference = SceneRenderer::Engine::Lifetime::ReferenceOf(*seed.node); reference && reference->IsActor())
					RecheckFadeAmount(seed.node.get());
				NoteFadeSeeded(seed.node.get(), seed.generation);
				auto& copy = unsentSeeds.emplace_back();
				std::memcpy(copy.bytes.data(), static_cast<const void*>(seed.node.get()), FadeState::NodeBytes(FadeState::PlanOf(*seed.node)));
				copy.treeLod = FadeState::TreeLodSelected(*seed.node);
				{
					FadeNodeState state = FadeState::ReadNode(*seed.node);
					const FadeRootStatic root = FadeState::StaticOf(*seed.node, copy.treeLod);
					const auto& centre = seed.node->worldBound.center;
					const float c[3] = { centre.x, centre.y, centre.z };
					if (FadeState::FirstUpdate(state, root, c, frame)) {
						copy.updated = true;
						copy.fade = state.currentFade;
						copy.flags = state.flags;
					}
					copy.verdict = state.verdict;
				}
				copy.globals = a_start.globals;
				copy.row = seed.row;
				copy.generation = seed.generation;
				seedRows = std::max(seedRows, seed.row + 1);
			}
			unsentSeedCount.store(unsentSeeds.size(), std::memory_order_relaxed);
		}

		Api::FrameValueInput FadeSeedsKick(const Api::FrameRowSetKick&)
		{
			DCLF_ZONE("CS.DCLF.FV.Kick.FadeSeeds");
			if (!unsentSeeds.empty()) {
				auto input = std::make_shared<SeedInput>();
				input->values = std::exchange(unsentSeeds, {});
				unsentSeedCount.store(0, std::memory_order_relaxed);
				input->rows = seedRows;
				return { std::move(input) };
			}
			if (!idleSeeds || idleSeeds->rows != seedRows) {
				auto input = std::make_shared<SeedInput>();
				input->rows = seedRows;
				idleSeeds = std::move(input);
			}
			return { idleSeeds };
		}

		void FadeSeedsSample(Api::FrameRowSetProducer& a_producer)
		{
			DCLF_ZONE("CS.DCLF.FrameValues.FadeSeeds");
			a_producer.BeginBuild(fadeSeeds);
			auto& out = fadeSeeds.Mutable();
			const auto* input = a_producer.Input<SeedInput>();
			const std::uint32_t rows = input ? input->rows : 0u;
			if (out.size() < rows) {
				const std::size_t first = out.size();
				out.resize(rows, FadeRootStatic{});
				fadeSeeds.MarkRange(first, rows - first);
			}
			std::uint64_t seeded = 0;
			if (input)
				for (const auto& copy : input->values) {
					FrameGlobals::Scope scope(copy.globals);
					FadeRootStatic row = FadeState::StaticOf(*reinterpret_cast<const RE::NiAVObject*>(copy.bytes.data()), copy.treeLod);
					row.generation = copy.generation;
					if (copy.updated) {
						row.initial.currentFade = copy.fade;
						row.initial.flags = copy.flags;
					}
					row.initial.verdict = copy.verdict;
					if (copy.row < out.size()) {
						out[copy.row] = row;
						fadeSeeds.Mark(copy.row);
						++seeded;
					}
				}
			a_producer.NoteSeeded(seeded);
		}

		void FadeSeedsSend(Api::FrameRowSetProducer& a_producer)
		{
			a_producer.Send(fadeSeeds);
		}
	}

	void RegisterSeeds(Api::InstallContext& a_context)
	{
		// Two seed rows per listed root: a seed's row is 2 * root + odd.
		fadeSeedsPool = a_context.RegisterFrameRowSet({ .name = "fade-seeds", .stride = sizeof(FadeRootStatic), .frameStart = &FadeSeedsFrameStart,
			.kick = &FadeSeedsKick, .sample = &FadeSeedsSample, .send = &FadeSeedsSend,
			.require = [](const Api::FrameRowSetRequirements& a_requirements) -> std::uint64_t { return 2ull * Extensions::RootListOf(a_requirements.tables).Size(); } });
	}

	std::uint32_t SeedsIndex()
	{
		return FrameValues::Get().RowSetIndex(fadeSeedsPool);
	}

	const std::vector<FadeRootStatic>& ProducerSeeds()
	{
		return fadeSeeds.Get();
	}

	SeedCounts PeekSeedCounts()
	{
		return { unsentSeedCount.load(std::memory_order_relaxed) };
	}
}
