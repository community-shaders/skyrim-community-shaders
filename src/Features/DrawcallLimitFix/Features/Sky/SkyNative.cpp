// The sky's draws, from the sky root the frame ticket holds: its sky objects' passes and its sky-object effects.
// Render thread.
// The engine functions this follows (AE 1.6.1170): BSSkyShaderProperty::GetRenderPasses 0x1414e6fd0, RenderBatches 0x1414b4fe0 and
// its group step 0x1414f39c0, BSSkyShader::SetupTechnique 0x1414e5d00 and SetupGeometry 0x1414e6030, the transform 0x1414aaf10.

// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "SceneRenderer/Gpu/PlacementRows/BillboardRow.h"
#include "SceneRenderer/Render/FrameDriver.h"
#include "Snapshot/ShadowCameras.h"
#include "SceneRenderer/Shading/FrameGlobals.h"
#include "SceneRenderer/Shading/LightingDescriptors.h"
#include "Features/DrawcallLimitFix/Features/Effects/EffectConstants.h"
#include "Features/DrawcallLimitFix/Features/MenuViews/MenuScenes.h"
#include "Utils/Zones.h"
#include "Features/DrawcallLimitFix/Features/Sky/SkyNative.h"
#include "EnginePorts/Engine.h"
#include "EnginePorts/ImageSpace/ImageSpaceBlock.h"
#include "RenderGraph/Native/WorldPass.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/GameCamera.h"
#include "Snapshot/PresentationClock.h"
#include "Snapshot/Publication.h"

#include "EnginePorts/Pipeline/Descriptions.h"
#include "EnginePorts/Tripwire/Tripwire.h"
#include "RenderGraph/PublishedResources.h"
#include "Features/CloudShadows.h"
#include "Features/CloudShadows/ORGCloudShadows.h"
#include "Features/Effects11.h"
#include "Features/LinearLighting.h"
#include "Features/PhysicalSky.h"
#include "Globals.h"
#include "ShaderCache.h"
#include "State.h"
#include "Utils/Logging.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <rhi_helpers.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <format>

namespace DCLF::Features::Sky::Native
{
	namespace
	{
		namespace Pipeline = ::RenderGraph::Engine::Pipeline;
		using ::RenderGraph::Engine::Tripwire::Unwrap;

		namespace Address
		{
			// The engine globals SetupGeometry and SetupTechnique read (AE, SE).
			inline constexpr Engine::Offset kCloudOffsets{ { 415144 }, { 528203 } };    // NiPoint2[]: each cloud layer's texture offset
			inline constexpr Engine::Offset kSkyColours{ { 415145 }, { 528199 } };      // NiColorA[3]: the atmosphere's BlendColor
			inline constexpr Engine::Offset kVParams{ { 390973 }, { 513233 } };         // float: VParams, and PParams.y's scale
			inline constexpr Engine::Offset kDefaultTexture{ { 411499 }, { 525017 } };  // NiSourceTexture*: t0 of SunOcclude and Stars
			inline constexpr Engine::Offset kWhiteTexture{ { 411503 }, { 525021 } };    // NiSourceTexture*: t0 of the others without a base
			inline constexpr Engine::Offset kNullTexture{ { 411502 }, { 525020 } };     // NiSourceTexture*: the null texture clouds compare with
			inline constexpr Engine::Offset kNoiseTexture{ { 411504 }, { 525022 } };    // NiSourceTexture*: t2, the noise gradient
			inline constexpr Engine::Offset kSkyShader{ { 415143 }, { 528198 } };       // BSSkyShader*: the sun query's pass shader
		}

		// FinishAccumulating's alpha reference for the sky batch (AE 0x1414b2d90: 0.5019608).
		constexpr float kFaceAlphaRef = 128.0f / 255.0f;
		// The shadow state's stencil reference at a face's sky batch.
		constexpr std::uint32_t kFaceStencilRef = 255;

		template <class T>
		T Global(const Engine::Offset& a_offset)
		{
			return *reinterpret_cast<const T*>(REL::Offset(a_offset).address());
		}

		template <class T>
		T Field(const void* a_object, std::size_t a_offset)
		{
			T value;
			std::memcpy(&value, static_cast<const std::byte*>(a_object) + a_offset, sizeof(T));
			return value;
		}

		/**
		 * @brief The ImageSpace data's sky brightness (ImageSpaceManager +0xE4), PParams.y's other factor: the update's ImageSpace
		 * block, or the manager while the block holds none.
		 */
		float SkyBrightness()
		{
			if (const auto* block = Snapshot::CurrentBlock<::RenderGraph::Engine::ImageSpace::Block>(); block && block->inputs.read)
				return block->inputs.At(0xE4);
			const auto* ism = CS_ENGINE_READ(ImageSpace, RecordTime, RE::ImageSpaceManager::GetSingleton());
			return ism ? Field<float>(ism, 0xE4) : 0.0f;
		}

		// BSSkyShaderProperty fields (SetupGeometry, GetRenderPasses).
		constexpr std::size_t kBlendColor = 0x88;      // NiColorA
		constexpr std::size_t kBaseTexture = 0x98;     // NiSourceTexture*
		constexpr std::size_t kBlendTexture = 0xA0;    // NiSourceTexture*
		constexpr std::size_t kBlendValue = 0xB8;      // float fBlendValue
		constexpr std::size_t kCloudLayer = 0xBC;      // std::uint16_t usCloudLayer
		constexpr std::size_t kSkyObjectType = 0xC0;   // std::uint32_t
		// BSGeometry: the world and previous world transforms (NiTransform, 13 floats).
		constexpr std::size_t kWorld = 0x7C;
		constexpr std::size_t kPreviousWorld = 0xB0;

		constexpr std::uint32_t kFirstPass = 0x5C00005D;
		constexpr std::uint32_t kLastPass = 0x5C000064;

		/** @brief SetupTechnique's raw technique for a pass id (BSSkyShader::SetupTechnique's switch). */
		std::uint32_t TechniqueOf(std::uint32_t a_pass)
		{
			switch (a_pass) {
			case 0x5C00005E:
				return 8;
			case 0x5C006072:
				return 1;
			case 0x5C00005F:
				return 2;
			case 0x5C000060:
				return 3;
			case 0x5C000061:
				return 7;
			case 0x5C000062:
				return 4;
			case 0x5C000063:
				return 5;
			case 0x5C000064:
				return 6;
			default:
				return 0;
			}
		}

		/** @brief Which of t0-t2 a technique samples. */
		std::array<bool, 3> TexturesOf(std::uint32_t a_technique)
		{
			switch (a_technique) {
			case 1:
				return { true, false, true };
			case 2:
			case 3:
			case 4:
			case 6:
			case 7:
				return { true, false, false };
			case 5:
				return { true, true, false };
			case 8:
				return { false, false, true };
			default:
				return { false, false, false };
			}
		}

		/** @brief The render state modes a sky draw depends on, as the engine sets them pass by pass. */
		struct Modes
		{
			std::uint32_t depth = 0, stencil = 0, fill = 0, cull = 0, depthBias = 0, scissor = 0;
			std::uint32_t blend = 0, alphaToCoverage = 0, write = 0, blendExtra = 0;
			bool alphaTest = false;

			/** @brief The modes of the RenderWorld point in scope (WorldPass::Scope). */
			static Modes AtPoint()
			{
				const auto& world = *::RenderGraph::Engine::Native::WorldPass::Current();
				Modes m;
				m.depth = world.depthMode;
				m.stencil = world.stencil;
				m.fill = world.fill;
				m.cull = world.cull;
				m.depthBias = world.depthBias;
				m.scissor = world.scissor;
				m.blend = world.blend;
				m.alphaToCoverage = world.alphaToCoverage;
				m.write = world.write;
				m.blendExtra = world.blendExtra;
				m.alphaTest = world.alphaTest;
				return m;
			}

			/** @brief BSSkyShader::SetupTechnique (engine/sky.md). */
			void Setup(std::uint32_t a_technique)
			{
				depth = 1;
				switch (a_technique) {
				case 0:
					write = 0;
					break;
				case 1:
					depth = 0;
					blend = 2;
					write = 11;
					break;
				case 2:
					alphaTest = true;
					write = 0;
					depth = 3;
					depthBias = 3;
					break;
				case 3:
					blend = 2;
					break;
				case 4:
				case 5:
				case 6:
				case 7:
					blend = 1;
					depthBias = 2;
					break;
				case 8:
					blend = 1;
					break;
				default:
					break;
				}
			}

			/** @brief BSSkyShader::RestoreTechnique (0x1412fa810). */
			void Restore()
			{
				blend = 0;
				write = 1;
				depth = 3;
				alphaTest = false;
				depthBias = 0;
			}

			/**
			 * @brief The shadow state at a face's sky batch, as the engine's face render leaves it in its steady state:
			 * stencil mode 2 and cull mode 2 from the face render, the alpha test from FinishAccumulating. The face's render flags (8)
			 * keep the cull mode for every pass.
			 */
			static Modes FaceBatch()
			{
				Modes m;
				m.depth = 3;
				m.stencil = 2;
				m.cull = 2;
				m.write = 1;
				m.alphaTest = true;
				return m;
			}

			/** @brief The shadow state at a face's cloud group: the batch's last technique restored, then write mode 11. */
			static Modes FaceClouds()
			{
				Modes m = FaceBatch();
				m.Restore();
				m.write = 11;
				return m;
			}
		};

		/** @brief The engine's 4x4 from a transform, less a position adjustment (FUN_1414aaf10): rows are the rotation's columns. */
		std::array<float, 16> MatrixOf(const float* a_transform, const RE::NiPoint3& a_adjust)
		{
			const float* r = a_transform;  // NiMatrix3, row-major
			const float s = a_transform[12];
			return { s * r[0], s * r[3], s * r[6], 0.0f,
				s * r[1], s * r[4], s * r[7], 0.0f,
				s * r[2], s * r[5], s * r[8], 0.0f,
				a_transform[9] - a_adjust.x, a_transform[10] - a_adjust.y, a_transform[11] - a_adjust.z, 1.0f };
		}

		void Transpose(const std::array<float, 16>& a_in, float* a_out)
		{
			for (int i = 0; i < 4; ++i)
				for (int j = 0; j < 4; ++j)
					a_out[j * 4 + i] = a_in[i * 4 + j];
		}

