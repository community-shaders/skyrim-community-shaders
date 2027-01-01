// The CPU pipeline's draw families: tree LOD and grass. The depth run resolves each family's row and arguments once a frame, and the
// colour run draws the same ones, since colour tests EQUAL.

#include "SceneRenderer/Render/Direct/SiteFrame.h"
#include "SceneRenderer/Render/Internal.h"
#include "SceneRenderer/Render/Main/Resources.h"

#include <Resources/Buffers/Buffer.h>
#include <rhi.h>

#include <algorithm>
#include <array>
#include <memory>
#include <span>
#include <vector>

namespace SceneRenderer::Direct::detail
{
	namespace
	{
		using FamilyFrame = std::vector<FamilyDraw>;

		/** @brief Render thread, depth run. What the frame draws, complete, with the families that write IDs last. */
		std::shared_ptr<FamilyFrame> ResolveFamilies(FrameSlot& a_slot, const MainCommitInputs& a_inputs)
		{
			if (!a_inputs.adopted || !a_inputs.resources || !a_inputs.resources->scene)
				return nullptr;
			const auto& scene = *a_inputs.resources->scene;
			const auto& draws = IndirectDraws::Get();
			auto frame = std::make_shared<FamilyFrame>();
			for (std::size_t f = 0; f < Extensions::kDrawFamilies; ++f) {
				const auto family = static_cast<Api::DrawFamily>(f);
				const auto resolve = Extensions::DrawFamilies()[f].main.direct;
				if (!resolve || !draws.DrawFamilyOwned(family) || !Draws::FamilySetUp(scene, family))
					continue;
				auto pipelines = Draws::FamilyPipelinesOf(scene, family);
				Api::DrawFamilyDirect direct{ scene, *a_inputs.adopted };
				if (!pipelines || !resolve(direct) || !direct.arguments)
					continue;
				const auto arguments = direct.arguments->GetAPIResource().GetHandle();
				if (!arguments.valid())
					continue;
				auto& draw = frame->emplace_back(FamilyDraw{ .family = f, .pipelines = std::move(pipelines), .row = direct.row, .arguments = arguments });
				a_slot.holds.push_back(std::move(direct.arguments));
				if (direct.indices) {
					draw.indices = direct.indices->buffer->GetAPIResource().GetHandle();
					a_slot.holds.push_back(std::move(direct.indices));
				}
			}
			(void)std::ranges::stable_partition(*frame, [](const FamilyDraw& a_draw) { return !Extensions::Resolves(a_draw.family); });
			return frame;
		}
	}

	void PrepareFamilies(FrameSlot& a_slot, SiteRun& a_run, const MainCommitInputs& a_inputs)
	{
		// Without a depth run the families were not culled, and their colour has no depth to test against.
		if (a_run.site == Site::Depth)
			a_slot.familyState = ResolveFamilies(a_slot, a_inputs);
		if (const auto* frame = static_cast<const FamilyFrame*>(a_slot.familyState.get()))
			a_run.bindings.families = *frame;
	}

	void RecordFamilies(rhi::CommandList& a_list, SiteRun& a_run, const SiteTargets& a_targets, bool a_depthPass)
	{
		const auto families = a_run.bindings.families;
		auto& slot = *a_run.slot;
		if (!slot.set || families.empty())
			return;
		const auto record = [&](const SiteRendering& a_pass, std::span<const FamilyDraw> a_draws) {
			a_list.BeginPass(a_pass.begin);
			RecordContext context{ a_list, *slot.set, ViewType::Main, a_run.site, a_depthPass, a_run.bindings, slot.counters };
			if (BeginList(context))
				RecordFamilyDraws(context, a_draws);
			a_list.EndPass();
		};
		const auto plain = families.first(static_cast<std::size_t>(std::ranges::count_if(families, [](const FamilyDraw& a_draw) { return !Extensions::Resolves(a_draw.family); })));
		if (!plain.empty()) {
			const char* const name = a_depthPass ? "DCLF direct families depth" : "DCLF direct families colour";
			const auto colours = a_depthPass ? std::span<const Attachment>{} : std::span<const Attachment>(a_targets.colours);
			record(SiteRendering(name, colours, a_targets.depth, MainArea(a_run)), plain);
		}
		if (!a_depthPass)
			return;
		// A family that writes IDs draws in a pass of its own, and its feature's resolve pass draws its colour.
		for (const FamilyDraw& draw : families.subspan(plain.size()))
			// The target may not exist (Draws::HasIdTarget).
			if (const auto& target = a_targets.colours[draw.family]; target.resource.valid()) {
				SiteRendering pass("DCLF direct family IDs", { &target, 1 }, a_targets.depth, MainArea(a_run));
				// The CPU pipeline's one depth pass starts the ID target at no ID.
				pass.colours[0].loadOp = rhi::LoadOp::Clear;
				pass.colours[0].clear.rgba[3] = 0.0f;
				record(pass, { &draw, 1 });
			}
	}
}
