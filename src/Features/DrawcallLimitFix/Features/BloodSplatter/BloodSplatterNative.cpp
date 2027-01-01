// The game half finds the flare's light and copies the splatter root's geometries. The render half aims the flare with the drawn camera, as
// Main::RenderWorld's setup (AE 106979), and draws as the engine's GetRenderPasses (AE 106964), SetupTechnique (AE 106975) and SetupGeometry
// (AE 106976) would.

#include "Features/DrawcallLimitFix/Features/BloodSplatter/BloodSplatter.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/Publication.h"
#include "Snapshot/ShadowCameras.h"

#include "EnginePorts/ImageSpace/ImageSpace.h"
#include "EnginePorts/Pipeline/Descriptions.h"
#include "EnginePorts/UiTargets.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "Globals.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/Frame/Variables.h"
#include "RenderGraph/Native/Native.h"
#include "SceneRenderer/EngineAccess/Family/DrawHelpers.h"
#include "SceneRenderer/EngineAccess/HookSites.h"
#include "State.h"
#include "Utils/Logging.h"
#include "Utils/VersionedRelocation.h"

#include <rhi_helpers.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <format>
#include <iterator>

namespace DCLF::Features::BloodSplatter
{
	namespace
	{
		// BSShaderProperty::alpha.
		constexpr std::size_t kPropertyAlpha = 0x30;
		// NiTransform, 13 floats.
		constexpr std::size_t kWorld = 0x7C;

		/** @brief Depth first, as the engine's cull meets them. */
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

		/** @brief a_block holds the geometries. Game thread. */
		bool TakeDraws(Block& a_block, std::string& a_why)
		{
			auto& out = a_block.draws;
			auto* splatter = RE::ScreenSplatter::GetSingleton();
			if (!splatter || !splatter->root || !splatter->camera) {
				a_why = "no ScreenSplatter root or camera";
				return false;
			}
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
				draw.flare = property->bloodTextures[RE::BSBloodSplatterShaderProperty::kFlareColor] != nullptr;
				if (const auto* shape = reinterpret_cast<const Family::TriShape*>(geometry->GetGeometryRuntimeData().rendererData)) {
					draw.vertexBuffer.copy_from(shape->vertexBuffer);
					draw.indexBuffer.copy_from(shape->indexBuffer);
					draw.vertexDesc = shape->vertexDesc;
				}
				draw.triangles = static_cast<RE::BSTriShape*>(geometry)->GetTrishapeRuntimeData().triangleCount;
				const auto* world = reinterpret_cast<const float*>(reinterpret_cast<const std::byte*>(geometry) + kWorld);
				Family::MultiplyTranspose(Family::MatrixOf(world, camera.eye.data()).data(), camera.viewProj.data(), &draw.worldViewProj[0][0]);
				float propertyAlpha = 0.0f;
				std::memcpy(&propertyAlpha, reinterpret_cast<const std::byte*>(property) + kPropertyAlpha, sizeof(float));
				draw.alpha = (property->alphaSource ? *property->alphaSource : 0.0f) * propertyAlpha * a_block.alphaScale;
				if (draw.flare) {
					draw.alpha *= a_block.flareAlphaScale;
					draw.views[2].copy_from(Family::ViewOf(property->bloodTextures[RE::BSBloodSplatterShaderProperty::kFlareColor].get()));
					out.push_back(std::move(draw));
				} else {
					draw.views[0].copy_from(Family::ViewOf(property->bloodTextures[RE::BSBloodSplatterShaderProperty::kBloodColor].get()));
					draw.views[1].copy_from(Family::ViewOf(property->bloodTextures[RE::BSBloodSplatterShaderProperty::kBloodAlpha].get()));
					splatters.push_back(std::move(draw));
				}
			}
			std::ranges::move(splatters, std::back_inserter(out));
			return true;
		}

