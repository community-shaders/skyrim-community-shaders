// The water reflection's update and add-root hooks (game half) and its faces' draws (render half).

// ReflectionView.h first, because volk must precede every Vulkan header.
#include "Features/DrawcallLimitFix/Features/Reflection/ReflectionFaces.h"
#include "Features/DrawcallLimitFix/Core/Engine/EngineAccess.h"
#include "Features/DrawcallLimitFix/Core/Engine/HookSites.h"
#include "Features/DrawcallLimitFix/Core/Engine/RenderThreadBudget.h"
#include "Features/DrawcallLimitFix/Core/Render/LoadHold.h"
#include "Features/DrawcallLimitFix/Core/Scene/FrameView/FrameView.h"
#include "Features/DrawcallLimitFix/Diagnostics/Zones.h"
#include "Features/DrawcallLimitFix/Features/Reflection/ReflectionView.h"
#include "Features/DrawcallLimitFix/Features/Sky/Sky.h"
#include "RenderGraph/Engine/Native/WaterEffects.h"
#include "Snapshot/EngineReads.h"

#include "Deferred.h"
#include "Globals.h"
#include "RenderGraph/Engine/Tripwire/Tripwire.h"

#include <array>
#include <cstring>
#include <utility>

namespace DCLF::Features::Reflection::ReflectionFaces
{
	static_assert(kLodRoots == Api::ViewRootBit(Api::ViewRoot::LodLandAndObjects) && kTreeRoot == Api::ViewRootBit(Api::ViewRoot::LodTrees),
		"ReflectionFaces' root bits are Api::ViewRootBit's");

	namespace
	{
		namespace Address
		{
			inline constexpr Engine::Offset kUpdateCall{ { 32174, 0xc1c }, { 31383, 0x8a0 } };  // TESWaterReflections::Update's call
			// The update's LOD add-roots. AE calls FUN_1405275e0(camera, root). SE calls the shared array append FUN_1401d05c0 directly,
			// so AddLodRoot's first argument is the array there. It only forwards it.
			inline constexpr std::array<Engine::Offset, 3> kAddRootCalls{ { { { 32160, 0x29d }, { 31373, 0x28e } }, { { 32160, 0x2b6 }, { 31373, 0x2ae } }, { { 32160, 0x2cf }, { 31373, 0x2ce } } } };
		}

		// Set at install, then render thread only.
		FaceOriented faceOriented = nullptr;
		RootsOwned rootsOwned = nullptr;
		// The LOD roots the running or last update added (AddLodRoot). Game thread.
		std::uint32_t updateLodRoots = 0;
		// The face being drawn's LOD roots. Render thread.
		std::uint32_t faceLodRoots = kReflectAll;

		/** @brief Since the last report. */
		struct FaceStats
		{
			std::uint32_t drawn = 0, noSky = 0, left = 0, submitFailed = 0;
			std::string leftWhy;  // the last reason a face was not drawn
		};
		FaceStats faceStats;

		/**
		 * @brief BSCubeMapCamera::SetFace's orientation (AE 0x1414ed500, SE 0x1412fe0e0): the world rotation's rows, its columns the
		 * view direction, up and right in D3D's cube map conventions (+X, -X, +Y, -Y, +Z, -Z).
		 */
		constexpr std::array<std::array<float, 9>, 6> kFaceRotations{ {
			{ 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, -1.0f },
			{ -1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f },
			{ 0.0f, 0.0f, 1.0f, 1.0f, 0.0f, 0.0f, 0.0f, -1.0f, 0.0f },
			{ 0.0f, 0.0f, 1.0f, -1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f },
			{ 0.0f, 0.0f, 1.0f, 0.0f, 1.0f, 0.0f, 1.0f, 0.0f, 0.0f },
			{ 0.0f, 0.0f, -1.0f, 0.0f, 1.0f, 0.0f, -1.0f, 0.0f, 0.0f },
		} };

		/** @brief The cube camera as TESWaterReflections::Update placed it: its local translate and scale, frustum and port. */
		struct CubeView
		{
			RE::NiPoint3 translate;
			float scale = 1.0f;
			RE::NiFrustum frustum;
			std::array<float, 4> port{};  // NiRect<float>: left, right, top, bottom
		};

		CubeView ViewOf(const RE::NiCamera& a_camera)
		{
			auto& data = const_cast<RE::NiCamera&>(a_camera).GetRuntimeData2();
			CubeView view{ .translate = a_camera.local.translate, .scale = a_camera.local.scale, .frustum = data.viewFrustum };
			// NiRect<float> members are protected.
			std::memcpy(view.port.data(), &data.port, sizeof(view.port));
			return view;
		}

