// Adapted from hakasapl/HorizonFix, WaterSkirt.cpp (GPL-3.0 with Modding Exception).
#include "Features/ExtendedHorizon.h"

#include "Coverage.h"
#include "Features/DrawcallLimitFix.h"
#include "Features/DrawcallLimitFix/Diagnostics/Zones.h"
#include "Globals.h"
#include "RenderGraph/Engine/Engine.h"
#include "ShaderCache.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/Publication.h"
#include "State.h"
#include "Utils/Game.h"
#include "Utils/GameThread.h"

#include <DirectXPackedVector.h>
#include <chrono>
#include <numbers>
#include <optional>

namespace
{
	using namespace HorizonWater;

	// Repeating a river rectangle or a shoreline mesh would leave stripes across the horizon.
	// Check flatness, aspect ratio and projected triangle area against the bounding rectangle.
	bool IsSolidWater(RE::BSTriShape* shape)
	{
		if (shape->GetType() == RE::BSGeometry::Type::kDynamicTriShape ||
			shape->GetType() == RE::BSGeometry::Type::kParticleShaderDynamicTriShape)
			return false;

		const auto& mesh = shape->GetTrishapeRuntimeData();
		const auto data = shape->GetGeometryRuntimeData().rendererData;
		if (!data || !mesh.vertexCount || !mesh.triangleCount)
			return false;

		// The engine also builds quads without readable CPU buffers. Only trust that topology
		// when we can't verify the mesh. Its bare float4 format omits VF_FULLPREC.
		const bool quad = mesh.vertexCount == 4 && mesh.triangleCount == 2;
		if (!data->rawVertexData || !data->rawIndexData)
			return quad;
		const auto desc = std::bit_cast<uint64_t>(data->vertexDesc);
		const size_t stride = (desc & 0xF) * sizeof(uint32_t);
		const bool full = data->vertexDesc.HasFlag(RE::BSGraphics::Vertex::VF_FULLPREC) || desc == 0x0000100000000004ULL;
		if (stride < (full ? 3 * sizeof(float) : 3 * sizeof(uint16_t)))
			return false;

		std::vector<RE::NiPoint3> positions(mesh.vertexCount);
		RE::NiPoint3 lo{ FLT_MAX, FLT_MAX, FLT_MAX };
		RE::NiPoint3 hi{ -FLT_MAX, -FLT_MAX, -FLT_MAX };
		const auto* vertex = data->rawVertexData;
		for (auto& p : positions) {
			if (full) {
				std::memcpy(&p.x, vertex, 3 * sizeof(float));
			} else {
				using DirectX::PackedVector::XMConvertHalfToFloat;
				uint16_t halves[3];
				std::memcpy(halves, vertex, sizeof(halves));
				p = { XMConvertHalfToFloat(halves[0]), XMConvertHalfToFloat(halves[1]), XMConvertHalfToFloat(halves[2]) };
			}
			vertex += stride;
			lo.x = std::min(lo.x, p.x);
			lo.y = std::min(lo.y, p.y);
			lo.z = std::min(lo.z, p.z);
			hi.x = std::max(hi.x, p.x);
			hi.y = std::max(hi.y, p.y);
			hi.z = std::max(hi.z, p.z);
		}

		const auto extent = hi - lo;
		const float halfDiagonal = 0.5f * std::hypot(extent.x, extent.y);
		const float radius = shape->GetModelData().modelBound.radius;
		if (radius <= 0 || halfDiagonal < 0.5f * radius || halfDiagonal > 2.0f * radius)
			return quad;  // Stale CPU copy
		const float side = std::max(extent.x, extent.y);
		if (side <= 1.0f || std::min(extent.x, extent.y) < 0.98f * side || extent.z > std::max(1.0f, side * 0.001f))
			return false;

		double twiceArea = 0.0;
		const auto* indices = data->rawIndexData;
		for (uint32_t i = 0; i < mesh.triangleCount; ++i, indices += 3) {
			if (indices[0] >= mesh.vertexCount || indices[1] >= mesh.vertexCount || indices[2] >= mesh.vertexCount)
				return false;
			const auto a = positions[indices[1]] - positions[indices[0]];
			const auto b = positions[indices[2]] - positions[indices[0]];
			twiceArea += std::abs(double(a.x) * b.y - double(a.y) * b.x);
		}
		return twiceArea >= 2.0 * 0.98 * extent.x * extent.y;
	}