		/** @brief D3DXMatrixMultiplyTranspose: transpose(a * b), b as the engine stores it. */
		void MultiplyTranspose(const std::array<float, 16>& a_a, const float* a_b, float* a_out)
		{
			for (int i = 0; i < 4; ++i)
				for (int j = 0; j < 4; ++j) {
					float sum = 0.0f;
					for (int k = 0; k < 4; ++k)
						sum += a_a[i * 4 + k] * a_b[k * 4 + j];
					a_out[j * 4 + i] = sum;
				}
		}

		/** @brief The D3D11 view of a NiSourceTexture's renderer texture (+0x48, then +0x10), or null. */
		ID3D11ShaderResourceView* ViewOf(const void* a_texture)
		{
			if (!a_texture)
				return nullptr;
			const auto* renderer = Field<const std::byte*>(a_texture, 0x48);
			return renderer ? Unwrap(Field<ID3D11ShaderResourceView*>(renderer, 0x10)) : nullptr;
		}

		/** @brief The engine globals a sky draw reads (SetupGeometry, SetupTechnique). The game half takes them. */
		struct SkyGlobals
		{
			float vParams = 0.0f;
			std::array<float, 2 * kCloudLayers> cloudOffsets{};  // each cloud layer's texture offset
			std::array<float, 12> skyColours{};                  // the atmosphere's BlendColor, three NiColorA
			ID3D11ShaderResourceView* defaultView = nullptr;     // t0 of SunOcclude and Stars without a base texture
			ID3D11ShaderResourceView* whiteView = nullptr;       // t0 of the others without one
			ID3D11ShaderResourceView* noiseView = nullptr;       // t2, the noise gradient
			double gameTime = 0.0;                               // a ticket's: its snapshot's game seconds (FrameSnapshot::gameTime)

			/** @brief Reads them now. */
			static SkyGlobals Take()
			{
				SkyGlobals out;
				CS_ENGINE_READ_MARK(ShaderManagerState, CapturePoint);
				out.vParams = Global<float>(Address::kVParams);
				std::memcpy(out.cloudOffsets.data(), reinterpret_cast<const void*>(REL::Offset(Address::kCloudOffsets).address()), sizeof(out.cloudOffsets));
				std::memcpy(out.skyColours.data(), reinterpret_cast<const void*>(REL::Offset(Address::kSkyColours).address()), sizeof(out.skyColours));
				out.defaultView = ViewOf(Global<const void*>(Address::kDefaultTexture));
				out.whiteView = ViewOf(Global<const void*>(Address::kWhiteTexture));
				out.noiseView = ViewOf(Global<const void*>(Address::kNoiseTexture));
				return out;
			}
		};

		/** @brief Render thread: the sky globals the frame's ticket took, or null before the first ticket. */
		const SkyGlobals* TicketGlobals();

		/** @brief The vertex shader's VertexDesc for a raw technique: the engine keys its layout on the vanilla shader's. */
		std::uint64_t VertexDescOf(const RE::BSShader& a_shader, std::uint32_t a_technique)
		{
			for (const auto& entry : a_shader.vertexShaders)
				if (entry && entry->id == a_technique)
					return entry->vertexDesc;
			return 0;
		}

		/** @brief Draws left out while their program builds or a texture streams in, each logged once by view and technique. */
		Family::RefusalLog& LeftOut()
		{
			static Family::RefusalLog log("[DCLF] sky: a draw is left out until its program is built and its textures have streamed in");
			return log;
		}

		std::uint64_t s_builds = 0;  // render thread: one per batch, cloud group, sun or face build

		/** @brief What every pass of a batch or cloud group reads alike: the camera and the engine globals, at the call. */
		struct Frame
		{
			std::uint64_t build = ++s_builds;  // which build this is, so a slot entry's owners join its run once
			BatchInputs inputs;
			State* state = nullptr;
			RE::NiPoint3 posAdjust, previousPosAdjust, eye;
			// The sky root follows the camera, and the ticket took it at snapshotEye, the snapshot camera's position. An anchored frame keeps
			// each object's place relative to that and draws it around its own eye: the drawn camera, or a face's.
			bool anchored = false;
			RE::NiPoint3 snapshotEye;
			std::array<float, 16> viewProj{};
			SkyGlobals sky;
			float skyScale = 0.0f, alphaRef = 0.0f;
			Family::Viewport viewport;
			std::uint32_t reflection = 0;
			std::uint32_t stencilRef = 0;
			RE::NiFrustum frustum;              // the view camera's: a soft effect's depth range
			const FaceView* face = nullptr;  // a face's camera, for an effect's FrameBuffer rows

			/** @brief What a main view, sun or glare draw reads, at its RenderWorld point (WorldPass). */
			bool Read(const BatchInputs& a_inputs, const SkyGlobals& a_sky, std::string& a_why)
			{
				inputs = a_inputs;
				state = globals::state;
				if (!state) {
					a_why = "no CS state";
					return false;
				}
				// The frame camera, with the render side's last drawn camera as the previous one. The sun's query is unjittered.
				const auto& block = a_inputs.view == View::Sun ? Snapshot::FrameCamera::Post() : Snapshot::FrameCamera::Main();
				const auto eyes = Snapshot::FrameCamera::EyesOf(block);
				posAdjust = eyes.eye;
				previousPosAdjust = eyes.previous;
				viewProj = Snapshot::FrameCamera::RowMajor(&block.data.CameraViewProj);
				if (const auto& snapshot = Snapshot::Current()) {
					// The game's camera itself: the sky objects' records hold world positions the game set from this camera
					// (SetupSunAndSky moves the sky with it), so they are re-anchored from it onto the drawn eye.
					const auto& camera = Snapshot::GameCameraAccess::Main(*snapshot);
					anchored = camera.valid;
					snapshotEye = camera.position;
				}
				eye = posAdjust;
				frustum = Snapshot::FrameCamera::View().frustum;
				sky = a_sky;
				skyScale = sky.vParams * SkyBrightness();
				viewport = Family::LatchViewport(0);
				const auto& world = *::RenderGraph::Engine::Native::WorldPass::Current();
				alphaRef = world.alphaRef;
				stencilRef = world.stencilRef;
				return true;
			}

			/**
			 * @brief A face drawn without the engine's face render: what the engine's face would hold at its sky batch. The camera data
			 * and posAdjust are the face camera's (SetCameraData), the eye is the accumulator's (the camera position), the alpha
			 * reference is FinishAccumulating's 128/255, and the viewport is the face's.
			 */
			bool ReadFace(const FaceView& a_view, const BatchInputs& a_inputs, const SkyGlobals& a_sky, std::string& a_why)
			{
				inputs = a_inputs;
				state = globals::state;
				if (!state) {
					a_why = "no CS state";
					return false;
				}
				// SetCameraData leaves a face's previous posAdjust zero.
				posAdjust = eye = a_view.eye;
				previousPosAdjust = {};
				if (const auto& snapshot = Snapshot::Current()) {
					// A face can wait for a later frame than the update that placed its eye, while the sky root is always the snapshot's.
					// The dome is only a few hundred units wide, so without the re-anchoring a walking step turns the clouds by degrees.
					const auto& camera = Snapshot::GameCameraAccess::Main(*snapshot);
					anchored = camera.valid;
					snapshotEye = camera.position;
				}
				viewProj = a_view.viewProj;
				frustum = a_view.frustum;
				face = &a_view;
				sky = a_sky;
				skyScale = sky.vParams * SkyBrightness();
				viewport = Family::LatchViewport(0);
				viewport.rect = a_view.rect;
				alphaRef = kFaceAlphaRef;
				stencilRef = kFaceStencilRef;
				reflection = static_cast<std::uint32_t>(State::ExtraShaderDescriptors::IsReflections);
				return true;
			}
		};

		/**
		 * @brief A draw's program key and programs, by what makes them: the engine's state objects, the descriptor, the targets.
		 * Describing the states and finding the program take a map lookup each, and a frame's sky draws use a handful of keys. A
		 * program is cached once built, and the program cache never drops one, so an entry stays right.
		 */
		struct ProgramInputs
		{
			const void* blend = nullptr;
			const void* depthStencil = nullptr;
			const void* raster = nullptr;
			const RE::BSShader* shader = nullptr;
			std::uint32_t descriptor = 0;
			std::uint32_t variant = 0;
			std::array<std::uint32_t, 4> colourFormats{};
			std::uint32_t depthFormat = 0;
			std::uint32_t occlusion = 0;
			bool operator==(const ProgramInputs&) const = default;
		};

		struct CachedProgram
		{
			ProgramInputs inputs;
			Family::ProgramKey key;
			std::shared_ptr<const void> program, occlusionProgram;
		};

		std::vector<CachedProgram> s_programs;  // render thread
		std::uint64_t s_programsEpoch = 0;  // SkyDraws::ProgramEpoch when s_programs was filled

		/** @brief A cloud layer's Cloud Shadows part (TryLatchDraw's): its face occlusion draw, or its own layer's self shadow. */
		struct CloudPart
		{
			bool occlusion = false;
			std::int32_t layer = -1;
		};

		/**
		 * @brief A draw's t0-t2 and s0-s2, kept for the frame by the views it samples: the faces and the main batch draw the same sky
		 * objects, so most draws find theirs.
		 */
		struct Slots
		{
			std::array<ID3D11ShaderResourceView*, 3> views{};
			std::array<bool, 3> used{};
			std::array<std::uint32_t, 3> textures{}, samplers{};
			Family::Owners owners;
			std::uint64_t build = 0;  // the last build whose run holds the owners
		};

		struct SlotCache
		{
			std::uint32_t frame = UINT32_MAX;
			std::vector<Slots> entries;
		};
		SlotCache s_slots;  // render thread

		/**
		 * @brief The slots for a_views, resolved on the frame's first use. Null, with a_why, when one cannot be read; a_streaming then
		 * says whether it is a texture still streaming in, which a later frame takes.
		 */
		Slots* SlotsOf(const std::array<ID3D11ShaderResourceView*, 3>& a_views, const std::array<bool, 3>& a_used, std::string& a_why, bool& a_streaming)
		{
			a_streaming = false;
			if (const auto frame = Family::RenderFrame(); s_slots.frame != frame) {
				s_slots.frame = frame;
				s_slots.entries.clear();
			}
			for (auto& entry : s_slots.entries)
				if (entry.views == a_views && entry.used == a_used)
					return &entry;
			Slots slots{ .views = a_views, .used = a_used };
			for (std::uint32_t t = 0; t < 3; ++t) {
				auto* view = a_views[t];
				Util::Outcome failure;
				if (Family::SlotTexture(view, GpuTextures::ViewKind::Texture2D, GpuTextures::Tag(GpuTextures::Source::FrameSlot, t), slots.textures[t], slots.owners, &failure) !=
					Family::SlotResult::Ok) {
					a_why = std::format("t{}: {}", t, GpuTextures::DescribeFailure(view, t, failure));
					a_streaming = failure.Waits();
					return nullptr;
				}
				// t0 and t1: WRAP, LINEAR (SetupGeometry); t2: WRAP, POINT (SetupTechnique).
				slots.samplers[t] = !a_used[t] ? Family::SlotSampler(0, 0, slots.owners) : Family::SlotSampler(3, t == 2 ? 0u : 1u, slots.owners);
				if (slots.samplers[t] == GpuTextures::kInvalid) {
					a_why = "a sampler with no graph sampler";
					return nullptr;
				}
			}
			return &s_slots.entries.emplace_back(std::move(slots));
		}