		/** @brief The reflection cube's face size, read again only when the engine's cube texture changes. */
		std::array<std::uint32_t, 2> CubeSize()
		{
			static ID3D11Texture2D* texture = nullptr;
			static std::array<std::uint32_t, 2> size{};
			auto* renderer = CS_ENGINE_READ(Renderer, RecordTime, globals::game::renderer);
			auto* next = renderer ? ::RenderGraph::Engine::Tripwire::Unwrap(renderer->GetRendererData().cubemapRenderTargets[RE::RENDER_TARGETS_CUBEMAP::kREFLECTIONS].texture) : nullptr;
			if (next != texture) {
				texture = next;
				size = {};
				if (texture) {
					D3D11_TEXTURE2D_DESC desc{};
					texture->GetDesc(&desc);
					size = { desc.Width, desc.Height };
				}
			}
			return size;
		}

		/**
		 * @brief A face's camera without SetFace: the position TESWaterReflections::Update gave the cube camera (its local translate;
		 * the world transform follows only at SetFace's update), the face's rotation, and the frustum and port the update set.
		 */
		Sky::FaceView FaceViewOf(const CubeView& a_cube, std::uint32_t a_face, const std::array<std::uint32_t, 2>& a_size, ShadowCameras::Camera& a_camera)
		{
			Sky::FaceView view;
			view.face = a_face;
			const auto& rotation = kFaceRotations[a_face];
			for (std::uint32_t r = 0; r < 3; ++r)
				for (std::uint32_t c = 0; c < 3; ++c)
					view.world.rotate.entry[r][c] = rotation[r * 3 + c];
			view.world.translate = a_cube.translate;
			view.world.scale = a_cube.scale;
			view.frustum = a_cube.frustum;
			ShadowCameras::CameraMatrices(view.world, view.frustum, a_cube.port, a_camera);
			view.viewProj = a_camera.viewProj;
			view.eye = view.world.translate;
			view.rect = ShadowCameras::Viewport(a_cube.port, a_size[0], a_size[1]);
			return view;
		}

		/** @brief TESWaterReflections::Update (0x140520570) at TESWaterSystem::Update's call. Its add-roots note theirs from none. */
		struct Update
		{
			static void thunk(void* a_reflection)
			{
				updateLodRoots = 0;
				func(a_reflection);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/**
		 * @brief The add-root at a LOD call site. The update reaches it only when its bReflectLOD* setting is on, so it notes the root.
		 */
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

		/** @brief Clears a face of the reflection cube to a_colour, as the engine's face render clears its target. */
		void ClearFace(std::uint32_t a_face, const std::array<float, 4>& a_colour)
		{
			auto* renderer = CS_ENGINE_READ(Renderer, RecordTime, globals::game::renderer);
			auto* view = renderer ? REX::W32::AsReal(renderer->GetRendererData().cubemapRenderTargets[RE::RENDER_TARGETS_CUBEMAP::kREFLECTIONS].cubeSideRTV[a_face]) : nullptr;
			if (view && globals::d3d::context)
				globals::d3d::context->ClearRenderTargetView(::RenderGraph::Engine::Tripwire::Unwrap(view), a_colour.data());
		}

		/** @brief The faces that are not drawn. */
		Family::RefusalLog& Refusals()
		{
			static Family::RefusalLog log("[DCLF] reflection faces: a face is not drawn");
			return log;
		}

		/**
		 * @brief Draws a face: its sky, computed from the frame's sky root, and DCLF's LOD camera, after CS's reflection prepasses (Deferred).
		 * A face without a sky is cleared to a_clear and holds only its LOD: with a_noSky (the engine's mode 0x19, bReflectSky off), and
		 * where the sky shows nothing, as in an interior. False, reported, when it could not be drawn.
		 */
		bool DrawFace(const CubeView& a_camera, std::uint32_t a_face, const std::array<float, 4>& a_clear, bool a_noSky)
		{
			DCLF_ZONE("CS.DCLF.Reflection.NativeFaces");
			ShadowCameras::Camera camera;
			const auto view = FaceViewOf(a_camera, a_face, CubeSize(), camera);
			std::shared_ptr<Sky::Run> run;
			if (!a_noSky) {
				std::string why;
				run = Sky::PrepareFace(view, why);
				if (!run) {
					++faceStats.left;
					Refusals().Report(fmt::format("face {}", a_face), why);
					faceStats.leftWhy = std::move(why);
					return false;
				}
			}
			const bool cleared = !run || run->draws.empty();
			// The update renders one face a call, and a frame may hold several updates. The prepasses bind the same views every time and
			// their graph clients run only at the frame's first, so they run and are read once a frame.
			static std::uint32_t preparedFrame = UINT32_MAX;
			static Sky::FaceInputs inputs;
			const auto frame = Family::RenderFrame();
			const bool first = std::exchange(preparedFrame, frame) != frame;
			globals::deferred->BeginReflectionFace(first);
			if (first)
				inputs = Sky::ReadFaceInputs();
			if (cleared)
				ClearFace(a_face, a_clear);
			else if (!Sky::SubmitFace(std::move(run), inputs))
				++faceStats.submitFailed;
			faceOriented(camera, a_face);
			globals::deferred->EndReflectionFace();
			++faceStats.drawn;
			faceStats.noSky += cleared ? 1u : 0u;
			return true;
		}
	}

