// Render thread, except CullHiddenByUpdate, which runs at a capture point.

#include "Features/DrawcallLimitFix/Features/Reflection/ReflectionView.h"
#include "EnginePorts/Targets/EngineTargetSet.h"
#include "Features/DrawcallLimitFix/Features/Reflection/ReflectionFaces.h"
#include "ShaderCache.h"
#include "Snapshot/EngineReads.h"

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Extensions/Views.h"
#include "SceneRenderer/Gpu/Pipelines/DrawPipelines.h"
#include "SceneRenderer/Render/IndirectDraws.h"
#include "SceneRenderer/Settings/Toggles.h"

namespace DCLF::Features::Reflection
{
	namespace
	{
		using Technique = SIE::ShaderCache::LightingShaderTechniques;

		constexpr std::uint64_t TechniqueBit(Technique a_technique) { return std::uint64_t{ 1 } << static_cast<std::uint32_t>(a_technique); }

		/** @brief The colour format is unknown before the engine has made the cube. The depth is DCLF's own, at the engine's D24S8 precision. */
		ForwardTargets TakeCube(ReflectionFrame& a_reflection)
		{
			constexpr auto kCube = RE::RENDER_TARGETS_CUBEMAP::kREFLECTIONS;
			auto* renderer = CS_ENGINE_READ(Renderer, globals::game::renderer);
			a_reflection.cube.copy_from(renderer ? REX::W32::AsReal(renderer->GetRendererData().cubemapRenderTargets[kCube].texture) : nullptr);
			return { ::RenderGraph::Engine::Targets::AdoptedShape(::RenderGraph::Engine::Targets::Cubemap(kCube)).format, DXGI_FORMAT_D24_UNORM_S8_UINT };
		}
	}

	void FaceOriented(const ShadowCameras::Camera& a_camera, std::uint32_t a_face, std::uint32_t a_lodRoots, bool a_drawn)
	{
		auto& draws = IndirectDraws::Get();
		const auto* state = draws.ViewState(gView);
		if (!state)
			return;
		auto& reflection = FrameState();
		if (a_face >= kFaces)
			return;
		const auto targets = TakeCube(reflection);
		if (targets.colour == DXGI_FORMAT_UNKNOWN || !reflection.cube)
			return;
		if (!(state->targets == targets) && state->targets.colour != DXGI_FORMAT_UNKNOWN)
			logger::info("[DCLF] reflection faces' targets changed: colour {} -> {}, depth {} -> {}", static_cast<int>(state->targets.colour),
				static_cast<int>(targets.colour), static_cast<int>(state->targets.depth), static_cast<int>(targets.depth));
		draws.SetViewTargets(gView, targets);
		reflection.lodRoots = a_lodRoots;
		// Drawing the LOD would put new land over the old sky.
		if (!a_drawn)
			return;
		auto& face = reflection.faces[a_face];
		face = {};
		// No jitter and no previous camera, as the engine uploads it for a face.
		Draws::PerFrameBlock(a_camera, Draws::FrameBlockNow(), false, nullptr, face.perFrame.data());
		face.perFrameBytes = ShadowCameras::kBlockBytes;
		const auto* floats = reinterpret_cast<const float*>(face.perFrame.data());
		std::memcpy(face.viewProj.data(), floats + 32, sizeof(float) * 16);
		face.eye = { floats[160], floats[161], floats[162] };
		face.captured = true;
	}

	void Prepare(const Api::ViewPointContext& a_context)
	{
		// For every LOD slot the frame uses. A slot is missing from the faces until its pipeline is ready, a few frames later.
		auto& draws = IndirectDraws::Get();
		const auto* state = draws.ViewState(gView);
		if (!state)
			return;
		auto& reflection = FrameState();
		// Known before any face is drawn, so the reflection phase is the set's from the start.
		if (state->targets.colour == DXGI_FORMAT_UNKNOWN || !reflection.cube) {
			const auto targets = TakeCube(reflection);
			if (state->targets.colour == DXGI_FORMAT_UNKNOWN && targets.colour != DXGI_FORMAT_UNKNOWN) {
				draws.SetViewTargets(gView, targets);
				draws.PostViewInputs();
			}
		}
		const bool on = state->targets.colour != DXGI_FORMAT_UNKNOWN && Extensions::ViewRegistered(gView);
		if (on)
			DrawPipelines::Get().SetViewForwardTargets(gView, state->targets);
		// A root left out by bReflectLODLand, bReflectLODObjects or bReflectLODTrees also leaves out its techniques' slots, and the tree families'
		// faces draw nothing. The roots are the last captured faces', so a changed setting reaches the faces with the next revision.
		const std::uint32_t roots = reflection.lodRoots;
		std::uint64_t leftOut = 0;
		if (!(roots & ReflectionFaces::kReflectLand))
			leftOut |= TechniqueBit(Technique::LODLand) | TechniqueBit(Technique::LODLandNoise);
		if (!(roots & ReflectionFaces::kReflectObjects))
			leftOut |= TechniqueBit(Technique::LODObjects) | TechniqueBit(Technique::LODObjectHD);
		draws.SetViewTechniquesLeftOut(gView, leftOut);
		draws.SetViewRootsShown(gView, (roots & ReflectionFaces::kReflectTrees) ? ~0u : ~Api::ViewRootBit(Api::ViewRoot::LodTrees));
		static std::uint32_t loggedRoots = ReflectionFaces::kReflectAll;
		if (roots != loggedRoots) {
			loggedRoots = roots;
			logger::info("[DCLF] reflection faces draw LOD roots {:#x} (land 1, objects 2, trees 4)", roots);
		}
		if (on)
			(void)draws.ResolveViewPipelines(gView, *a_context.tables, a_context.catalog, {});
		draws.ResolveViewFaces(gView, on, a_context.catalog);
		// Not at the first face: that is drawn only in a view whose target its graph has, and it can come in play, with no load to hold it back, when
		// the game started in an interior.
		if (on && draws.SetUpView(gView))
			draws.ImportViewTarget(gView, reflection.cube.get());
		draws.DecideViewFaces(gView);
	}

	void CullHiddenByUpdate(Api::CullHiddenNodes& a_nodes)
	{
		// TESWaterReflections::Update (AE 32160) hides them while it renders the faces.
		if (auto* player = CS_ENGINE_READ(Player, RE::PlayerCharacter::GetSingleton()))
			a_nodes.Add(player->Get3D(false));
		if (auto* water = CS_ENGINE_READ(Water, RE::TESWaterSystem::GetSingleton())) {
			const RE::BSSpinLockGuard guard(water->lock);  // a cell's attach can add water from another thread
			for (const auto& object : water->waterObjects)
				if (object && object->shape)
					a_nodes.Add(object->shape.get());
		}
	}

	bool Covered(const Api::ViewCoverage& a_coverage)
	{
		// The faces are a snapshot component of this frame with their own frame constants, so no earlier commit has to be held.
		const auto& c = a_coverage;
		return c.main && c.epochsCovered && c.targetImported;
	}
}