	RE::BSTriShape* FindDonor(RE::NiNode* waterRoot)
	{
		RE::BSTriShape* best = nullptr;
		RE::BSVisit::TraverseScenegraphGeometries(waterRoot, [&](RE::BSGeometry* geometry) {
			auto shape = geometry->AsTriShape();
			if (shape && shape->worldBound.radius > 0 && shape->world.scale > 0 && shape->name != ExtendedHorizon::kTileName) {
				const auto count = shape->GetTrishapeRuntimeData().vertexCount;
				if ((!best || count < best->GetTrishapeRuntimeData().vertexCount ||
						(count == best->GetTrishapeRuntimeData().vertexCount && shape->worldBound.radius > best->worldBound.radius)) &&
					IsSolidWater(shape))
					best = shape;
			}
			return RE::BSVisit::BSVisitControl::kContinue;
		});
		return best;
	}

	struct Tile
	{
		float x, y, size;
		int block = -1;
		int subtile = -1;

		bool Covered(const Coverage& coverage) const
		{
			if (block < 0)
				return false;
			// A pure void block needs just one draw. Otherwise use the finer grid, yielding
			// to the game's terrain and water only where the whole subtile is accounted for.
			if (subtile < 0)
				return coverage.touched[block];
			return !coverage.touched[block] || coverage.cells[block][subtile] == UINT16_MAX;
		}
	};

	/** @brief The resolved scene settings, as the game thread last received them. */
	struct Control
	{
		bool enabled = false;
		int radius = 0;
		int quality = 0;
		std::optional<float> heightOverride;
		std::vector<std::string> allowedWorldspaces;
		bool operator==(const Control&) const = default;
	};

	// Only the main thread touches this: the scene graph, the donor, the map coverage and the settings it received.
	struct WaterSkirt final : RE::BSTEventSink<RE::MenuOpenCloseEvent>
	{
		Control control;
		float farWaterDistance = 0.0f;       // the radius while the skirt is shown, read by the snapshot's capture
		RE::TESWorldSpace* world = nullptr;  // the exterior the skirt was built for
		const RE::TESWorldSpace* checkedWorld = nullptr;
		bool checkedAllowed = false;
		RE::NiPointer<RE::NiNode> root;
		RE::NiPointer<RE::BSPortalGraph> graph;
		RE::NiPointer<RE::BSTriShape> donor;
		std::vector<Tile> tiles;
		Coverage map;
		RE::NiPoint3 center{};
		int radius = 0;
		int quality = 0;
		bool mapOpen = false;
		bool mainMenuOpen = false;
		bool loading = false;
		std::chrono::steady_clock::time_point nextSearch{};

		/** @brief Whether the list holds the world itself, not its LOD parent: walled cities can inherit Tamriel's water. */
		bool IsAllowed(const RE::TESWorldSpace* a_world)
		{
			if (a_world != checkedWorld) {
				checkedWorld = a_world;
				checkedAllowed = Util::IsWorldspaceListed(control.allowedWorldspaces, a_world);
			}
			return checkedAllowed;
		}

		void Detach()
		{
			if (graph) {
				auto& list = graph->alwaysRenderChildren;
				const auto it = std::ranges::find_if(list, [&](const auto& child) { return child.get() == root.get(); });
				if (it != list.end())
					list.erase(it);
				graph.reset();
			}
			if (root && root->parent)
				root->parent->DetachChild(root.get());
		}

		void Clear()
		{
			farWaterDistance = 0.0f;
			world = nullptr;
			Detach();
			root.reset();
			donor.reset();
			tiles.clear();
			radius = 0;
			nextSearch = {};
		}

		void Attach(RE::TES* tes)
		{
			// Drawcall Limit Fix lists the water under the LOD water root itself and reads no portal graph.
			if (RenderGraph::Engine::GraphMode()) {
				if (root->parent != tes->objLODWaterRoot) {
					Detach();
					tes->objLODWaterRoot->AttachChild(root.get(), true);
				}
				return;
			}
			// Both the main view and the water mask/motion-vector pass traverse this list.
			// A cell transition can replace the portal graph or clear the existing list.
			const auto scene = RE::BSShaderManager::State::GetSingleton().shadowSceneNode[0];
			const auto current = scene ? scene->GetRuntimeData().portalGraph : nullptr;
			const auto fallback = tes->lodLandRoot ? tes->lodLandRoot : tes->objLODWaterRoot;
			if (current != graph.get() || (root->parent && root->parent != fallback))
				Detach();
			if (current) {
				graph.reset(current);
				auto& list = current->alwaysRenderChildren;
				if (std::ranges::none_of(list, [&](const auto& child) { return child.get() == root.get(); }))
					list.push_back(RE::NiPointer<RE::NiAVObject>{ root.get() });
			} else if (!root->parent) {
				fallback->AttachChild(root.get(), true);
			}
		}

