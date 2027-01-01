// The local map's scene for CS (LocalMapRenderer::Render, AE 16335, SE 16094): its camera and roots as the render reads
// them, CS's visibility for its ortho camera (a sphere cull, no engine cull), and the pass each visible geometry makes.

#include "Compat/Compat.h"
#include "Features/DrawcallLimitFix/Features/MenuViews/MenuScenes.h"
#include "Features/DrawcallLimitFix/Features/MenuViews/SceneWalk.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/EngineAccess/Family/DrawHelpers.h"
#include "SceneRenderer/Shading/MaterialPort.h"
#include "Snapshot/ShadowCameras.h"

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "Globals.h"
#include "State.h"
#include "Utils/ShaderDescriptor.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <utility>
#include <vector>

namespace DCLF::Features::MenuViews::Scenes::Native
{
	namespace
	{
		using Engine::At;
		using Engine::Global;

		// The fog of war batch runs while this byte is set (AE 359696, SE 501260).
		constexpr Engine::Offset kFogOfWar{ { 359696 }, { 501260 } };
		// The main ShadowSceneNode's portal graph, which the main camera walk binds to the first list process's entry, and the graph's
		// list the render culls (AE 76561).
		constexpr std::size_t kSceneNodeGraph = 0x228;
		constexpr std::size_t kGraphList = 0x58;
		// A cell's node children the render culls, in its order (the table at AE 188663). Child 2 is the land.
		constexpr std::array<std::uint32_t, 4> kCellChildren{ 2, 3, 6, 7 };
		constexpr std::uint32_t kLandChild = 2;
		// ShadowSceneNode[0]'s children the render culls after the portal graph's list, in its order.
		constexpr std::array<std::uint32_t, 2> kSceneChildren{ 9, 8 };

		RE::NiAVObject* ChildOf(RE::NiAVObject* a_object, std::uint32_t a_index)
		{
			auto* node = a_object ? a_object->AsNode() : nullptr;
			if (!node || a_index >= node->GetChildren().size())
				return nullptr;
			return node->GetChildren()[static_cast<std::uint16_t>(a_index)].get();
		}

		/** @brief A cell's node children (AE 16343): {2 when the worldspace has land, 3, 6, 7}, culled shown by the frustum. */
		void AddCell(RE::TESObjectCELL* a_cell, bool a_land, std::vector<LocalMapRoot>& a_out)
		{
			if (!a_cell || !a_cell->GetRuntimeData().loadedData)
				return;
			auto* cell3D = a_cell->GetRuntimeData().loadedData->cell3D.get();
			for (const auto index : kCellChildren)
				if (index != kLandChild || a_land)
					if (auto* child = ChildOf(cell3D, index))
						a_out.push_back({ child, true });
		}
	}

