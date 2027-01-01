// The water batches at the driver's water points in RenderWorld. Render thread. Each batch takes DCLF's claimed draws for the anchor's pass
// first (Indirect::ReachBatch), then computes the shapes DCLF does not draw. A shape that cannot be computed is left out, as is a batch
// whose own inputs cannot be read. The reason is logged once.

#include "EnginePorts/Textures/GpuTextures.h"
#include "Features/DrawcallLimitFix/Features/Water/Draw/WaterDraw.h"
#include "Features/DrawcallLimitFix/Features/Water/Water.h"
#include "Features/DrawcallLimitFix/Features/Water/WaterNative.h"
#include "RenderGraph/Native/WorldPass.h"
#include "SceneRenderer/EngineAccess/Family/DrawHelpers.h"
#include "Utils/Zones.h"

#include "Deferred.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "Globals.h"
#include "RenderGraph/FrameAnchors.h"
#include "Utils/Logging.h"

#include <algorithm>
#include <format>

namespace DCLF::Features::Water
{
	namespace
	{
		static_assert(sizeof(Deferred::DirectionalShadowLightData) == Family::LitHeaders::kDirectionalShadowBytes, "t98's record");

		const char* NameOf(View a_view) { return a_view == View::Mask ? "mask" : "surface"; }

		Family::RefusalLog& Refusals()
		{
			static Family::RefusalLog log("[DCLF] water: a batch is not drawn");
			return log;
		}

		bool ReadInputs(View a_view, Run& a_run, std::uint32_t& a_depthFormat)
		{
			constexpr auto main = RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN;
			a_depthFormat = Family::DepthFormat(main);
			if (!a_depthFormat) {
				Refusals().Report("the main depth has no format");
				return false;
			}

			if (!HeadersRead(a_view)) {
				std::ranges::transform(Family::LitHeaders::kKinds, a_run.headerIndices.begin(), [](auto a_kind) { return GpuTextures::Get().NullIndex(a_kind); });
				return true;
			}
			const auto read = WaterDraws::Clients().Reader(a_view);
			if (!Family::ResolveHeaders(Family::LitHeaders::kRegisters, Family::LitHeaders::kKinds, a_run.headerIndices, read, Refusals(),
					std::format("a {} batch", NameOf(a_view))))
				return false;
			std::string why;
			if (!Integrations::PhysicalSky::ResolveLatchedHandles(a_run.physSky, a_run.owners, read, why, false, true)) {
				Refusals().Report(std::format("a {} batch", NameOf(a_view)), why);
				return false;
			}
			return true;
		}

		/** @brief Submits a batch's computed draws and its claimed water as one run, unless there is nothing to draw. */
		void SubmitDraws(Run& a_shape, std::vector<Draw>&& a_draws, Family::Owners&& a_owners, ClaimedWater&& a_claimed)
		{
			for (auto& owner : a_owners)
				a_shape.owners.push_back(std::move(owner));
			if (a_draws.empty() && !a_claimed) {
				WaterDraws::Clients().Keep(std::move(a_shape.owners));
				return;
			}
			auto run = std::make_shared<Run>();
			run->view = a_shape.view;
			run->draws = std::move(a_draws);
			run->headerIndices = a_shape.headerIndices;
			run->physSky = a_shape.physSky;
			run->owners = std::move(a_shape.owners);
			run->claimed = std::move(a_claimed);
			WaterDraws::Clients().Submit(std::move(run));
		}

		/** @brief An engine batch: RenderBatches' technique range and its geometry group, or -1. */
		struct Batch
		{
			View view = View::Surface;
			std::uint32_t first = 0, last = 0;
			std::int32_t group = -1;
		};

		/** @brief a_claims: the batch may hold DCLF's claimed water. Geometry group 10, just before the surface, never does. */
		void BatchPoint(const Batch& a_batch, bool a_claims)
		{
			const auto view = a_batch.view;
			ClaimedWater claimed;
			Family::Owners claimedOwners;
			if (a_claims)
				Indirect::ReachBatch(view, claimed, claimedOwners);
			const ::RenderGraph::Engine::Native::WorldPass::Scope world(
				view == View::Mask ? ::RenderGraph::Engine::Native::WorldPass::Point::WaterMask : ::RenderGraph::Engine::Native::WorldPass::Point::WaterSurface);
			Native::BatchInputs inputs{ .view = view, .first = a_batch.first, .last = a_batch.last, .group = a_batch.group };
			if (!claimed && !Native::SceneHasPasses(inputs))
				return;
			Run run;
			run.view = view;
			run.owners = std::move(claimedOwners);
			if (!WaterDraws::Clients().CanTake(view)) {
				WaterDraws::Clients().Keep(std::move(run.owners));
				return;
			}
			std::vector<Draw> draws;
			Family::Owners owners;
			// Claimed water reads none of these inputs, so a missing one only costs the draws computed here.
			if (Native::SceneHasPasses(inputs) && ReadInputs(view, run, inputs.depthFormat)) {
				inputs.directionalShadow = &Deferred::Sun().light;
				inputs.physSky = run.physSky;
				std::string why;
				if (const auto built = Native::BuildScene(inputs, draws, owners, why); built != Family::PassResult::Drawn) {
					Refusals().Report(built, std::format("a {} batch's water", NameOf(view)), why);
					draws.clear();
				}
			}
			SubmitDraws(run, std::move(draws), std::move(owners), std::move(claimed));
		}
	}

	void NativeMaskBatch()
	{
		// The pre-resolve's RenderBatches of the Stencil technique (SE 99938 +0x4A6, AE 106583 +0x492).
		BatchPoint({ View::Mask, 0x5c00006d, 0x5c000070 }, true);
	}

	void NativeSurfaceBatch()
	{
		// Geometry group 10 first (SE 99939 +0x126 and +0x146, AE 106584 +0x123 and +0x143): it holds the wading surface. The batch below
		// leaves that surface out, and the plain surface skips the pixels the wading mask marked, so it must always be drawn here.
		BatchPoint({ View::Surface, 1, 0x5c006074, 10 }, false);
		// The post-resolve's RenderBatches of the water techniques (SE 99939 +0x164, AE 106584 +0x161).
		BatchPoint({ View::Surface, 0x5c000071, 0x5c006071 }, true);
	}
}