		/**
		 * @brief One pass's draw, as SetupTechnique, SetupGeometry and the engine's state for it would make it. a_cloudLayers is the
		 * cloud group's last face layer when the pass is a cloud layer of the group, else null.
		 */
		PassResult BuildPass(const Frame& a_frame, const PassObject& a_object, std::uint32_t a_technique, const Modes& a_modes, std::int32_t* a_cloudLayers, Draw& a_draw,
			Family::Owners& a_owners, std::string& a_why)
		{
			if (!a_object.drawable) {
				a_why = "a pass that is not a BSSkyShader draw";
				return PassResult::Failed;
			}
			if (!a_object.triShape) {
				a_why = "a sky pass that is not a TriShape";
				return PassResult::Failed;
			}
			auto* state = a_frame.state;
			const auto& inputs = a_frame.inputs;
			const auto& shader = *a_object.shader;
			const auto type = a_object.type;
			// CS's per-pass sky bits (sun, moon, Secunda, cloud scattering), as its SetupGeometry hook sets them (Hooks.cpp), and
			// Cloud Shadows' layer for a cloud draw, as its SetupMaterial hook finds it (CloudShadows.cpp).
			state->UpdateSkyShaderPermutation(type, a_object.geometry);
			if (globals::features::effects11.loaded)
				globals::features::effects11.ModifySky(type);
			auto& cloudShadows = globals::features::cloudShadows;
			CloudPart cloud;
			if (a_cloudLayers && cloudShadows.loaded) {
				cloudShadows.ModifySky(type, a_object.geometry, inputs.view == View::Face);
				cloud.occlusion = inputs.view == View::Face && cloudShadows.overrideSky && cloudShadows.cloudShadowBlendState;
				cloud.layer = cloudShadows.currentLayerForDraw;
			}
			const bool selfShadow = a_cloudLayers && cloudShadows.loaded && inputs.view == View::Main && cloudShadows.bindLayerSelfShadow;
			// The flags are taken here, as a latched draw takes them: SkyShaderHacks never runs for this draw.
			cloudShadows.overrideSky = false;
			cloudShadows.bindLayerSelfShadow = false;

			std::uint32_t vertexDescriptor = a_technique;
			std::uint32_t pixelDescriptor = a_technique;
			state->ModifyShaderLookup(shader, vertexDescriptor, pixelDescriptor);
			a_draw.stencilRef = a_frame.stencilRef;
			auto* depthStencil = Pipeline::EngineDepthStencilState(a_modes.depth, a_modes.stencil);
			auto* blend = cloud.occlusion ? cloudShadows.cloudShadowBlendState :
			                                Pipeline::EngineBlendState(a_modes.blend, a_modes.alphaToCoverage, a_modes.write, a_modes.blendExtra);
			auto* raster = Pipeline::EngineRasterState(a_modes.fill, a_modes.cull, a_modes.depthBias, a_modes.scissor);
			if (!depthStencil) {
				a_why = "a state with no description";
				return PassResult::Failed;
			}
			ProgramInputs programInputs{ .blend = blend, .depthStencil = depthStencil, .raster = raster, .shader = &shader, .descriptor = pixelDescriptor, .variant = inputs.view != View::Main ? kVariantFaces : 0u, .occlusion = cloud.occlusion ? 1u : 0u };
			if (inputs.view == View::Main) {
				std::copy(inputs.colourFormats.begin(), inputs.colourFormats.end(), programInputs.colourFormats.begin());
				programInputs.depthFormat = inputs.depthFormat;
			} else {
				programInputs.colourFormats = { inputs.colourFormats[0], cloud.occlusion ? static_cast<std::uint32_t>(rhi::helpers::ToRHI(DXGI_FORMAT_R8_UNORM)) : 0u, 0u,
					0u };
				programInputs.depthFormat = cloud.occlusion ? 0u : inputs.depthFormat;
			}
			if (const auto epoch = SkyDraws::ProgramEpoch(); epoch != s_programsEpoch) {
				s_programs.clear();
				s_programsEpoch = epoch;
			}
			const auto cached = std::ranges::find(s_programs, programInputs, &CachedProgram::inputs);
			if (cached != s_programs.end()) {
				a_draw.key = cached->key;
				a_draw.program = cached->program;
				a_draw.occlusionProgram = cached->occlusionProgram;
			} else {
				a_draw.key.descriptor = programInputs.descriptor;
				a_draw.key.defineStage = Family::DefineStage::Pixel;
				a_draw.key.variant = programInputs.variant;
				// Cloud Shadows' occlusion draws have no depth target.
				if (!Family::DescribeStates(a_draw.key, blend, cloud.occlusion ? nullptr : depthStencil, raster)) {
					a_why = "a state with no description";
					return PassResult::Failed;
				}
				a_draw.key.colourFormats = programInputs.colourFormats;
				a_draw.key.depthFormat = programInputs.depthFormat;
				bool building = false;
				a_draw.program = SkyDraws::Program(a_draw.key, shader, &building);
				if (!a_draw.program) {
					a_why = building ? Family::kProgramBuilding : "its program cannot be built";
					return building ? PassResult::LeftOut : PassResult::Failed;
				}
				if (cloud.occlusion) {
					auto occlusionKey = a_draw.key;
					occlusionKey.maskedTargets = 1;
					a_draw.occlusionProgram = SkyDraws::Program(occlusionKey, shader, &building);
					if (!a_draw.occlusionProgram) {
						a_why = building ? Family::kProgramBuilding : "its occlusion program cannot be built";
						return building ? PassResult::LeftOut : PassResult::Failed;
					}
				}
				// Bounded: the states come from fixed engine tables, so only a changed target format makes new entries.
				if (s_programs.size() >= 256)
					s_programs.clear();
				s_programs.push_back({ programInputs, a_draw.key, a_draw.program, a_draw.occlusionProgram });
			}
			if (cloud.occlusion) {
				// Each face layer once, in engine order, so a later layer holds every earlier layer's occlusion.
				if (cloud.layer < 0 || cloud.layer >= static_cast<std::int32_t>(kCloudLayers) || cloud.layer <= *a_cloudLayers) {
					a_why = "a cloud layer out of order";
					return PassResult::Failed;
				}
				a_draw.occlusion = true;
				a_draw.layer = cloud.layer;
				*a_cloudLayers = cloud.layer;
			}

			// Geometry: the TriShape's buffers and its whole index range, as the dispatcher draws it.
			Family::Geometry latched;
			std::string detail;
			if (const auto result = Family::LatchGeometry(a_object.shape, 0, a_object.triangles, VertexDescOf(shader, a_technique), D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST,
					latched, a_owners, &detail);
				result != Family::GeometryResult::Ok) {
				a_why = std::format("geometry: {} {}", Family::ReasonOf(result), detail);
				return PassResult::Failed;
			}

			// SetupGeometry's constants.
			auto& c = a_draw.constants;
			auto world = a_object.world;
			auto previousWorld = a_object.previousWorld;
			if (a_frame.anchored) {
				// The object's place relative to the snapshot's camera, around this render's eye and around the eye the last render drew
				// with (the previous eye), so the sky moves with the drawn camera and its motion is the camera's turn alone.
				const RE::NiPoint3 rel{ world[9] - a_frame.snapshotEye.x, world[10] - a_frame.snapshotEye.y, world[11] - a_frame.snapshotEye.z };
				world[9] = a_frame.posAdjust.x + rel.x;
				world[10] = a_frame.posAdjust.y + rel.y;
				world[11] = a_frame.posAdjust.z + rel.z;
				previousWorld[9] = a_frame.previousPosAdjust.x + rel.x;
				previousWorld[10] = a_frame.previousPosAdjust.y + rel.y;
				previousWorld[11] = a_frame.previousPosAdjust.z + rel.z;
			}
			const auto m = MatrixOf(world.data(), a_frame.posAdjust);
			MultiplyTranspose(m, a_frame.viewProj.data(), c.worldViewProj);
			Transpose(m, c.world);
			Transpose(MatrixOf(previousWorld.data(), a_frame.previousPosAdjust), c.previousWorld);
			c.eyePosition[0] = a_frame.eye.x - a_frame.posAdjust.x;
			c.eyePosition[1] = a_frame.eye.y - a_frame.posAdjust.y;
			c.eyePosition[2] = a_frame.eye.z - a_frame.posAdjust.z;
			c.vParams = a_frame.sky.vParams;
			switch (type) {
			case 2:
				std::memcpy(c.blendColor, a_frame.sky.skyColours.data(), sizeof(c.blendColor));
				break;
			case 0:
			case 1:
			case 3:
			case 5:
			case 6:
			case 7:
				// The first colour only: SetupGeometry leaves the other two zero.
				std::ranges::copy(a_object.blendColor, c.blendColor);
				break;
			default:
				c.blendColor[3] = 1.0f;
				break;
			}
			if (type == 3) {
				if (a_object.cloudLayer >= kCloudLayers) {
					a_why = std::format("a cloud layer {} past the engine's {}", a_object.cloudLayer, kCloudLayers);
					return PassResult::Failed;
				}
				c.pParams[0] = a_technique == 6 && !a_object.fadeSecond ? 1.0f - a_object.blendValue : a_object.blendValue;
				std::memcpy(c.texCoordOff, a_frame.sky.cloudOffsets.data() + 2u * a_object.cloudLayer, sizeof(c.texCoordOff));
			}
			// The MoonAndStarsMask and SunOcclude pixel shaders declare no PParams (the capture reads it as zero, and Sky.hlsl does not read it).
			c.pParams[1] = type == 6 || type == 1 || a_technique == 2 || a_technique == 0 ? 0.0f : a_frame.skyScale;
			c.vertexRef = latched.vertexRef;
			c.indexRef = latched.indexRef;
			c.vertexLayout[0] = static_cast<std::uint32_t>(latched.layout);
			c.vertexLayout[1] = static_cast<std::uint32_t>(latched.layout >> 32);
			c.vertexStride = latched.stride;
			c.firstIndex = latched.firstIndex;
			a_draw.indexCount = latched.indexCount;

			// SetupGeometry's and SetupTechnique's textures.
			// A texture the property has, or the technique's fallback when it has none.
			const auto& sky = a_frame.sky;
			const auto baseOr = [&](ID3D11ShaderResourceView* a_fallback) { return a_object.hasBase ? a_object.baseView.get() : a_fallback; };
			std::array<ID3D11ShaderResourceView*, 3> textures{};
			switch (a_technique) {
			case 0:
			case 3:
				textures[0] = baseOr(sky.defaultView);
				break;
			case 6:
				if (a_object.fadeSecond)
					textures[0] = a_object.hasBlend ? a_object.blendView.get() : sky.whiteView;
				else
					textures[0] = baseOr(sky.whiteView);
				break;
			default:
				textures[0] = baseOr(sky.whiteView);
				if (a_technique == 5)
					textures[1] = a_object.hasBlend ? a_object.blendView.get() : baseOr(nullptr);
				break;
			}
			textures[2] = sky.noiseView;
			const auto used = TexturesOf(a_technique);
			std::array<ID3D11ShaderResourceView*, 3> views{};
			for (std::uint32_t t = 0; t < 3; ++t)
				views[t] = used[t] ? textures[t] : nullptr;
			// A texture still streaming in leaves the draw out, as a building program does.
			bool streaming = false;
			auto* slots = SlotsOf(views, used, a_why, streaming);
			if (!slots)
				return streaming ? PassResult::LeftOut : PassResult::Failed;
			std::copy(slots->textures.begin(), slots->textures.end(), c.textures);
			std::copy(slots->samplers.begin(), slots->samplers.end(), c.samplers);
			if (std::exchange(slots->build, a_frame.build) != a_frame.build)
				a_owners.insert(a_owners.end(), slots->owners.begin(), slots->owners.end());
			// Cloud self shadowing (t26): a main pass cloud layer reads its own layer's occlusion, anything else the occlusion cubemap.
			c.textures[3] = kSelfShadowFromOcclusion;
			if (selfShadow) {
				const auto layer = cloud.layer;
				auto* layerTexture = layer >= 0 && layer < CloudShadows::kMaxCloudLayers ? cloudShadows.texCloudShadowLayers[layer] : nullptr;
				if (!layerTexture || !layerTexture->srv) {
					a_why = "a cloud layer with no occlusion texture";
					return PassResult::Failed;
				}
				if (const auto id = ORGCloudShadows::PublishedLayerId(layer); !id.empty()) {
					if (SkyDraws::ReadPublished(View::Main, id, c.textures[3]) != Family::InputResult::Graph) {
						a_why = std::format("a cloud layer whose occlusion '{}' its client cannot read", id);
						return PassResult::Failed;
					}
				} else if (Family::SlotTexture(layerTexture->srv.get(), GpuTextures::ViewKind::Cube, GpuTextures::Tag(GpuTextures::Source::FrameSlot, 26), c.textures[3],
							   a_owners) != Family::SlotResult::Ok) {
					a_why = "a cloud layer whose occlusion cannot be imported";
					return PassResult::Failed;
				}
			}
			c.alphaTestRef = a_modes.alphaTest ? a_frame.alphaRef : 0.0f;
			c.extraShaderDescriptor = state->permutationData.ExtraShaderDescriptor | a_frame.reflection;
			c.physSky = inputs.physSky;
			a_draw.viewport = a_frame.viewport;
			return PassResult::Drawn;
		}