	LocalMapScene CollectLocalMap(const void* a_renderer)
	{
		LocalMapScene scene;
		const auto* renderer = static_cast<const RE::LocalMapMenu::LocalMapCullingProcess*>(a_renderer)->GetRendererData();
		scene.camera = renderer->camera.camera.get();
		scene.fogRoot = renderer->unk30358.get();  // the fog of war's root
		scene.fogOfWar = Global<std::uint8_t>(kFogOfWar) != 0;
		auto* tes = RE::TES::GetSingleton();
		auto* interior = tes ? tes->interiorCell : nullptr;
		auto* worldSpace = tes ? tes->GetRuntimeData2().worldSpace : nullptr;
		// Land draws unless the worldspace has fixed dimensions (flag 0x40); water only in an exterior that is not a small world
		// (worldspace flag 1). Local Map Upgrade draws the water of small worlds too.
		const bool land = !worldSpace || !worldSpace->flags.any(RE::TESWorldSpace::Flag::kFixedDimensions);
		const bool smallWorld = worldSpace && worldSpace->flags.any(RE::TESWorldSpace::Flag::kSmallWorld);
		scene.water = !interior && (!smallWorld || Compat::IsLoaded(Compat::Mod::LocalMapUpgrade));
		// The loaded cells, or the interior cell; an exterior adds its worldspace's attached sky cell.
		if (interior)
			AddCell(interior, land, scene.roots);
		else if (tes && tes->gridCells) {
			const auto* grid = tes->gridCells;
			for (std::uint32_t x = 0; x < grid->length; ++x)
				for (std::uint32_t y = 0; y < grid->length; ++y)
					if (auto* cell = grid->GetCell(x, y); cell && cell->cellState == RE::TESObjectCELL::CellState::kAttached)
						AddCell(cell, land, scene.roots);
			if (auto* sky = worldSpace ? worldSpace->GetSkyCell() : nullptr; sky && sky->cellState == RE::TESObjectCELL::CellState::kAttached)
				AddCell(sky, land, scene.roots);
		}
		// The main camera's portal graph list. CS skips the walk that binds the graph to the first list process's entry, so it is
		// read from the scene node.
		if (auto* sceneNode = Global<std::byte*>(Engine::Address::kShadowSceneNode))
			if (auto* graph = At<std::byte*>(sceneNode, kSceneNodeGraph)) {
				const auto& list = At<RE::BSTArray<RE::NiPointer<RE::NiAVObject>>>(graph, kGraphList);
				for (const auto& object : list)
					if (object)
						scene.roots.push_back({ object.get(), false });
			}
		// ShadowSceneNode[0]'s children 9 and 8 (object and tree LOD).
		auto* sceneNode = RE::BSShaderManager::State::GetSingleton().shadowSceneNode[0];
		for (const auto index : kSceneChildren)
			if (auto* child = ChildOf(sceneNode, index))
				scene.roots.push_back({ child, false });
		return scene;
	}

	void LocalMapVisible(std::span<const LocalMapRoot> a_roots, const RE::NiCamera& a_camera, std::vector<RE::BSGeometry*>& a_out)
	{
		a_out.clear();
		ShadowCameras::Planes planes;
		ShadowCameras::FrustumPlanes(const_cast<RE::NiCamera&>(a_camera).GetRuntimeData2().viewFrustum, a_camera.world, planes);
		const SceneWalk walk{ .billboards = &a_camera };
		const auto visit = [&](RE::BSGeometry& a_geometry, std::int32_t) { a_out.push_back(&a_geometry); };
		for (const auto& root : a_roots) {
			if (!root.object)
				continue;
			if (!root.cell)
				WalkScene(root.object, walk, [](const RE::NiAVObject&) { return true; }, visit);
			else if (auto* geometry = root.object->AsGeometry())
				a_out.push_back(geometry);
			else if (auto* node = root.object->AsNode())
				WalkChildren(*node, walk, [&](const RE::NiAVObject& a_object) { return !Family::Outside(a_object.worldBound, planes); }, visit);
		}
	}

	LocalMapPass LocalMapPassOf(const RE::BSGeometry& a_geometry, View a_view, bool a_water)
	{
		using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
		const auto* property = a_geometry.GetGeometryRuntimeData().shaderProperty.get();
		if (!property)
			return LocalMapPass::None;
		if (netimmerse_cast<const RE::BSLightingShaderProperty*>(property)) {
			// GetRenderPasses_LocalMap hands a landscape property to its own GetRenderPasses (vtable +0x150); the fog of war's mode has none.
			if (property->flags.any(Flag::kMultiTextureLandscape))
				return a_view == View::LocalMap ? LocalMapPass::Land : LocalMapPass::None;
			return LocalMapPass::Utility;
		}
		if (a_view != View::LocalMap)
			return LocalMapPass::None;
		if (netimmerse_cast<const RE::BSWaterShaderProperty*>(property))
			return a_water ? LocalMapPass::Water : LocalMapPass::None;
		if (netimmerse_cast<const RE::BSDistantTreeShaderProperty*>(property))
			return LocalMapPass::Tree;
		return LocalMapPass::None;
	}