		/** @brief A menu's frozen background keeps the world's blood. */
		bool ShowsBlood(Snapshot::FrameKind a_kind)
		{
			return a_kind == Snapshot::FrameKind::World || a_kind == Snapshot::FrameKind::MenuOverWorld;
		}
	}

	void CaptureBlock(Snapshot::Builder& a_builder)
	{
		if (!ShowsBlood(a_builder.Built().kind))
			return;
		// Nearly always, so the search for the flare's light is not made.
		if (const auto* splatter = RE::ScreenSplatter::GetSingleton(); splatter && splatter->root && !splatter->root->GetChildren().size()) {
			a_builder.Set(Block{});
			return;
		}
		auto* camera = CS_ENGINE_READ(Camera, RE::Main::WorldRootCamera());
		if (!camera)
			return;
		Block block;
		{
			// It reads the sun light (+0x200) and the active lights (+0x130).
			using FlarePoint = bool (*)(RE::ShadowSceneNode*, const RE::NiPoint3*, const RE::NiPoint3*, RE::NiPoint3*);
			static const REL::Relocation<FlarePoint> flarePoint{ REL::Offset(Address::kFlarePoint) };
			const auto& r = camera->world.rotate.entry;
			const RE::NiPoint3 forward{ r[0][0], r[1][0], r[2][0] };
			RE::NiPoint3 point;
			auto* node = RE::BSShaderManager::State::GetSingleton().shadowSceneNode[0];
			block.hasFlarePoint = node && flarePoint(node, &camera->world.translate, &forward, &point);
			block.flarePoint = { point.x, point.y, point.z };
		}
		block.ctrl = Engine::Global<float>(Address::kCtrl);
		block.alphaScale = Engine::Global<float>(Address::kAlphaScale);
		block.flareAlphaScale = Engine::Global<float>(Address::kFlareAlphaScale);
		if (!TakeDraws(block, block.refused)) {
			block.draws.clear();
			block.geometries.clear();
		}
		a_builder.Set(std::move(block));
	}

	namespace
	{
		/** @brief The adopted snapshot's draws. Null with a_why when the capture could not take them, null without it for a frame that shows none. */
		const Block* DrawnBlock(std::string& a_why)
		{
			const Block* block = Snapshot::CurrentBlock<Block>();
			if (!block) {
				// The main menu's frames run the point too.
				if (const auto snapshot = Snapshot::Current(); !snapshot || ShowsBlood(snapshot->kind))
					a_why = "no screen blood block in the adopted snapshot";
				return nullptr;
			}
			a_why = block->refused;
			return a_why.empty() ? block : nullptr;
		}

		/** @brief What the engine's setup (AE 106979) leaves for the blood shader. These are its values without a light. */
		struct Flare
		{
			std::array<float, 4> lightLoc{ 0.0f, 0.0f, 0.0f, 0.1f };  // the light's place in the port, -1..1
			float scale = 0.0f;                                       // how much the camera faces the light
		};

		Flare FlareOf(const Block& a_block)
		{
			Flare flare;
			const auto& drawn = Snapshot::FrameCamera::View();
			if (!a_block.hasFlarePoint || !drawn.valid)
				return flare;
			const auto unit = [](float a_x, float a_y, float a_z) {
				const float length = std::sqrt(a_x * a_x + a_y * a_y + a_z * a_z);
				return length > 1e-6f ? std::array<float, 3>{ a_x / length, a_y / length, a_z / length } : std::array<float, 3>{};
			};
			const auto& r = drawn.rotation.entry;
			const auto& eye = drawn.position;
			const RE::NiPoint3 point{ a_block.flarePoint[0], a_block.flarePoint[1], a_block.flarePoint[2] };
			const auto forward = unit(r[0][0], r[1][0], r[2][0]);
			const auto toPoint = unit(point.x - eye.x, point.y - eye.y, point.z - eye.z);
			// The sun can be behind the camera. The engine passes the negative scale on, and its frame buffer, which holds no negative colours, adds
			// nothing. The HDR scene target would subtract the flare.
			flare.scale = (std::max)(0.0f, forward[0] * toPoint[0] + forward[1] * toPoint[1] + forward[2] * toPoint[2]);
			if (RE::NiPoint3 screen; Snapshot::FrameCamera::WorldToScreen(drawn, point, screen, 1e-5f))
				flare.lightLoc = { std::clamp(screen.x, 0.0f, 1.0f) * 2.0f - 1.0f, std::clamp(screen.y, 0.0f, 1.0f) * 2.0f - 1.0f, screen.z, 0.1f };
			return flare;
		}
	}

	namespace
	{
		namespace Pipeline = ::RenderGraph::Engine::Pipeline;

		// SetupTechnique: the splatter multiplies the frame (DEST_COLOR, ZERO), the flare adds (ONE, ONE).
		constexpr std::uint32_t kSplatterBlend = 4, kFlareBlend = 5;
		constexpr std::uint32_t kWriteMode = 1, kFill = 0, kCull = 1;
		// CLAMP, LINEAR.
		constexpr std::uint32_t kAddress = 0, kFilter = 1;

		Family::RefusalLog& Refusals()
		{
			static Family::RefusalLog log("[DCLF] blood splatter: a draw is left out");
			return log;
		}

		/** @brief Null when there is nothing to draw. A draw that cannot be made is left out, logged once. */
		std::shared_ptr<Run> BuildRun()
		{
			std::string why;
			const Block* block = DrawnBlock(why);
			if (!block) {
				if (!why.empty())
					Refusals().Report(why);
				return nullptr;
			}
			const auto& inputs = block->draws;
			if (inputs.empty())
				return nullptr;
			const Flare flare = FlareOf(*block);
			auto* shader = Engine::Global<RE::BSShader*>(Address::kShader);  // engine-read: set once at start-up by the shader's constructor
			if (!shader) {
				Refusals().Report("no BSBloodSplatterShader");
				return nullptr;
			}
			// HDR's scene texture keeps the world a menu froze, with its blood, so drawing again would darken it frame by frame. Without HDR each frame
			// composes the frozen world anew.
			const auto targets = ::RenderGraph::Engine::UiTargets::Current();
			const auto& frame = ::RenderGraph::Frame::Driver::Current();
			if (targets.hdr && frame.kind != ::RenderGraph::Frame::Kind::World && !frame.capture)
				return nullptr;
			const auto format = static_cast<std::uint32_t>(rhi::helpers::ToRHI(targets.sceneFormat));
			if (!format) {
				Refusals().Report("no scene target");
				return nullptr;
			}
			// SetRenderTarget(kFRAMEBUFFER) takes the whole target. The shadow state's viewport is CS's render resolution here.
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
			// The run also keeps the owners of a draw left out.
			auto& owners = run->owners;
			owners.reserve(inputs.size() * 6 + 1);
			const std::uint32_t sampler = Family::SlotSampler(kAddress, kFilter, owners);
			if (sampler == GpuTextures::kInvalid) {
				Refusals().Report("no graph sampler for CLAMP, LINEAR");
				return run;
			}
			// What depends only on the technique (0 splatter, 1 flare) is worked out once per run.
			struct Technique
			{
				bool tried = false;
				Family::ProgramKey key;
				std::shared_ptr<const void> program;
			};
			std::array<Technique, 2> techniques{};
			// The flare's t3, the adapted luminance the post chain wrote last.
			const auto luminanceId = ::RenderGraph::Engine::ImageSpace::AdaptedLuminanceId();
			std::uint32_t luminanceIndex = GpuTextures::kInvalid;
			const auto luminanceResult = BloodSplatterDraws::Clients().ReadPublished(luminanceId, luminanceIndex);
			for (const auto& input : inputs) {
				const std::uint32_t technique = input.flare ? 1u : 0u;
				auto& prepared = techniques[technique];
				if (!prepared.tried) {
					prepared.tried = true;
					std::uint32_t vertexDescriptor = technique, pixelDescriptor = technique;
					globals::state->ModifyShaderLookup(*shader, vertexDescriptor, pixelDescriptor);
					prepared.key.descriptor = pixelDescriptor;
					prepared.key.defineStage = Family::DefineStage::Pixel;
					if (!Family::DescribeStates(prepared.key, Pipeline::EngineBlendState(input.flare ? kFlareBlend : kSplatterBlend, 0, kWriteMode, 0), nullptr,
							Pipeline::EngineRasterState(kFill, kCull, 0, 0))) {
						Refusals().Report("a blend or rasterizer state with no description");
					} else {
						prepared.key.colourFormats[0] = format;
						bool building = false;
						prepared.program = BloodSplatterDraws::Programs().Get(prepared.key, &building);
						if (!prepared.program)
							Refusals().Report(building ? Family::PassResult::LeftOut : Family::PassResult::Failed, std::format("descriptor {:#x}", pixelDescriptor),
								building ? Family::kProgramBuilding : "its program cannot be built");
					}
				}
				if (!prepared.program)
					continue;
				Draw draw{};
				draw.key = prepared.key;
				draw.program = prepared.program;
				std::string detail;
				const Family::TriShape shape{ input.vertexBuffer.get(), input.indexBuffer.get(), input.vertexDesc };
				if (Family::LatchTriangles(&shape, input.triangles, Family::VertexDescOf(*shader, technique), draw, draw.constants, owners, detail) != Family::GeometryResult::Ok) {
					Refusals().Report("a splatter's geometry", detail);
					continue;
				}
				auto& c = draw.constants;
				std::memcpy(c.worldViewProj, input.worldViewProj, sizeof(c.worldViewProj));
				std::memcpy(c.lightLoc, flare.lightLoc.data(), sizeof(c.lightLoc));
				c.ctrl[0] = block->ctrl;
				c.alpha[0] = input.flare ? input.alpha * flare.scale : input.alpha;
				bool texturesOk = true;
				for (std::uint32_t t = 0; t < 4 && texturesOk; ++t) {
					c.samplers[t] = sampler;
					if (t == 3 && input.flare) {
						if (luminanceResult != Family::InputResult::Graph) {
							Refusals().Report(std::format("the flare's luminance {}: {}", luminanceId, Family::ReasonOf(luminanceResult)));
							texturesOk = false;
						} else {
							c.textures[t] = luminanceIndex;
						}
						continue;
					}
					Util::Outcome failure;
					if (Family::SlotTexture(input.views[t].get(), GpuTextures::ViewKind::Texture2D, GpuTextures::Tag(GpuTextures::Source::FrameSlot, t), c.textures[t], owners,
							&failure) != Family::SlotResult::Ok) {
						Refusals().Report(Family::ResultOf(failure), std::format("t{} cannot be read", t), GpuTextures::DescribeFailure(input.views[t].get(), t, failure));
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

		/** @brief Called when ScreenSplatter's root has children. CS draws the blood at the EngineDraws anchor instead of the engine's function. */
		struct RenderScreenSplatter
		{
			static void thunk()
			{
				if (!BloodSplatterDraws::Clients().CanTake())
					return;
				auto run = BuildRun();
				if (!run)
					return;
				if (run->draws.empty()) {
					BloodSplatterDraws::Clients().Keep(std::move(run->owners));
					return;
				}
				BloodSplatterDraws::Clients().Submit(std::move(run));
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief SE 35560 +0xA6A, AE 36559 +0xA73, AE 1.7.104 +0xA90. */
		std::uintptr_t ScreenSplatterSite()
		{
			return REL::RelocationID(35560, 36559).address() + Util::VersionedRelocation::Select(0xA6A, 0xA73, 0xA90);
		}
	}

	void PreflightHooks()
	{
		HookSites::RequireSkippingCall("Main::Draw's call of RenderScreenSplatter", ScreenSplatterSite(), "while CS draws the game");
	}

	void InstallHooks()
	{
		Snapshot::RegisterCapture(&CaptureBlock);
		stl::write_thunk_call<RenderScreenSplatter>(ScreenSplatterSite());
		// On the main thread once the graph runs, before any blood is drawn.
		Family::AddSetup("blood splatter", &BloodSplatterDraws::Setup);
		logger::info("[DCLF] blood splatter: drawn from ScreenSplatter's root at Main::Draw's RenderScreenSplatter call");
	}
}
