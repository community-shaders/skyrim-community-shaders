// The screen blood from game data, in both graph modes. The game-side capture runs Main::RenderWorld's light flare setup and copies
// the block; the render side builds the draws from ScreenSplatter's root and camera as the engine's cull, RenderBatches,
// BSBloodSplatterShader::SetupTechnique and SetupGeometry would make them (AE 1.6.1170: GetRenderPasses 0x1414c1490, SetupTechnique
// 0x1414c18b0, SetupGeometry 0x1414c1a60, the light flare setup 0x1414c1e00). See docs/development/engine/blood-splatter.md.

// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "Snapshot/ShadowCameras.h"
#include "Features/DrawcallLimitFix/Features/BloodSplatter/BloodSplatter.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/Publication.h"

#include "SceneRenderer/EngineAccess/HookSites.h"
#include "Globals.h"
#include "RenderGraph/Native/Native.h"
#include "EnginePorts/Pipeline/Descriptions.h"
#include "EnginePorts/Tripwire/Tripwire.h"
#include "EnginePorts/UiTargets.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/Frame/Variables.h"
#include "State.h"
#include "Utils/Logging.h"
#include "Utils/NativeHooks.h"
#include "Utils/VersionedRelocation.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <rhi_helpers.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <format>

namespace DCLF::Features::BloodSplatter
{
	namespace
	{
		using ::RenderGraph::Engine::Tripwire::Unwrap;

		template <class T>
		T Global(const Engine::Offset& a_offset)
		{
			T value;
			std::memcpy(&value, reinterpret_cast<const void*>(REL::Offset(a_offset).address()), sizeof(T));
			return value;
		}

		// BSShaderProperty::alpha.
		constexpr std::size_t kPropertyAlpha = 0x30;
		// BSGeometry's world transform (NiTransform, 13 floats).
		constexpr std::size_t kWorld = 0x7C;

		/** @brief FUN_1414aaf10: the object's matrix in rows, scaled rotation and translation less a_posAdjust. */
		std::array<float, 16> MatrixOf(const float* a_transform, const std::array<float, 3>& a_adjust)
		{
			const float* r = a_transform;
			const float s = a_transform[12];
			return { s * r[0], s * r[3], s * r[6], 0.0f,
				s * r[1], s * r[4], s * r[7], 0.0f,
				s * r[2], s * r[5], s * r[8], 0.0f,
				a_transform[9] - a_adjust[0], a_transform[10] - a_adjust[1], a_transform[11] - a_adjust[2], 1.0f };
		}

		/** @brief D3DXMatrixMultiplyTranspose: transpose(a * b), as rows. */
		void MultiplyTranspose(const std::array<float, 16>& a_a, const std::array<float, 16>& a_b, float (*a_out)[4])
		{
			for (int i = 0; i < 4; ++i)
				for (int j = 0; j < 4; ++j) {
					float sum = 0.0f;
					for (int k = 0; k < 4; ++k)
						sum += a_a[i * 4 + k] * a_b[k * 4 + j];
					a_out[j][i] = sum;
				}
		}

		/** @brief The D3D11 view of a NiSourceTexture's renderer texture (+0x48, then +0x10), or null. */
		ID3D11ShaderResourceView* ViewOf(const RE::NiSourceTexture* a_texture)
		{
			if (!a_texture)
				return nullptr;
			const auto* renderer = *reinterpret_cast<const std::byte* const*>(reinterpret_cast<const std::byte*>(a_texture) + 0x48);
			return renderer ? Unwrap(*reinterpret_cast<ID3D11ShaderResourceView* const*>(renderer + 0x10)) : nullptr;
		}

		/** @brief Appends a_object's blood geometry, depth first, as the cull meets it. Hidden subtrees are skipped. */
		void Walk(RE::NiAVObject* a_object, std::vector<RE::BSGeometry*>& a_out)
		{
			if (!a_object || a_object->GetFlags().any(RE::NiAVObject::Flag::kHidden))
				return;
			if (auto* geometry = a_object->AsGeometry()) {
				a_out.push_back(geometry);
				return;
			}
			if (auto* node = a_object->AsNode())
				for (auto& child : node->GetChildren())
					Walk(child.get(), a_out);
		}
	}