	LocalMapTreeDetail::LocalMapTreeDetail()
	{
		// The tree manager's call with 1 (AE 27097): each loaded tree's switch node (+0x180) shows its child 1, or its last.
		auto* manager = RE::BSTreeManager::GetSingleton();
		if (!manager)
			return;
		for (const auto& tree : manager->loadedTrees) {
			auto* node = tree ? At<std::byte*>(tree.get(), 0x180) : nullptr;
			if (!node)
				continue;
			const auto size = At<std::uint16_t>(node, 0x124);
			if (!size)
				continue;
			const auto index = (std::min)(1, static_cast<int>(size) - 1);
			if (auto& shown = At<std::int32_t>(node, 0x12C); index > -2 && index < static_cast<int>(At<std::uint16_t>(node, 0x122)) && shown != index)
				changed.emplace_back(&shown, std::exchange(shown, index));
		}
	}

	LocalMapTreeDetail::~LocalMapTreeDetail()
	{
		for (const auto& [shown, index] : changed)
			*shown = index;
	}

	Inputs SampleLocalMapInputs(const RE::NiCamera& a_camera)
	{
		// kLOCAL_MAP_SWAP stores the shaders' output in 8 bits and ISLocalMap reads it as it is, with no exposure or tonemapping, so a
		// physical sun would saturate it: everything the map draws is lit in the engine's own units.
		// The render makes ShadowSceneNode[0] its accumulator's scene node (+0x148): the land's lights and fog are the world's.
		auto in = SampleSceneInputs(RE::BSShaderManager::State::GetSingleton().shadowSceneNode[0], a_camera, nullptr,
			GeometryPort::Units::Engine);
		in.localMap = true;
		// EyePosition is the current accumulator's eye less posAdjust (AE 107300 +0x10EC); the local map's accumulator keeps a zero eye, so
		// the land reads the camera's position negated.
		for (std::uint32_t c = 0; c < 3; ++c)
			in.pipeline.eyePosition[c] = 0.0f - (&in.eye.x)[c];
		return in;
	}

	Water::Port::FrameInputs SampleLocalMapWater(const Inputs& a_in, bool a_water)
	{
		auto f = Water::Port::CaptureFrame();
		// SetCameraData put the local map camera in the shadow state: posAdjust is its eye, no previous one, its own matrices.
		f.posAdjust = { a_in.eye.x, a_in.eye.y, a_in.eye.z };
		f.previousPosAdjust = {};
		f.viewProj = a_in.camera.viewProj;
		f.proj00 = a_in.camera.proj[0];
		f.proj11 = a_in.camera.proj[5];
		// SubmitAccumulator makes the local map camera the current camera (CameraDataWater's planes); its accumulator's eye stays zero.
		f.cameraNear = a_in.camera.frustum.fNear;
		f.cameraFar = a_in.camera.frustum.fFar;
		f.eyePosition = {};
		f.waterEnabled = a_water;
		f.localMapPasses = true;
		f.rawWater = false;
		f.mapMenuOpen = true;
		f.linearLighting = false;
		return f;
	}

	namespace
	{
		// BSWaterShaderMaterial's first normal map (SetupGeometry).
		constexpr std::size_t kNormal1 = 0x40;
		// The water shader (GetRenderPasses' pass shader).
		constexpr Engine::Offset kWaterShader{ { 415108 }, { 528163 } };

		/** @brief Writes a port row group into latch rows. */
		template <std::size_t N>
		void PutRows(const std::array<Water::Port::Row, N>& a_rows, float (*a_out)[4])
		{
			for (std::size_t r = 0; r < N; ++r)
				std::ranges::copy(a_rows[r], a_out[r]);
		}
	}