	namespace
	{
		bool Known()
		{
			using namespace Address;
			for (const auto& offset : { kUpdateCall, kAddRootCalls[0], kAddRootCalls[1], kAddRootCalls[2] })
				if (!offset.Known())
					return false;
			return true;
		}
	}

	void Preflight()
	{
		using namespace Address;
		if (!Known())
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
		if (!Known()) {
			logger::warn("[DCLF] reflection update hooks not installed: this runtime lacks their addresses");
			return;
		}
		// Preflight checked every call. The hooks chain onto whatever they call.
		stl::write_thunk_call<Update>(base + kUpdateCall);
		// LOD land 0x14315b898, LOD objects 0x14315b8a0, LOD trees 0x14315b880.
		stl::write_thunk_call<AddLodRoot<kReflectLand>>(base + kAddRootCalls[0]);
		stl::write_thunk_call<AddLodRoot<kReflectObjects>>(base + kAddRootCalls[1]);
		stl::write_thunk_call<AddLodRoot<kReflectTrees>>(base + kAddRootCalls[2]);
		logger::info("[DCLF] reflection hooks installed: the update and its LOD add-roots");
	}

	void SetFaceOriented(FaceOriented a_callback) { faceOriented = a_callback; }
	void SetRootsOwned(RootsOwned a_callback) { rootsOwned = a_callback; }
	std::uint32_t UpdateLodRoots() { return updateLodRoots; }
	std::uint32_t FaceLodRoots() { return faceLodRoots; }

	std::array<float, 4> FaceClearColour()
	{
		// TESWaterReflections::Update (AE 0x140520858) sets the renderer's clear colour to the sky's lower colour times
		// BSShaderManager::State's inverse frame buffer range, with alpha 0. CS's water update skips that call, so the colour is made here.
		std::array<float, 4> colour{};
		const auto* sky = CS_ENGINE_READ(Sky, CapturePoint, globals::game::sky);
		const auto* state = CS_ENGINE_READ(ShaderManagerState, CapturePoint, globals::game::smState);
		if (!sky || !state)
			return colour;
		const auto& lower = sky->skyColor[RE::TESWeather::ColorTypes::kSkyLower];
		colour = { lower.red * state->invFrameBufferRange, lower.green * state->invFrameBufferRange, lower.blue * state->invFrameBufferRange, 0.0f };
		return colour;
	}

	void UpdateReflection(RE::TESWaterReflections* a_reflection)
	{
		updateLodRoots = 0;
		a_reflection->UpdateActor();
	}

	void ReleaseRoots(RE::NiCamera* a_camera)
	{
		auto& roots = *reinterpret_cast<RE::BSTArray<RE::NiPointer<RE::NiAVObject>>*>(reinterpret_cast<std::byte*>(a_camera) + 0x188);
		roots.clear();
	}

	std::uint32_t DrawRecorded(std::span<const ::RenderGraph::Engine::Native::WaterEffects::Face> a_faces)
	{
		// A face is drawn only while DCLF can draw every LOD root a face shows. It cannot before the load's first publications.
		const std::uint32_t owned = rootsOwned();
		std::uint32_t drawn = 0;
		for (const auto& face : a_faces) {
			const CubeView view{ .translate = face.translate, .scale = face.scale, .frustum = face.frustum, .port = face.port };
			faceLodRoots = face.lodRoots;
			if (!face.plain && !face.noSky) {
				++faceStats.left;
				faceStats.leftWhy = "a face with silhouettes, which CS does not draw";
				Refusals().Report(fmt::format("face {}", face.face), faceStats.leftWhy);
				continue;
			}
			if (owned != (kLodRoots | kTreeRoot)) {
				++faceStats.left;
				faceStats.leftWhy = fmt::format("DCLF cannot draw its LOD roots yet (it can draw {:#x})", owned);
				LoadHold::NoteUndrawable(LoadHold::View::Reflection, fmt::format("reflection face {}: {}", face.face, faceStats.leftWhy));
				// The face is still the view's: the view's coverage starts from its camera.
				ShadowCameras::Camera camera;
				(void)FaceViewOf(view, face.face, CubeSize(), camera);
				faceOriented(camera, face.face);
				continue;
			}
			drawn += DrawFace(view, face.face, face.clear, face.noSky) ? 1u : 0u;
		}
		return drawn;
	}

	std::string TakeReport()
	{
		const auto s = std::exchange(faceStats, {});
		return fmt::format("[DCLF] reflection faces: {} drawn ({} without the sky), {} sky submits failed{}, {} not drawn{}\n", s.drawn, s.noSky, s.submitFailed,
			s.submitFailed ? " <- FAILED" : "", s.left, s.leftWhy.empty() ? std::string() : fmt::format(" (last: {})", s.leftWhy));
	}
}