	/** @brief The draws from ScreenSplatter's root and camera, with a_block's values; their geometries are held in a_block. Game thread. */
	bool TakeDraws(Block& a_block, std::string& a_why)
	{
		auto& out = a_block.draws;
		const Block* block = &a_block;
		auto* splatter = RE::ScreenSplatter::GetSingleton();
		if (!splatter || !splatter->root || !splatter->camera) {
			a_why = "no ScreenSplatter root or camera";
			return false;
		}
		// SetCameraData(ScreenSplatter's camera): its view-projection and posAdjust.
		ShadowCameras::Camera camera;
		ShadowCameras::CameraMatrices(*splatter->camera, camera);

		std::vector<RE::BSGeometry*> geometries;
		Walk(splatter->root.get(), geometries);
		std::vector<DrawInputs> splatters;
		for (auto* geometry : geometries) {
			auto* property = netimmerse_cast<RE::BSBloodSplatterShaderProperty*>(geometry->GetGeometryRuntimeData().shaderProperty.get());
			if (!property)
				continue;
			if (geometry->GetType().get() != RE::BSGeometry::Type::kTriShape) {
				a_why = "a blood geometry that is not a TriShape";
				return false;
			}
			a_block.geometries.emplace_back(geometry);
			DrawInputs draw;
			// GetRenderPasses: the flare pass when the property has a flare texture, else the splatter pass.
			draw.flare = property->bloodTextures[RE::BSBloodSplatterShaderProperty::kFlareColor] != nullptr;
			draw.shape = reinterpret_cast<const Family::TriShape*>(geometry->GetGeometryRuntimeData().rendererData);
			draw.triangles = static_cast<RE::BSTriShape*>(geometry)->GetTrishapeRuntimeData().triangleCount;
			const auto* world = reinterpret_cast<const float*>(reinterpret_cast<const std::byte*>(geometry) + kWorld);
			MultiplyTranspose(MatrixOf(world, camera.eye), camera.viewProj, draw.worldViewProj);
			std::memcpy(draw.lightLoc, block->lightLoc.data(), sizeof(draw.lightLoc));
			draw.ctrl = block->ctrl;
			float propertyAlpha = 0.0f;
			std::memcpy(&propertyAlpha, reinterpret_cast<const std::byte*>(property) + kPropertyAlpha, sizeof(float));
			draw.alpha = (property->alphaSource ? *property->alphaSource : 0.0f) * propertyAlpha * block->alphaScale;
			if (draw.flare) {
				draw.alphaBeforeFlare = draw.alpha * block->flareAlphaScale;
				draw.alpha = draw.alphaBeforeFlare * block->flareScale;
				draw.hdrTarget = block->hdrTarget;
				draw.views[2] = ViewOf(property->bloodTextures[RE::BSBloodSplatterShaderProperty::kFlareColor].get());
				if (block->hdrTarget < 0 || block->hdrTarget >= RE::RENDER_TARGETS::kTOTAL) {
					a_why = std::format("a flare HDR target {} out of range", block->hdrTarget);
					return false;
				}
				out.push_back(draw);
			} else {
				draw.views[0] = ViewOf(property->bloodTextures[RE::BSBloodSplatterShaderProperty::kBloodColor].get());
				draw.views[1] = ViewOf(property->bloodTextures[RE::BSBloodSplatterShaderProperty::kBloodAlpha].get());
				splatters.push_back(draw);
			}
		}
		out.insert(out.end(), splatters.begin(), splatters.end());
		return true;
	}

	/** @brief Whether a frame can show blood: the world's, and a menu's over it, whose frozen background keeps the blood. */
	bool ShowsBlood(Snapshot::FrameKind a_kind)
	{
		return a_kind == Snapshot::FrameKind::World || a_kind == Snapshot::FrameKind::MenuOverWorld;
	}

	void CaptureBlock(Snapshot::Builder& a_builder)
	{
		if (!ShowsBlood(a_builder.Built().kind))
			return;
		auto* camera = CS_ENGINE_READ(Camera, CapturePoint, RE::Main::WorldRootCamera());
		if (!camera)
			return;
		// Game thread: the setup only does arithmetic on the camera and the sun and writes globals that only the blood shader reads.
		using FlareSetup = void (*)(RE::NiCamera*);
		static const REL::Relocation<FlareSetup> flareSetup{ REL::Offset(Address::kFlareSetup) };
		flareSetup(camera);
		Block block;
		// The point the setup aimed at, from the same eye and forward: the render side projects it with its own camera.
		{
			// Its first argument is the world's ShadowSceneNode: it reads the sun light (+0x200) and the active lights (+0x130).
			using FlarePoint = bool (*)(RE::ShadowSceneNode*, const RE::NiPoint3*, const RE::NiPoint3*, RE::NiPoint3*);
			static const REL::Relocation<FlarePoint> flarePoint{ REL::Offset(Address::kFlarePoint) };
			const auto& r = camera->world.rotate.entry;
			const RE::NiPoint3 forward{ r[0][0], r[1][0], r[2][0] };
			RE::NiPoint3 point;
			auto* node = RE::BSShaderManager::State::GetSingleton().shadowSceneNode[0];
			block.hasFlarePoint = node && flarePoint(node, &camera->world.translate, &forward, &point);
			block.flarePoint = { point.x, point.y, point.z };
		}
		block.lightLoc = Global<std::array<float, 4>>(Address::kLightLoc);
		block.flareScale = Global<float>(Address::kFlareScale);
		block.hdrTarget = Global<std::int32_t>(Address::kHdrTarget);
		block.ctrl = Global<float>(Address::kCtrl);
		block.alphaScale = Global<float>(Address::kAlphaScale);
		block.flareAlphaScale = Global<float>(Address::kFlareAlphaScale);
		if (!TakeDraws(block, block.refused)) {
			block.draws.clear();
			block.geometries.clear();
		}
		a_builder.Set(block);
	}