		/**
		 * @brief Takes a pass's result for the draw it built last: a draw whose program still builds or whose texture still streams in
		 * is dropped and the rest of the batch is drawn; a_why then says why the last one was dropped. False when it failed.
		 */
		bool Take(PassResult a_result, std::vector<Draw>& a_draws, View a_view, std::uint32_t a_technique, std::string& a_why)
		{
			if (a_result == PassResult::LeftOut) {
				a_draws.pop_back();
				const char* view = a_view == View::Main ? "main" : a_view == View::Face ? "face" : a_view == View::Glare ? "glare" : "sun";
				LeftOut().Report(std::format("a {} draw of technique {}", view, a_technique), a_why);
			}
			return a_result != PassResult::Failed;
		}
	}

	PassObject TakePass(const RE::BSGeometry* a_geometry, const RE::BSShaderProperty* a_property, const RE::BSShader* a_shader)
	{
		PassObject out;
		if (!a_geometry || !a_property || !a_shader || a_shader->shaderType.get() != RE::BSShader::Type::Sky)
			return out;
		out.drawable = true;
		out.shader = a_shader;
		out.geometry = a_geometry;
		out.type = Field<std::uint32_t>(a_property, kSkyObjectType);
		std::memcpy(out.blendColor.data(), static_cast<const std::byte*>(static_cast<const void*>(a_property)) + kBlendColor, sizeof(out.blendColor));
		out.blendValue = Field<float>(a_property, kBlendValue);
		out.cloudLayer = Field<std::uint16_t>(a_property, kCloudLayer);
		out.twoSided = (Field<std::uint64_t>(a_property, 0x38) & 0x1000000000ull) != 0;
		const auto* alpha = Field<const std::byte*>(a_geometry, 0x120);
		out.alphaTest = alpha && ((Field<std::uint16_t>(alpha, 0x30) >> 9) & 1u);
		const void* base = Field<const void*>(a_property, kBaseTexture);
		const void* blend = Field<const void*>(a_property, kBlendTexture);
		// A layer only the new weather has holds the null texture as its base and fades in with its second one. The property's own flag for
		// that (+0xBE) is set by GetRenderPasses, which does not run for a sky drawn natively.
		out.fadeSecond = base == Global<const void*>(Address::kNullTexture);
		out.hasBase = base != nullptr;
		out.hasBlend = blend != nullptr;
		out.baseView.copy_from(ViewOf(base));
		out.blendView.copy_from(ViewOf(blend));
		std::memcpy(out.world.data(), static_cast<const std::byte*>(static_cast<const void*>(a_geometry)) + kWorld, sizeof(out.world));
		std::memcpy(out.previousWorld.data(), static_cast<const std::byte*>(static_cast<const void*>(a_geometry)) + kPreviousWorld, sizeof(out.previousWorld));
		out.triShape = a_geometry->GetType().get() == RE::BSGeometry::Type::kTriShape;
		if (out.triShape) {
			out.shape = reinterpret_cast<const Family::TriShape*>(a_geometry->GetGeometryRuntimeData().rendererData);
			out.triangles = static_cast<const RE::BSTriShape*>(a_geometry)->GetTrishapeRuntimeData().triangleCount;
		}
		return out;
	}

	namespace
	{
		/** @brief The pass the engine's sun query draw makes of a_geometry: its shader property (+0x128) with the sky shader. Reads the engine. */
		PassObject TakeSunPass(const RE::BSGeometry* a_geometry)
		{
			return TakePass(a_geometry, a_geometry ? Field<const RE::BSShaderProperty*>(a_geometry, 0x128) : nullptr, Global<const RE::BSShader*>(Address::kSkyShader));
		}

		/**
		 * @brief The modes at the cloud group, from those at its sky batch: FinishAccumulating sets write mode 11 between
		 * them, and a batch that drew anything ended with its last technique restored and alpha to coverage off.
		 */
		Modes CloudModes(Modes a_atBatch, bool a_batchDrew)
		{
			if (a_batchDrew) {
				a_atBatch.Restore();
				a_atBatch.alphaToCoverage = 0;
			}
			a_atBatch.write = 11;
			return a_atBatch;
		}
	}

	PassResult BuildSun(const PassObject& a_object, const BatchInputs& a_inputs, Draw& a_draw, Family::Owners& a_owners, std::string& a_why)
	{
		DCLF_ZONE("CS.DCLF.Sky.Native.BuildSun");
		const SkyGlobals* sky = TicketGlobals();
		if (!sky) {
			a_why = "the frame's ticket holds no sky";
			return PassResult::Failed;
		}
		Frame frame;
		if (!frame.Read(a_inputs, *sky, a_why))
			return PassResult::Failed;
		// SetupGeometry reads the eye from the current accumulator: the world camera's position, the frame camera's eye. The rest of the
		// draw is unjittered.
		const auto& camera = Snapshot::FrameCamera::Main().data;
		frame.eye = { camera.CameraPosAdjust.x, camera.CameraPosAdjust.y, camera.CameraPosAdjust.z };
		// RenderPassImmediately(pass, 2, no alpha test): SetupTechnique has no case for pass id 2, so it is raw technique 0 (SunOcclude).
		Modes modes = Modes::AtPoint();
		modes.alphaTest = false;
		modes.Setup(0);
		// SetupGeometry: the sun blends additively.
		modes.blend = 2;
		return BuildPass(frame, a_object, 0, modes, nullptr, a_draw, a_owners, a_why);
	}

	namespace
	{
		/** @brief A face's sky pass: what the engine's face cull would register for a sky object. */
		struct FacePass
		{
			const PassObject* object = nullptr;  // what the game half took
			std::uint32_t passId = 0;
			std::uint32_t sub = 0;  // the batch sub-group (FindTechniqueGroup), or the cloud list
			std::int32_t billboard = -1;              // the billboard node above it (RootObjects::billboards), or -1
			const RE::NiTransform* relative = nullptr;  // its transform relative to that node
		};

		/**
		 * @brief GetRenderPasses' pass id for a sky object type (AE 0x1414e6fd0). The sun glare's (0x5C006072) is outside the sky
		 * batch's range: Order leaves it out of the batch, and BuildGlare draws it at the post-resolve's end.
		 */
		std::uint32_t PassIdOf(const RE::BSShaderProperty* a_property, std::uint32_t a_type)
		{
			switch (a_type) {
			case 1:
				return kGlarePass;
			case 3:
				if (Field<float>(a_property, kBlendValue) <= 0.0f)
					return 0x5C000062;
				// CloudsFade when the base or the blend texture is the null texture, else CloudsLerp.
				return Field<const void*>(a_property, kBaseTexture) == Global<const void*>(Address::kNullTexture) ||
				               Field<const void*>(a_property, kBlendTexture) == Global<const void*>(Address::kNullTexture) ?
				           0x5C000064u :
				           0x5C000063u;
			case 5:
				return 0x5C000060;
			case 7:
				return 0x5C00005F;
			case 2:
			case 4:
				return 0x5C00005E;
			default:
				return 0x5C000061;
			}
		}

