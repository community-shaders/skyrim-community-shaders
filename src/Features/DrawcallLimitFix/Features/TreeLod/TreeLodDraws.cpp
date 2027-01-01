// Tree LOD's draw family in the main passes. A trees view's faces are in TreeLodFaces.cpp.

#include "Features/DrawcallLimitFix/Features/TreeLod/TreeLod.h"
#include "Features/DrawcallLimitFix/Features/TreeLod/TreeLodMirror.h"
#include "Features/DrawcallLimitFix/Features/TreeLod/TreeLodTables.h"
#include "SceneRenderer/Extensions/DrawFamilies.h"
#include "SceneRenderer/Gpu/Pipelines/DrawPipelines.h"
#include "SceneRenderer/Gpu/Pipelines/DrawPipelinesRhi.h"
#include "SceneRenderer/Render/DrawFamilies/FamilySlots.h"
#include "SceneRenderer/Render/LoadHold.h"

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "ShaderCache.h"
#include <Render/PassBuilders.h>
#include <rhi.h>

#include <cstdint>
#include <span>
#include <vector>

namespace DCLF::Features::TreeLod
{
	namespace
	{
		// The mirror is drained every frame, running or not.
		void Serve(const Api::DrawFamilyFrame&)
		{
			RenderMirror().Drain();
		}

		/** @brief Logs each run of frames whose tree LOD groups nobody drew, and how many of them a load's hold did not cover. */
		void NoteUndrawn(bool a_undrawn, const char* a_why)
		{
			static std::uint32_t frames = 0, outsideHold = 0;
			static const char* why = "";
			if (a_undrawn) {
				++frames;
				outsideHold += LoadHold::Active() ? 0 : 1;
				why = a_why;
				return;
			}
			if (frames)
				logger::info("[DCLF] tree LOD: nobody drew it for {} frames ({} of them outside a load's hold), last because {}", frames, outsideHold, why);
			frames = outsideHold = 0;
		}

		// DCLF's while there is something to draw, its pipelines are built and the atlas exists. Nothing else draws tree LOD.
		bool Decide(const Api::DrawFamilyFrame& a_frame)
		{
			// Some LOD setups have no tree LOD at all, drawing their distant trees as object LOD.
			if (!RenderMirror().HasGroups()) {
				if (a_frame.empty)
					*a_frame.empty = true;
				return false;
			}
			// Not ready yet: the family waits. Nobody draws tree LOD for those frames, and a load's hold waits.
			const bool ready = a_frame.scene && TablesOf(*a_frame.scene) && TreeLodAtlasReady();
			const bool owned = a_frame.Pipelines(ready);
			if (!ready && a_frame.waits)
				*a_frame.waits = true;
			NoteUndrawn(!owned, ready ? "its pipelines are not in the adopted revision" : "its tables or atlas are not there");
			return owned;
		}

		const void* ProgramSource()
		{
			return Engine::Global<RE::BSShader*>(Address::kDistantTreeShader);
		}

		// DistantTree's descriptors as the engine's main view uses them: colour Deferred and AlphaTest, depth Depth and AlphaTest.
		// A view's forward program uses AlphaTest alone.
		using TreeTechnique = SIE::ShaderCache::DistantTreeShaderTechniques;
		using TreeFlag = SIE::ShaderCache::DistantTreeShaderFlags;
		constexpr std::uint32_t kTreeAlphaTest = static_cast<std::uint32_t>(TreeFlag::AlphaTest);
		constexpr Api::DrawFamilyProgram kProgram{ .shaderType = static_cast<std::uint8_t>(RE::BSShader::Type::DistantTree),
			.name = "DistantTree",
			.label = "tree LOD",
			.keyName = "tree-lod",
			.sourcePath = "Data/Shaders/DistantTree.hlsl",
			.descriptors = { .colour = static_cast<std::uint32_t>(TreeFlag::Deferred) | kTreeAlphaTest,
				.depth = static_cast<std::uint32_t>(TreeTechnique::Depth) | kTreeAlphaTest,
				.forward = kTreeAlphaTest },
			.build = Api::DrawFamilyBuild::DepthThenEqualColour,
			.signature = Api::DrawFamilySignature::DrawInstanced };
		static_assert(kProgram.descriptors.colour == 0x10100 && kProgram.descriptors.depth == 0x10001 && kProgram.descriptors.forward == 0x10000,
			"tree LOD's descriptors are not the engine's (Deferred | AlphaTest, Depth | AlphaTest, AlphaTest)");

