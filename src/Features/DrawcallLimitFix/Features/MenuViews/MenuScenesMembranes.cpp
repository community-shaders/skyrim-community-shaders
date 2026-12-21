// The world's and first person's membranes in both graph modes: the shader effects' membrane passes, computed as the menu scenes' are
// (MenuScenesNative.cpp). The world's are drawn into kMAIN at the end of the opaque pass, first person's by its colour epoch between its
// opaque and its blended draws. The game half copies what they read into the frame ticket.

// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "SceneRenderer/EngineAccess/Capture/SceneCapture.h"
#include "SceneRenderer/EngineAccess/Lifetime.h"
#include "SceneRenderer/EngineAccess/SkinPalettes.h"
#include "SceneRenderer/EngineAccess/SkinPartitions.h"
#include "SceneRenderer/Extensions/MaterialPorts.h"
#include "SceneRenderer/Gpu/FrameValues.h"
#include "SceneRenderer/Gpu/GpuResources.h"
#include "SceneRenderer/Handoff/ShadowViews.h"
#include "SceneRenderer/Render/FrameDriver.h"
#include "SceneRenderer/Render/Resources/GpuLayouts.h"
#include "Snapshot/ShadowCameras.h"
#include "SceneRenderer/Scene/FrameView/FrameView.h"
#include "SceneRenderer/Scene/Model/Tables.h"
#include "SceneRenderer/Shading/ConstantEvaluator.h"
#include "SceneRenderer/Shading/EngineShaders.h"
#include "SceneRenderer/Shading/FrameGlobals.h"
#include "SceneRenderer/Shading/GeometryPort.h"
#include "SceneRenderer/Shading/LightingConstants.h"
#include "SceneRenderer/Shading/LightingDescriptors.h"
#include "SceneRenderer/Shading/MaterialPort.h"
#include "SceneRenderer/Shading/MaterialSources.h"
#include "SceneRenderer/Extensions/Views.h"
#include "SceneRenderer/Render/IndirectDraws.h"
#include "Features/DrawcallLimitFix/Features/FirstPerson/FirstPersonView.h"
#include "Features/DrawcallLimitFix/Features/MenuViews/MenuScenes.h"
#include "Features/DrawcallLimitFix/Features/MenuViews/MenuViews.h"