		bool IsCloudPass(std::uint32_t a_passId)
		{
			const auto technique = TechniqueOf(a_passId);
			return technique >= 4 && technique <= 6;
		}

		/** @brief FindTechniqueGroup's sub-group (SE 0x141308bb0): 4 for property flag bit 54, else two-sided (bit 36) and alpha test. */
		std::uint32_t SubGroupOf(const RE::BSGeometry* a_geometry, const RE::BSShaderProperty* a_property)
		{
			const auto flags = Field<std::uint64_t>(a_property, 0x38);
			if (flags & (1ull << 54))
				return 4;
			const auto* alpha = Field<const std::byte*>(a_geometry, 0x120);
			const std::uint32_t alphaTest = alpha ? (Field<std::uint16_t>(alpha, 0x30) >> 9) & 1u : 0u;
			return static_cast<std::uint32_t>((flags >> 35) & 2u) | alphaTest;
		}

		/** @brief Whether a bound lies wholly outside a plane of the set (NiCullingProcess's test: n.c - d < -r). */
		bool Outside(const RE::NiBound& a_bound, const ShadowCameras::Planes& a_planes)
		{
			for (std::uint32_t p = 0; p < 6; ++p) {
				if (!(a_planes.mask & (1u << p)))
					continue;
				const auto& plane = a_planes.plane[p];
				const float distance = plane[0] * a_bound.center.x + plane[1] * a_bound.center.y + plane[2] * a_bound.center.z - plane[3];
				if (distance < -a_bound.radius)
					return true;
			}
			return false;
		}

		/**
		 * @brief An NiBillboardNode above sky objects, as the game half took it: its world before the turn (0x140d3e650 rebuilds it from
		 * the parent's world and its local) and its face mode. The engine turns it to the camera in the cull (NiBillboardNode::OnVisible),
		 * which native does not run, so native's draws turn its leaves to their view's camera (Turn).
		 */
		struct Billboard
		{
			RE::NiTransform base;
			std::uint32_t mode = 0;
		};

		using PlacementRows::Viewer;

		/** @brief A leaf's world below a billboard turned to a_camera: the turned node times the leaf's transform relative to it. */
		RE::NiTransform TurnedWorld(const Billboard& a_node, const RE::NiTransform& a_relative, const Viewer& a_camera)
		{
			RE::NiTransform node = a_node.base;
			node.rotate = PlacementRows::TurnedRotation(a_node.base.rotate, a_node.base.translate, a_node.mode, a_camera);
			return node * a_relative;
		}

		/**
		 * @brief a_object with its world turned to a_camera when it hangs below a billboard (a_billboard), as the engine's cull would have
		 * left it. Its previous world is the same turn: no motion of its own, as DCLF's billboards. a_out holds the copy.
		 */
		const PassObject& Turned(const PassObject& a_object, const Billboard* a_billboard, const RE::NiTransform& a_relative, const Viewer& a_camera, PassObject& a_out)
		{
			if (!a_billboard)
				return a_object;
			a_out = a_object;
			const auto world = TurnedWorld(*a_billboard, a_relative, a_camera);
			static_assert(sizeof(RE::NiTransform) == sizeof(a_out.world));
			std::memcpy(a_out.world.data(), &world, sizeof(world));
			a_out.previousWorld = a_out.world;
			return a_out;
		}

		namespace Scenes = ::DCLF::Features::MenuViews::Scenes;

		/**
		 * @brief A sky-object effect (a BSEffectShaderProperty with flag bit 45) as the game half took it: what its Effect draw reads
		 * (EffectFactsOf), its buffers and the states its setup takes from the property and the alpha property. Not drawable, with
		 * why, when the draw cannot be computed.
		 */
		struct SkyEffect
		{
			bool drawable = false;
			std::string why;
			Scenes::Native::EffectFacts facts;
			// Held, since the draw reads the buffers and the material's textures after the capture.
			RE::NiPointer<RE::BSGeometry> geometry;
			RE::NiPointer<RE::BSShaderProperty> property;
			const Family::TriShape* shape = nullptr;
			std::uint32_t triangles = 0;
			float radius = 0.0f;  // the world bound's
			bool twoSided = false, depthTest = false, depthWrite = false;
			bool blending = false, alphaTest = false;
			std::uint32_t blendMode = 0;  // the alpha property's pair (AlphaBlendModeOf), 0 for a pair the setup leaves as it finds it
			bool sourceAlpha = false;     // Linear Lighting decodes its source alpha (LinearLighting::DecodesSourceAlpha)
			bool aurora = false;          // under the sky's aurora root: CS's IsAurora bit (State::UpdateEffectShaderPermutation)
		};

		/** @brief Takes a sky-object effect from a geometry under the sky root. Reads the engine. */
		std::shared_ptr<const SkyEffect> TakeEffect(RE::BSGeometry& a_geometry, RE::BSShaderProperty& a_property)
		{
			using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
			auto out = std::make_shared<SkyEffect>();
			if (!netimmerse_cast<RE::BSEffectShaderProperty*>(&a_property)) {
				out->why = "a shader other than the sky's or the Effect shader";
				return out;
			}
			if (a_geometry.GetType().get() != RE::BSGeometry::Type::kTriShape) {
				out->why = "not a BSTriShape";
				return out;
			}
			if (!Scenes::Native::EffectFactsOf(a_geometry, true, out->facts, out->why))
				return out;
			out->drawable = true;
			out->geometry.reset(&a_geometry);
			out->property.reset(&a_property);
			out->shape = reinterpret_cast<const Family::TriShape*>(a_geometry.GetGeometryRuntimeData().rendererData);
			out->triangles = static_cast<const RE::BSTriShape&>(a_geometry).GetTrishapeRuntimeData().triangleCount;
			out->radius = a_geometry.worldBound.radius;
			out->twoSided = a_property.flags.any(Flag::kTwoSided);
			out->depthTest = a_property.flags.any(Flag::kZBufferTest);
			out->depthWrite = a_property.flags.any(Flag::kZBufferWrite);
			if (const auto* alpha = a_geometry.GetGeometryRuntimeData().alphaProperty.get()) {
				out->blending = alpha->GetAlphaBlending();
				out->alphaTest = alpha->GetAlphaTesting();
				out->blendMode = AlphaBlendModeOf(alpha->alphaFlags);
				out->sourceAlpha = ::LinearLighting::DecodesSourceAlpha(a_property.flags.underlying(), alpha->alphaFlags);
			}
			// The weather's aurora model: Procedural Aurora hides it and Effects11 grades it through this bit.
			if (const auto* sky = CS_ENGINE_READ(Sky, CapturePoint, globals::game::sky); sky && sky->auroraRoot)
				for (const RE::NiAVObject* node = &a_geometry; node && !out->aurora; node = node->parent)
					out->aurora = node == sky->auroraRoot.get();
			return out;
		}

		/** @brief One object under the sky root as the game half took it, in the cull's pre-order. Hidden objects are left out with their subtrees. */
		struct RootObject
		{
			enum class Kind : std::uint8_t
			{
				Node,    // its children follow, up to end
				Pass,    // a sky object with a pass
				Effect,  // a geometry with another shader (a sky-object effect)
				None     // a geometry with no property or no pass
			};
			Kind kind = Kind::None;
			bool always = false;  // kAlwaysDraw: skips its own bound test
			std::uint32_t end = 0;  // the index past its subtree
			RE::NiBound bound;
			// Pass: held, since the draw is built after the capture.
			RE::NiPointer<RE::BSGeometry> geometry;
			RE::NiPointer<RE::BSShaderProperty> property;
			PassObject pass;  // Pass: what the draw reads
			std::uint32_t passId = 0;
			std::uint32_t sub = 0;
			std::string name;  // Effect: the geometry's name, for the refusal
			std::shared_ptr<const SkyEffect> effect;  // Effect: what its draw reads
			// Pass: the billboard node above it (RootObjects::billboards), or -1, and its transform relative to that node.
			std::int32_t billboard = -1;
			RE::NiTransform relative;
		};

		/** @brief The sky root's objects, the sun's query pass and the sky globals, taken once per game update (TicketPart::SkyRoot). */
		struct RootObjects
		{
			bool shown = false;  // the sky has a root and it is not hidden: it is objects' first entry
			std::vector<RootObject> objects;
			std::vector<Billboard> billboards;
			SkyGlobals globals;
			const RE::BSShader* effectShader = nullptr;  // the engine's BSEffectShader, the effects' pass shader
			PassObject sun;  // the sun's query geometry, not drawable without one
			// The billboard node above the sun's query geometry, or -1, and the geometry's transform relative to it.
			std::int32_t sunBillboard = -1;
			RE::NiTransform sunRelative;

			const Billboard* BillboardAt(std::int32_t a_index) const
			{
				return a_index >= 0 && a_index < static_cast<std::int32_t>(billboards.size()) ? &billboards[a_index] : nullptr;
			}
		};

		/** @brief The billboard node nearest above a_object, or null, with a_object's transform relative to it. Reads the engine. */
		const RE::NiNode* BillboardAbove(const RE::NiAVObject* a_object, RE::NiTransform& a_relative)
		{
			if (!a_object)
				return nullptr;
			a_relative = a_object->local;
			for (const RE::NiNode* node = a_object->parent; node; node = node->parent) {
				if (netimmerse_cast<RE::NiBillboardNode*>(const_cast<RE::NiNode*>(node)))
					return node;
				a_relative = node->local * a_relative;
			}
			return nullptr;
		}

		/** @brief A billboard node's base and face mode (0x140d3e650: the parent's world times its local, before the turn). */
		Billboard TakeBillboard(const RE::NiNode& a_node)
		{
			return { a_node.parent ? a_node.parent->world * a_node.local : a_node.local, PlacementRows::BillboardFaceMode(&a_node) };
		}

		const RootObjects* TicketRoot()
		{
			return static_cast<const RootObjects*>(TicketPartOf(TicketPart::SkyRoot));
		}

