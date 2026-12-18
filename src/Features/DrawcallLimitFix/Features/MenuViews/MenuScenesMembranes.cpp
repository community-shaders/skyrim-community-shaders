// The main pass's world membranes in both graph modes: the shader effects' membrane passes, computed as the menu scenes' are
// (MenuScenesNative.cpp), drawn into kMAIN at the end of the opaque pass. The game half copies what they read into the frame ticket.

// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "Features/DrawcallLimitFix/Core/Engine/Capture/SceneCapture.h"
#include "Features/DrawcallLimitFix/Core/Engine/Lifetime.h"
#include "Features/DrawcallLimitFix/Core/Engine/SkinPalettes.h"
#include "Features/DrawcallLimitFix/Core/Engine/SkinPartitions.h"
#include "Features/DrawcallLimitFix/Core/Extensions/MaterialPorts.h"
#include "Features/DrawcallLimitFix/Core/Gpu/FrameValues.h"
#include "Features/DrawcallLimitFix/Core/Gpu/GpuResources.h"
#include "Features/DrawcallLimitFix/Core/Handoff/ShadowViews.h"
#include "Features/DrawcallLimitFix/Core/Render/FrameDriver.h"
#include "Features/DrawcallLimitFix/Core/Render/Resources/GpuLayouts.h"
#include "Features/DrawcallLimitFix/Core/Render/Shadow/ShadowCameras.h"
#include "Features/DrawcallLimitFix/Core/Scene/FrameView/FrameView.h"
#include "Features/DrawcallLimitFix/Core/Scene/Model/Tables.h"
#include "Features/DrawcallLimitFix/Core/Shading/ConstantEvaluator.h"
#include "Features/DrawcallLimitFix/Core/Shading/EngineShaders.h"
#include "Features/DrawcallLimitFix/Core/Shading/FrameGlobals.h"
#include "Features/DrawcallLimitFix/Core/Shading/GeometryPort.h"
#include "Features/DrawcallLimitFix/Core/Shading/LightingConstants.h"
#include "Features/DrawcallLimitFix/Core/Shading/LightingDescriptors.h"
#include "Features/DrawcallLimitFix/Core/Shading/MaterialPort.h"
#include "Features/DrawcallLimitFix/Core/Shading/MaterialSources.h"
#include "Features/DrawcallLimitFix/Features/MenuViews/MenuScenes.h"
#include "Features/DrawcallLimitFix/Features/MenuViews/MenuViews.h"

#include "EngineFixes/LandscapeSeamsFix.h"
#include "Features/DrawcallLimitFix/Core/Gpu/GpuTextures.h"
#include "Features/LightLimitFix.h"
#include "Features/LinearLighting.h"
#include "Globals.h"
#include "RenderGraph/Engine/ImageSpace/ImageSpace.h"
#include "RenderGraph/Engine/Native/Native.h"
#include "RenderGraph/Engine/Native/WorldPass.h"
#include "RenderGraph/Engine/Pipeline/Descriptions.h"
#include "RenderGraph/Engine/Scaleform/Scaleform.h"
#include "RenderGraph/Engine/Skeleton/Skeleton.h"
#include "RenderGraph/Engine/Tripwire/Tripwire.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/Frame/MemoryDemand.h"
#include "RenderGraph/FrameClock.h"
#include "RenderGraph/PublishedResources.h"
#include "Features/DrawcallLimitFix/Core/Settings/Switches.h"
#include "Features/DrawcallLimitFix/Core/Render/Dropped.h"
#include "ShaderCache.h"
#include "Snapshot/CoreFrame.h"
#include "Snapshot/EngineReads.h"
#include "State.h"
#include "TruePBR/BSLightingShaderMaterialPBRLandscape.h"
#include "Utils/Logging.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstring>
#include <deque>
#include <iterator>
#include <memory>
#include <mutex>
#include <vector>


namespace DCLF::Features::MenuViews::Scenes::Native
{
	namespace
	{
		/** @brief The world membranes' refusals, each reason logged once, and the first render with draws. */
		struct WorldMembraneState
		{
			std::mutex lock;
			std::vector<std::string> refused;
			std::vector<std::string> skipped;
			std::uint64_t leftOut = 0;
			// Since the last summary: frames with membranes, the membranes found, drawn, left out and refused.
			std::uint64_t frames = 0, found = 0, drawn = 0, leftOutSince = 0, refusedSince = 0;
			bool drawnLogged = false;
		};