	bool CollectDraws(std::vector<DrawInputs>& a_out, std::string& a_why)
	{
		a_out.clear();
		const Block* block = Snapshot::CurrentBlock<Block>();
		if (!block) {
			// The main menu's frames run the point too.
			const auto snapshot = Snapshot::Current();
			if (snapshot && !ShowsBlood(snapshot->kind))
				return true;
			a_why = "no screen blood block in the adopted snapshot";
			return false;
		}
		if (!block->refused.empty()) {
			a_why = block->refused;
			return false;
		}
		a_out = block->draws;
		// The flare setup's screen part with the drawn camera (AE 0x1414c1e00 after its point): the scale is how much the
		// camera faces the point, and LightLoc the point in the port, mapped to -1..1, or the setup's default when it does not project.
		const auto& drawn = Snapshot::FrameCamera::View();
		if (!block->hasFlarePoint || !drawn.valid)
			return true;
		const auto unit = [](float a_x, float a_y, float a_z) {
			const float length = std::sqrt(a_x * a_x + a_y * a_y + a_z * a_z);
			return length > 1e-6f ? std::array<float, 3>{ a_x / length, a_y / length, a_z / length } : std::array<float, 3>{};
		};
		const auto& r = drawn.rotation.entry;
		const auto& eye = drawn.position;
		const RE::NiPoint3 point{ block->flarePoint[0], block->flarePoint[1], block->flarePoint[2] };
		const auto forward = unit(r[0][0], r[1][0], r[2][0]);
		const auto toPoint = unit(point.x - eye.x, point.y - eye.y, point.z - eye.z);
		const float flareScale = forward[0] * toPoint[0] + forward[1] * toPoint[1] + forward[2] * toPoint[2];
		std::array<float, 4> lightLoc{ 0.0f, 0.0f, 0.0f, 0.1f };
		if (RE::NiPoint3 screen; Snapshot::FrameCamera::WorldToScreen(drawn, point, screen, 1e-5f))
			lightLoc = { std::clamp(screen.x, 0.0f, 1.0f) * 2.0f - 1.0f, std::clamp(screen.y, 0.0f, 1.0f) * 2.0f - 1.0f, screen.z, 0.1f };
		for (auto& draw : a_out) {
			std::memcpy(draw.lightLoc, lightLoc.data(), sizeof(draw.lightLoc));
			if (draw.flare)
				draw.alpha = draw.alphaBeforeFlare * flareScale;
		}
		return true;
	}
}

namespace DCLF::Features::BloodSplatter
{
	namespace
	{
		namespace Pipeline = ::RenderGraph::Engine::Pipeline;

		// SetupTechnique's blend modes: the splatter multiplies the frame (DEST_COLOR, ZERO), the flare adds (ONE, ONE). Depth and
		// stencil are off. The write mask, fill, cull, bias and scissor are what the frame left set (observed: 1, 0, 1, 0, 0).
		constexpr std::uint32_t kSplatterBlend = 4, kFlareBlend = 5;
		constexpr std::uint32_t kWriteMode = 1, kFill = 0, kCull = 1;
		// SetupGeometry's and SetupTechnique's samplers: CLAMP, LINEAR.
		constexpr std::uint32_t kAddress = 0, kFilter = 1;

		Family::RefusalLog& Refusals()
		{
			static Family::RefusalLog log("[DCLF] blood splatter: a native draw is left out");
			return log;
		}