	RE::BSShader* WaterShader()
	{
		return Global<RE::BSShader*>(kWaterShader);
	}

	bool WaterFactsOf(const RE::BSGeometry& a_geometry, WaterFacts& a_out, std::string& a_why)
	{
		a_out = {};
		const auto* property = netimmerse_cast<const RE::BSWaterShaderProperty*>(a_geometry.GetGeometryRuntimeData().shaderProperty.get());
		const auto* material = property ? static_cast<const RE::BSWaterShaderMaterial*>(property->material) : nullptr;
		if (!material || material->GetType() != RE::BSShaderMaterial::Type::kWater || a_geometry.GetType().get() != RE::BSGeometry::Type::kTriShape) {
			a_why = "not a water TriShape with a water material";
			return false;
		}
		a_out.object = Water::Port::CaptureObject(*property, a_geometry);
		const auto bytes = Water::Port::BytesOf(*material);
		std::ranges::copy(bytes, a_out.material.begin());
		// The texture LOD's pixel stage reads: t4, the first normal map (or the white texture).
		const void* normals = nullptr;
		std::memcpy(&normals, bytes.data() + kNormal1, sizeof(normals));
		a_out.normals = MaterialPort::ViewOf(normals ? normals : Global<const void*>(Water::Port::Address::kWhiteTexture));
		return true;
	}

	bool ComputeWater(const Water::Port::FrameInputs& a_frame, const WaterFacts& a_facts, WaterResult& a_out, std::string& a_why)
	{
		namespace Port = Water::Port;
		a_out = {};
		auto* shader = WaterShader();
		if (!shader) {
			a_why = "no water shader";
			return false;
		}
		const auto& object = a_facts.object;
		// The local map's pass: LOD with normal texture coordinates, +1 with vertex colours. The engine's local map passes carry
		// no Reflections or Cubemap bit, whatever the property's flags 0x40 and 0x4000.
		const std::uint32_t descriptor = 0x4802u + (((object.vertexDescLow >> 0x16) & 0x3Cu) ? 1u : 0u);
		std::uint32_t pixel = descriptor;
		a_out.vertex = descriptor;
		globals::state->ModifyShaderLookup(*shader, a_out.vertex, pixel);
		const auto rows = Port::Assemble(Port::EvaluateTechnique(descriptor, a_frame), Port::EvaluateMaterial(a_facts.material, a_frame), Port::EvaluateObject(object, descriptor, a_frame),
			Port::EvaluateGeometry(object, a_frame));
		auto& c = a_out.constants;
		PutRows(rows.vsTechnique, c.vsTechnique);
		PutRows(rows.vsMaterial, c.vsMaterial);
		PutRows(rows.vsGeometry, c.vsGeometry);
		PutRows(rows.psTechnique, c.psTechnique);
		PutRows(rows.psMaterial, c.psMaterial);
		PutRows(rows.psGeometry, c.psGeometry);
		// The local map's water draws find TextureProj (PS b2 c0-c3) zero; LOD's pixel stage reads none of it.
		std::memset(c.psGeometry, 0, 4 * sizeof(c.psGeometry[0]));
		// CS's permutation block, as its BeginTechnique hook sets it for the engine's draws.
		const auto& permutation = globals::state->permutationData;
		c.descriptors[0] = descriptor;
		c.descriptors[1] = Util::ShaderDescriptor::UploadedPixelDescriptor(descriptor, pixel, State::GetRuntimePixelBits(*shader));
		c.descriptors[2] = permutation.ExtraShaderDescriptor;
		c.descriptors[3] = permutation.ExtraFeatureDescriptor;
		// The states: SetupGeometry's water stencil test (mode 30, reference 1) and depth test without write; the batch leaves no blend,
		// colour writes (mode 1) and no culling.
		a_out.state = { .blend = 0, .write = 1, .depth = 1, .cull = 0, .stencil = 30, .stencilRef = 1 };
		return true;
	}
}