		WorldMembraneState& GetWorldMembranes()
		{
			static WorldMembraneState state;
			return state;
		}

		/**
		 * @brief The inputs the world's membranes are computed from: the per-frame block's eye (posAdjust) and previous eye, which the
		 * world's rows are relative to, the world scene node's fog, and the frame camera. The fog is the frame's technique inputs'
		 * (FrameGlobals, the game half's).
		 */
		Inputs SampleWorldInputs()
		{
			Inputs in;
			const auto& frame = Snapshot::FrameCamera::Main();
			const auto& eye = frame.GetCameraPosAdjust();
			const auto& previous = frame.GetCameraPreviousPosAdjust();
			in.eye = { eye.x, eye.y, eye.z };
			in.previousEye = { previous.x, previous.y, previous.z };
			in.havePrevious = true;
			in.technique = FrameGlobals::Current().technique;
			in.camera = Snapshot::FrameCamera::View();
			return in;
		}

		/**
		 * @brief A world membrane as the game half copies it (TicketPart::WorldMembranes): the geometry, held for its buffers, and the
		 * values MembraneFacts reads that the game changes. The render half reads only this copy.
		 */
		struct WorldMembraneCopy
		{
			RE::NiPointer<RE::BSGeometry> geometry;
			RE::BSTSmartPointer<RE::BSEffectShaderData> heldData;  // holds the effect data's textures
			alignas(RE::BSEffectShaderData) std::array<std::byte, sizeof(RE::BSEffectShaderData)> data{};  // its values this update
			RE::NiPointer<RE::NiSourceTexture> normalTexture, diffuseTexture;
			float scale = 1.0f;  // the geometry's world scale
			RE::NiBound worldBound, fadeBound;
			std::uint64_t flags = 0;
			bool material = false, fade = false, alpha = false;
			std::uint16_t alphaFlags = 0;
			std::uint8_t alphaThreshold = 0;
			std::uint32_t partitions = 0;
			bool skinned = false;
			// The buffers AddGeometry draws (MembraneFacts::shapes), and the partition that owns them, held so RaceMenu's swap cannot free
			// them before the render half draws.
			RE::NiPointer<RE::NiSkinPartition> partition;
			std::vector<const Family::TriShape*> shapes;
			std::vector<std::uint32_t> triangles;
		};

		/** @brief A game update's world membranes (TicketPart::WorldMembranes). */
		struct WorldMembraneCapture
		{
			std::vector<WorldMembraneCopy> membranes;
			std::size_t effects = 0;  // the shader effects with a root
		};

		/** @brief The facts a copied membrane gives: pointers into a_copy. Its place comes from the world pass (PlaceOf). */
		MembraneFacts FactsOf(const WorldMembraneCopy& a_copy)
		{
			MembraneFacts f;
			f.geometry = a_copy.geometry.get();
			f.data = reinterpret_cast<const RE::BSEffectShaderData*>(a_copy.data.data());
			f.radius = a_copy.worldBound.radius;
			f.flags = a_copy.flags;
			f.lighting = true;
			f.material = a_copy.material;
			f.fadeBound = a_copy.fade ? &a_copy.fadeBound : nullptr;
			f.normalTexture = a_copy.normalTexture.get();
			f.diffuseTexture = a_copy.diffuseTexture.get();
			f.alpha = a_copy.alpha;
			f.alphaFlags = a_copy.alphaFlags;
			f.alphaThreshold = a_copy.alphaThreshold;
			f.partitions = a_copy.partitions;
			f.shapes = a_copy.shapes.data();
			f.triangles = a_copy.triangles.data();
			f.shapeCount = static_cast<std::uint32_t>(a_copy.shapes.size());
			return f;
		}

