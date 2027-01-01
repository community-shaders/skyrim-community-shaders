#include "Features/DrawcallLimitFix/Features/Reflection/ReflectionFaces.h"
#include "Features/DrawcallLimitFix/Features/Reflection/ReflectionView.h"
#include "Features/DrawcallLimitFix/Features/Sky/Sky.h"
#include "RenderGraph/Native/WaterEffects.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/EngineAccess/HookSites.h"
#include "SceneRenderer/Render/IndirectDraws.h"
#include "SceneRenderer/Render/LoadHold.h"
#include "Snapshot/EngineReads.h"
#include "Utils/Zones.h"

#include "Deferred.h"
#include "EnginePorts/Targets/EngineTargetSet.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "Globals.h"
#include "State.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

namespace DCLF::Features::Reflection::ReflectionFaces
{
	namespace
	{
		namespace Address
		{
			inline constexpr Engine::Offset kUpdateCall{ { 32174, 0xc1c }, { 31383, 0x8a0 } };  // TESWaterReflections::Update's call
			// AE has a function for them (AE 32258). SE calls the shared array append (SE 15623), so AddLodRoot's first argument is the array there.
			inline constexpr std::array<Engine::Offset, 3> kAddRootCalls{ { { { 32160, 0x29d }, { 31373, 0x28e } }, { { 32160, 0x2b6 }, { 31373, 0x2ae } }, { { 32160, 0x2cf }, { 31373, 0x2ce } } } };
		}

		// The running or last update's (AddLodRoot). Game thread.
		std::uint32_t updateLodRoots = 0;

		using ::RenderGraph::Engine::Native::WaterEffects::Face;

		/** @brief The LOD roots a face needs DCLF to draw. */
		constexpr std::uint32_t kNeededRoots = Api::ViewRootBit(Api::ViewRoot::LodLandAndObjects) | Api::ViewRootBit(Api::ViewRoot::LodTrees);

		/**
		 * @brief BSCubeMapCamera::SetFace's world rotations (AE 107563, SE 100722), by rows. The columns are the view direction, up and right in
		 * D3D's cube map order (+X, -X, +Y, -Y, +Z, -Z).
		 */
		constexpr std::array<std::array<float, 9>, 6> kFaceRotations{ {
			{ 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, -1.0f },
			{ -1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f },
			{ 0.0f, 0.0f, 1.0f, 1.0f, 0.0f, 0.0f, 0.0f, -1.0f, 0.0f },
			{ 0.0f, 0.0f, 1.0f, -1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f },
			{ 0.0f, 0.0f, 1.0f, 0.0f, 1.0f, 0.0f, 1.0f, 0.0f, 0.0f },
			{ 0.0f, 0.0f, -1.0f, 0.0f, 1.0f, 0.0f, -1.0f, 0.0f, 0.0f },
		} };

		std::array<std::uint32_t, 2> CubeSize()
		{
			const auto shape = ::RenderGraph::Engine::Targets::AdoptedShape(::RenderGraph::Engine::Targets::Cubemap(RE::RENDER_TARGETS_CUBEMAP::kREFLECTIONS));
			return { shape.width, shape.height };
		}

		/** @brief Uses the camera's local translate: its world transform follows only at the engine's SetFace. */
		Sky::FaceView FaceViewOf(const Face& a_face, const std::array<std::uint32_t, 2>& a_size)
		{
			Sky::FaceView view{ .face = a_face.face, .clear = a_face.clear, .noSky = a_face.noSky };
			const auto& rotation = kFaceRotations[a_face.face];
			for (std::uint32_t r = 0; r < 3; ++r)
				for (std::uint32_t c = 0; c < 3; ++c)
					view.world.rotate.entry[r][c] = rotation[r * 3 + c];
			view.world.translate = a_face.translate;
			view.world.scale = a_face.scale;
			ShadowCameras::CameraMatrices(view.world, a_face.frustum, a_face.port, view.camera);
			view.rect = ShadowCameras::Viewport(a_face.port, a_size[0], a_size[1]);
			return view;
		}

