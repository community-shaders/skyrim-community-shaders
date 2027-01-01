// PixelRowsCS writes one DCLFPixelObjectRow per object slot once a frame: material fades, EmitColor, the alpha test reference and other
// values that are constant per draw, so Lighting.hlsl does not compute them per pixel (t116).

#include "Features/DrawcallLimitFix/Features/Fades/FadeScene.h"
#include "SceneRenderer/Render/Main/Resources.h"
#include "Utils/Zones.h"

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "RenderGraph/BufferRefs.h"
#include "RenderGraph/ComputeProgram.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "SceneRenderer/Extensions/FrameBindings.h"
#include "SceneRenderer/Extensions/FrameRowSets.h"
#include "SceneRenderer/Extensions/PassContext.h"
#include "SceneRenderer/Gpu/FrameValues.h"
#include "SceneRenderer/Gpu/Pipelines/DrawPipelines.h"
#include "SceneRenderer/Gpu/SetupPrograms.h"
#include "SceneRenderer/Render/Epochs/GraphConditions.h"
#include "SceneRenderer/Render/Passes/DrawHelpers.h"
#include "SceneRenderer/Render/Resources/FrameSlots.h"
#include "SceneRenderer/Render/Revision/Shapes.h"

#include <Render/LatchBlock.h>
#include <Render/PassBuilders.h>
#include <RenderPasses/Base/TypedRenderGraphPass.h>
#include <rhi.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>

namespace SceneRenderer::Draws
{
	namespace
	{
		constexpr const char* kPixelRowsShader = "DrawcallLimitFix/Features/Fades/PixelRowsCS.hlsl";
		struct PixelRowsConstants
		{
			std::uint32_t latchIndex = 0, latchOffset = 0;
			RenderGraph::BufferRef recordTextures, lodFadeFrame;
			std::uint32_t padding[2]{};
		};
		static_assert(sizeof(PixelRowsConstants) == 32);
		constexpr std::uint32_t kPixelRowsConstantWords = sizeof(PixelRowsConstants) / 4;
		constexpr std::uint32_t kPixelRowsGroups = 64;      // groups of 64 threads that stride over the rows
		constexpr std::uint32_t kPixelObjectRowBytes = 48;  // sizeof(DCLFPixelObjectRow)
	}

	struct PixelRowsBindings
	{
		RenderGraph::DeclaredRefs rows;
	};

	struct PixelRowsPrepared
	{
		std::shared_ptr<const ComputeProgram> program;
		std::shared_ptr<const org::LatchBlock> latch;
		RenderGraph::BufferRef frameConstants;
		// A CPU-pipeline epoch has its own barriers at entry and exit.
		bool outerBarriers = true;
	};

	/**
	 * @brief Full memory barriers on both sides keep the frames ordered, because the pool's backing is reused across frames. Declaring the
	 * sequences as written keeps the pass before the depth build.
	 */
	class PixelRowsPass final : public org::TypedRenderGraphPass<PixelRowsPass, PixelRowsPrepared, PixelRowsBindings>
	{
	public:
		PixelRowsPass(std::shared_ptr<Resources> a_resources, std::shared_ptr<const ComputeProgram> a_program, RenderGraphRuntime::Segment a_segment,
			Api::FrameRowSetId a_pool, const GraphConditions& a_conditions) :
			resources(std::move(a_resources)), program(std::move(a_program)), segment(a_segment), pool(a_pool),
			outerBarriers(!a_conditions.cpuPipeline) {}

		PixelRowsBindings Declare(org::PassBuilder& a_builder)
		{
			a_builder.PreferQueue(org::QueueKind::Graphics);
			const std::span<const org::SrvView> noReads{};
			const std::span<const org::UavView> noViews{};
			(void)a_builder.ShaderResource(resources->frameConstants, noReads);
			(void)a_builder.UnorderedAccess(*resources->sequences, noViews);
			PixelRowsBindings bindings;
			FrameValues::Get().DeclareRowSetWrite(a_builder, pool, FrameValues::kReadPlacements | FrameValues::kReadShading | FrameValues::kReadRowSets, bindings.rows);
			return bindings;
		}

		void Revision(std::vector<std::uint64_t>& a_out) const { a_out.push_back(resources->frameConstantsAddress); }

