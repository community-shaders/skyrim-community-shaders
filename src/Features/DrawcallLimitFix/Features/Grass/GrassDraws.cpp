// The grass draw family: indexed indirect draws, one per bucket and LOD tier, in the two depth phases. The colour is a full-screen resolve.

#include "Features/DrawcallLimitFix/Features/Grass/GrassMirror.h"
#include "Features/DrawcallLimitFix/Features/Grass/GrassTables.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/Extensions/DrawFamilies.h"
#include "SceneRenderer/Extensions/FrameBindings.h"
#include "SceneRenderer/Gpu/Pipelines/DrawPipelines.h"
#include "SceneRenderer/Gpu/Pipelines/DrawPipelinesRhi.h"
#include "SceneRenderer/Render/DrawFamilies/FamilySlots.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/Holders.h"

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "RenderGraph/AnchorPasses.h"
#include "ShaderCache.h"
#include <Render/PassBuilders.h>
#include <rhi.h>

#include <cstdint>
#include <span>
#include <vector>

namespace DCLF::Features::Grass
{
	namespace
	{
		// The engine's grass colour passes use the opaque write mode.
		constexpr std::uint8_t kWriteMode = 1;

		// Every frame, also when DCLF does not own grass.
		void Serve(const Api::DrawFamilyFrame&)
		{
			RenderMirror().Drain(TakenFadeClock());
		}

		// Out of the world no grass frame runs, so the render side drains the removals the world's unload sends.
		[[maybe_unused]] const bool g_grassOutOfWorld = Snapshot::Holders::AddOutOfWorldDrain(Snapshot::Holders::Side::Render, [] { RenderMirror().Drain(TakenFadeClock()); });

		/** @brief The tg console command hides BGSGrassManager's grass node (+0xF4 bit 0). Game half. */
		bool GrassShown()
		{
			CS_ENGINE_READ_MARK(Scene);
			const auto* manager = Engine::Global<const std::byte*>(Address::kGrassManager);
			const auto* node = manager ? *reinterpret_cast<const std::byte* const*>(manager + Address::kGrassManagerNode) : nullptr;
			return node && (*reinterpret_cast<const std::uint32_t*>(node + 0xF4) & 1u) == 0;
		}

		// Beside a render, so it reads the engine, not the rendered ticket, which the render thread replaces meanwhile.
		bool Decide(const Api::DrawFamilyFrame& a_frame)
		{
			if (!a_frame.scene || !TablesOf(*a_frame.scene) || !RenderMirror().HasBuckets())
				return false;
			return a_frame.Pipelines(GrassShown());
		}

		// Set by the shader's constructor at start-up (BSShaderManager::InitializeResources). Null before, and the family then has no program yet.
		const void* ProgramSource()
		{
			return Engine::Global<RE::BSShader*>(Address::kGrassShader);
		}

		// No AlphaTest, because the Z-prepass's IDs already decide coverage.
		using GrassTechnique = SIE::ShaderCache::GrassShaderTechniques;
		constexpr std::uint32_t kGrassColour = 0x3;
		constexpr Api::DrawFamilyProgram kProgram{ .shaderType = static_cast<std::uint8_t>(RE::BSShader::Type::Grass),
			.name = "RunGrass",
			.label = "grass",
			.keyName = "grass",
			.sourcePath = "Data/Shaders/RunGrass.hlsl",
			.descriptors = { .colour = kGrassColour,
				.depth = static_cast<std::uint32_t>(GrassTechnique::RenderDepth),
				.forward = 0,
				.colour2 = static_cast<std::uint32_t>(GrassTechnique::TruePbr) },
			.colours = 2,
			.writeMode = kWriteMode,
			.build = Api::DrawFamilyBuild::VisibilityThenResolve,
			.signature = Api::DrawFamilySignature::InstanceWordDrawIndexedInstanced };
		static_assert(kProgram.descriptors.depth == 0x8 && kProgram.descriptors.colour2 == 0x9 &&
						  (kProgram.descriptors.colour & static_cast<std::uint32_t>(SIE::ShaderCache::GrassShaderFlags::AlphaTest)) == 0,
			"grass's descriptors are not the engine's (RenderDepth, TruePbr; the colour program without AlphaTest)");

		// DCLFGrassPush in RunGrass.hlsl (b190).
		void Push(rhi::CommandList& a_commands, RenderGraph::BufferRef a_draw)
		{
			std::uint32_t words[kDrawPushWords]{ a_draw.viewSlot, a_draw.byteOffset };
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
				*a_declare.indices = builder.IndexBuffer(*tables->indexArena);
			a_declare.row = tables->drawRef;
			for (const auto& table : { tables->instances, tables->owners, tables->frame, tables->visible, tables->shapes, tables->meshes })
				builder.ShaderResource(*table, noViews);
			builder.ShaderResource(tables->buckets, noViews);
			builder.ShaderResource(tables->draw, noViews);
			builder.ShaderResource(*tables->indexArena, noViews);  // the vertex stage's copied vertices
			static constexpr std::string_view kCollisionIds[] = { GrassShared::kCollisionGraphId };
			Extensions::DeclareGraphTextures(builder, kCollisionIds);
		}

		FrameAnchors::Texture MainTarget(const Draws::SceneBuffers& a_scene)
		{
			return TablesOf(a_scene) ? ::RenderGraph::AnchorPasses::TextureOf(*a_scene.drawIds) : FrameAnchors::Texture{};
		}

		bool MainDirect(Api::DrawFamilyDirect& a_draw)
		{
			const auto* tables = TablesOf(a_draw.scene);
			if (!tables || !tables->draws || !tables->drawRef || !tables->indexArena)
				return false;
			a_draw.row = tables->drawRef;
			a_draw.arguments = tables->draws;
			a_draw.indices = a_draw.adopted.Find(*tables->indexArena);
			return a_draw.indices && a_draw.indices->buffer;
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
			const bool phaseTwo = a_record.pass == Api::DrawFamilyPass::DepthPhaseTwo;
			commands.BindPipeline(pipelines.depth);
			Push(commands, a_record.row);
			commands.ExecuteIndirect(pipelines.drawSignature, a_record.arguments, (phaseTwo ? kPhaseTwoArgs : kPhaseOneArgs) + pipelines.argumentsOffset, a_record.arguments,
				phaseTwo ? offsetof(DrawsHeader, phaseTwoDraws) : offsetof(DrawsHeader, phaseOneDraws), kMaxDrawSlots);
		}
	}

	void RegisterFamily(Api::InstallContext& a_context)
	{
		a_context.RegisterDrawFamily({ .family = Api::DrawFamily::Grass,
			.resources = TablesId(),
			.frame = { .serve = &Serve, .decide = &Decide, .programSource = &ProgramSource },
			.main = { .declare = &MainDeclare, .revision = &MainRevision, .record = &MainRecord, .direct = &MainDirect, .target = &MainTarget },
			.program = kProgram });
	}
}