		void LayoutTile(float x, float y, float size, int splits)
		{
			const float half = 0.5f * size;
			const float dx = std::abs(x);
			const float dy = std::abs(y);
			const auto inside = [this](float a, float b) {
				return a * a + b * b <= static_cast<float>(radius) * radius;
			};
			if (!splits) {
				if (inside(dx, dy))
					tiles.push_back({ x, y, size });
				return;
			}
			if (!inside(std::max(0.0f, dx - half), std::max(0.0f, dy - half)))
				return;
			if (inside(dx + half, dy + half)) {
				tiles.push_back({ x, y, size });
				return;
			}
			// Only tiles straddling the circular rim need subdivision.
			const float quarter = half * 0.5f;
			for (const float sx : { -quarter, quarter })
				for (const float sy : { -quarter, quarter })
					LayoutTile(x + sx, y + sy, half, splits - 1);
		}

		void BuildLayout()
		{
			radius = control.radius;
			quality = control.quality;
			tiles.clear();
			const int span = static_cast<int>(std::ceil(radius / kTileSize)) + 1;
			for (int y = -span; y <= span; ++y) {
				for (int x = -span; x <= span; ++x) {
					if (std::abs(x) > 1 || std::abs(y) > 1) {
						LayoutTile(x * kTileSize, y * kTileSize, kTileSize, quality);
						continue;
					}
					const int block = (y + 1) * 3 + x + 1;
					tiles.push_back({ x * kTileSize, y * kTileSize, kTileSize, block });
					constexpr float size = kSubtileCells * kCellSize;
					constexpr float offset = (kDivisions - 1) * 0.5f;
					for (int i = 0; i < Coverage::kSubtilesPerBlock; ++i) {
						tiles.push_back({ x * kTileSize + (i % kDivisions - offset) * size,
							y * kTileSize + (i / kDivisions - offset) * size, size, block, i });
					}
				}
			}
		}

		bool ResizeSkirt()
		{
			// NiTArray can grow by a single element at a time. Reserve the full new layout
			// in one allocation, moving existing clones when increasing the rim quality.
			if (tiles.size() > UINT16_MAX)
				return false;
			if (!root || root->GetChildren().capacity() < tiles.size()) {
				RE::NiPointer<RE::NiNode> replacement{ RE::NiNode::Create(static_cast<uint16_t>(tiles.size())) };
				if (!replacement)
					return false;
				if (root) {
					Detach();
					for (auto count = root->GetChildren().size(); count > 0; --count) {
						RE::NiPointer<RE::NiAVObject> child;
						root->DetachChildAt(count - 1, child);
						replacement->AttachChild(child.get(), false);
					}
				}
				root = std::move(replacement);
				root->name = "CS_ExtendedHorizon";
				root->GetFlags().set(RE::NiAVObject::Flag::kAlwaysDraw);
			}

			// The root exclusively owns a dense array of clones. Reuse them across edits.
			auto& children = root->GetChildren();
			for (auto count = children.size(); count > tiles.size(); --count)
				root->DetachChildAt(count - 1);
			for (size_t i = children.size(); i < tiles.size(); ++i) {
				RE::NiCloningProcess cloning{};
				cloning.scale = { 1.0f, 1.0f, 1.0f };
				const RE::NiPointer<RE::NiObject> clone{ donor->CreateClone(cloning) };
				if (!clone)
					return false;
				donor->ProcessClone(cloning);
				const auto tile = clone->AsGeometry();
				if (!tile)
					return false;
				tile->name = ExtendedHorizon::kTileName;
				// The engine tests against the short game frustum. Cull with the true size below.
				tile->GetFlags().set(RE::NiAVObject::Flag::kAlwaysDraw);
				tile->GetModelData().modelBound.radius = 1.0e9f;
				root->AttachChild(tile, false);
			}

			// BTR water is axis-aligned; its model radius is the square's half-diagonal.
			const float invScale = 1.0f / donor->world.scale;
			const auto modelCenter = (donor->worldBound.center - donor->world.translate) * invScale;
			const float side = donor->worldBound.radius * invScale * std::numbers::sqrt2_v<float>;
			if (!(side >= 1.0f))
				return false;
			for (uint16_t i = 0; i < tiles.size(); ++i) {
				auto& local = children[i]->local;
				local.scale = tiles[i].size / side;
				local.translate = RE::NiPoint3{ tiles[i].x, tiles[i].y, 0.0f } - modelCenter * local.scale;
			}
			return true;
		}