		void MainDeclare(Api::DrawFamilyDeclare& a_declare)
		{
			const auto* tables = TablesOf(a_declare.scene);
			if (!tables)
				return;
			const std::span<const org::SrvView> noViews{};  // Device-address reads need ordering, not a descriptor.
			auto& builder = a_declare.builder;
			a_declare.arguments[0] = builder.IndirectArguments(*tables->visible).Resource();
			a_declare.row = tables->drawRef;
			for (const auto& table : { tables->shapes, tables->instances, tables->meshes })
				builder.ShaderResource(*table, noViews);
			builder.ShaderResource(tables->draw, noViews);
		}

		// The CPU pipeline's main draw: the visible list's adopted version and the draw row's ref.
		bool MainDirect(Api::DrawFamilyDirect& a_draw)
		{
			const auto* tables = TablesOf(a_draw.scene);
			if (!tables || !tables->visible || !tables->drawRef || !a_draw.adopted.Names(*tables->visible))
				return false;
			const auto& version = a_draw.adopted.Of(*tables->visible).version;
			if (!version || !version->buffer)
				return false;
			a_draw.row = tables->drawRef;
			a_draw.arguments = version->buffer;
			return true;
		}

		// The pipelines are built late and rebuilt on a target change.
		void MainRevision(const Api::DrawFamilyRevision& a_revision, std::vector<std::uint64_t>& a_out)
		{
			a_out.push_back(reinterpret_cast<std::uintptr_t>(a_revision.pipelines.get()));
		}

		// The arguments come from the visible list's header.
		void MainRecord(const Api::DrawFamilyRecord& a_record)
		{
			using TreeInstances::VisibleHeader;
			const auto& pipelines = a_record.Drawn<FamilyPipelines>();
			const bool colour = a_record.pass == Api::DrawFamilyPass::Colour, phaseTwo = a_record.pass == Api::DrawFamilyPass::DepthPhaseTwo;
			std::uint32_t words[kDrawPushWords]{ a_record.row.viewSlot, a_record.row.byteOffset, phaseTwo ? 1u : 0u };
			const std::uint64_t arguments = colour ? offsetof(VisibleHeader, colour) : phaseTwo ? offsetof(VisibleHeader, phaseTwo) :
			                                                                                      offsetof(VisibleHeader, phaseOne);
			auto& commands = a_record.commands;
			commands.BindPipeline(colour ? pipelines.colour : pipelines.depth);
			commands.PushConstants(rhi::ShaderStage::AllGraphics, 0, kDrawPushBinding, 0, kDrawPushWords, words);
			commands.ExecuteIndirect(pipelines.drawSignature, a_record.arguments, arguments, {}, 0, 1);
		}
	}

	void RegisterFamily(Api::InstallContext& a_context)
	{
		a_context.RegisterDrawFamily({ .family = Api::DrawFamily::TreeInstances,
			.resources = TablesId(),
			.colourRange = "cs.dclf.colour.tree-lod",
			.frame = { .serve = &Serve, .decide = &Decide, .programSource = &ProgramSource },
			.main = { .declare = &MainDeclare, .revision = &MainRevision, .record = &MainRecord, .direct = &MainDirect },
			.faces = FacesContribution(),
			.program = kProgram });
	}
}