		std::uint64_t VertexDescOf(const RE::BSShader& a_shader, std::uint32_t a_technique)
		{
			for (const auto& entry : a_shader.vertexShaders)
				if (entry && entry->id == a_technique)
					return entry->vertexDesc;
			return 0;
		}

		/** @brief This frame's run. Null when there is nothing to draw. A draw that cannot be made is left out, logged once. */
		std::shared_ptr<Run> BuildRun()
		{
			// Reused: the hook runs on the render thread every frame the flare or blood shows.
			thread_local std::vector<DrawInputs> inputs;
			std::string why;
			if (!CollectDraws(inputs, why)) {
				Refusals().Report(why);
				return nullptr;
			}
			if (inputs.empty())
				return nullptr;
			auto* shader = *reinterpret_cast<RE::BSShader**>(REL::Offset(Address::kShader).address());
			auto* state = globals::state;
			if (!shader || !state) {
				Refusals().Report("no BSBloodSplatterShader or CS state");
				return nullptr;
			}
			// The blood multiplies the finished scene. HDR's scene texture keeps the world a menu froze, with the blood the capture
			// frame drew on it, so drawing again there would darken it frame by frame. Without HDR each frame composes the frozen world anew.
			const auto targets = ::RenderGraph::Engine::UiTargets::Current();
			const auto& frame = ::RenderGraph::Frame::Driver::Current();
			if (targets.hdr && frame.kind != ::RenderGraph::Frame::Kind::World && !frame.capture)
				return nullptr;
			const auto format = static_cast<std::uint32_t>(rhi::helpers::ToRHI(targets.sceneFormat));
			if (!format) {
				Refusals().Report("no scene target");
				return nullptr;
			}
			// The whole target: SetRenderTarget(kFRAMEBUFFER) with the engine's viewport at full size. The shadow state's viewport
			// is CS's render resolution here, which the engine's draws only ever had when CS upscales.
			namespace Vars = ::RenderGraph::Frame::Vars;
			const auto display = Vars::Adopted(Vars::DisplaySize());
			if (!display.width || !display.height) {
				Refusals().Report("no display size");
				return nullptr;
			}
			Family::Viewport viewport;
			viewport.rect = { 0, 0, display.width, display.height };
			auto run = std::make_shared<Run>();
			run->draws.reserve(inputs.size());
			// Every draw holds its own geometry and textures, and the run keeps them, also for a draw left out.
			auto& owners = run->owners;
			owners.reserve(inputs.size() * 6 + 1);
			// One sampler serves every slot of every draw.
			const std::uint32_t sampler = Family::SlotSampler(kAddress, kFilter, owners);
			if (sampler == GpuTextures::kInvalid) {
				Refusals().Report("no graph sampler for CLAMP, LINEAR");
				return run;
			}
			// What depends only on the technique (0 splatter, 1 flare) is worked out once per run: the key and its program.
			struct Technique
			{
				bool tried = false;
				Family::ProgramKey key;
				std::shared_ptr<const void> program;
			};
			std::array<Technique, 2> techniques{};
			// The flare's t3 is the same target for every flare of the run.
			std::int32_t luminanceTarget = 0;
			std::uint32_t luminanceIndex = GpuTextures::kInvalid;
			Family::InputResult luminanceResult = Family::InputResult::NotListed;
			std::string luminanceId;
			for (const auto& input : inputs) {
				const std::uint32_t technique = input.flare ? 1u : 0u;
				auto& prepared = techniques[technique];
				if (!prepared.tried) {
					prepared.tried = true;
					std::uint32_t vertexDescriptor = technique, pixelDescriptor = technique;
					state->ModifyShaderLookup(*shader, vertexDescriptor, pixelDescriptor);
					prepared.key.descriptor = pixelDescriptor;
					prepared.key.defineStage = Family::DefineStage::Pixel;
					if (!Family::DescribeStates(prepared.key, Pipeline::EngineBlendState(input.flare ? kFlareBlend : kSplatterBlend, 0, kWriteMode, 0), nullptr,
							Pipeline::EngineRasterState(kFill, kCull, 0, 0))) {
						Refusals().Report("a blend or rasterizer state with no description");
					} else {
						prepared.key.colourFormats[0] = format;
						bool building = false;
						prepared.program = BloodSplatterDraws::Program(prepared.key, *shader, &building);
						if (!prepared.program)
							Refusals().Report(std::format("descriptor {:#x}", pixelDescriptor), building ? Family::kProgramBuilding : "its program cannot be built");
					}
				}
				if (!prepared.program)
					continue;
				Draw draw{};
				draw.key = prepared.key;
				draw.program = prepared.program;
				Family::Geometry geometry;
				std::string detail;
				if (const auto result = Family::LatchGeometry(input.shape, 0, input.triangles, VertexDescOf(*shader, technique), D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST,
						geometry, owners, &detail);
					result != Family::GeometryResult::Ok) {
					Refusals().Report(std::format("geometry: {}", Family::ReasonOf(result)), detail);
					continue;
				}
				auto& c = draw.constants;
				std::memcpy(c.worldViewProj, input.worldViewProj, sizeof(c.worldViewProj));
				std::memcpy(c.lightLoc, input.lightLoc, sizeof(c.lightLoc));
				c.ctrl[0] = input.ctrl;
				c.alpha[0] = input.alpha;
				c.vertexRef = geometry.vertexRef;
				c.indexRef = geometry.indexRef;
				c.vertexLayout[0] = static_cast<std::uint32_t>(geometry.layout);
				c.vertexLayout[1] = static_cast<std::uint32_t>(geometry.layout >> 32);
				c.vertexStride = geometry.stride;
				c.firstIndex = geometry.firstIndex;
				draw.indexCount = geometry.indexCount;
				bool texturesOk = true;
				for (std::uint32_t t = 0; t < 4 && texturesOk; ++t) {
					c.samplers[t] = sampler;
					// The flare's t3 is the adapted luminance, an engine target the graph publishes: read by its published id.
					if (t == 3 && input.flare && input.hdrTarget > 0) {
						if (luminanceId.empty() || luminanceTarget != input.hdrTarget) {
							luminanceTarget = input.hdrTarget;
							luminanceId = Family::EngineTargetId(static_cast<RE::RENDER_TARGET>(input.hdrTarget));
							luminanceResult = BloodSplatterDraws::ReadPublished(luminanceId, luminanceIndex);
						}
						if (luminanceResult != Family::InputResult::Graph) {
							Refusals().Report(std::format("the flare's luminance {}: {}", luminanceId, Family::ReasonOf(luminanceResult)));
							texturesOk = false;
						} else {
							c.textures[t] = luminanceIndex;
						}
						continue;
					}
					Util::Outcome failure;
					if (Family::SlotTexture(input.views[t], GpuTextures::ViewKind::Texture2D, GpuTextures::Tag(GpuTextures::Source::FrameSlot, t), c.textures[t], owners,
							&failure) != Family::SlotResult::Ok) {
						Refusals().Report(std::format("t{} cannot be read", t), GpuTextures::DescribeFailure(input.views[t], t, failure));
						texturesOk = false;
					}
				}
				if (!texturesOk)
					continue;
				draw.viewport = viewport;
				run->draws.push_back(std::move(draw));
			}
			return run;
		}