		/** @brief Copies a_geometry's membrane facts into a_out on the game half. False when it makes no membrane pass. */
		bool CopyMembrane(RE::BSGeometry& a_geometry, WorldMembraneCopy& a_out)
		{
			// Qualified: the copy's FactsOf above hides the geometry's.
			const auto live = Native::FactsOf(a_geometry);
			if (!MembranePassOf(live))
				return false;
			const auto& runtime = a_geometry.GetGeometryRuntimeData();
			const auto* property = netimmerse_cast<const RE::BSLightingShaderProperty*>(runtime.shaderProperty.get());
			a_out.geometry.reset(&a_geometry);
			a_out.heldData = property->effectData;
			std::memcpy(a_out.data.data(), live.data, sizeof(RE::BSEffectShaderData));
			if (const auto* material = static_cast<const RE::BSLightingShaderMaterialBase*>(property->material)) {
				a_out.normalTexture = material->normalTexture;
				a_out.diffuseTexture = material->diffuseTexture;
			}
			a_out.scale = a_geometry.world.scale;
			a_out.worldBound = a_geometry.worldBound;
			a_out.flags = live.flags;
			a_out.material = live.material;
			a_out.fade = live.fadeBound != nullptr;
			if (live.fadeBound)
				a_out.fadeBound = *live.fadeBound;
			a_out.alpha = live.alpha;
			a_out.alphaFlags = live.alphaFlags;
			a_out.alphaThreshold = live.alphaThreshold;
			a_out.partitions = DrawnPartitions(a_geometry);
			// The buffers the render half draws: each partition's for a shape that draws partitions, else its own renderer data.
			if (a_out.partitions) {
				auto* partition = runtime.skinInstance->skinPartition.get();
				a_out.partition.reset(partition);
				a_out.shapes.resize(partition->numPartitions, nullptr);
				a_out.triangles.resize(partition->numPartitions, 0);
				for (std::uint32_t i = 0; i < partition->numPartitions; ++i) {
					a_out.shapes[i] = reinterpret_cast<const Family::TriShape*>(partition->partitions[i].buffData);
					a_out.triangles[i] = partition->partitions[i].triangles;
				}
			} else if (a_geometry.AsTriShape()) {
				a_out.shapes.push_back(reinterpret_cast<const Family::TriShape*>(runtime.rendererData));
				a_out.triangles.push_back(static_cast<const RE::BSTriShape&>(a_geometry).GetTrishapeRuntimeData().triangleCount);
			}
			a_out.skinned = runtime.skinInstance != nullptr;
			return true;
		}

		/** @brief Appends the shown geometries under a_object whose Lighting property makes a membrane pass, copied. */
		void CopyMembranes(RE::NiAVObject* a_object, std::vector<const RE::BSGeometry*>& a_seen, std::vector<WorldMembraneCopy>& a_out)
		{
			if (!a_object || a_object->GetFlags().any(RE::NiAVObject::Flag::kHidden))
				return;
			if (auto* geometry = a_object->AsGeometry()) {
				if (std::ranges::find(a_seen, geometry) != a_seen.end())
					return;
				a_seen.push_back(geometry);
				WorldMembraneCopy copy;
				if (CopyMembrane(*geometry, copy))
					a_out.push_back(std::move(copy));
				return;
			}
			auto* node = a_object->AsNode();
			if (!node)
				return;
			if (auto* switchNode = netimmerse_cast<RE::NiSwitchNode*>(node)) {
				const auto index = switchNode->GetSwitchRuntimeData().index;
				if (index >= 0 && static_cast<std::size_t>(index) < node->GetChildren().size())
					CopyMembranes(node->GetChildren()[static_cast<std::uint16_t>(index)].get(), a_seen, a_out);
				return;
			}
			for (auto& child : node->GetChildren())
				CopyMembranes(child.get(), a_seen, a_out);
		}

		/** @brief The shader effects' attach roots (vfunc 0x3C), the first-person skeleton left out: its view has its own camera. */
		void EffectRoots(RE::ProcessLists& a_lists, const RE::NiAVObject* a_firstPerson, std::vector<RE::NiPointer<RE::NiAVObject>>& a_out)
		{
			// The attach root is the 3D the effect data went to: the target's, or a weapon's. lastRootNode is the effect's own particle
			// shader geometry.
			a_lists.ForEachShaderEffect([&](RE::ShaderReferenceEffect* a_effect) {
				auto* root = a_effect->effectShaderData ? a_effect->GetAttachRoot() : nullptr;
				if (root && root == a_firstPerson)
					NoteDropped("first person", "the first-person view draws no membranes", a_effect->effectData ? fmt::format("{:08X}", a_effect->effectData->GetFormID()) : "?");
				if (root && root != a_firstPerson && std::ranges::find(a_out, root, &RE::NiPointer<RE::NiAVObject>::get) == a_out.end())
					a_out.emplace_back(root);
				return RE::BSContainer::ForEachResult::kContinue;
			});
		}