		void Update(RE::TES* tes, const RE::NiPoint3& player, float height, RE::NiCamera* camera)
		{
			if (!donor) {
				// Water LOD may stream in after the scene has become active.
				const auto now = std::chrono::steady_clock::now();
				if (now < nextSearch)
					return;
				nextSearch = now + std::chrono::seconds(1);
				donor.reset(FindDonor(tes->objLODWaterRoot));
				if (!donor)
					return;
			}

			const bool first = !root;
			const bool relayout = first || radius != control.radius || quality != control.quality;
			if (relayout) {
				// A detached skirt is captured whole when it is attached again, so its tiles need no transform events.
				if (root && RenderGraph::Engine::GraphMode())
					Detach();
				BuildLayout();
				if (!ResizeSkirt()) {
					Clear();
					nextSearch = std::chrono::steady_clock::now() + std::chrono::seconds(1);
					return;
				}
			}

			const int bx = static_cast<int>(std::floor(player.x / kTileSize));
			const int by = static_cast<int>(std::floor(player.y / kTileSize));
			const int originX = (bx - 1) * kBlockCells;
			const int originY = (by - 1) * kBlockCells;
			const RE::NiPoint3 target{ (bx + 0.5f) * kTileSize, (by + 0.5f) * kTileSize, height };
			if (first || center.x != target.x || center.y != target.y)
				map.ReadMap(world, originX, originY);
			if (relayout || center != target) {
				if (RenderGraph::Engine::GraphMode())
					Detach();
				center = target;
				root->local.translate = center;
				RE::NiUpdateData update{};
				root->Update(update);
			}
			Attach(tes);

			auto coverage = map;
			coverage.AddWater(originX, originY);
			// Extend only our copy of the far plane. The side and near planes then operate on
			// real tile bounds without projecting every tile back towards the camera.
			auto view = camera->GetRuntimeData2().viewFrustum;
			view.fFar = (center - camera->world.translate).Length() + radius + kTileSize;
			RE::NiFrustumPlanes frustum{};
			Util::ComputeFrustumPlanes(frustum, view, camera->world);
			// The graph can draw with a later camera than this one. The extra tenth of the distance covers about six degrees of turn.
			const float turnSlack = RenderGraph::Engine::GraphMode() ? 0.1f : 0.0f;
			const auto& children = root->GetChildren();
			for (uint16_t i = 0; i < tiles.size(); ++i) {
				const auto& tile = tiles[i];
				const RE::NiPoint3 position{ center.x + tile.x, center.y + tile.y, center.z };
				// One side length leaves slack over the half-diagonal for camera motion.
				const float slack = turnSlack * (position - camera->world.translate).Length();
				const bool hide = tile.Covered(coverage) || !Util::IsSphereInFrustum(frustum, position, tile.size + slack);
				if (children[i]->GetAppCulled() != hide)
					DrawcallLimitFix::WriteHidden(children[i].get(), hide);
			}
			if (root->GetAppCulled())
				DrawcallLimitFix::WriteHidden(root.get(), false);
			farWaterDistance = static_cast<float>(radius);
		}

		RE::BSEventNotifyControl ProcessEvent(const RE::MenuOpenCloseEvent* event, RE::BSTEventSource<RE::MenuOpenCloseEvent>*) override
		{
			// The map pauses sky updates and renders the local map with its own camera.
			// Only show the root again after checking the fast-travel destination.
			if (!event)
				return RE::BSEventNotifyControl::kContinue;
			if (event->menuName == RE::MapMenu::MENU_NAME) {
				mapOpen = event->opening;
				if (mapOpen && root) {
					DrawcallLimitFix::WriteHidden(root.get(), true);
					farWaterDistance = 0.0f;
				}
			} else if (event->menuName == RE::MainMenu::MENU_NAME || event->menuName == RE::LoadingMenu::MENU_NAME) {
				(event->menuName == RE::MainMenu::MENU_NAME ? mainMenuOpen : loading) = event->opening;
				if (event->opening)
					Clear();
			}
			return RE::BSEventNotifyControl::kContinue;
		}
	} skirt;
}