		/**
		* @brief The ticket's sky globals with the cloud layers' texture offsets at the render's game time (PresentationClock::AtGameTime):
		* the clouds scroll every render between the tickets' offsets, never past the newest. Render owner (the sky's draws are built
		* there); made once a render.
		*/
		const SkyGlobals* TicketGlobals()
		{
			const auto* root = TicketRoot();
			if (!root)
				return nullptr;
			struct Presenting
			{
				std::array<Snapshot::Presented<float, Snapshot::WrappedTraits>, 2 * kCloudLayers> offsets;
				SkyGlobals globals;
				const RootObjects* root = nullptr;
				std::uint64_t snapshot = 0;
				double gameTime = -1.0;
			};
			static Presenting presenting;
			const auto& frame = Snapshot::PresentationClock::Current();
			if (presenting.root != root || presenting.snapshot != frame.snapshot || presenting.gameTime != frame.gameTime) {
				presenting.root = root;
				presenting.snapshot = frame.snapshot;
				presenting.gameTime = frame.gameTime;
				presenting.globals = root->globals;
				for (std::size_t i = 0; i < presenting.offsets.size(); ++i)
					presenting.globals.cloudOffsets[i] = Snapshot::PresentationClock::AtGameTime(presenting.offsets[i], root->globals.gameTime, root->globals.cloudOffsets[i]);
			}
			return &presenting.globals;
		}

		/**
		 * @brief Takes a_object's subtree into a_out in pre-order. a_billboard is the billboard node above it (RootObjects::billboards) or
		 * -1, and a_relative its transform relative to that node.
		 */
		void Flatten(RE::NiAVObject* a_object, RootObjects& a_out, std::int32_t a_billboard, const RE::NiTransform& a_relative)
		{
			if (!a_object)
				return;
			const auto flags = a_object->GetFlags();
			if (flags.all(RE::NiAVObject::Flag::kHidden))
				return;
			auto& objects = a_out.objects;
			const auto index = objects.size();
			{
				auto& entry = objects.emplace_back();
				entry.always = flags.all(RE::NiAVObject::Flag::kAlwaysDraw);
				entry.bound = a_object->worldBound;
			}
			if (auto* node = a_object->AsNode()) {
				objects[index].kind = RootObject::Kind::Node;
				// A billboard node's children are relative to it; below another node they add its local.
				std::int32_t billboard = a_billboard;
				RE::NiTransform relative = a_relative;
				if (netimmerse_cast<RE::NiBillboardNode*>(node)) {
					billboard = static_cast<std::int32_t>(a_out.billboards.size());
					a_out.billboards.push_back(TakeBillboard(*node));
					relative = RE::NiTransform();
				}
				for (auto& child : node->GetChildren())
					if (child)
						Flatten(child.get(), a_out, billboard, billboard >= 0 ? relative * child->local : relative);
				objects[index].end = static_cast<std::uint32_t>(objects.size());
				return;
			}
			auto& entry = objects[index];
			entry.billboard = a_billboard;
			entry.relative = a_relative;
			entry.end = static_cast<std::uint32_t>(index + 1);
			auto* geometry = a_object->AsGeometry();
			auto* property = geometry ? geometry->GetGeometryRuntimeData().shaderProperty.get() : nullptr;
			if (!property)
				return;
			// Physical Sky's storm replacement keeps the geometry it replaces out of the engine's culls (its AppendVirtual and
			// GetRenderPasses hooks), so none of its passes register.
			if (globals::features::physicalSky.IsReplacedSkyGeometry(geometry))
				return;
			if (!netimmerse_cast<RE::BSSkyShaderProperty*>(property)) {
				entry.kind = RootObject::Kind::Effect;
				entry.name = geometry->name.c_str();
				entry.effect = TakeEffect(*geometry, *property);
				return;
			}
			const auto passId = PassIdOf(property, Field<std::uint32_t>(property, kSkyObjectType));
			if (!passId)
				return;
			entry.kind = RootObject::Kind::Pass;
			entry.geometry.reset(geometry);
			entry.property.reset(property);
			entry.pass = TakePass(geometry, property, Global<const RE::BSShader*>(Address::kSkyShader));
			entry.passId = passId;
			entry.sub = IsCloudPass(passId) ? 0u : SubGroupOf(geometry, property);
		}

		/**
		 * @brief The game half's capture (TicketPart::SkyRoot): the sky root flattened, with each object's bound and pass.
		 */
		std::shared_ptr<const void> CaptureRootObjects()
		{
			auto out = std::make_shared<RootObjects>();
			out->globals = SkyGlobals::Take();
			out->effectShader = Global<const RE::BSShader*>(Effects::Address::kEffectShader);
			if (const auto& building = Snapshot::Building())
				out->globals.gameTime = building->gameTime;
			out->sun = TakeSunPass(SunQueryGeometryNow());
			if (const auto* node = BillboardAbove(SunQueryGeometryNow(), out->sunRelative)) {
				out->sunBillboard = static_cast<std::int32_t>(out->billboards.size());
				out->billboards.push_back(TakeBillboard(*node));
			}
			auto* sky = CS_ENGINE_READ(Sky, CapturePoint, globals::game::sky);
			if (!sky || !sky->root)
				return out;
			CS_ENGINE_READ_MARK(Scene, CapturePoint);
			Flatten(sky->root.get(), *out, -1, RE::NiTransform());
			out->shown = !out->objects.empty();
			// The sun glare's node is not under the sky root (Main::RenderFirstPersonView culls it on its own): its subtree follows the
			// root's, where no root cull visits it. Hidden while Sun::Update hides it, as the root's hidden objects.
			if (auto* sun = sky->sun; sun && sun->sunGlareNode)
				Flatten(sun->sunGlareNode.get(), *out, -1, RE::NiTransform());
			return out;
		}

		/** @brief What the cull of the sky root registers for a face or the main camera, in registration order. */
		struct FaceCull
		{
			const ShadowCameras::Planes* planes = nullptr;
			const std::vector<RootObject>* objects = nullptr;
			std::vector<FacePass> passes;
			// The sky-object effects in view, in registration order.
			std::vector<const RootObject*> effects;
			// The main camera's cull registers every sky object that is not hidden, whatever its bound (parity: the engine's main
			// accumulator held exactly these). A face tests each object's bound.
			bool noBounds = false;

			/** @brief An always-drawn object skips its own bound test; its children test theirs (as the engine's cull does). */
			void Visit(std::uint32_t a_index, bool a_always)
			{
				if (a_index >= objects->size())
					return;
				const auto& object = (*objects)[a_index];
				const bool always = a_always || object.always;
				if (!always && !noBounds && Outside(object.bound, *planes))
					return;
				switch (object.kind) {
				case RootObject::Kind::Node:
					for (auto child = a_index + 1; child < object.end; child = (*objects)[child].end)
						Visit(child, false);
					break;
				case RootObject::Kind::Effect:
					effects.push_back(&object);
					break;
				case RootObject::Kind::Pass:
					passes.push_back({ &object.pass, object.passId, object.sub, object.billboard, &object.relative });
					break;
				case RootObject::Kind::None:
					break;
				}
			}
		};

		/** @brief The face's draw order: the batch by technique, sub-group and newest first (push-front), then the clouds as registered. */
		void Order(const std::vector<FacePass>& a_registered, std::vector<FacePass>& a_batch, std::vector<FacePass>& a_clouds)
		{
			a_batch.clear();
			a_clouds.clear();
			for (const auto& pass : a_registered)
				if (IsCloudPass(pass.passId))
					a_clouds.push_back(pass);
			for (std::uint32_t passId = kFirstPass; passId <= kLastPass; ++passId) {
				if (IsCloudPass(passId))
					continue;
				for (std::uint32_t sub = 0; sub < 5; ++sub)
					for (auto it = a_registered.rbegin(); it != a_registered.rend(); ++it)
						if (it->passId == passId && it->sub == sub)
							a_batch.push_back(*it);
			}
		}

		/**
		 * @brief What a root pass's draw reads: the game half's values. A leaf below a billboard is turned to the view's camera, as the
		 * engine's cull of the view would turn it (a_turned holds the copy).
		 */
		const PassObject& ObjectOf(const FacePass& a_pass, const Viewer& a_camera, PassObject& a_turned)
		{
			const auto* root = TicketRoot();
			const auto* billboard = root && a_pass.relative ? root->BillboardAt(a_pass.billboard) : nullptr;
			return Turned(*a_pass.object, billboard, billboard ? *a_pass.relative : RE::NiTransform(), a_camera, a_turned);
		}

		/**
		 * @brief The passes the engine's cull of the sky root would register, in the engine's draw order: the sky batch by technique,
		 * sub-group and newest first, then geometry group 13: the sky-object effects (accumulation hint 0x12, each put at the group's
		 * head, so newest first), then the cloud layers (hint 0x11, appended) in registration order. No passes while the sky has no root
		 * or hides it, as in an interior: the engine's cull then registers none. False, with a_why, without the ticket's part.
		 */
		bool RootPasses(const RE::NiFrustum& a_frustum, const RE::NiTransform& a_world, bool a_face, std::vector<FacePass>& a_batch,
			std::vector<const RootObject*>& a_effects, std::vector<FacePass>& a_clouds, std::string& a_why)
		{
			DCLF_ZONE("CS.DCLF.Sky.Native.RootPasses");
			// The game half took the sky root into the frame ticket.
			const auto* root = TicketRoot();
			if (!root) {
				a_why = "the frame's ticket holds no sky root";
				return false;
			}
			a_batch.clear();
			a_effects.clear();
			a_clouds.clear();
			if (!root->shown)
				return true;
			ShadowCameras::Planes planes;
			ShadowCameras::FrustumPlanes(a_frustum, a_world, planes);
			// Render thread: the registration list is kept between calls.
			static FaceCull cull;
			cull.planes = &planes;
			cull.objects = &root->objects;
			cull.passes.clear();
			cull.effects.clear();
			cull.noBounds = !a_face;
			// TESWaterReflections::Update holds the sky root always drawn while it renders the faces (AE 0x140520570).
			cull.Visit(0, a_face);
			a_effects.assign(cull.effects.rbegin(), cull.effects.rend());
			Order(cull.passes, a_batch, a_clouds);
			return true;
		}
	}

	namespace
	{
		static_assert(sizeof(Scenes::EffectSceneConstants) == kEffectFrameAt, "a sky effect's FrameBuffer rows follow its constants");

		/** @brief A sky-object effect that cannot be drawn, each reason logged once. */
		Family::RefusalLog& EffectRefusals()
		{
			static Family::RefusalLog log("[DCLF] sky: a sky-object effect is not drawn");
			return log;
		}