		/**
		 * @brief The game half (TicketPart::WorldMembranes): every shader effect's shown membrane geometry, copied. Frustum culling is
		 * the render half's, with the frame camera. The captures the render half let go are released here, on the game thread, so the last
		 * reference to a geometry or texture is never dropped on the render thread.
		 */
		std::shared_ptr<const void> CaptureWorldMembranes()
		{
			if (!WorldMembranesEnabled())
				return nullptr;
			static std::deque<std::shared_ptr<WorldMembraneCapture>> retained;
			while (!retained.empty() && retained.front().use_count() == 1)
				retained.pop_front();
			auto* lists = CS_ENGINE_READ(Data, CapturePoint, RE::ProcessLists::GetSingleton());
			if (!lists)
				return nullptr;
			auto* player = CS_ENGINE_READ(Player, CapturePoint, RE::PlayerCharacter::GetSingleton());
			const auto* firstPerson = player ? player->Get3D(true) : nullptr;
			std::vector<RE::NiPointer<RE::NiAVObject>> roots;
			EffectRoots(*lists, firstPerson, roots);
			if (roots.empty())
				return nullptr;
			CS_ENGINE_READ_MARK(Scene, CapturePoint);
			auto out = std::make_shared<WorldMembraneCapture>();
			out->effects = roots.size();
			std::vector<const RE::BSGeometry*> seen;
			for (const auto& root : roots)
				CopyMembranes(root.get(), seen, out->membranes);
			retained.push_back(out);
			return out;
		}

		/** @brief Where the world pass draws a membrane's object in this render. */
		struct MembranePlace
		{
			RE::NiTransform world, previousWorld;
			std::array<std::byte, kBonesBytes> bones;
		};

		/** @brief a_geometry's object slot in a_tables, or ~0u. Render thread. */
		std::uint32_t ObjectSlotOf(const SceneTables& a_tables, const RE::BSGeometry* a_geometry)
		{
			// Objects keep their slots, so the last frame's is nearly always right and the column is searched only for a new glow.
			static ankerl::unordered_dense::map<const RE::BSGeometry*, std::uint32_t> known;
			const auto& objects = a_tables.objectGeometry;
			if (const auto it = known.find(a_geometry); it != known.end() && it->second < objects.size() && objects[it->second] == a_geometry)
				return it->second;
			const auto found = std::ranges::find(objects, a_geometry);
			if (found == objects.end())
				return ~0u;
			if (known.size() >= 1024)
				known.clear();
			return known[a_geometry] = static_cast<std::uint32_t>(found - objects.begin());
		}

		/**
		 * @brief Takes the transforms, palettes and positions the world pass draws a_copy's object with, so the glow passes its depth
		 * test. The game's own values are a newer pose: a render blends the last two (Motion Interpolation). Null when taken, else why not.
		 */
		const char* PlaceOf(const WorldMembraneCopy& a_copy, MembraneFacts& a_facts, MembranePlace& a_out, Run& a_run)
		{
			const auto& tables = Scene::FrameView::Get().GetTables();
			const auto slot = ObjectSlotOf(tables, a_copy.geometry.get());
			const auto* rows = FrameValues::Get().RowsIfDone(true);
			if (slot == ~0u || !rows || slot >= rows->size())
				return kNotDrawn;
			const BindlessPlacement& row = (*rows)[slot];
			if (row.bound[3] == kHiddenBoundRadius)
				return kNotDrawn;
			const auto transform = [&](const float* a_rows) {
				RE::NiTransform t;
				t.scale = a_copy.scale;
				for (int i = 0; i < 3; ++i)
					for (int k = 0; k < 3; ++k)
						t.rotate.entry[i][k] = a_rows[i * 4 + k] / a_copy.scale;
				t.translate = { a_rows[3], a_rows[7], a_rows[11] };
				return t;
			};
			a_out.world = transform(row.world);
			a_out.previousWorld = transform(row.previousWorld);
			a_facts.world = &a_out.world;
			a_facts.previousWorld = &a_out.previousWorld;
			if (a_copy.skinned) {
				const auto* palettes = FrameValues::Get().PalettesIfDone(true);
				const std::uint32_t count = slot < tables.boneRows.size() ? tables.boneRows[slot] : 0u;
				const auto at = PaletteRowsOf(count ? tables.boneOffset[slot] : 0u, count);
				if (!palettes || !count || count > kPaletteRows || std::size_t(at.previous) + count > palettes->size())
					return kNotDrawn;
				a_out.bones.fill(std::byte{ 0 });
				for (std::uint32_t i = 0; i < count; ++i) {
					std::memcpy(a_out.bones.data() + i * 16, (*palettes)[at.previous + i].v, 16);
					std::memcpy(a_out.bones.data() + kBonesBytes / 2 + i * 16, (*palettes)[at.current + i].v, 16);
				}
				a_facts.bones = a_out.bones.data();
			}
			if (a_copy.geometry->GetType().get() == RE::BSGeometry::Type::kDynamicTriShape) {
				const std::uint32_t stream = slot < tables.streamRow.size() ? tables.streamRow[slot] : ~0u;
				if (stream >= tables.streamRows.size() || !tables.streamRows[stream].vertices)
					return kNoPositions;
				const auto& positions = tables.streamRows[stream];
				a_facts.positionsAt = a_run.Append(std::as_bytes(std::span<const float>(positions.vertices, std::size_t(positions.count) * 4)));
			}
			return nullptr;
		}