#include "EngineFixes/LandscapeSeamsFix.h"
#include "EnginePorts/Textures/GpuTextures.h"
#include "Features/LightLimitFix.h"
#include "Features/LinearLighting.h"
#include "Globals.h"
#include "EnginePorts/ImageSpace/ImageSpace.h"
#include "RenderGraph/Native/Native.h"
#include "RenderGraph/Native/WorldPass.h"
#include "EnginePorts/Pipeline/Descriptions.h"
#include "EnginePorts/Scaleform/Scaleform.h"
#include "EnginePorts/Skeleton/Skeleton.h"
#include "EnginePorts/Tripwire/Tripwire.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/Frame/MemoryDemand.h"
#include "RenderGraph/FrameClock.h"
#include "RenderGraph/PublishedResources.h"
#include "SceneRenderer/Settings/Switches.h"
#include "SceneRenderer/Render/Dropped.h"
#include "ShaderCache.h"
#include "Snapshot/CoreFrame.h"
#include "Snapshot/EngineReads.h"
#include "State.h"
#include "TruePBR/BSLightingShaderMaterialPBRLandscape.h"
#include "Utils/Logging.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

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
		/** @brief A view's membrane refusals, each reason logged once, and the first render with draws. */
		struct MembraneLog
		{
			const char* what;  // whose membranes, for the log
			std::mutex lock;
			std::vector<std::string> refused;
			std::vector<std::string> skipped;
			std::uint64_t leftOut = 0;
			// Since the last summary: frames with membranes, the membranes found, drawn, left out and refused.
			std::uint64_t frames = 0, found = 0, drawn = 0, leftOutSince = 0, refusedSince = 0;
			bool drawnLogged = false;

			/** @brief Logs a_why once: a reason a frame draws none, with the frame's effect count. */
			void Skipped(const char* a_why, std::size_t a_effects)
			{
				std::scoped_lock guard(lock);
				if (std::ranges::find(skipped, std::string(a_why)) != skipped.end())
					return;
				skipped.emplace_back(a_why);
				logger::info("[DCLF] {} membranes: a frame draws none: {} ({} shader effects)", what, a_why, a_effects);
			}

			/** @brief Logs a membrane left out for a reason not logged before. */
			void Refuse(const RE::BSGeometry& a_geometry, const char* a_why, const std::string& a_detail)
			{
				const char* name = a_geometry.name.c_str() ? a_geometry.name.c_str() : "?";
				std::scoped_lock guard(lock);
				++(LeftOut(a_why) ? leftOutSince : refusedSince);
				if (LeftOut(a_why)) {
					if (leftOut++ == 0)
						logger::info("[DCLF] {} membranes: {} is left out of this frame: {} ({})", what, name, a_why, a_detail);
					return;
				}
				NoteDropped("membranes", a_why, name);
				if (std::ranges::find(refused, std::string(a_why)) != refused.end() || refused.size() >= 32)
					return;
				refused.emplace_back(a_why);
				logger::warn("[DCLF] {} membranes: {} is not drawn: {} ({}); further membranes refused for this reason are not logged", what, name, a_why, a_detail);
			}

			/** @brief Counts a frame with a_found membranes and a_draws draws, which a_taken says were handed on. */
			void Count(std::size_t a_found, std::size_t a_draws, bool a_taken)
			{
				std::scoped_lock guard(lock);
				found += a_found;
				drawn += a_taken ? a_draws : 0;
				if (a_draws && !std::exchange(drawnLogged, true))
					logger::info("[DCLF] {} membranes: the first render with membranes: {} draws of {} geometries{}", what, a_draws, a_found,
						a_taken ? "" : " (its client cannot take them; nothing drawn)");
				if (++frames < 300)
					return;
				logger::info("[DCLF] {} membranes: {} frames with membranes: {} found, {} draws, {} left out for a frame, {} refused", what, frames, found, drawn, leftOutSince,
					refusedSince);
				frames = found = drawn = leftOutSince = refusedSince = 0;
			}
		};

		MembraneLog& WorldLog()
		{
			static MembraneLog log{ .what = "world" };
			return log;
		}

		MembraneLog& FirstPersonLog()
		{
			static MembraneLog log{ .what = "first-person" };
			return log;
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
			// The driver's RenderWorld writes no shadow state, so the world pass's viewport, the render size and the depth window it draws
			// in, comes from CS's frame.
			static_assert(sizeof(globals::FrameBuffer) == kFrameBytes, "the per-frame block is 45 rows");
			in.frameBlock = std::as_bytes(std::span(&frame, 1));
			in.viewport = Family::FrameViewport(kMainTarget, static_cast<std::int32_t>(RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN), 0,
				::RenderGraph::Engine::Native::WorldPass::InShiftWindow());
			return in;
		}

		/**
		 * @brief The inputs first person's membranes are computed from: the block and eyes its depth epoch took this frame
		 * (FirstPerson::FirstPersonFrame), so that a shell lies on the arms its colour draws, and its depth range in front of the world's.
		 */
		Inputs SampleFirstPersonInputs()
		{
			auto in = SampleWorldInputs();
			const auto& frame = FirstPerson::FrameState();
			static_assert(std::tuple_size_v<decltype(frame.perFrame)> >= kFrameBytes, "first person's block starts with the per-frame block");
			in.frameBlock = std::span<const std::byte>(frame.perFrame).first(kFrameBytes);
			globals::FrameBuffer block;
			std::memcpy(&block, in.frameBlock.data(), kFrameBytes);
			const auto& eye = block.CameraPosAdjust;
			const auto& previous = block.CameraPreviousPosAdjust;
			in.eye = { eye.x, eye.y, eye.z };
			in.previousEye = { previous.x, previous.y, previous.z };
			in.viewport.depthRange = { 0.0f, IndirectDraws::Get().ViewDepthRange(FirstPerson::gView) };
			return in;
		}

		/**
		 * @brief A membrane as the game half copies it (TicketPart::Membranes): the geometry, held for its buffers, and the
		 * values MembraneFacts reads that the game changes. The render half reads only this copy.
		 */
		struct MembraneCopy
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

		/** @brief A game update's membranes (TicketPart::Membranes). */
		struct MembraneCapture
		{
			std::vector<MembraneCopy> world, firstPerson;  // first person's are those under its skeleton, which its view draws
			std::size_t effects = 0;  // the shader effects with a root
		};

		/** @brief The facts a copied membrane gives: pointers into a_copy. Its place is its scene object's (PlaceOf). */
		MembraneFacts FactsOf(const MembraneCopy& a_copy)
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
		bool CopyMembrane(RE::BSGeometry& a_geometry, MembraneCopy& a_out)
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

		/**
		 * @brief Appends the shown geometries under a_object whose Lighting property makes a membrane pass, copied. a_root is walked
		 * whatever its own hidden bit says: the game hides the first-person skeleton between its passes, and its view's set tells whether
		 * it is drawn.
		 */
		void CopyMembranes(RE::NiAVObject* a_object, const RE::NiAVObject* a_root, std::vector<const RE::BSGeometry*>& a_seen, std::vector<MembraneCopy>& a_out)
		{
			if (!a_object || (a_object != a_root && a_object->GetFlags().any(RE::NiAVObject::Flag::kHidden)))
				return;
			if (auto* geometry = a_object->AsGeometry()) {
				if (std::ranges::find(a_seen, geometry) != a_seen.end())
					return;
				a_seen.push_back(geometry);
				MembraneCopy copy;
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
					CopyMembranes(node->GetChildren()[static_cast<std::uint16_t>(index)].get(), a_root, a_seen, a_out);
				return;
			}
			for (auto& child : node->GetChildren())
				CopyMembranes(child.get(), a_root, a_seen, a_out);
		}

		/**
		 * @brief The shader effects' attach roots (vfunc 0x3C): a_underFirstPerson takes the first-person skeleton and what hangs under it,
		 * such as the weapon node of an enchanted weapon, a_world the rest.
		 */
		void EffectRoots(RE::ProcessLists& a_lists, const RE::NiAVObject* a_firstPerson, std::vector<RE::NiPointer<RE::NiAVObject>>& a_world,
			std::vector<RE::NiPointer<RE::NiAVObject>>& a_underFirstPerson)
		{
			// The attach root is the 3D the effect data went to: the target's, or a weapon's. lastRootNode is the effect's own particle
			// shader geometry.
			a_lists.ForEachShaderEffect([&](RE::ShaderReferenceEffect* a_effect) {
				auto* root = a_effect->effectShaderData ? a_effect->GetAttachRoot() : nullptr;
				if (!root)
					return RE::BSContainer::ForEachResult::kContinue;
				bool firstPerson = false;
				for (const RE::NiAVObject* at = root; a_firstPerson && at && !firstPerson; at = at->parent)
					firstPerson = at == a_firstPerson;
				auto& out = firstPerson ? a_underFirstPerson : a_world;
				if (std::ranges::find(out, root, &RE::NiPointer<RE::NiAVObject>::get) == out.end())
					out.emplace_back(root);
				return RE::BSContainer::ForEachResult::kContinue;
			});
		}

		/**
		 * @brief The game half (TicketPart::Membranes): every shader effect's shown membrane geometry, copied. Frustum culling is
		 * the render half's, with the frame camera. First person's parts take none, as its own draws don't. The captures the render half
		 * let go are released here, on the game thread, so the last reference to a geometry or texture is never dropped on the render
		 * thread.
		 */
		std::shared_ptr<const void> CaptureMembranes()
		{
			static std::deque<std::shared_ptr<MembraneCapture>> retained;
			while (!retained.empty() && retained.front().use_count() == 1)
				retained.pop_front();
			auto* lists = CS_ENGINE_READ(Data, CapturePoint, RE::ProcessLists::GetSingleton());
			if (!lists)
				return nullptr;
			auto* player = CS_ENGINE_READ(Player, CapturePoint, RE::PlayerCharacter::GetSingleton());
			const auto* firstPerson = player ? player->Get3D(true) : nullptr;
			std::vector<RE::NiPointer<RE::NiAVObject>> roots, underFirstPerson;
			EffectRoots(*lists, firstPerson, roots, underFirstPerson);
			if (roots.empty() && underFirstPerson.empty())
				return nullptr;
			CS_ENGINE_READ_MARK(Scene, CapturePoint);
			auto out = std::make_shared<MembraneCapture>();
			out->effects = roots.size() + underFirstPerson.size();
			std::vector<const RE::BSGeometry*> seen;
			for (const auto& root : roots)
				CopyMembranes(root.get(), nullptr, seen, out->world);
			for (const auto& root : underFirstPerson)
				CopyMembranes(root.get(), firstPerson, seen, out->firstPerson);
			retained.push_back(out);
			return out;
		}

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
		 * @brief Points a_facts at the scene object of a_copy's geometry: the vertex stage reads the placement and palettes the scene's own
		 * passes draw that object with in this render, so the glow passes its depth test. Both are the frame's blend of the last two poses
		 * (Motion Interpolation), which its upload job may still be writing: only the slot is known here. A dynamic shape's positions are
		 * copied. Null when placed, else why not.
		 */
		const char* PlaceOf(const MembraneCopy& a_copy, MembraneFacts& a_facts, EffectObjectRows& a_out, Run& a_run)
		{
			const auto& tables = Scene::FrameView::Get().GetTables();
			const auto slot = ObjectSlotOf(tables, a_copy.geometry.get());
			a_out.placements = FrameValues::Get().PlacementsIndex();
			if (slot == ~0u || !a_out.placements)
				return kNotDrawn;
			a_out.slot = slot;
			if (a_copy.skinned) {
				a_out.palettes = FrameValues::Get().PalettesIndex();
				a_out.paletteRows = slot < tables.boneRows.size() ? tables.boneRows[slot] : 0u;
				if (!a_out.palettes || !a_out.paletteRows)
					return kNotDrawn;
				const auto at = PaletteRowsOf(tables.boneOffset[slot], a_out.paletteRows);
				a_out.currentPalette = at.current;
				a_out.previousPalette = at.previous;
			}
			a_facts.object = &a_out;
			if (a_copy.geometry->GetType().get() == RE::BSGeometry::Type::kDynamicTriShape) {
				const std::uint32_t stream = slot < tables.streamRow.size() ? tables.streamRow[slot] : ~0u;
				if (stream >= tables.streamRows.size() || !tables.streamRows[stream].vertices)
					return kNoPositions;
				const auto& positions = tables.streamRows[stream];
				a_facts.positionsAt = a_run.Append(std::as_bytes(std::span<const float>(positions.vertices, std::size_t(positions.count) * 4)));
			}
			return nullptr;
		}

		/**
		 * @brief The run of a_view that draws a_geometries into a_targets, computed from a_in. A membrane CS cannot compute is left out and
		 * logged. The main and the first-person accumulator don't sort by closest point (their +0x51 is 0).
		 */
		std::shared_ptr<Run> ComputeRun(View a_view, const Inputs& a_in, std::span<const MembraneCopy* const> a_geometries,
			const std::array<std::int32_t, kMaxColours>& a_targets, MembraneLog& a_log)
		{
			constexpr bool kClosestPoint = false;
			auto run = std::make_shared<Run>();
			run->view = a_view;
			std::uint32_t frame = ~0u;
			for (const auto* copy : a_geometries) {
				std::string detail;
				auto facts = FactsOf(*copy);
				EffectObjectRows object;
				const char* why = PlaceOf(*copy, facts, object, *run);
				if (!why)
					why = AddMembrane(a_in, facts, true, kClosestPoint, a_targets, *run, frame, detail);
				if (why)
					a_log.Refuse(*facts.geometry, detail.starts_with("no shader") ? kBuilding : why, detail);
			}
			return run;
		}
	}

	void RegisterMembranesCapture()
	{
		RegisterTicketPart(TicketPart::Membranes, &CaptureMembranes);
	}

	void RenderWorldMembranes()
	{
		// The game half's copy: the effect data's attach walk (AE 17330) gave the effects' Lighting geometries the shared effect data,
		// which adds their membrane pass.
		const auto* captured = static_cast<const MembraneCapture*>(TicketPartOf(TicketPart::Membranes));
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
		std::vector<const MembraneCopy*> geometries;
		for (const auto& copy : captured->world)
			if (!Outside(copy.worldBound, planes))
				geometries.push_back(&copy);
		auto& log = WorldLog();
		if (geometries.empty())
			return log.Skipped("no geometry with a membrane pass in view", effects);
		// The world pass's forward targets: kMAIN, the motion vectors and this frame's normals target.
		const auto run = ComputeRun(View::WorldMembrane, in, geometries, { kMainTarget, kMotionVectorTarget, ::RenderGraph::Engine::Native::WorldPass::NormalsTarget() }, log);
		const auto draws = run->draws.size();
		bool taken = false;
		if (draws)
			taken = SceneDraws::Hand(run);
		else
			SceneDraws::Keep(std::move(run->owners));
		log.Count(geometries.size(), draws, taken);
	}

	void RenderFirstPersonMembranes(const Api::ViewPointContext& a_context)
	{
		SceneDraws::StageFirstPerson(nullptr, *a_context.owners);
		const auto* captured = static_cast<const MembraneCapture*>(TicketPartOf(TicketPart::Membranes));
		if (!captured || captured->firstPerson.empty())
			return;
		// Only the parts first person's epochs draw. A hidden part, or one still joining, has no arm for its shell to lie on.
		const auto claims = Scene::FrameView::Get().FrameClaims();
		std::vector<const MembraneCopy*> geometries;
		for (const auto& copy : captured->firstPerson)
			if (claims && (claims->PhasesOf(copy.geometry.get()) & FirstPerson::kSetFirstPerson))
				geometries.push_back(&copy);
		auto& log = FirstPersonLog();
		if (geometries.empty())
			return log.Skipped("first person draws none of the parts with a membrane pass", captured->effects);
		auto run = ComputeRun(View::FirstPersonMembrane, SampleFirstPersonInputs(), geometries, { kMainTarget, kMotionVectorTarget, -1 }, log);
		const auto draws = run->draws.size();
		if (draws)
			SceneDraws::StageFirstPerson(std::move(run), *a_context.owners);
		else
			SceneDraws::Keep(std::move(run->owners));
		log.Count(geometries.size(), draws, draws != 0);
	}
}