		PixelRowsPrepared Prepare(const PixelRowsBindings& a_bindings, const org::PassPrepareContext& a_preparation) const
		{
			const auto frame = CurrentFrame(a_preparation, segment);
			if (!program || !frame || !frame->latch || !BuildsDraws(a_preparation, *resources, segment))
				return {};
			RenderGraph::CheckDeclaredRefs(a_bindings.rows, a_preparation, "cs.dclf.z.pixel-rows");
			return { program, frame->latch, resources->frameConstantsRef, outerBarriers };
		}

		static void Record(const PixelRowsBindings&, const PixelRowsPrepared& a_frame, org::PassRecordContext& a_recording)
		{
			if (!a_frame.program || !a_frame.latch || !a_frame.frameConstants)
				return;
			auto& commands = a_recording.Commands();
			const org::RunRef& run = a_recording.Run();
			PixelRowsConstants constants{};
			SetLatchWords(constants, *a_frame.latch, run);
			constants.recordTextures = a_frame.frameConstants + std::uint64_t(kFrameSlotRecord) * kFrameSlotBytes + offsetof(DrawBindings, textures);
			constants.lodFadeFrame = a_frame.frameConstants + LodFadeFrameAddress(0);
			const rhi::GlobalBarrier global = rhi::FullMemoryBarrier();
			const rhi::BarrierBatch batch{ {}, {}, { &global, 1 } };
			if (a_frame.outerBarriers)
				commands.Barriers(batch);
			RecordDispatch(a_recording, *a_frame.program, constants, kPixelRowsGroups);
			if (a_frame.outerBarriers)
				commands.Barriers(batch);
		}

	private:
		std::shared_ptr<Resources> resources;
		std::shared_ptr<const ComputeProgram> program;
		RenderGraphRuntime::Segment segment;
		Api::FrameRowSetId pool;
		bool outerBarriers = true;  // fixed at graph build
	};
}

namespace DCLF::Features::Fades
{
	namespace
	{
		Api::FrameRowSetId pixelRowsPool;
		std::uint32_t kickedRows = 0;  // render thread

		// Only the GPU writes these rows.
		Api::FrameValueInput PixelRowsKick(const Api::FrameRowSetKick& a_kick)
		{
			DCLF_ZONE("CS.DCLF.FV.Kick.PixelRows");
			kickedRows = static_cast<std::uint32_t>(a_kick.objectSlots);
			return {};
		}

		Api::FrameRows PixelFrameRows()
		{
			const auto& values = FrameValues::Get();
			const std::uint64_t address = values.RowSetAddress(pixelRowsPool);
			const RenderGraph::BufferRef ref = values.RowSetRef(pixelRowsPool);
			// The kick may have seen more rows than the version holds.
			return { address, ref, ref ? static_cast<std::uint32_t>(std::min<std::uint64_t>(kickedRows, values.RowSetRows(pixelRowsPool))) : 0u };
		}

		const SetupPrograms::Compute kPixelRowsProgram{ "DCLF object rows",
			[] { return ComputeProgram::Desc{ .source = Draws::kPixelRowsShader, .constantWords = Draws::kPixelRowsConstantWords }; } };

		std::shared_ptr<const void> PixelRowsSetup(const Api::PassSetup&)
		{
			return kPixelRowsProgram.Get();
		}

		std::shared_ptr<org::RenderPass> MakePixelRows(const Api::PassContext& a_context)
		{
			return std::make_shared<Draws::PixelRowsPass>(a_context.Main(), a_context.State<ComputeProgram>(), a_context.segment, pixelRowsPool, a_context.Conditions());
		}
	}

	void RegisterPixelRows(Api::InstallContext& a_context)
	{
		pixelRowsPool = a_context.RegisterFrameRowSet({ .name = "pixel-rows", .stride = Draws::kPixelObjectRowBytes,
			.perRender = true,  // the render's object rows, read on the render thread
			.gpuWritten = true,
			.kick = &PixelRowsKick,
			.require = [](const Api::FrameRowSetRequirements& a_requirements) -> std::uint64_t { return a_requirements.objectRows; },
			.textureRegister = kPixelObjectsRegister });
		a_context.RegisterPass({ .key = "fades.pixel-rows", .passName = "cs.dclf.z.pixel-rows", .make = &MakePixelRows, .setup = &PixelRowsSetup, .frameRows = &PixelFrameRows, .cpuPipeline = true });
	}
}