		/** @brief Logs a membrane left out of the world for a reason not logged before. */
		void RefuseWorldMembrane(const RE::BSGeometry& a_geometry, const char* a_why, const std::string& a_detail)
		{
			auto& state = GetWorldMembranes();
			const char* name = a_geometry.name.c_str() ? a_geometry.name.c_str() : "?";
			std::scoped_lock lock(state.lock);
			++(LeftOut(a_why) ? state.leftOutSince : state.refusedSince);
			if (LeftOut(a_why)) {
				if (state.leftOut++ == 0)
					logger::info("[DCLF] world membranes: {} is left out of this frame: {} ({})", name, a_why, a_detail);
				return;
			}
			NoteDropped("membranes", a_why, name);
			if (std::ranges::find(state.refused, std::string(a_why)) != state.refused.end() || state.refused.size() >= 32)
				return;
			state.refused.emplace_back(a_why);
			logger::warn("[DCLF] world membranes: {} is not drawn: {} ({}); further membranes refused for this reason are not logged", name, a_why, a_detail);
		}
	}

	void RegisterWorldMembranesCapture()
	{
		RegisterTicketPart(TicketPart::WorldMembranes, &CaptureWorldMembranes);
	}

	void RenderWorldMembranes()
	{
		// Each reason a frame draws no membranes is logged once, with the frame's effect count.
		const auto skipped = [](const char* a_why, std::size_t a_effects) {
			auto& state = GetWorldMembranes();
			std::scoped_lock lock(state.lock);
			if (std::ranges::find(state.skipped, std::string(a_why)) == state.skipped.end()) {
				state.skipped.emplace_back(a_why);
				logger::info("[DCLF] world membranes: a frame draws none: {} ({} shader effects)", a_why, a_effects);
			}
		};
		if (!WorldMembranesEnabled())
			return;
		// The game half's copy: the effect data's attach walk (AE 17330) gave the effects' Lighting geometries the shared effect data,
		// which adds their membrane pass.
		const auto* captured = static_cast<const WorldMembraneCapture*>(TicketPartOf(TicketPart::WorldMembranes));
		const std::size_t effects = captured ? captured->effects : 0;
		if (!effects)
			return;
		{
			static std::atomic_flag logged;
			if (!logged.test_and_set(std::memory_order_relaxed))
				logger::info("[DCLF] world membranes: the first frame with shader effects ({})", effects);
		}
		if (!SceneDraws::CanTake(View::WorldMembrane))
			return;
		const auto in = SampleWorldInputs();
		ShadowCameras::Planes planes;
		RE::NiTransform camera;
		camera.rotate = in.camera.rotation;
		camera.translate = in.camera.position;
		ShadowCameras::FrustumPlanes(in.camera.frustum, camera, planes);
		std::vector<const WorldMembraneCopy*> geometries;
		for (const auto& copy : captured->membranes)
			if (!Outside(copy.worldBound, planes))
				geometries.push_back(&copy);
		if (geometries.empty())
			return skipped("no geometry with a membrane pass in view", effects);

		// The world pass's forward targets: kMAIN, the motion vectors and this frame's normals target.
		const std::array<std::int32_t, kMaxColours> targets{ kMainTarget, kMotionVectorTarget, ::RenderGraph::Engine::Native::WorldPass::NormalsTarget() };
		// The main accumulator does not sort by closest point (its +0x51 is 0 for the world).
		constexpr bool kClosestPoint = false;
		auto run = std::make_shared<Run>();
		run->view = View::WorldMembrane;
		std::uint32_t frame = ~0u;
		for (const auto* copy : geometries) {
			std::string detail;
			auto facts = FactsOf(*copy);
			MembranePlace place;
			const char* why = PlaceOf(*copy, facts, place, *run);
			if (!why)
				why = AddMembrane(in, facts, true, kClosestPoint, targets, *run, frame, detail);
			if (why)
				RefuseWorldMembrane(*facts.geometry, detail.starts_with("no shader") ? kBuilding : why, detail);
		}
		const auto draws = run->draws.size();
		// CS_DCLF_WORLD_MEMBRANES_DUMP=N logs every draw's latched constants and the frame rows of the first frame with N draws or more.
		{
			static const std::uint64_t dumpAt = std::strtoull(RegisteredSwitchValue("CS_DCLF_WORLD_MEMBRANES_DUMP").c_str(), nullptr, 10);
			static std::atomic_flag dumped;
			if (dumpAt && draws >= dumpAt && !dumped.test_and_set()) {
				const auto rows = [&](const char* a_what, const float (*a_rows)[4], std::size_t a_count) {
					for (std::size_t i = 0; i < a_count; ++i)
						logger::info("[DIAG] membrane   {} c{}: {} {} {} {}", a_what, i, a_rows[i][0], a_rows[i][1], a_rows[i][2], a_rows[i][3]);
				};
				for (std::size_t d = 0; d < run->draws.size(); ++d) {
					const auto& draw = run->draws[d];
					if (draw.latchOffset == ~0u || draw.latchOffset + sizeof(EffectSceneConstants) > run->latch.size())
						continue;
					EffectSceneConstants c;
					std::memcpy(&c, run->latch.data() + draw.latchOffset, sizeof(c));
					logger::info("[DIAG] membrane draw {}: descriptors {:#x} {:#x} {:#x} {:#x} renderToUI {} alphaTestRef {} textures {} {} {} {} {} samplers {} {} {} {} {}", d,
						c.descriptors[0], c.descriptors[1], c.descriptors[2], c.descriptors[3], c.renderToUI, c.alphaTestRef, c.textures[0], c.textures[1], c.textures[2],
						c.textures[3], c.textures[4], c.samplers[0], c.samplers[1], c.samplers[2], c.samplers[3], c.samplers[4]);
					rows("vsTechnique", c.vsTechnique, kEffectVSTechniqueRows);
					rows("vsMaterial", c.vsMaterial, kEffectVSMaterialRows);
					rows("vsGeometry", c.vsGeometry, kEffectVSGeometryRows);
					rows("psTechnique", c.psTechnique, kEffectPSTechniqueRows);
					rows("psMaterial", c.psMaterial, kEffectPSMaterialRows);
					rows("psGeometry", c.psGeometry, kEffectPSGeometryRows);
					if (d == 0 && draw.frameOffset != ~0u && draw.frameOffset + kFrameBytes <= run->latch.size()) {
						float frameRows[kFrameRows][4];
						std::memcpy(frameRows, run->latch.data() + draw.frameOffset, kFrameBytes);
						rows("frame", frameRows, kFrameRows);
					}
				}
			}
		}
		bool taken = false;
		if (draws)
			taken = SceneDraws::Hand(std::move(run));
		else
			SceneDraws::Keep(std::move(run->owners));
		auto& state = GetWorldMembranes();
		{
			std::scoped_lock lock(state.lock);
			state.found += geometries.size();
			state.drawn += taken ? draws : 0;
			if (++state.frames == 300) {
				logger::info("[DCLF] world membranes: {} frames with membranes: {} found, {} draws, {} left out for a frame, {} refused", state.frames, state.found,
					state.drawn, state.leftOutSince, state.refusedSince);
				state.frames = state.found = state.drawn = state.leftOutSince = state.refusedSince = 0;
			}
		}
		if (draws && !std::exchange(state.drawnLogged, true))
			logger::info("[DCLF] world membranes: the first render with membranes: {} of {} geometries drawn{}", draws, geometries.size(), taken ? "" : " (its client cannot take them; nothing drawn)");
	}
}
