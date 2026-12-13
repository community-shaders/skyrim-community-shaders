// The water reflection's update and add-root hooks (game half) and its faces' draws (render half).

// ReflectionView.h first, because volk must precede every Vulkan header.
#include "Features/DrawcallLimitFix/Features/Reflection/ReflectionView.h"
#include "Features/DrawcallLimitFix/Features/Reflection/ReflectionFaces.h"
#include "Features/DrawcallLimitFix/Core/Engine/EngineAccess.h"
#include "Features/DrawcallLimitFix/Core/Engine/HookSites.h"
#include "Features/DrawcallLimitFix/Core/Engine/RenderThreadBudget.h"
#include "Features/DrawcallLimitFix/Core/Scene/FrameView/FrameView.h"
#include "Features/DrawcallLimitFix/Diagnostics/Zones.h"
#include "Features/DrawcallLimitFix/Features/Sky/Sky.h"
#include "RenderGraph/Engine/Native/WaterEffects.h"
#include "Snapshot/EngineReads.h"

#include "Deferred.h"
#include "Globals.h"
#include "RenderGraph/Engine/Tripwire/Tripwire.h"

#include <array>
#include <cstring>
#include <set>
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
			std::string leftWhy;  // the last reason a face was not drawn, or not whole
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
			auto* view = renderer ? renderer->GetRendererData().cubemapRenderTargets[RE::RENDER_TARGETS_CUBEMAP::kREFLECTIONS].cubeSideRTV[a_face] : nullptr;
			if (view && globals::d3d::context)
				globals::d3d::context->ClearRenderTargetView(::RenderGraph::Engine::Tripwire::Unwrap(view), a_colour.data());
		}

		/**
		 * @brief Draws a_faces: per face, its sky computed from the Sky object list and DCLF's LOD camera,
		 * after CS's reflection prepasses (Deferred). The prepasses and the inputs they bind are the
		 * same for every face, so they run once a frame. With a_noSky (the engine's mode 0x19, bReflectSky off) a face has no sky: it is
		 * cleared to a_clear and holds only its LOD. Returns the faces it could not draw.
		 */
		std::uint32_t DrawFaces(const CubeView& a_camera, std::uint32_t a_faces, const std::array<float, 4>* a_noSky = nullptr)
		{
			DCLF_ZONE("CS.DCLF.Reflection.NativeFaces");
			struct Prepared
			{
				std::uint32_t face = 0;
				ShadowCameras::Camera camera;
				std::shared_ptr<Sky::Run> run;
			};
			std::array<Prepared, 6> prepared;
			std::uint32_t count = 0;
			std::uint32_t left = 0;
			const auto size = CubeSize();
			// Each face's run first. A face the sky family cannot take is not drawn.
			for (std::uint32_t f = 0; f < 6; ++f) {
				const std::uint32_t bit = 1u << f;
				if (!(a_faces & bit))
					continue;
				auto& face = prepared[count];
				if (a_noSky) {
					(void)FaceViewOf(a_camera, f, size, face.camera);
					face.face = f;
					++count;
					continue;
				}
				std::string why;
				face.run = Sky::PrepareFace(FaceViewOf(a_camera, f, size, face.camera), why);
				if (!face.run) {
					left |= bit;
					++faceStats.left;
					static std::set<std::string> logged;
					if (logged.size() < 32 && logged.insert(why).second)
						logger::info("[DCLF] reflection faces: a face is not drawn ({}); logged once per reason", why);
					faceStats.leftWhy = std::move(why);
					continue;
				}
				face.face = f;
				++count;
			}
			if (!count)
				return left;
			// The update renders one face a call, and a frame may hold several updates. The prepasses bind the same views every time and
			// their graph clients run only at the frame's first, so they run and are read once a frame.
			static std::uint32_t preparedFrame = UINT32_MAX;
			static Sky::FaceInputs inputs;
			const auto frame = Family::RenderFrame();
			const bool first = std::exchange(preparedFrame, frame) != frame;
			globals::deferred->BeginReflectionFace(first);
			if (first)
				inputs = Sky::ReadFaceInputs();
			for (std::uint32_t i = 0; i < count; ++i) {
				auto& face = prepared[i];
				if (a_noSky)
					ClearFace(face.face, *a_noSky);
				else if (!Sky::SubmitFace(std::move(face.run), inputs))
					++faceStats.submitFailed;
				if (faceOriented)
					faceOriented(face.camera, face.face);
			}
			globals::deferred->EndReflectionFace();
			faceStats.drawn += count;
			faceStats.noSky += a_noSky ? count : 0u;
			return left;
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
		// A face is drawn only while DCLF can draw every LOD root a face shows and the sky family its sky.
		const std::uint32_t owned = rootsOwned ? rootsOwned() : 0u;
		const bool drawable = owned == (kLodRoots | kTreeRoot) && Sky::Enabled();
		std::uint32_t drawn = 0;
		const auto size = CubeSize();
		for (const auto& face : a_faces) {
			const CubeView view{ .translate = face.translate, .scale = face.scale, .frustum = face.frustum, .port = face.port };
			faceLodRoots = face.lodRoots;
			// A face without the sky is DCLF's LOD alone, on the clear colour.
			if (face.noSky && owned == (kLodRoots | kTreeRoot)) {
				if (!DrawFaces(view, 1u << face.face, &face.clear))
					++drawn;
				continue;
			}
			if (!face.plain || !drawable) {
				++faceStats.left;
				faceStats.leftWhy = !face.plain ? (face.noSky ? "a face without the sky whose LOD roots DCLF does not draw yet" : "a face with silhouettes") :
				                                    fmt::format("a face whose LOD roots or sky DCLF does not draw yet (roots {:#x}, sky {})", owned, Sky::Enabled());
				static Util::ReasonLog log("[DCLF] reflection faces: a recorded face has no sky");
				log.Report(faceStats.leftWhy);
				// A plain face is still the view's: the view draws its LOD, and its coverage starts from those faces.
				if (face.plain && faceOriented) {
					ShadowCameras::Camera camera;
					(void)FaceViewOf(view, face.face, size, camera);
					faceOriented(camera, face.face);
				}
				continue;
			}
			if (!DrawFaces(view, 1u << face.face))
				++drawn;
		}
		return drawn;
	}

	std::string TakeReport()
	{
		const auto s = std::exchange(faceStats, {});
		return fmt::format("[DCLF] reflection faces: {} drawn ({} without the sky), {} sky submits failed{}, {} not drawn whole{}\n", s.drawn, s.noSky, s.submitFailed,
			s.submitFailed ? " <- FAILED" : "", s.left, s.leftWhy.empty() ? std::string() : fmt::format(" (last: {})", s.leftWhy));
	}
}