void ExtendedHorizon::DataLoaded()
{
	if (auto ui = CS_ENGINE_READ(UI, Other, RE::UI::GetSingleton()))
		ui->AddEventSink<RE::MenuOpenCloseEvent>(&skirt);
}

void ExtendedHorizon::GameReset()
{
	skirt.Clear();
}

void ExtendedHorizon::Reset()
{
	// Scene Manager applies the resolved settings on the render thread. Send only changes.
	static Control sent;
	Control next;
	const auto state = globals::state;
	if (userSettings.Enabled && globals::shaderCache->IsEnabled() && state->enableVShaders && state->enablePShaders &&
		state->ShaderEnabled(RE::BSShader::Type::Water)) {
		next.enabled = true;
		next.radius = userSettings.WaterSkirtRadius;
		next.quality = userSettings.WaterSkirtRimQuality;
		if (userSettings.OverrideWaterHeight)
			next.heightOverride = userSettings.WaterHeight;
		next.allowedWorldspaces = userSettings.AllowedWorldspaces;
	}
	if (sent == next)
		return;
	sent = next;
	GameThread::Write(GameWrite::kExtendedHorizonSettings, [this, next = std::move(next)]() mutable {
		skirt.control = std::move(next);
		skirt.checkedWorld = nullptr;
		OnSkyUpdate();
	});
}

void ExtendedHorizon::OnSkyUpdate()
{
	DCLF_ZONE("CS.ExtendedHorizon.Update");
	if (skirt.mapOpen)
		return;
	const auto& control = skirt.control;
	const auto tes = CS_ENGINE_READ(TES, CapturePoint, RE::TES::GetSingleton());
	const auto world = control.enabled && !skirt.mainMenuOpen && !skirt.loading && tes && !tes->interiorCell && tes->objLODWaterRoot ?
	                       tes->GetRuntimeData2().worldSpace :
	                       nullptr;
	if (!world || !skirt.IsAllowed(world)) {
		skirt.Clear();
		return;
	}
	if (skirt.world != world) {
		skirt.Clear();
		skirt.world = world;
	}
	const float height = control.heightOverride ? *control.heightOverride : GetLODWaterHeight(world);
	const auto player = CS_ENGINE_READ(Player, CapturePoint, RE::PlayerCharacter::GetSingleton());
	const auto camera = CS_ENGINE_READ(Camera, CapturePoint, RE::Main::WorldRootCamera());
	if (!player || !camera || !std::isfinite(height) || std::abs(height) > kMaxHeight) {
		skirt.Clear();
		return;
	}
	skirt.Update(tes, player->GetPosition(), height, camera);
}

void ExtendedHorizon::Capture(Snapshot::Builder& a_builder)
{
	DCLF_ZONE("CS.ExtendedHorizon.Capture");
	if (!globals::features::extendedHorizon.loaded)
		return;
	Block block{ .farWaterDistance = skirt.farWaterDistance };
	const auto tes = CS_ENGINE_READ(TES, CapturePoint, RE::TES::GetSingleton());
	if (const auto world = tes && !tes->interiorCell ? tes->GetRuntimeData2().worldSpace : nullptr) {
		block.automaticHeight = GetLODWaterHeight(world);
		block.hasHeight = std::isfinite(block.automaticHeight) && std::abs(block.automaticHeight) <= kMaxHeight;
		if (!block.hasHeight)
			block.automaticHeight = 0.0f;
	}
	a_builder.Set(std::move(block));
}

ExtendedHorizon::Settings ExtendedHorizon::GetCommonBufferData() const
{
	// The map's frames can repeat the last world update's blocks, taken before the skirt was hidden.
	const auto& snapshot = Snapshot::Current();
	const Block* block = loaded && snapshot && !snapshot->menus.map ? Snapshot::CurrentBlock<Block>() : nullptr;
	return { .farWaterDistance = block ? block->farWaterDistance : 0.0f };
}
