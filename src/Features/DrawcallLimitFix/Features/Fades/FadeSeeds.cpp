// A seed is a root's node as it was at the start of the frame, for FadeStateCS and the builds.

#include "Features/DrawcallLimitFix/Features/Fades/FadeRoots.h"
#include "Features/DrawcallLimitFix/Features/Fades/FadeScene.h"
#include "Features/DrawcallLimitFix/Features/Fades/FadeState.h"
#include "Features/DrawcallLimitFix/Features/Fades/FadesInternal.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/EngineAccess/Lifetime.h"
#include "SceneRenderer/Extensions/FrameRowSets.h"
#include "SceneRenderer/Gpu/FrameValues.h"
#include "SceneRenderer/Runtime/KeptState.h"
#include "SceneRenderer/Scene/FrameView/FrameView.h"
#include "SceneRenderer/Shading/FrameGlobals.h"
#include "Utils/Zones.h"

#include <utility>

namespace DCLF::Features::Fades
{
	namespace
	{
		struct Seed
		{
			std::uint32_t row = 0;
			FadeRootStatic root;
		};

		/** @brief The seeds since the last kick, in request order. */
		struct SeedInput
		{
			std::vector<Seed> values;
			std::uint32_t rows = 0;
		};

		Api::FrameRowSetId fadeSeedsPool;

		// Game half. idleSeeds saves an allocation in frames without seeds.
		std::vector<Seed> unsentSeeds;
		std::uint32_t seedRows = 0;
		std::shared_ptr<const SeedInput> idleSeeds;

		// Producer only, one at a time in frame order.
		KeptWholeArray<FadeRootStatic> fadeSeeds;

		/** @brief Game half, before this frame's culls and fade updates write the nodes. */
		void FadeSeedsFrameStart(const Api::FrameRowSetFrameStart& a_start)
		{
			RecheckPlayerFades();
			auto seeds = Scene::FrameView::Get().TakeComponentSeeds(Scene::FadeRootComponentId());
			// A seed is drawn before FadeStateCS steps it, so it takes the engine's first OnVisible: a node last visible more than a frame ago
			// goes straight to 1 or 0, and a tree or plant takes its first step. A fade of 0 would hide it when its LOD is already gone.
			const FadeFrame frame = seeds.empty() ? FadeFrame{} : FadeState::FrameNow();
			FrameGlobals::Scope globals(a_start.globals);  // for StaticOf's LOD scale
			for (auto& seed : seeds) {
				if (!seed.node)
					continue;
				// ReferenceOf gives none for a detached node, which can outlive its reference.
				if (const auto* reference = SceneRenderer::Engine::Lifetime::ReferenceOf(*seed.node); reference && reference->IsActor())
					RecheckFadeAmount(seed.node.get());
				NoteFadeSeeded(seed.node.get(), seed.generation);
				auto root = FadeState::StaticOf(*seed.node);
				root.generation = seed.generation;
				const auto& centre = seed.node->worldBound.center;
				const float c[3] = { centre.x, centre.y, centre.z };
				FadeState::FirstUpdate(root.initial, root, c, frame);
				unsentSeeds.push_back({ seed.row, root });
				seedRows = std::max(seedRows, seed.row + 1);
			}
		}

		Api::FrameValueInput FadeSeedsKick(const Api::FrameRowSetKick&)
		{
			DCLF_ZONE("CS.DCLF.FV.Kick.FadeSeeds");
			if (unsentSeeds.empty() && idleSeeds && idleSeeds->rows == seedRows)
				return { idleSeeds };
			auto input = std::make_shared<SeedInput>();
			input->values = std::exchange(unsentSeeds, {});
			input->rows = seedRows;
			if (input->values.empty())
				idleSeeds = input;
			return { std::move(input) };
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
			if (!input)
				return;
			// The kick's row count covers every seed it sends.
			for (const auto& seed : input->values) {
				out[seed.row] = seed.root;
				fadeSeeds.Mark(seed.row);
			}
		}

		void FadeSeedsSend(Api::FrameRowSetProducer& a_producer)
		{
			a_producer.Send(fadeSeeds);
		}
	}

	void RegisterSeeds(Api::InstallContext& a_context)
	{
		fadeSeedsPool = a_context.RegisterFrameRowSet({ .name = "fade-seeds", .stride = sizeof(FadeRootStatic), .frameStart = &FadeSeedsFrameStart, .kick = &FadeSeedsKick, .sample = &FadeSeedsSample, .send = &FadeSeedsSend, .require = [](const Api::FrameRowSetRequirements& a_requirements) -> std::uint64_t { return 2ull * Extensions::RootListOf(a_requirements.tables).Size(); } });
	}

	std::uint32_t SeedsIndex()
	{
		return FrameValues::Get().RowSetIndex(fadeSeedsPool);
	}

	const std::vector<FadeRootStatic>& ProducerSeeds()
	{
		return fadeSeeds.Get();
	}
}