		/**
		 * @brief A sky-object effect's draw, as RenderPassImmediately in group 13's pass list draws it: BSEffectShader's Setup functions
		 * (Scenes::Native::ComputeEffect) with the shadow state a_modes, which the caller has updated for the pass. The draw is placed as the
		 * sky objects are (BuildPass): around the drawn eye in the main view, below a billboard turned to a_camera.
		 */
		PassResult BuildEffect(const Frame& a_frame, const RootObject& a_object, const Modes& a_modes, const Viewer& a_camera, Draw& a_draw,
			Family::Owners& a_owners, std::string& a_why)
		{
			namespace EF = Effects::EffectFlag;
			const auto& effect = *a_object.effect;
			const auto* root = TicketRoot();
			const auto* shader = root ? root->effectShader : nullptr;
			if (!shader) {
				a_why = "the engine has no Effect shader";
				return PassResult::Failed;
			}
			const auto& inputs = a_frame.inputs;
			const bool main = inputs.view == View::Main;
			Scenes::Native::EffectFacts facts = effect.facts;
			// The main view's sky is drawn inside CS's deferred pass, which gives the pixel stage its Deferred form (State::ModifyShaderLookup).
			if (main)
				facts.pixel |= EF::Deferred;
			if (const auto* billboard = root->BillboardAt(a_object.billboard)) {
				facts.world = TurnedWorld(*billboard, a_object.relative, a_camera);
				facts.previousWorld = facts.world;
			} else if (a_frame.anchored) {
				// As BuildPass: the object's place relative to the snapshot's camera, around this render's eye and the previous one.
				const auto rel = facts.world.translate - a_frame.snapshotEye;
				facts.world.translate = a_frame.posAdjust + rel;
				facts.previousWorld.translate = a_frame.previousPosAdjust + rel;
			}
			Scenes::Native::Inputs in;
			in.eye = a_frame.posAdjust;
			in.previousEye = a_frame.previousPosAdjust;
			in.havePrevious = true;
			const auto& frameGlobals = FrameGlobals::Current();
			in.technique = frameGlobals.technique;
			in.material = frameGlobals.material;
			in.camera.frustum = a_frame.frustum;
			Scenes::Native::EffectResult result;
			if (!Scenes::Native::ComputeEffect(in, facts, result, a_why)) {
				// The shader cache compiles a missing stage on request: a later batch draws it.
				if (!a_why.starts_with("no shader"))
					return PassResult::Failed;
				a_why = std::format("{}: {}", Family::kProgramBuilding, a_why);
				return PassResult::LeftOut;
			}

			// The program: the Effect build's descriptor with the vertex stage's Skinned and SkyObject bits, both stages' defines.
			a_draw.key.descriptor = result.pixel | (result.vertex & (EF::Skinned | EF::SkyObject));
			a_draw.key.defineStage = Family::DefineStage::Pixel;
			a_draw.stencilRef = a_frame.stencilRef;
			auto* depthStencil = Pipeline::EngineDepthStencilState(a_modes.depth, a_modes.stencil);
			auto* blend = Pipeline::EngineBlendState(a_modes.blend, a_modes.alphaToCoverage, a_modes.write, a_modes.blendExtra);
			auto* raster = Pipeline::EngineRasterState(a_modes.fill, a_modes.cull, a_modes.depthBias, a_modes.scissor);
			if (!depthStencil || !Family::DescribeStates(a_draw.key, blend, depthStencil, raster)) {
				a_why = "a state with no description";
				return PassResult::Failed;
			}
			if (main)
				std::copy(inputs.colourFormats.begin(), inputs.colourFormats.end(), a_draw.key.colourFormats.begin());
			else
				a_draw.key.colourFormats[0] = inputs.colourFormats[0];
			a_draw.key.depthFormat = inputs.depthFormat;
			bool building = false;
			a_draw.program = SkyDraws::EffectProgram(a_draw.key, *shader, &building);
			if (!a_draw.program) {
				a_why = building ? Family::kProgramBuilding : "its program cannot be built";
				return building ? PassResult::LeftOut : PassResult::Failed;
			}

			auto c = result.constants;
			const auto* vs = globals::shaderCache->GetVertexShader(*shader, result.vertex);
			if (!vs) {
				a_why = "no shader for its vertex descriptor";
				return PassResult::LeftOut;
			}
			Family::Geometry latched;
			std::string detail;
			if (const auto latchResult = Family::LatchGeometry(effect.shape, 0, effect.triangles, vs->vertexDesc, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST, latched, a_owners, &detail);
				latchResult != Family::GeometryResult::Ok) {
				a_why = std::format("geometry: {} {}", Family::ReasonOf(latchResult), detail);
				return PassResult::Failed;
			}
			c.vertexRef = latched.vertexRef;
			c.indexRef = latched.indexRef;
			c.vertexLayout[0] = static_cast<std::uint32_t>(latched.layout);
			c.vertexLayout[1] = static_cast<std::uint32_t>(latched.layout >> 32);
			c.vertexStride = latched.stride;
			c.firstIndex = latched.firstIndex;
			a_draw.indexCount = latched.indexCount;

			// CS's permutation block as its hooks set it inside the world's render, with Linear Lighting's source alpha bit (its SetupGeometry
			// hook), the aurora bit and a face's reflection bit.
			using Extra = State::ExtraShaderDescriptors;
			auto& linear = globals::features::linearLighting;
			const bool linearOn = linear.loaded && linear.IsLinearLightingActive();
			c.alphaTestRef = a_modes.alphaTest ? a_frame.alphaRef : 0.0f;
			c.descriptors[0] = result.vertex;
			c.descriptors[1] = result.rawPixel & ~result.pixel;
			c.descriptors[2] = (a_frame.state->permutationData.ExtraShaderDescriptor &
								   ~(static_cast<std::uint32_t>(Extra::SourceAlphaBlend) | static_cast<std::uint32_t>(Extra::ProjectedTextureIsSRGB) |
									   static_cast<std::uint32_t>(Extra::IsAurora))) |
			                   (linearOn && effect.sourceAlpha ? static_cast<std::uint32_t>(Extra::SourceAlphaBlend) : 0u) |
			                   (effect.aurora ? static_cast<std::uint32_t>(Extra::IsAurora) : 0u) | a_frame.reflection;
			c.descriptors[3] = a_frame.state->permutationData.ExtraFeatureDescriptor;
			c.effectRadius = effect.radius;
			c.baseTextureIsWorking = 0;
			c.renderToUI = 0;

			// The material's textures and samplers. A slot the record leaves unwritten reads the null view.
			auto null = GpuTextures::Get().NullOf(GpuTextures::ViewKind::Texture2D);
			if (null.index == GpuTextures::kInvalid) {
				a_why = "no null view";
				return PassResult::Failed;
			}
			c.nullTexture = null.index;
			if (null.owner)
				a_owners.push_back(std::move(null.owner));
			for (std::uint32_t t = 0; t < Scenes::kEffectSlots; ++t) {
				const bool written = t < Scenes::kEffectSlotsRead && ((result.record.textureWritten >> t) & 1);
				auto* view = written ? Unwrap(result.record.textures[t]) : nullptr;
				Util::Outcome failure;
				const auto slot = Family::SlotTexture(view, GpuTextures::ViewKind::Texture2D, GpuTextures::Tag(GpuTextures::Source::FrameSlot, t), c.textures[t], a_owners, &failure);
				if (slot == Family::SlotResult::Published) {
					// A target a graph pass writes, such as the depth copy a soft effect samples, is read by its published id.
					const auto id = PublishedResources::ExportedId(view);
					if (SkyDraws::ReadPublished(inputs.view, id, c.textures[t]) != Family::InputResult::Graph) {
						a_why = std::format("t{} holds '{}', which its client cannot read", t, id);
						return PassResult::Failed;
					}
				} else if (slot != Family::SlotResult::Ok) {
					a_why = std::format("t{}: {}", t, GpuTextures::DescribeFailure(view, t, failure));
					const bool streaming = failure.Waits();
					return streaming ? PassResult::LeftOut : PassResult::Failed;
				}
				const std::uint32_t filter = result.record.filterModes[t] == kUnwrittenFilterMode ? 0u : result.record.filterModes[t];
				c.samplers[t] = Family::SlotSampler(written ? result.record.addressModes[t] : 0u, written ? filter : 0u, a_owners);
				if (c.samplers[t] == GpuTextures::kInvalid) {
					a_why = "a sampler with no graph sampler";
					return PassResult::Failed;
				}
			}

			// FrameBuffer (b12): the frame camera's block in the main view, the face camera's rows in a face.
			float frame[Scenes::kFrameRows][4];
			if (a_frame.face)
				Scenes::Native::CameraFrameRows(a_frame.face->view, a_frame.face->proj, a_frame.face->viewProj, a_frame.face->eye, frame);
			else {
				static_assert(sizeof(globals::FrameBuffer) == Scenes::kFrameBytes, "the per-frame block is 45 rows");
				std::memcpy(frame, &Snapshot::FrameCamera::Main().data, Scenes::kFrameBytes);
			}
			a_draw.effect.resize(kEffectFrameAt + Scenes::kFrameBytes);
			std::memcpy(a_draw.effect.data(), &c, sizeof(c));
			std::memcpy(a_draw.effect.data() + kEffectFrameAt, frame, Scenes::kFrameBytes);
			a_draw.viewport = a_frame.viewport;
			return PassResult::Drawn;
		}

		/**
		 * @brief The shadow state for a sky-object effect's pass in group 13's pass list, from the state the list's last pass left: the
		 * list's cull mode for the pass (kept by a face's render flags 0x108) and its alpha test (RenderPersistentPassList, AE 0x1414f19d0),
		 * then BSEffectShader::SetupGeometry's (AE 0x1414eab10): the depth mode of the depth flags, the sky object's depth bias mode 2, and
		 * the alpha property's blend (FUN_14150bc80).
		 */
		void EffectModes(const SkyEffect& a_effect, bool a_face, Modes& a_modes)
		{
			if (!a_face)
				a_modes.cull = a_effect.twoSided ? 0u : 1u;
			a_modes.alphaTest = a_effect.alphaTest;
			if (!a_effect.depthTest)
				a_modes.depth = 0;
			else if (!a_effect.depthWrite)
				a_modes.depth = 1;
			else if (a_effect.blending)
				a_modes.depth = 3;
			a_modes.depthBias = 2;
			// Below full property alpha an unblended pass blends by alpha. A pair the setup does not know leaves the mode as it is.
			if (a_effect.blending) {
				if (a_effect.blendMode)
					a_modes.blend = a_effect.blendMode;
			} else
				a_modes.blend = a_effect.facts.alpha < 1.0f ? 1u : 0u;
		}

