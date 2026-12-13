// The water family's batches at the driver's water points, in RenderWorld. Render thread.
// Each batch first submits DCLF's water epoch for the water the scene path claims (Indirect::ReachBatch). The tracked water shapes the
// epochs do not draw (the wading displacement mesh, and any water the scene path refuses) are computed here (WaterNative.cpp) and drawn
// by the anchor's pass (WaterDraws.cpp). A batch that cannot be computed is not drawn: a family defect, its reason logged once.

// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "RenderGraph/Engine/Native/WorldPass.h"
#include "Features/DrawcallLimitFix/Diagnostics/Zones.h"
#include "Features/DrawcallLimitFix/Core/Gpu/GpuTextures.h"
#include "Features/DrawcallLimitFix/Features/Water/Draw/WaterDraw.h"
#include "Features/DrawcallLimitFix/Features/Water/Water.h"
#include "Features/DrawcallLimitFix/Features/Water/WaterNative.h"
#include "Snapshot/EngineReads.h"

#include "Deferred.h"
#include "Globals.h"
#include "RenderGraph/Engine/Engine.h"
#include "RenderGraph/FrameAnchors.h"
#include "Utils/Logging.h"

#include <rhi_helpers.h>

#include <algorithm>
#include <format>

namespace DCLF::Features::Water
{
	namespace
	{
		static_assert(sizeof(Deferred::DirectionalShadowLightData) == kDirectionalShadowBytes, "t98's record");

		// The most draws one run holds. A longer batch continues in a new run.
		constexpr std::size_t kMaxRunDraws = 64;

		const char* NameOf(View a_view) { return a_view == View::Mask ? "mask" : "surface"; }

		/** @brief The batches left out, each logged once per reason. */
		Family::RefusalLog& Refusals()
		{
			static Family::RefusalLog log("[DCLF] water: a batch is not drawn");
			return log;
		}

		std::uint32_t FormatOf(ID3D11DepthStencilView* a_dsv)
		{
			if (!a_dsv)
				return 0;
			D3D11_DEPTH_STENCIL_VIEW_DESC desc{};
			a_dsv->GetDesc(&desc);
			return static_cast<std::uint32_t>(rhi::helpers::ToRHI(desc.Format));
		}

		/** @brief Reads the batch's depth format and header inputs. False, logged, when one cannot be read. */
		bool ReadInputs(View a_view, Run& a_run, std::uint32_t& a_depthFormat)
		{
			constexpr auto main = RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN;
			const auto& depths = CS_ENGINE_READ(Renderer, RecordTime, globals::game::renderer)->GetDepthStencilData().depthStencils;
			a_depthFormat = FormatOf(depths[main].views[0]);
			if (!a_depthFormat)
				return false;

			for (std::size_t h = 0; h < kHeaderRegisters.size(); ++h) {
				if (!HeadersRead(a_view)) {
					auto binding = GpuTextures::Get().NullOf(kHeaderKinds[h]);
					if (binding.index == GpuTextures::kInvalid)
						return false;
					a_run.headerIndices[h] = binding.index;
					if (binding.owner)
						a_run.owners.push_back(std::move(binding.owner));
					continue;
				}
				Family::Header header;
				GpuTextures::ResolveFailure failure = GpuTextures::ResolveFailure::None;
				ID3D11ShaderResourceView* view = nullptr;
				const auto result = Family::ResolveHeader(kHeaderRegisters[h], kHeaderKinds[h], GpuTextures::Tag(GpuTextures::Source::FamilyHeader, static_cast<std::uint32_t>(h)),
					header, a_run.owners, &failure, &view);
				if (result == Family::HeaderResult::Buffer) {
					// A D3D11 buffer, as on Light Limit Fix's D3D11 path, cannot be imported.
					Refusals().Report(std::format("the water: t{} is a D3D11 buffer the graph cannot read", kHeaderRegisters[h]), "turn on its feature's ORG path");
					return false;
				}
				if (result != Family::HeaderResult::Ok) {
					Refusals().Report(std::format("a {} batch whose t{} could not be imported", NameOf(a_view), kHeaderRegisters[h]),
						GpuTextures::DescribeFailure(view, kHeaderRegisters[h], failure));
					return false;
				}
				a_run.headerIndices[h] = header.index;
				if (header.publishedId.empty())
					continue;
				const auto read = WaterDraws::ReadPublished(a_view, header.publishedId, a_run.headerIndices[h]);
				if (read != Family::InputResult::Graph) {
					Refusals().Report(std::format("a {} batch whose t{} holds '{}'", NameOf(a_view), kHeaderRegisters[h], header.publishedId), Family::ReasonOf(read));
					return false;
				}
			}
			// Physical Sky's resources, which the pixel stages read through the draw's latch. A view that reads no headers reads none of them.
			if (!HeadersRead(a_view))
				return true;
			const auto readPhysSky = [a_view](std::string_view a_id, std::uint32_t& a_index, std::string& a_why) {
				const auto result = WaterDraws::ReadPublished(a_view, a_id, a_index);
				a_why = Family::ReasonOf(result);
				return result == Family::InputResult::Graph;
			};
			std::string why;
			if (!Integrations::PhysicalSky::ResolveOrgHandles(a_run.physSky, a_run.owners, readPhysSky, why, false, true)) {
				Refusals().Report(std::format("a {} batch", NameOf(a_view)), why);
				return false;
			}
			return true;
		}

