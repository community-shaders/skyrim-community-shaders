// The CPU-driven pipeline's draw families: tree LOD and grass at the depth and colour sites.
//
// The depth run resolves each family's row and arguments once a frame, and the colour run draws the same ones. Colour
// tests EQUAL against the depth draw, and the arguments come from the depth epoch's family culls.

// Main/Resources.h goes first because volk must come before every Vulkan header.
#include "SceneRenderer/Render/Main/Resources.h"
#include "SceneRenderer/Render/Internal.h"
#include "SceneRenderer/Render/Direct/SiteFrame.h"

#include <Resources/Buffers/Buffer.h>
#include <rhi.h>

#include <algorithm>
#include <array>
#include <memory>

namespace SceneRenderer::Direct::detail
{
	namespace
	{
		/** @brief A frame's family draws, by family. */
		struct FamilyFrame
		{
			std::array<FamilyDraw, Extensions::kDrawFamilies> draws{};
		};

		/** @brief Render thread, depth run: resolves each family DCLF draws this frame. Null when none is drawn. */
		std::shared_ptr<FamilyFrame> ResolveFamilies(FrameSlot& a_slot, const MainCommitInputs& a_inputs)
		{
			if (!a_inputs.adopted || !a_inputs.resources || !a_inputs.resources->scene)
				return nullptr;
			const auto& scene = *a_inputs.resources->scene;
			const auto& draws = IndirectDraws::Get();
			std::shared_ptr<FamilyFrame> frame;
			for (std::size_t f = 0; f < Extensions::kDrawFamilies; ++f) {
				const auto family = static_cast<Api::DrawFamily>(f);
				const auto resolve = Extensions::DrawFamilies()[f].contribution.main.direct;
				if (!resolve || !draws.DrawFamilyOwned(family) || !Draws::FamilySetUp(scene, family))
					continue;
				auto pipelines = Draws::FamilyPipelinesOf(scene, family);
				Api::DrawFamilyDirect direct{ scene, *a_inputs.adopted };
				if (!pipelines || !resolve(direct) || !direct.arguments)
					continue;
				if (!frame)
					frame = std::make_shared<FamilyFrame>();
				auto& draw = frame->draws[f];
				draw.pipelines = std::move(pipelines);
				draw.row = direct.row;
				draw.arguments = direct.arguments->GetAPIResource().GetHandle();
				a_slot.holds.push_back(std::move(direct.arguments));
				if (direct.indices) {
					draw.indices = direct.indices->GetAPIResource().GetHandle();
					a_slot.holds.push_back(std::move(direct.indices));
				}
			}
			return frame;
		}

		/** @brief A rendering of the main targets for the families' draws, colour or depth only, all loaded. */
		struct FamilyPass
		{
			std::array<rhi::ColorAttachment, Draws::kColorTargets> colours{};
			rhi::ColorAttachment ids{};
			rhi::DepthAttachment depth{};
			rhi::PassBeginInfo begin{};

			FamilyPass(const SiteRun& a_run, bool a_colours, const char* a_name)
			{
				const auto& targets = *a_run.targets;
				const auto& shape = *a_run.shape;
				for (std::uint32_t i = 0; a_colours && i < targets.count; ++i) {
					colours[i].rtv = targets.colours[i];
					colours[i].loadOp = rhi::LoadOp::Load;
					colours[i].storeOp = rhi::StoreOp::Store;
					colours[i].resource = targets.colourResources[i];
				}
				depth.dsv = targets.depth;
				depth.depthLoad = rhi::LoadOp::Load;
				depth.depthStore = rhi::StoreOp::Store;
				depth.stencilLoad = rhi::LoadOp::Load;
				depth.stencilStore = rhi::StoreOp::Store;
				begin.colors = { colours.data(), a_colours ? targets.count : 0u };
				begin.depth = &depth;
				begin.width = shape.width;
				begin.height = shape.height;
				begin.minDepth = shape.minDepth;
				begin.maxDepth = shape.maxDepth;
				begin.contents = rhi::PassContents::Inline;
				begin.debugName = a_name;
			}
			/** @brief A family's depth draws with its ID target, which the CPU pipeline's one depth pass starts at no ID. */
			void UseIds(const FamilyTarget& a_target)
			{
				ids.rtv = a_target.view;
				ids.resource = a_target.resource;
				ids.loadOp = rhi::LoadOp::Clear;
				ids.clear.rgba[3] = 0.0f;
				begin.colors = { &ids, 1u };
			}
			FamilyPass(const FamilyPass&) = delete;
			FamilyPass& operator=(const FamilyPass&) = delete;
		};
	}

	void PrepareFamilies(FrameSlot& a_slot, SiteRun& a_run, const MainCommitInputs& a_inputs)
	{
		// Without a depth run this frame the families were not culled and their colour has no depth to test against.
		if (a_run.site == Site::Depth)
			a_slot.familyState = ResolveFamilies(a_slot, a_inputs);
		if (const auto* frame = static_cast<const FamilyFrame*>(a_slot.familyState.get()))
			a_run.bindings.families = frame->draws;
	}

	void RecordFamilies(SiteOut& a_out, SiteRun& a_run, bool a_depthPass)
	{
		const auto& families = a_run.bindings.families;
		if (!a_run.slot->set || std::none_of(families.begin(), families.end(), [](const FamilyDraw& a_draw) { return a_draw.pipelines != nullptr; }))
			return;
		auto& slot = *a_run.slot;
		auto& list = a_out.Inline();
		const auto record = [&](const FamilyPass& a_pass, std::uint32_t a_families) {
			list.BeginPass(a_pass.begin);
			RecordContext context{ list, *slot.set, ViewType::Main, 0, a_run.site, a_depthPass, a_run.bindings, &slot.counters };
			if (BeginList(context))
				RecordFamilyDraws(context, a_families);
			list.EndPass();
		};
		// A family that writes IDs draws in a pass of its own, and its colour is its feature's resolve pass.
		std::uint32_t plain = 0, resolves = 0;
		for (std::size_t f = 0; f < families.size(); ++f)
			if (families[f].pipelines)
				(Extensions::Resolves(f) ? resolves : plain) |= 1u << f;
		if (plain) {
			const FamilyPass pass(a_run, !a_depthPass, a_depthPass ? "DCLF direct families depth" : "DCLF direct families colour");
			record(pass, plain);
		}
		for (std::size_t f = 0; a_depthPass && f < families.size(); ++f)
			// The site's pass leaves out a target that does not exist (Draws::HasIdTarget).
			if (((resolves >> f) & 1u) && a_run.familyTargets[f].resource.valid()) {
				FamilyPass pass(a_run, false, "DCLF direct family IDs");
				pass.UseIds(a_run.familyTargets[f]);
				record(pass, 1u << f);
			}
	}
}