		/**
		 * @brief The draws of the sky root's passes in draw order: the batch as RenderBatches walks the engine's registrations, then
		 * geometry group 13 as RenderPersistentPassList walks it: the sky-object effects, then the cloud layers, starting from
		 * a_groupModes. A face's render flags (0x108) keep the cull mode.
		 */
		bool DrawRootPasses(const Frame& a_frame, const std::vector<FacePass>& a_batch, const std::vector<const RootObject*>& a_effects,
			const std::vector<FacePass>& a_clouds, View a_view, Modes a_modes, Modes a_groupModes, const Viewer& a_camera, std::vector<Draw>& a_draws,
			Family::Owners& a_owners, std::string& a_why)
		{
			PassObject turned;
			a_draws.reserve(a_batch.size() + a_effects.size() + a_clouds.size());
			a_owners.reserve(a_owners.size() + 8 * (a_batch.size() + a_effects.size() + a_clouds.size()));
			Modes modes = a_modes;
			std::uint32_t current = UINT32_MAX;
			for (const auto& facePass : a_batch) {
				if (a_view != View::Face)
					modes.cull = (facePass.sub == 2 || facePass.sub == 3) ? 0u : 1u;
				modes.alphaTest = facePass.sub == 1 || facePass.sub == 3 || facePass.sub == 4;
				modes.alphaToCoverage = 0;
				const std::uint32_t technique = TechniqueOf(facePass.passId);
				if (technique != current) {
					if (current != UINT32_MAX)
						modes.Restore();
					modes.Setup(technique);
					current = technique;
				}
				const auto& object = ObjectOf(facePass, a_camera, turned);
				// SetupGeometry: the sun and the moons blend additively.
				if (object.type == 0 || object.type == 6)
					modes.blend = 2;
				if (!Take(BuildPass(a_frame, object, technique, modes, nullptr, a_draws.emplace_back(), a_owners, a_why), a_draws, a_view, technique, a_why))
					return false;
			}
			// The effects' states carry from pass to pass. The clouds' techniques set every state the effects change.
			modes = a_groupModes;
			for (const auto* object : a_effects) {
				if (!object->effect || !object->effect->drawable) {
					EffectRefusals().Report(object->name, object->effect ? object->effect->why : std::string());
					continue;
				}
				EffectModes(*object->effect, a_view == View::Face, modes);
				// A refused effect leaves the rest of the sky drawn. One left out says why the batch lacks it, as Take does.
				std::string why;
				const auto result = BuildEffect(a_frame, *object, modes, a_camera, a_draws.emplace_back(), a_owners, why);
				if (result == PassResult::LeftOut) {
					a_draws.pop_back();
					LeftOut().Report(std::format("a {} sky-object effect", a_view == View::Main ? "main" : "face"), why);
					a_why = std::move(why);
				} else if (result == PassResult::Failed) {
					a_draws.pop_back();
					EffectRefusals().Report(object->name, why);
				} else {
					// One line per view the first time a sky-object effect draws, so a run's log shows the path is in use.
					static std::atomic<bool> loggedMain{ false }, loggedFace{ false };
					auto& logged = a_view == View::Main ? loggedMain : loggedFace;
					if (!logged.exchange(true, std::memory_order_relaxed))
						logger::info("[DCLF] sky: draws sky-object effects in the {} ({} first)", a_view == View::Main ? "main view" : "reflection faces",
							object->name);
				}
			}
			modes = a_groupModes;
			current = UINT32_MAX;
			std::int32_t lastLayer = -1;
			for (const auto& facePass : a_clouds) {
				const auto& object = ObjectOf(facePass, a_camera, turned);
				if (a_view != View::Face)
					modes.cull = object.twoSided ? 0u : 1u;
				modes.alphaTest = object.alphaTest;
				const std::uint32_t technique = TechniqueOf(facePass.passId);
				if (technique != current) {
					if (current != UINT32_MAX)
						modes.Restore();
					modes.Setup(technique);
					current = technique;
				}
				if (!Take(BuildPass(a_frame, object, technique, modes, &lastLayer, a_draws.emplace_back(), a_owners, a_why), a_draws, a_view, technique, a_why))
					return false;
			}
			return true;
		}

		/** @brief The render frame's main camera (late look's turn of the snapshot's) as a world transform and frustum. False when it has none. */
		bool MainCamera(RE::NiTransform& a_world, RE::NiFrustum& a_frustum, RE::NiPoint3& a_eye)
		{
			const auto& view = Snapshot::FrameCamera::View();
			if (!view.valid)
				return false;
			a_world.rotate = view.rotation;
			a_world.translate = view.position;
			a_world.scale = 1.0f;
			a_frustum = view.frustum;
			a_eye = view.position;
			return true;
		}
	}

	const PassObject* TicketSunPass(const Snapshot::EngineRef& a_geometry)
	{
		const auto* root = TicketRoot();
		if (!root || !root->sun.drawable || !a_geometry.Names(root->sun.geometry))
			return nullptr;
		// The query geometry hangs below the sun's billboard: turned to the frame's camera, as the world's cull turned it in the engine.
		const auto* billboard = root->BillboardAt(root->sunBillboard);
		const auto& view = Snapshot::FrameCamera::View();
		if (!billboard || !view.valid)
			return &root->sun;
		// Render thread: the turned copy lives until the next call.
		static PassObject turned;
		return &Turned(root->sun, billboard, root->sunRelative, Viewer::Of(view.rotation, view.position), turned);
	}

	void RegisterRootCapture()
	{
		RegisterTicketPart(TicketPart::SkyRoot, &CaptureRootObjects);
	}

	bool BuildMain(const BatchInputs& a_inputs, std::vector<Draw>& a_draws, Family::Owners& a_owners, std::string& a_why)
	{
		DCLF_ZONE("CS.DCLF.Sky.Native.BuildMain");
		a_draws.clear();
		RE::NiTransform world;
		RE::NiFrustum frustum;
		RE::NiPoint3 eye;
		if (!MainCamera(world, frustum, eye)) {
			a_why = "the adopted snapshot has no main camera";
			return false;
		}
		// Render thread: the lists are kept between frames.
		static std::vector<FacePass> batch, clouds;
		static std::vector<const RootObject*> effects;
		if (!RootPasses(frustum, world, false, batch, effects, clouds, a_why))
			return false;
		if (batch.empty() && effects.empty() && clouds.empty())
			return true;
		Frame frame;
		if (!frame.Read(a_inputs, *TicketGlobals(), a_why))
			return false;
		frame.eye = eye;
		const Modes atBatch = Modes::AtPoint();
		return DrawRootPasses(frame, batch, effects, clouds, View::Main, atBatch, CloudModes(atBatch, !batch.empty()), Viewer::Of(world.rotate, eye),
			a_draws, a_owners, a_why);
	}

	bool BuildFace(const FaceView& a_view, const BatchInputs& a_inputs, std::vector<Draw>& a_draws, Family::Owners& a_owners, std::string& a_why)
	{
		DCLF_ZONE("CS.DCLF.Sky.Native.BuildFace");
		a_draws.clear();
		// Render thread: the lists are kept between faces.
		static std::vector<FacePass> batch, clouds;
		static std::vector<const RootObject*> effects;
		if (!RootPasses(a_view.frustum, a_view.world, true, batch, effects, clouds, a_why))
			return false;
		if (batch.empty() && effects.empty() && clouds.empty())
			return true;
		Frame frame;
		if (!frame.ReadFace(a_view, a_inputs, *TicketGlobals(), a_why))
			return false;
		return DrawRootPasses(frame, batch, effects, clouds, View::Face, Modes::FaceBatch(), Modes::FaceClouds(), Viewer::Of(a_view.world.rotate, a_view.eye),
			a_draws, a_owners, a_why);
	}

	namespace
	{
		/**
		 * @brief The sun glare the frame's ticket took with the sky root, or null. The capture leaves out hidden subtrees, and Sun::Update
		 * hides the glare's node while the sun is occluded or below the horizon.
		 */
		const RootObject* TicketGlare()
		{
			const auto* root = TicketRoot();
			if (!root)
				return nullptr;
			const auto glare = std::ranges::find(root->objects, kGlarePass, &RootObject::passId);
			return glare != root->objects.end() && glare->kind == RootObject::Kind::Pass ? &*glare : nullptr;
		}
	}

	bool GlareVisible()
	{
		return TicketGlare() != nullptr;
	}

	PassResult BuildGlare(const BatchInputs& a_inputs, Draw& a_draw, Family::Owners& a_owners, std::string& a_why)
	{
		DCLF_ZONE("CS.DCLF.Sky.Native.BuildGlare");
		const auto* glare = TicketGlare();
		if (!glare) {
			a_why = "the frame's ticket holds no visible sun glare";
			return PassResult::Failed;
		}
		const auto* root = TicketRoot();
		Frame frame;
		if (!frame.Read(a_inputs, root->globals, a_why))
			return PassResult::Failed;
		// The glare's node is a billboard: turned to the frame's camera, as the engine's cull of the sky root (or first person's cull of
		// the node) turns it.
		RE::NiTransform cameraWorld;
		RE::NiFrustum frustum;
		RE::NiPoint3 eye;
		if (!MainCamera(cameraWorld, frustum, eye)) {
			a_why = "the adopted snapshot has no main camera";
			return PassResult::Failed;
		}
		PassObject turned;
		const auto& object = Turned(glare->pass, root->BillboardAt(glare->billboard), glare->relative, Viewer::Of(cameraWorld.rotate, eye), turned);
		// RenderBatches(0x5C006072) at the post-resolve's end: the group step's cull and alpha test for the glare's sub-group (render
		// flags 0x44, which keep neither), then SetupTechnique's depth off, additive blend and write mode 11. The resolve functions
		// leave stencil, fill, depth bias, scissor and alpha to coverage at 0 there.
		Modes modes;
		modes.cull = (glare->sub == 2 || glare->sub == 3) ? 0u : 1u;
		modes.alphaTest = glare->sub == 1 || glare->sub == 3 || glare->sub == 4;
		modes.Setup(TechniqueOf(kGlarePass));
		return BuildPass(frame, object, TechniqueOf(kGlarePass), modes, nullptr, a_draw, a_owners, a_why);
	}
}