		/**
		 * @brief Draws a batch's computed draws: runs of at most kMaxRunDraws draws, the first carrying the batch's headers' owners and
		 * the CPU-driven frame's DCLF water. Nothing is submitted when there is nothing to draw.
		 */
		void SubmitDraws(Run& a_shape, std::vector<Draw>&& a_draws, Family::Owners&& a_owners, void* a_cpuWater, std::uint32_t a_cpuVariant)
		{
			if (a_draws.empty() && !a_cpuWater) {
				for (auto& owner : a_owners)
					a_shape.owners.push_back(std::move(owner));
				WaterDraws::Keep(std::move(a_shape.owners));
				return;
			}
			for (std::size_t at = 0;; at += kMaxRunDraws) {
				auto run = std::make_shared<Run>();
				run->view = a_shape.view;
				run->headerIndices = a_shape.headerIndices;
				run->physSky = a_shape.physSky;
				if (at == 0) {
					run->owners = std::move(a_shape.owners);
					for (auto& owner : a_owners)
						run->owners.push_back(std::move(owner));
					run->cpuWater = a_cpuWater;
					run->cpuVariant = a_cpuVariant;
				}
				const auto end = (std::min)(a_draws.size(), at + kMaxRunDraws);
				run->draws.assign(std::make_move_iterator(a_draws.begin() + at), std::make_move_iterator(a_draws.begin() + end));
				WaterDraws::Submit(std::move(run));
				if (end >= a_draws.size())
					break;
			}
		}

		/** @brief An engine batch: RenderBatches' technique range and its geometry group, or -1. */
		struct Batch
		{
			View view = View::Surface;
			std::uint32_t first = 0, last = 0;
			std::int32_t group = -1;
		};

		/**
		 * @brief A water batch. a_epoch: the batch first submits DCLF's water epoch for what it claims (the mask and the surface; geometry
		 * group 10 just before the surface has none). The rest of the batch's water is computed and drawn here.
		 */
		void BatchPoint(const Batch& a_batch, bool a_epoch)
		{
			const auto view = a_batch.view;
			void* cpuWater = nullptr;
			std::uint32_t cpuVariant = 0;
			if (a_epoch)
				Indirect::ReachBatch(view, cpuWater, cpuVariant);
			if (!FrameAnchors::IsRenderOwner() || !WaterDraws::Available()) {
				if (cpuWater)
					Refusals().Report(std::format("a CPU-driven frame's {} batch", NameOf(view)), "the water family cannot draw");
				return;
			}
			const ::RenderGraph::Engine::Native::WorldPass::Scope world(
				view == View::Mask ? ::RenderGraph::Engine::Native::WorldPass::Point::WaterMask : ::RenderGraph::Engine::Native::WorldPass::Point::WaterSurface);
			Native::BatchInputs inputs{ .view = view, .first = a_batch.first, .last = a_batch.last, .group = a_batch.group };
			// Claimed water leaves nothing to compute.
			if (!cpuWater && !Native::SceneHasPasses(inputs))
				return;
			Family::BeginBatch();
			Run run;
			run.view = view;
			if (!ReadInputs(view, run, inputs.depthFormat) || !WaterDraws::CanTake(view)) {
				if (cpuWater)
					Refusals().Report(std::format("a CPU-driven frame's {} batch", NameOf(view)), "the water family does not take it yet");
				WaterDraws::Keep(std::move(run.owners));
				return;
			}
			// The sun's shadow record is the frame's, so it is read once per batch rather than per draw.
			static Deferred::DirectionalShadowLightData directionalShadow{};
			if (globals::deferred)
				globals::deferred->GetDirectionalShadowLightData(directionalShadow);
			inputs.directionalShadow = &directionalShadow;
			inputs.physSky = run.physSky;
			std::vector<Draw> draws;
			Family::Owners owners;
			std::string why;
			if (!Native::BuildScene(inputs, draws, owners, why)) {
				Refusals().Report(std::format("a {} batch's water", NameOf(view)), why);
				draws.clear();
			}
			SubmitDraws(run, std::move(draws), std::move(owners), cpuWater, cpuVariant);
		}
	}

	void NativeMaskBatch()
	{
		// The pre-resolve's RenderBatches of the Stencil technique (SE 99938 +0x4A6, AE 106583 +0x492).
		BatchPoint({ View::Mask, 0x5c00006d, 0x5c000070 }, true);
	}

	void NativeSurfaceBatch(RE::BSShaderAccumulator* a_accumulator)
	{
		// Geometry group 10 first when it is a batch, not a pass list (SE 99939 +0x146, AE 106584 +0x143): it holds the wading surface.
		const auto* batchRenderer = a_accumulator->GetRuntimeData()->batchRenderer;
		if (const auto* group = batchRenderer ? batchRenderer->geometryGroups[10] : nullptr; group && !(group->flags & 1))
			BatchPoint({ View::Surface, 1, 0x5c006074, 10 }, false);
		// The post-resolve's RenderBatches of the water techniques (SE 99939 +0x164, AE 106584 +0x161).
		BatchPoint({ View::Surface, 0x5c000071, 0x5c006071 }, true);
	}
}
