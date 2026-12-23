// The grass draw family. Decides each frame whether DCLF draws grass, and records the
// indexed indirect draws, one per bucket and LOD tier, in the two depth phases and the colour pass.

// volk must precede every Vulkan header in the translation unit.
#include <rhi_interop_vulkan.h>
#include "Features/DrawcallLimitFix/Features/Grass/GrassTables.h"
#include "Features/DrawcallLimitFix/Features/Grass/GrassMirror.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/Extensions/DrawFamilies.h"
#include "SceneRenderer/Extensions/FrameBindings.h"
#include "SceneRenderer/Gpu/Pipelines/DrawPipelines.h"
#include "SceneRenderer/Gpu/Pipelines/DrawPipelinesRhi.h"
#include "SceneRenderer/Render/DrawFamilies/FamilySlots.h"
#include "SceneRenderer/Render/FrameDriver.h"
#include "SceneRenderer/Render/LoadHold.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/Holders.h"

#include "GrassShared/GrassCapture.h"
#include "GrassShared/GrassFrame.h"

#include "ShaderCache.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include <Render/PassBuilders.h>
#include <rhi.h>

#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace DCLF::Features::Grass
{
	namespace
	{
		// The engine's grass colour passes use the opaque write mode.
		constexpr std::uint8_t kWriteMode = 1;

		// Drained every frame, even when DCLF does not own grass.
		void Serve(const Api::DrawFamilyFrame& a_frame)
		{
			GrassShared::SetDclfOwned(false);
			RenderMirror().Drain(a_frame.frame, TakenFadeClock());
		}

		// Out of the world no grass frame runs, so the render side drains the removals the world's unload sends.
		[[maybe_unused]] const bool g_grassOutOfWorld = Snapshot::Holders::AddOutOfWorldDrain(Snapshot::Holders::Side::Render, [] { RenderMirror().Drain(0, TakenFadeClock()); });

		/**
		 * @brief The game half (TicketPart::GrassShown): a part while the engine shows its grass. The tg console command hides
		 * BGSGrassManager's grass node (+0xF4 bit 0).
		 */
		std::shared_ptr<const void> TakeGrassShown()
		{
			static const auto shown = std::make_shared<const bool>(true);
			CS_ENGINE_READ_MARK(Scene, CapturePoint);
			const auto* manager = Engine::Global<const std::byte*>(Address::kGrassManager);
			const auto* node = manager ? *reinterpret_cast<const std::byte* const*>(manager + Address::kGrassManagerNode) : nullptr;
			return node && (*reinterpret_cast<const std::uint32_t*>(node + 0xF4) & 1u) == 0 ? shown : nullptr;
		}

		bool Decide(const Api::DrawFamilyFrame& a_frame)
		{
			const auto& mirror = RenderMirror();
			if (!a_frame.scene || !TablesOf(*a_frame.scene) || !mirror.BucketSlots())
				return false;
			return a_frame.Pipelines(TicketPartOf(TicketPart::GrassShown) != nullptr);
		}

		// Grass Optimizations and Grass Collision stand down on the frames DCLF draws grass.
		// On those frames Grass Collision's update runs from here instead, before the depth commit reads it.
		void Owned(bool a_owned)
		{
			// Nothing draws grass during a load hold either, even before DCLF owns the family.
			const bool standDown = a_owned || LoadHold::Active();
			GrassShared::SetDclfOwned(standDown);
			if (!standDown)
				return;
			// Not the renderer's posAdjust, which belongs to the last pass here rather than the main view.
			const auto eye = Snapshot::FrameCamera::DrawnEye();
			GrassShared::RunStoodDownFrame({ .eye = { eye.x, eye.y, eye.z } });
		}

		// Falls back to the shader GrassShared saw until the BSGrassShader singleton is known.
		const void* ProgramSource()
		{
			if (auto* shader = Engine::Global<RE::BSShader*>(Address::kGrassShader))
				return shader;
			return GrassShared::GrassShader();
		}

		// Colour has no AlphaTest because the EQUAL depth test already decides coverage. Grass has no forward program.
		using GrassTechnique = SIE::ShaderCache::GrassShaderTechniques;
		constexpr std::uint32_t kGrassColour = 0x3;
		constexpr Api::DrawFamilyProgram kProgram{ .shaderType = static_cast<std::uint8_t>(RE::BSShader::Type::Grass),
			.name = "RunGrass",
			.label = "grass",
			.keyName = "grass",
			.sourcePath = "Data/Shaders/RunGrass.hlsl",
			.nativeNote = "grass stays native",
			.descriptors = { .colour = kGrassColour,
				.depth = static_cast<std::uint32_t>(GrassTechnique::RenderDepth),
				.forward = 0,
				.colour2 = static_cast<std::uint32_t>(GrassTechnique::TruePbr) },
			.colours = 2,
			.writeMode = kWriteMode,
			.build = Api::DrawFamilyBuild::DepthThenEqualColour,
			.signature = Api::DrawFamilySignature::InstanceWordDrawIndexedInstanced };
		static_assert(kProgram.descriptors.depth == 0x8 && kProgram.descriptors.colour2 == 0x9 &&
						  (kProgram.descriptors.colour & static_cast<std::uint32_t>(SIE::ShaderCache::GrassShaderFlags::AlphaTest)) == 0,
			"grass's descriptors are not the engine's (RenderDepth, TruePbr; the colour program without AlphaTest)");

		// Matches DCLFGrassPush in RunGrass.hlsl (b190).
		void Push(rhi::CommandList& a_commands, RenderGraph::BufferRef a_draw, std::uint32_t a_phase, std::uint32_t a_program)
		{
			std::uint32_t words[kDrawPushWords]{ a_draw.viewSlot, a_draw.byteOffset, a_phase, a_program };
			a_commands.PushConstants(rhi::ShaderStage::AllGraphics, 0, kDrawPushBinding, 0, kDrawPushWords, words);
		}

		void MainDeclare(Api::DrawFamilyDeclare& a_declare)
		{
			auto* tables = TablesOf(a_declare.scene);
			if (!tables)
				return;
			const std::span<const org::SrvView> noViews{};  // Device-address reads need ordering, not a descriptor.
			auto& builder = a_declare.builder;
			a_declare.arguments[0] = builder.IndirectArguments(tables->draws);
			if (a_declare.indices)
				*a_declare.indices = builder.IndexBuffer(tables->indexArena);
			a_declare.row = tables->drawRef;
			for (const auto& table : { tables->instances, tables->owners, tables->frame, tables->visible, tables->shapes, tables->buckets, tables->meshes })
				builder.ShaderResource(*table, noViews);
			builder.ShaderResource(tables->draw, noViews);
			// Both programs' vertex stages read the collision texture. Only the colour programs sample the shadow mask. RenderDepth
			// reads just its diffuse alpha (RunGrass.hlsl).
			static constexpr std::string_view kCollisionIds[] = { GrassShared::kCollisionGraphId };
			Extensions::DeclareGraphTextures(builder, kCollisionIds);
			if (!a_declare.depth)
				Extensions::DeclareGraphTextures(builder, Extensions::ShadowMaskGraphTextureIds());
		}

		bool MainDirect(Api::DrawFamilyDirect& a_draw)
		{
			const auto* tables = TablesOf(a_draw.scene);
			if (!tables || !tables->draws || !tables->drawRef || !tables->indexArena)
				return false;
			a_draw.row = tables->drawRef;
			a_draw.arguments = tables->draws;
			a_draw.indices = tables->indexArena;
			return true;
		}

		void MainRevision(const Api::DrawFamilyRevision& a_revision, std::vector<std::uint64_t>& a_out)
		{
			a_out.push_back(reinterpret_cast<std::uintptr_t>(a_revision.pipelines.get()));
		}

		// argumentsOffset skips the instance word on Vulkan, which has no push-constant argument in its signature.
		void MainRecord(const Api::DrawFamilyRecord& a_record)
		{
			using namespace GrassInstances;
			const auto& pipelines = a_record.Drawn<FamilyPipelines>();
			auto& commands = a_record.commands;
			if (!a_record.indices.valid())
				return;
			commands.SetIndexBuffer(rhi::IndexBufferView{ a_record.indices, 0, 0, rhi::Format::R16_UInt });
			if (a_record.pass != Api::DrawFamilyPass::Colour) {
				const bool phaseTwo = a_record.pass == Api::DrawFamilyPass::DepthPhaseTwo;
				commands.BindPipeline(pipelines.depth);
				Push(commands, a_record.row, phaseTwo ? 2u : 1u, 0u);
				commands.ExecuteIndirect(pipelines.drawSignature, a_record.arguments, (phaseTwo ? kPhaseTwoArgs : kPhaseOneArgs) + pipelines.argumentsOffset, a_record.arguments,
					phaseTwo ? offsetof(DrawsHeader, phaseTwoDraws) : offsetof(DrawsHeader, phaseOneDraws), kMaxDrawSlots);
				return;
			}
			for (std::uint32_t program = 0; program < 2; ++program) {
				commands.BindPipeline(program ? pipelines.colour2 : pipelines.colour);
				Push(commands, a_record.row, 0u, program);
				commands.ExecuteIndirect(pipelines.drawSignature, a_record.arguments, kColourArgs[program] + pipelines.argumentsOffset, a_record.arguments,
					offsetof(DrawsHeader, colourDraws) + program * sizeof(std::uint32_t), kMaxDrawSlots);
			}
		}
	}

	void RegisterFamily(Api::InstallContext& a_context)
	{
		RegisterTicketPart(TicketPart::GrassShown, &TakeGrassShown);
		a_context.RegisterDrawFamily({ .family = Api::DrawFamily::Grass,
			.objectClass = Api::ObjectClass::Grass,
			.resources = TablesId(),
			.colourRange = "cs.dclf.colour.grass",
			.frame = { .serve = &Serve, .decide = &Decide, .owned = &Owned, .programSource = &ProgramSource },
			.main = { .declare = &MainDeclare, .revision = &MainRevision, .record = &MainRecord, .direct = &MainDirect },
			.program = kProgram });
	}
}