		/**
		* @brief Main::Draw's call of Main::RenderScreenSplatter (SE 35560 +0xA6A, AE 36559 +0xA73), made when ScreenSplatter's root has
		* children. The screen blood is drawn from game data at the EngineDraws anchor; the engine's function is not entered.
		*/
		struct RenderScreenSplatter
		{
			static void thunk()
			{
				NativeHooks::Fired<RenderScreenSplatter>();
				if (!BloodSplatterDraws::CanTake())
					return;
				Family::BeginBatch();
				auto run = BuildRun();
				if (!run)
					return;
				if (run->draws.empty()) {
					BloodSplatterDraws::Keep(std::move(run->owners));
					return;
				}
				BloodSplatterDraws::Submit(std::move(run));
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief Main::Draw's call of RenderScreenSplatter (SE +0xA6A, AE +0xA73, AE 1.7.104 +0xA90). */
		std::uintptr_t ScreenSplatterSite()
		{
			return REL::RelocationID(35560, 36559).address() + Util::VersionedRelocation::Select(0xA6A, 0xA73, 0xA90);
		}
	}

	void PreflightHooks()
	{
		HookSites::RequireSkippingCall("Main::Draw's call of RenderScreenSplatter", ScreenSplatterSite(), "in the render graph modes");
	}

	void InstallHooks()
	{
		Snapshot::RegisterCapture(&CaptureBlock);
		stl::write_thunk_call<RenderScreenSplatter>(ScreenSplatterSite());
		NativeHooks::Reached<RenderScreenSplatter>("blood on the screen");
		// The client is made on the main thread once the graph runs, before any blood is drawn.
		Family::AddSetup("blood splatter", &BloodSplatterDraws::Setup);
		logger::info("[DCLF] blood splatter: drawn from ScreenSplatter's root at Main::Draw's RenderScreenSplatter call");
	}
}