		/** @brief At TESWaterSystem::Update's call. */
		struct Update
		{
			static void thunk(void* a_reflection)
			{
				updateLodRoots = 0;
				func(a_reflection);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief The update calls it only when the root's bReflectLOD* setting is on. */
		template <std::uint32_t Root>
		struct AddLodRoot
		{
			static void thunk(void* a_camera, void* a_root)
			{
				updateLodRoots |= Root;
				func(a_camera, a_root);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		Family::RefusalLog& Refusals()
		{
			static Family::RefusalLog log("[DCLF] reflection faces: a face is not drawn");
			return log;
		}

		/** @brief As TESWaterReflections' constructor builds an exterior water's, with no water material. */
		RE::TESWaterReflections* CreateDynamicReflections()
		{
			auto* reflections = RE::malloc<RE::TESWaterReflections>();
			if (!reflections)
				return nullptr;
			std::memset(static_cast<void*>(reflections), 0, sizeof(RE::TESWaterReflections));
			*reinterpret_cast<std::uintptr_t*>(reflections) = RE::VTABLE_TESWaterReflections[0].address();
			stl::atomic_ref objectCount{ *RE::NiRefObject::GetTotalObjectCount() };
			++objectCount;

			reflections->flags.set(RE::TESWaterReflections::Flags::kDynamicCubemap);
			for (std::uint32_t side = 0; side < std::size(reflections->cubeMapSides); ++side)
				reflections->cubeMapSides[side] = { side, 0.0f };
			reflections->IncRefCount();
			return reflections;
		}

		void NoteLeft(std::string a_why)
		{
			auto& report = FrameState().report;
			++report.left;
			report.leftWhy = std::move(a_why);
		}

		bool SitesKnown() { return Address::kUpdateCall.Known() && std::ranges::all_of(Address::kAddRootCalls, &Engine::Offset::Known); }
	}

	void Preflight()
	{
		using namespace Address;
		if (!SitesKnown())
			return;
		const auto base = REL::Module::get().base();
		HookSites::RequireCall("the water reflection's update call", base + kUpdateCall);
		for (const auto& site : kAddRootCalls)
			HookSites::RequireCall("the water reflection's LOD add-root calls", base + site);
	}

	void Install()
	{
		using namespace Address;
		const auto base = REL::Module::get().base();
		if (!SitesKnown()) {
			logger::warn("[DCLF] reflection update hooks not installed: this runtime lacks their addresses");
			return;
		}
		stl::write_thunk_call<Update>(base + kUpdateCall);
		// LOD land AE 402324, LOD objects AE 402325, LOD trees AE 402321.
		stl::write_thunk_call<AddLodRoot<kReflectLand>>(base + kAddRootCalls[0]);
		stl::write_thunk_call<AddLodRoot<kReflectObjects>>(base + kAddRootCalls[1]);
		stl::write_thunk_call<AddLodRoot<kReflectTrees>>(base + kAddRootCalls[2]);
		logger::info("[DCLF] reflection hooks installed: the update and its LOD add-roots");
	}

	std::uint32_t UpdateLodRoots() { return updateLodRoots; }

	std::array<float, 4> FaceClearColour()
	{
		// TESWaterReflections::Update (AE 32160 +0x2E8) sets it as the clear colour, but CS's water update skips that call.
		const auto* sky = CS_ENGINE_READ(Sky, globals::game::sky);
		const auto* state = CS_ENGINE_READ(ShaderManagerState, globals::game::smState);
		if (!sky || !state)
			return {};
		const auto& lower = sky->skyColor[RE::TESWeather::ColorTypes::kSkyLower];
		return { lower.red * state->invFrameBufferRange, lower.green * state->invFrameBufferRange, lower.blue * state->invFrameBufferRange, 0.0f };
	}

	void UpdateExterior(bool a_mapOpen)
	{
		const auto sky = CS_ENGINE_READ(Sky, globals::game::sky);
		if (!sky || sky->mode.get() != RE::Sky::Mode::kFull || a_mapOpen)
			return;

		const auto player = CS_ENGINE_READ(Player, RE::PlayerCharacter::GetSingleton());
		const auto waterSystem = CS_ENGINE_READ(Water, RE::TESWaterSystem::GetSingleton());
		if (!player || !player->GetParentCell() || !waterSystem)
			return;

		static RE::TESWaterReflections* exteriorReflections = CreateDynamicReflections();  // for the session
		if (!exteriorReflections)
			return;

		// TESWaterSystem::Update holds this lock while it updates the water's own reflections
		RE::BSSpinLockGuard guard(waterSystem->lock);
		updateLodRoots = 0;
		exteriorReflections->UpdateActor();
	}

	void ReleaseRoots(RE::NiCamera* a_camera)
	{
		reinterpret_cast<RE::BSTArray<RE::NiPointer<RE::NiAVObject>>*>(reinterpret_cast<std::byte*>(a_camera) + 0x188)->clear();
	}

	DrawnFaces DrawRecorded(std::span<const Face> a_faces)
	{
		DCLF_ZONE("CS.DCLF.Reflection.NativeFaces");
		auto& draws = IndirectDraws::Get();
		// DCLF cannot draw every LOD root before the load's first publications.
		const std::uint32_t owned = draws.ViewLodRootsOwned(gView);
		const auto size = CubeSize();
		DrawnFaces result;
		std::vector<const Face*> ready;
		for (const auto& face : a_faces) {
			if (!face.plain && !face.noSky) {
				constexpr auto* kWhy = "a face with silhouettes, which CS does not draw";
				Refusals().Report(fmt::format("face {}", face.face), kWhy);
				NoteLeft(kWhy);
				result.refused |= 1u << face.face;
			} else if (owned == kNeededRoots) {
				ready.push_back(&face);
			} else {
				auto why = fmt::format("DCLF cannot draw its LOD roots yet (it can draw {:#x})", owned);
				// The face keeps its last picture. A load's hold waits for it, unless what is missing cannot be built. Outside a hold it is an error,
				// unless what is missing is still building.
				const auto gaps = draws.ViewLodRootGaps(gView);
				if (kNeededRoots & ~owned & ~(LoadHold::Active() ? gaps.failed : gaps.waiting))
					LoadHold::NoteUndrawable(LoadHold::View::Reflection, fmt::format("reflection face {}: {}", face.face, why));
				NoteLeft(std::move(why));
				// The view's coverage starts from the targets it learns here.
				FaceOriented(FaceViewOf(face, size).camera, face.face, face.lodRoots, false);
			}
		}
		if (ready.empty())
			return result;
		globals::deferred->ReflectionsPrepasses();
		constexpr auto kReflections = static_cast<std::uint32_t>(State::ExtraShaderDescriptors::IsReflections);
		auto& descriptor = globals::state->permutationData.ExtraShaderDescriptor;
		descriptor |= kReflections;
		const auto inputs = Sky::ReadFaceInputs();
		for (const auto* face : ready) {
			const auto view = FaceViewOf(*face, size);
			std::string why;
			if (const auto drawn = Sky::DrawFace(view, inputs, why); drawn != Family::PassResult::Drawn) {
				Refusals().Report(drawn, fmt::format("face {}", face->face), why);
				NoteLeft(std::move(why));
				continue;
			}
			FaceOriented(view.camera, face->face, face->lodRoots, true);
			++FrameState().report.drawn;
			result.drawn |= 1u << face->face;
		}
		descriptor &= ~kReflections;
		return result;
	}
}
