// The draws of the water DCLF does not claim. Render thread.
// Engine functions this follows (AE 1.6.1170): RenderBatches 106609, its technique walk 107640 and group step 107642, the pass draw 107644,
// BSWaterShader::SetupTechnique 107362 and SetupGeometry 107365, which also binds the textures.

#include "Features/DrawcallLimitFix/Features/Water/WaterNative.h"
#include "Features/DrawcallLimitFix/Features/Water/Port/WadingStamps.h"
#include "Features/DrawcallLimitFix/Features/Water/Port/WaterPort.h"
#include "Features/DrawcallLimitFix/Features/Water/Scene/WaterScene.h"
#include "RenderGraph/Native/WaterEffects.h"
#include "RenderGraph/Native/WorldPass.h"
#include "SceneRenderer/EngineAccess/Family/DrawHelpers.h"
#include "SceneRenderer/EngineAccess/Family/EngineModes.h"
#include "SceneRenderer/EngineAccess/Family/ProgramCache.h"
#include "SceneRenderer/Extensions/ObjectContributors.h"
#include "SceneRenderer/Gpu/Pipelines/ShaderPrograms.h"
#include "SceneRenderer/Render/FrameDriver.h"
#include "SceneRenderer/Scene/FrameView/FrameView.h"
#include "SceneRenderer/Scene/Model/SceneSet.h"
#include "SceneRenderer/Shading/LightingDescriptors.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/Publication.h"
#include "Snapshot/Retire.h"
#include "Snapshot/ShadowCameras.h"
#include "Utils/SoleOwner.h"
#include "Utils/Zones.h"

#include "EnginePorts/Pipeline/Descriptions.h"
#include "EnginePorts/Textures/GpuTextures.h"
#include "EnginePorts/Tripwire/Tripwire.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "Features/LightLimitFix.h"
#include "Features/LinearLighting.h"
#include "Globals.h"
#include "ShaderCache.h"
#include "State.h"
#include "Utils/Logging.h"
#include "Utils/ShaderDescriptor.h"

#include <Render/Runtime/NullViews.h>
#include <ankerl/unordered_dense.h>
#include <d3d11.h>
#include <winrt/base.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <deque>
#include <format>
#include <span>

namespace DCLF::Features::Water::Native
{
	namespace
	{
		namespace Pipeline = ::RenderGraph::Engine::Pipeline;
		using ::RenderGraph::Engine::Tripwire::Unwrap;

		// BSWaterShaderMaterial's texture fields, and the byte that picks the global cube.
		constexpr std::size_t kStaticCube = 0x38, kNormal1 = 0x40, kNormal2 = 0x48, kNormal3 = 0x50, kFlowNormals = 0x58, kGlobalCubeByte = 0x17D;

		constexpr std::uint32_t kFlowMapSlot = 8;

		template <std::size_t N>
		void PutRows(const std::array<Port::Row, N>& a_rows, float (*a_out)[4])
		{
			for (std::size_t r = 0; r < N; ++r)
				std::ranges::copy(a_rows[r], a_out[r]);
		}

		/** @brief What decides a draw's program and key. */
		struct ProgramInputs
		{
			const void* blend = nullptr;
			const void* depthStencil = nullptr;
			const void* raster = nullptr;
			const RE::BSShader* shader = nullptr;
			std::uint32_t descriptor = 0;
			std::array<std::uint32_t, 4> colourFormats{};
			std::uint32_t depthFormat = 0;
			bool operator==(const ProgramInputs&) const = default;
		};

		struct CachedProgram
		{
			ProgramInputs inputs;
			Family::ProgramKey key;
			std::shared_ptr<const void> program;
		};
		Family::ProgramCache<CachedProgram, 256> s_programs;  // render thread

		struct Modes
		{
			std::uint32_t depth = 0, stencil = 0, stencilRef = 0, fill = 0, cull = 0, depthBias = 0, scissor = 0;
			std::uint32_t blend = 0, alphaToCoverage = 0, write = 0, blendExtra = 0;

			/** @brief The modes of the RenderWorld point in scope (WorldPass::Scope). */
			static Modes AtPoint()
			{
				const auto& world = *::RenderGraph::Engine::Native::WorldPass::Current();
				Modes m;
				m.depth = world.depthMode;
				m.stencilRef = 255;
				m.cull = Family::Mode::kCullBack;
				m.write = Family::Mode::kWriteOpaque;
				return m;
			}

			/** @brief SetupTechnique after the group step: no culling. Stencil and Simple passes write the mask's channels, the others kMAIN or kRAW_WATER. */
			void Technique(std::uint32_t a_passEnum, std::uint32_t a_batchBlend)
			{
				cull = Family::Mode::kCullNone;
				blend = a_batchBlend;
				write = a_passEnum - Port::kSimplePass < Port::kSurfacePassBase - Port::kSimplePass ? Family::Mode::kWriteWaterMask : Family::Mode::kWriteOpaque;
			}

			/**
			 * @brief SetupGeometry's depth and stencil for a property with water-type bit a_bit. A stamp is the mask of water whose mask DCLF drew
			 * already, so it tests the depth and leaves it.
			 */
			void Geometry(std::uint32_t a_passEnum, std::uint32_t a_descriptor, std::uint32_t a_bit, bool a_stamp)
			{
				const std::uint32_t technique = Port::TechniqueOf(a_descriptor);
				// Anything that is not one bit up to 0x80 takes the stencil off.
				const std::uint32_t index = std::has_single_bit(a_bit) && a_bit <= 0x80 ? static_cast<std::uint32_t>(std::countr_zero(a_bit)) : 0xFFu;
				stencil = 0;
				stencilRef = 0xFF;
				if (a_passEnum - Port::kWadingMaskPass < 2) {
					// The wading mask increments where a surface wrote the water type's bit: modes 0x20-0x26 for bits 2-0x80.
					depth = Family::Mode::kDepthTest;
					depthBias = 1;
					if (index >= 1 && index <= 7)
						stencil = 0x1F + index;
				} else if (!(a_descriptor & Port::Flag::kWading)) {
					if (technique == Port::kTechniqueStencil) {
						// The mask writes the water type's bit: modes 2-9 for bits 1-0x80, the bit as reference.
						depth = a_stamp ? Family::Mode::kDepthTest : Family::Mode::kDepthTestWrite;
						if (index <= 7) {
							stencil = 2 + index;
							stencilRef = a_bit;
						}
					} else {
						depth = Family::Mode::kDepthTest;
						stencil = 0x1E;
						stencilRef = 1;
					}
				} else {
					// A wading surface draws where its mask incremented the bit: modes 0xE-0x14, reference the bit and 1.
					depth = Family::Mode::kDepthTest;
					depthBias = 1;
					if (index >= 1 && index <= 7) {
						stencil = 0xD + index;
						stencilRef = a_bit | 1u;
					}
				}
			}
		};

		struct Frame
		{
			BatchInputs inputs;
			Port::FrameInputs port;
			const Port::GameBlock* game = nullptr;  // the rendered snapshot's
			Modes start;
			std::array<std::int32_t, 2> targets{ -1, -1 };  // the view's colour targets
			std::array<std::uint8_t, 2> colours{};          // their indices in kMaskTargets or kSurfaceTargets
			std::array<std::uint32_t, 4> colourFormats{};
			std::array<std::byte, Family::LitHeaders::kStrictLightBytes> strictLights{};
			bool llf = false;

			bool Read(const BatchInputs& a_inputs, std::string& a_why)
			{
				inputs = a_inputs;
				game = Snapshot::CurrentBlock<Port::GameBlock>();
				if (!game) {
					a_why = "no snapshot";
					return false;
				}
				port = Port::CaptureFrame();
				start = Modes::AtPoint();
				// The surface's RT0 is SetupTechnique's: kRAW_WATER for ISWaterBlend, else kMAIN.
				if (a_inputs.view == View::Mask) {
					const auto& world = *::RenderGraph::Engine::Native::WorldPass::Current();
					targets = { world.colours[0], world.colours[1] };
				} else {
					targets = { port.rawWater ? 88 : 1, -1 };
				}
				const auto& allowed = a_inputs.view == View::Mask ? kMaskTargets : kSurfaceTargets;
				for (std::uint32_t i = 0; i < TargetsOf(a_inputs.view); ++i) {
					const auto found = std::ranges::find(allowed, targets[i]);
					if (targets[i] < 0 || found == allowed.end()) {
						a_why = std::format("colour target {} its view's client does not import", targets[i]);
						return false;
					}
					colours[i] = static_cast<std::uint8_t>(found - allowed.begin());
					colourFormats[i] = Family::ColourFormat(static_cast<std::uint32_t>(targets[i]));
					if (!colourFormats[i]) {
						a_why = "a colour target with no format";
						return false;
					}
				}
				auto& lightLimitFix = globals::features::lightLimitFix;
				llf = lightLimitFix.loaded;
				if (llf) {
					static_assert(sizeof(LightLimitFix::StrictLightDataCB) == Family::LitHeaders::kStrictLightBytes, "Light Limit Fix's PS b3");
					std::memcpy(strictLights.data(), &lightLimitFix.strictLightData, Family::LitHeaders::kStrictLightBytes);
				}
				return true;
			}

			void StrictLights(const RE::NiNode* a_room, std::byte* a_out) const
			{
				std::memcpy(a_out, strictLights.data(), Family::LitHeaders::kStrictLightBytes);
				if (!llf)
					return;
				auto data = reinterpret_cast<LightLimitFix::StrictLightDataCB*>(a_out);
				data->ShadowBitMask = 0;
				data->RoomIndex = globals::features::lightLimitFix.GetRoomIndexForRoom(a_room);
			}
		};

		/** @brief A slot's view and sampler modes, as SetupGeometry binds it. A null view reads zero. */
		struct Slot
		{
			ID3D11ShaderResourceView* view = nullptr;
			std::uint32_t address = 0, filter = 0;
		};

		/** @brief SetupGeometry's textures, without kREFLECTIONS in interiors. */
		bool SlotsOf(const Frame& a_frame, std::uint32_t a_descriptor, const std::byte* a_material, std::array<Slot, kMaterialSlots>& a_slots, std::string& a_why)
		{
			a_slots = {};
			if (a_frame.inputs.view != View::Surface)
				return true;
			auto* renderer = CS_ENGINE_READ(Renderer, globals::game::renderer);
			const auto& targets = renderer->GetRuntimeData().renderTargets;
			const auto bind = [&](std::uint32_t a_slot, ID3D11ShaderResourceView* a_view, std::uint32_t a_address, std::uint32_t a_filter) {
				a_slots[a_slot] = { Unwrap(a_view), a_address, a_filter };
			};
			const auto normal = [&](std::uint32_t a_slot, std::size_t a_field) {
				const void* texture = Engine::At<const void*>(a_material, a_field);
				bind(a_slot, texture ? Family::ViewOf(texture) : a_frame.game->whiteView, 3, 3);
			};
			ID3D11ShaderResourceView* reflections = REX::W32::AsReal(renderer->GetRendererData().cubemapRenderTargets[RE::RENDER_TARGET_CUBEMAP::kREFLECTIONS].SRV);
			if (a_descriptor & Port::Flag::kReflections) {
				bind(10, REX::W32::AsReal(targets[RE::RENDER_TARGET::kSSR].SRV), 0, 1);
				bind(11, REX::W32::AsReal(targets[RE::RENDER_TARGET::kSSR_RAW].SRV), 0, 1);
				const void* cube = Engine::At<const void*>(a_material, kStaticCube);
				auto* view = !Engine::At<std::uint8_t>(a_material, kGlobalCubeByte) && cube ? Family::ViewOf(cube) : Unwrap(reflections);
				// CS leaves kREFLECTIONS unbound in interiors, outside the map menu.
				if (a_frame.port.inInterior && !a_frame.port.mapMenuOpen && view == Unwrap(reflections))
					view = nullptr;
				bind(3, view, 0, 1);
			}
			if (a_descriptor & Port::Flag::kRefractions)
				bind(1, REX::W32::AsReal(targets[RE::RENDER_TARGET::kMAIN].SRVCopy), 0, 1);
			if (a_descriptor & Port::Flag::kWading) {
				// The texture the simulation's last step wrote.
				const auto target = ::RenderGraph::Engine::Native::WaterEffects::DisplacementTarget();
				if (target < 0 || target >= RE::RENDER_TARGET::kTOTAL) {
					a_why = std::format("a wading pass whose displacement target is {}", target);
					return false;
				}
				bind(2, REX::W32::AsReal(targets[target].SRV), 3, 1);
			}
			if ((a_descriptor & (Port::Flag::kDepth | Port::Flag::kVertexAlphaDepth)) == Port::Flag::kDepth)
				bind(7, REX::W32::AsReal(renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY].depthSRV), 0, 0);
			const bool flowmap = (a_descriptor & Port::Flag::kFlowmap) != 0;
			if (flowmap) {
				normal(9, kFlowNormals);
				normal(4, kNormal1);
			}
			// A flowmap without BlendNormals binds only t4 for the surface, underwater and LOD techniques.
			const std::uint32_t technique = Port::TechniqueOf(a_descriptor);
			const bool onlyFirst = flowmap && !(a_descriptor & Port::Flag::kBlendNormals) && (technique == 0 || technique >= 8);
			if (!onlyFirst) {
				normal(4, kNormal1);
				normal(5, kNormal2);
				normal(6, kNormal3);
			}
			return true;
		}

		using MaterialCopy = std::array<std::byte, Port::kMaterialBytes>;

		/** @brief What a pass's draw reads of its geometry, property and material, as the frame ticket holds it. */
		struct PassObject
		{
			bool triShape = false;                   // a BSTriShape
			const MaterialCopy* material = nullptr;  // its water material's bytes, in the ticket's part
			Port::ObjectInputs object;
			// Held: a plugin may replace the geometry's mesh before the draw.
			winrt::com_ptr<ID3D11Buffer> vertexBuffer, indexBuffer;
			std::uint64_t vertexDesc = 0;
			std::uint32_t triangles = 0;
			// Light Limit Fix numbers the rooms on the render thread, so the number is looked up there.
			const RE::NiNode* room = nullptr;  // lifetime-ok: a key, only looked up
		};

		/** @brief Reads the engine, in the game half's capture. */
		template <class CopyOf>
		void TakeObject(const RE::BSGeometry& a_geometry, const RE::BSWaterShaderProperty& a_water, const CopyOf& a_copyOf, PassObject& a_out)
		{
			a_out.triShape = a_geometry.GetType().get() == RE::BSGeometry::Type::kTriShape;
			const auto* material = static_cast<const RE::BSWaterShaderMaterial*>(a_water.material);
			if (material && material->GetType() == RE::BSShaderMaterial::Type::kWater)
				a_out.material = a_copyOf(*material);
			if (!a_out.triShape || !a_out.material)
				return;
			a_out.object = Port::CaptureObject(a_water, a_geometry);
			if (const auto* shape = reinterpret_cast<const Family::TriShape*>(a_geometry.GetGeometryRuntimeData().rendererData)) {
				a_out.vertexBuffer.copy_from(shape->vertexBuffer);
				a_out.indexBuffer.copy_from(shape->indexBuffer);
				a_out.vertexDesc = shape->vertexDesc;
			}
			a_out.triangles = static_cast<const RE::BSTriShape&>(a_geometry).GetTrishapeRuntimeData().triangleCount;
			if (globals::features::lightLimitFix.loaded)
				a_out.room = globals::features::lightLimitFix.GetRoomNode(const_cast<RE::BSGeometry*>(&a_geometry));
		}

		/** @brief One pass's draw, as the engine's setup and CS's hooks on it would make it. a_stamp is Modes::Geometry's. */
		Family::PassResult BuildPass(const Frame& a_frame, const RE::BSShader& a_shader, std::uint32_t a_passEnum, const PassObject& a_object, bool a_stamp, Modes& a_modes,
			Draw& a_draw, Family::Owners& a_owners, std::string& a_why)
		{
			using enum Family::PassResult;
			if (!a_object.triShape) {
				a_why = "a water pass that is not a TriShape";
				return Failed;
			}
			if (!a_object.material) {
				a_why = "a water property with no water material";
				return Failed;
			}
			const std::uint32_t descriptor = Port::RawDescriptor(a_passEnum);
			std::uint32_t vertexDescriptor = descriptor, pixelDescriptor = descriptor;
			globals::state->ModifyShaderLookup(a_shader, vertexDescriptor, pixelDescriptor);

			a_modes.Technique(a_passEnum, a_frame.start.blend);
			a_modes.Geometry(a_passEnum, descriptor, a_object.object.stencilBit, a_stamp);
			auto* depthStencil = Pipeline::EngineDepthStencilState(a_modes.depth, a_modes.stencil);
			auto* blend = Pipeline::EngineBlendState(a_modes.blend, a_modes.alphaToCoverage, a_modes.write, a_modes.blendExtra);
			auto* raster = Pipeline::EngineRasterState(a_modes.fill, a_modes.cull, a_modes.depthBias, a_modes.scissor);
			if (!depthStencil) {
				a_why = "a depth-stencil state with no description";
				return Failed;
			}
			const ProgramInputs inputs{ .blend = blend, .depthStencil = depthStencil, .raster = raster, .shader = &a_shader, .descriptor = vertexDescriptor, .colourFormats = a_frame.colourFormats, .depthFormat = a_frame.inputs.depthFormat };
			if (const auto* cached = s_programs.Find(WaterDraws::Programs().Epoch(), inputs)) {
				a_draw.key = cached->key;
				a_draw.program = cached->program;
			} else {
				// The vertex stage reads Wading, which State strips from the pixel descriptor.
				a_draw.key.descriptor = vertexDescriptor;
				a_draw.key.defineStage = Family::DefineStage::Vertex;
				if (!Family::DescribeStates(a_draw.key, blend, depthStencil, raster)) {
					a_why = "a depth-stencil, blend or rasterizer state with no description";
					return Failed;
				}
				a_draw.key.colourFormats = a_frame.colourFormats;
				a_draw.key.depthFormat = a_frame.inputs.depthFormat;
				bool building = false;
				{
					DCLF_ZONE("CS.DCLF.Water.Program");
					a_draw.program = WaterDraws::Programs().Get(a_draw.key, &building);
				}
				if (!a_draw.program) {
					a_why = building ? Family::kProgramBuilding : "its program cannot be built";
					return building ? LeftOut : Failed;
				}
				s_programs.Add({ inputs, a_draw.key, a_draw.program });
			}
			a_draw.colours = a_frame.colours;
			a_draw.stencilRef = a_modes.stencilRef;

			auto frame = a_frame.port;
			frame.linearLighting = globals::features::linearLighting.IsLinearLightingActive();
			const auto& object = a_object.object;
			const Port::MaterialBytes bytes(*a_object.material);
			const auto rows = Port::Assemble(Port::EvaluateTechnique(descriptor, frame), Port::EvaluateMaterial(bytes, frame), Port::EvaluateObject(object, descriptor, frame),
				Port::EvaluateGeometry(object, frame));
			auto& c = a_draw.latch.constants;
			PutRows(rows.vsTechnique, c.vsTechnique);
			PutRows(rows.vsMaterial, c.vsMaterial);
			PutRows(rows.vsGeometry, c.vsGeometry);
			PutRows(rows.psTechnique, c.psTechnique);
			PutRows(rows.psMaterial, c.psMaterial);
			PutRows(rows.psGeometry, c.psGeometry);
			a_frame.StrictLights(a_object.room, a_draw.latch.strictLights);
			std::memcpy(a_draw.latch.directionalShadow, a_frame.inputs.directionalShadow, Family::LitHeaders::kDirectionalShadowBytes);
			// CS's permutation block, as its BeginTechnique hook sets it. The shaders read the extra descriptor's InWorld bit.
			const auto& permutation = globals::state->permutationData;
			c.descriptors[0] = descriptor;
			c.descriptors[1] = Util::ShaderDescriptor::UploadedPixelDescriptor(descriptor, pixelDescriptor, State::GetRuntimePixelBits(a_shader));
			c.descriptors[2] = permutation.ExtraShaderDescriptor;
			c.descriptors[3] = permutation.ExtraFeatureDescriptor;
			c.physSky = a_frame.inputs.physSky;

			const Family::TriShape shape{ a_object.vertexBuffer.get(), a_object.indexBuffer.get(), a_object.vertexDesc };
			if (Family::LatchTriangles(&shape, a_object.triangles, Family::kEveryAttribute, a_draw, c, a_owners, a_why) != Family::GeometryResult::Ok)
				return Failed;

			// An unbound slot reads zero, with the first sampler.
			std::array<Slot, kMaterialSlots> slots;
			if (!SlotsOf(a_frame, descriptor, a_object.material->data(), slots, a_why))
				return Failed;
			const auto read = WaterDraws::Clients().Reader(a_frame.inputs.view);
			for (std::uint32_t t = 0; t < kMaterialSlots; ++t)
				if (const auto bound = Family::BindSlot(slots[t].view, MaterialKind(t), t, slots[t].address, slots[t].filter, read, c, a_owners, a_why); bound != Drawn)
					return bound;
			// t8 is a buffer, null for a draw that finds no flow.
			auto& flowMap = c.textures[kFlowMapSlot];
			if (!(descriptor & Port::Flag::kFlowmap) || !frame.flow)
				flowMap = GpuTextures::Get().NullIndex(org::runtime::NullViewKind::StructuredBuffer);
			else if (!read(WaterFlowMap::kId, flowMap, a_why))
				return Failed;
			a_draw.viewport = Family::LatchViewport(a_modes.depthBias);
			return Drawn;
		}
		// Geometry group 10 holds the wading surface, which FinishAccumulatingPostResolveDepth draws just before the water batch.
		constexpr std::uint8_t kGroup10Hint = 13;
		// The engine's global render mode holds that of the scene submitted last, which can be a local map a plugin draws in a menu.
		constexpr auto kMainRenderMode = static_cast<std::uint32_t>(RE::BSShaderAccumulator::RENDER_MODE::kNormal);
		// BSWaterShaderProperty: the stencil pass id GetRenderPasses cached the first time.
		constexpr std::size_t kCachedStencilPass = 0xC0;

		struct SceneShape
		{
			RE::NiBound bound;
			std::uint32_t cachedStencil = 0;  // GetRenderPasses' cached stencil pass id, or 0
			std::uint32_t sub = 0;            // the pass group's sub-group
			PassObject object;
		};

		/**
		 * @brief The tracked shapes the main camera's cull would reach and the frame's own batches may draw. Split once per game update by the
		 * claims the same ticket carries, so no shape is drawn twice or left out. BSSubIndexTriShapes (terrain LOD water) are not in it: only
		 * DCLF draws those, because a batch's draw takes the whole index range, with the segments that are off.
		 */
		struct SceneShapes
		{
			std::vector<SceneShape> shapes;      // neither claimed, waiting to be, nor kept out by a LOD gate
			std::vector<SceneShape> stamps;      // claimed, with a water-type bit that a wading shape above may test (Stamps)
			std::deque<MaterialCopy> materials;  // one per material: a lake's tiles share theirs. The shapes point into it.
		};

		/**
		 * @brief The ticket's part. The engine replaces a water material's textures in place, so it holds a reference on each one, which the frame
		 * lane releases on the game thread.
		 */
		struct ScenePart
		{
			std::shared_ptr<SceneShapes> scene;
			std::vector<Snapshot::EngineRef> textures;
		};

		/**
		 * @brief Whether the main camera's cull would reach an object: it hangs under the world root, and nothing above it is app-culled, except
		 * by a LOD gate, whose own veto keeps the shape out for as long as that is meant to. A shape
		 * detached by a cell change stays tracked until Core lets it go. The answers are kept for one capture, since some 1,400 water tiles
		 * share a few ancestors.
		 */
		class ReachedMemo
		{
		public:
			void Clear(const RE::NiAVObject* a_worldRoot, std::shared_ptr<const SetSnapshot> a_claims)
			{
				answers.clear();
				worldRoot = a_worldRoot;
				claims = std::move(a_claims);
			}
			bool operator()(const RE::NiAVObject* a_object)
			{
				chain.clear();
				bool reached = false;
				for (std::uint32_t depth = 0; a_object && depth < 128; a_object = a_object->parent, ++depth) {
					if (const auto it = answers.find(a_object); it != answers.end()) {
						reached = it->second;
						break;
					}
					chain.push_back(a_object);
					if (a_object->GetFlags().any(RE::NiAVObject::Flag::kHidden) && !claims->ownHidden.contains(a_object))
						break;
					if (a_object == worldRoot) {
						reached = true;
						break;
					}
				}
				for (const auto* node : chain)
					answers.emplace(node, reached);
				return reached;
			}

		private:
			ankerl::unordered_dense::map<const RE::NiAVObject*, bool> answers;
			std::vector<const RE::NiAVObject*> chain;
			const RE::NiAVObject* worldRoot = nullptr;
			std::shared_ptr<const SetSnapshot> claims;
		};

		/** @brief Bit 0 is not a water type's. */
		std::uint32_t WaterTypeBit(std::uint32_t a_bits)
		{
			return std::has_single_bit(a_bits) ? a_bits & 0xFEu : 0u;
		}

		/** @brief Game half: the tracked shapes, split again only when they or the claims changed. */
		struct TrackedByClaim
		{
			std::vector<const void*> tracked;
			std::uint64_t version = 0;
			std::shared_ptr<const SetSnapshot> claims;  // held, so no other set can take its address
			std::vector<const void*> undrawn;           // neither claimed, waiting to be, nor kept out by a LOD gate
			std::vector<const void*> drawn;             // members of the main phase

			void Update(std::shared_ptr<const SetSnapshot> a_claims)
			{
				const auto before = version;
				WaterScene::TrackedShapes(tracked, version);
				if (version == before && a_claims == claims)
					return;
				claims = std::move(a_claims);
				undrawn.clear();
				drawn.clear();
				for (const void* entry : tracked) {
					const auto* geometry = static_cast<const RE::BSGeometry*>(entry);  // lifetime-ok: a key, only looked up
					if (claims->vetoed.contains(geometry))
						continue;
					if (!(claims->ClaimedPhasesOf(geometry) & kSetMain))
						undrawn.push_back(entry);
					else if (claims->PhasesOf(geometry) & kSetMain)
						drawn.push_back(entry);
				}
			}
		};

		std::shared_ptr<const void> CaptureSceneShapes()
		{
			// Without claims DCLF draws no world, and neither do the batches.
			auto claims = Scene::FrameView::Get().FrameClaims();
			if (!claims)
				return std::make_shared<ScenePart>(ScenePart{ std::make_shared<SceneShapes>(), {} });
			static TrackedByClaim byClaim;
			byClaim.Update(std::move(claims));
			CS_ENGINE_READ_MARK(Scene);
			const auto* worldRoot = static_cast<const RE::NiAVObject*>(CS_ENGINE_READ(Data, RE::Main::WorldRootNode()));
			static ReachedMemo reached;
			reached.Clear(worldRoot, byClaim.claims);
			// Refilled once no render holds them, so an update allocates nothing.
			static std::array<std::shared_ptr<SceneShapes>, 4> spares;
			std::shared_ptr<SceneShapes> out;
			for (auto& spare : spares) {
				if (!spare)
					spare = std::make_shared<SceneShapes>();
				if (Util::SoleOwner(spare)) {
					out = spare;
					break;
				}
			}
			if (!out)
				out = std::make_shared<SceneShapes>();
			auto part = std::make_shared<ScenePart>();
			part->scene = out;
			static ankerl::unordered_dense::set<const void*> held;
			held.clear();
			static ankerl::unordered_dense::map<const void*, const MaterialCopy*> copies;
			copies.clear();
			const auto copyOf = [&](const RE::BSWaterShaderMaterial& a_material) {
				const auto [it, added] = copies.try_emplace(&a_material, nullptr);
				if (added) {
					auto& copy = out->materials.emplace_back();
					std::ranges::copy(Port::BytesOf(a_material), copy.begin());
					it->second = &copy;
					for (const std::uint16_t field : WaterScene::kMaterialTextureFields)
						if (auto* texture = Engine::At<RE::NiSourceTexture*>(copy.data(), field); texture && held.insert(texture).second)
							part->textures.emplace_back(texture);
				}
				return it->second;
			};
			out->materials.clear();
			out->shapes.clear();
			out->stamps.clear();
			const auto propertyOf = [](const RE::BSGeometry* a_geometry) -> const RE::BSWaterShaderProperty* {
				const auto* property = a_geometry ? a_geometry->GetGeometryRuntimeData().shaderProperty.get() : nullptr;
				const bool water = property && property->GetRTTI() == globals::rtti::BSWaterShaderPropertyRTTI.get() &&
				                   !Extensions::GeometryTypeRanged(static_cast<std::uint8_t>(a_geometry->GetType().get()));
				return water ? static_cast<const RE::BSWaterShaderProperty*>(property) : nullptr;  // lifetime-ok: the live geometry's own
			};
			const auto take = [&](const RE::BSGeometry* a_geometry, const RE::BSWaterShaderProperty* a_property, std::vector<SceneShape>& a_shapes) {
				auto& shape = a_shapes.emplace_back();
				shape.bound = a_geometry->worldBound;
				shape.cachedStencil = Engine::At<std::uint32_t>(a_property, kCachedStencilPass);
				const auto* alpha = a_geometry->GetGeometryRuntimeData().alphaProperty.get();
				shape.sub = SubPassOf(alpha && alpha->GetAlphaTesting(), a_property->flags.underlying());
				TakeObject(*a_geometry, *a_property, copyOf, shape.object);
			};
			std::uint32_t tested = 0;
			for (const void* entry : byClaim.undrawn) {
				const auto* geometry = static_cast<const RE::BSGeometry*>(entry);
				const auto* property = propertyOf(geometry);
				if (!property || !reached(geometry))
					continue;
				take(geometry, property, out->shapes);
				const auto& shape = out->shapes.back();
				// Its stencil pass is a wading mask: by the wading flag, or by the id the engine cached.
				if ((shape.object.object.waterFlags & 1u) || shape.cachedStencil - Port::kWadingMaskPass < 2)
					tested |= WaterTypeBit(shape.object.object.stencilBit);
			}
			for (const void* entry : tested ? std::span<const void* const>(byClaim.drawn) : std::span<const void* const>()) {
				const auto* geometry = static_cast<const RE::BSGeometry*>(entry);  // lifetime-ok: tracked shapes are alive
				const auto* property = propertyOf(geometry);
				if (property && (WaterTypeBit(property->unk8C) & tested) && reached(geometry))
					take(geometry, property, out->stamps);
			}
			TracyPlot("CS.DCLF.Water.Undrawn", static_cast<std::int64_t>(out->shapes.size()));
			return part;
		}

		struct ScenePass
		{
			const SceneShape* shape = nullptr;
			std::uint32_t passEnum = 0;
			bool stamp = false;  // Stamps
		};

		/**
		 * @brief The mask passes that write the water-type bits of claimed water. TESWaterSystem::Update hands the bits out again in every update,
		 * so DCLF's fixed mask pipelines leave the stencil alone. Only a wading mask reads a bit, so a_out gets a stamp for each claimed shape
		 * whose bit a wading pass in view tests and that can lie under its pixels. The wading passes come last, as their pass ids do.
		 */
		void Stamps(const SceneShapes& a_scene, const BatchInputs& a_inputs, const Port::FrameInputs& a_port, const RE::NiPoint3& a_eye,
			const ShadowCameras::Planes& a_planes, std::vector<ScenePass>& a_out)
		{
			const auto sphereOf = [](const RE::NiBound& a_bound) {
				return Port::Sphere{ { a_bound.center.x, a_bound.center.y, a_bound.center.z }, a_bound.radius };
			};
			struct Wading
			{
				std::uint32_t bit = 0;
				Port::Sphere sphere;
			};
			static thread_local std::vector<Wading> t_wading;
			t_wading.clear();
			for (const auto& pass : a_out)
				if (pass.passEnum - Port::kWadingMaskPass < 2)
					if (const auto bit = WaterTypeBit(pass.shape->object.object.stencilBit))
						t_wading.push_back({ bit, sphereOf(pass.shape->bound) });
			if (t_wading.empty())
				return;
			const std::array<float, 3> eye{ a_eye.x, a_eye.y, a_eye.z };
			for (const auto& shape : a_scene.stamps) {
				const std::uint32_t bit = WaterTypeBit(shape.object.object.stencilBit);
				if (Family::Outside(shape.bound, a_planes) || std::ranges::none_of(t_wading, [&](const Wading& a_wading) {
						return a_wading.bit == bit && Port::ShareAPixel(sphereOf(shape.bound), a_wading.sphere, eye);
					}))
					continue;
				const auto passes = Port::DeriveRenderPasses(shape.object.object, kMainRenderMode, a_port);
				const auto& stencil = passes.stencil;
				if (stencil.present && stencil.passEnum < Port::kWadingMaskPass && stencil.passEnum >= a_inputs.first && stencil.passEnum <= a_inputs.last)
					a_out.push_back({ &shape, stencil.passEnum, true });
			}
		}

		/**
		 * @brief The passes the main camera's registration would hold in a batch's range and group, in its draw order (technique, then sub-group):
		 * the ticket's shapes in the render frame's frustum. None while no claims are published. False, with a_why, without a main camera.
		 */
		bool ScenePasses(const SceneShapes& a_scene, const BatchInputs& a_inputs, const Port::FrameInputs& a_port, std::vector<ScenePass>& a_out, std::string& a_why)
		{
			DCLF_ZONE("CS.DCLF.Water.Native.ScenePasses");
			a_out.clear();
			const auto* view = &Snapshot::FrameCamera::View();
			if (!view->valid) {
				a_why = "the adopted snapshot has no main camera";
				return false;
			}
			RE::NiTransform world;
			world.rotate = view->rotation;
			world.translate = view->position;
			world.scale = 1.0f;
			ShadowCameras::Planes planes;
			ShadowCameras::FrustumPlanes(view->frustum, world, planes);
			// A stop withdraws the claims at once, also from the renders of a ticket taken before it.
			if (!Scene::FrameView::Get().FrameClaims())
				return true;
			const bool group10 = a_inputs.group == 10;
			for (const auto& shape : a_scene.shapes) {
				if (Family::Outside(shape.bound, planes))
					continue;
				const auto passes = Port::DeriveRenderPasses(shape.object.object, kMainRenderMode, a_port);
				if (passes.none || passes.localMap)
					continue;
				auto stencil = passes.stencil;
				if (shape.cachedStencil)
					stencil.passEnum = shape.cachedStencil;
				for (const auto& spec : { stencil, passes.surface }) {
					if (!spec.present || spec.passEnum < a_inputs.first || spec.passEnum > a_inputs.last || group10 != (spec.accumulationHint == kGroup10Hint))
						continue;
					a_out.push_back({ &shape, spec.passEnum });
				}
			}
			if (a_inputs.view == View::Mask)
				Stamps(a_scene, a_inputs, a_port, view->position, planes, a_out);
			std::ranges::stable_sort(a_out, [](const ScenePass& a_left, const ScenePass& a_right) {
				return a_left.passEnum != a_right.passEnum ? a_left.passEnum < a_right.passEnum : a_left.shape->sub < a_right.shape->sub;
			});
			return true;
		}
		/** @brief A batch's scene passes, computed once for SceneHasPasses and BuildScene. Render thread. */
		struct SceneBatch
		{
			std::uint32_t frame = UINT32_MAX;
			std::uint32_t first = 0, last = 0;
			std::int32_t group = -2;
			bool ok = false;
			std::string why;
			std::vector<ScenePass> passes;  // point into the rendered ticket's part, which lives through the frame
		};
		SceneBatch s_sceneBatch;

		const SceneBatch& SceneBatchOf(const BatchInputs& a_inputs, const Port::FrameInputs& a_port)
		{
			auto& batch = s_sceneBatch;
			const auto frame = Family::RenderFrame();
			if (batch.frame == frame && batch.first == a_inputs.first && batch.last == a_inputs.last && batch.group == a_inputs.group)
				return batch;
			batch.frame = frame;
			batch.first = a_inputs.first;
			batch.last = a_inputs.last;
			batch.group = a_inputs.group;
			batch.why.clear();
			batch.passes.clear();
			const auto* part = static_cast<const ScenePart*>(TicketPartOf(TicketPart::WaterScene));
			if (!part) {
				batch.ok = false;
				batch.why = "the frame's ticket holds no water shapes";
				return batch;
			}
			batch.ok = ScenePasses(*part->scene, a_inputs, a_port, batch.passes, batch.why);
			return batch;
		}

		Family::RefusalLog& Refusals()
		{
			static Family::RefusalLog log("[DCLF] water: a draw is left out");
			return log;
		}
	}

	void RegisterSceneCapture()
	{
		RegisterTicketPart(TicketPart::WaterScene, &CaptureSceneShapes);
	}

	bool SceneHasPasses(const BatchInputs& a_inputs)
	{
		const auto& batch = SceneBatchOf(a_inputs, Port::CaptureFrame());
		return !batch.ok || !batch.passes.empty();
	}

	Family::PassResult BuildScene(const BatchInputs& a_inputs, std::vector<Draw>& a_draws, Family::Owners& a_owners, std::string& a_why)
	{
		DCLF_ZONE("CS.DCLF.Water.Native.BuildScene");
		a_draws.clear();
		Frame frame;
		if (!frame.Read(a_inputs, a_why))
			return Family::PassResult::Failed;
		const auto& batch = SceneBatchOf(a_inputs, frame.port);
		if (!batch.ok) {
			a_why = batch.why;
			return Family::PassResult::Failed;
		}
		const auto& passes = batch.passes;
		const auto* shader = ShaderPrograms::FamilyShader(Api::ProgramFamily::Water);
		if (!passes.empty() && !shader) {
			a_why = "the engine has not loaded the water shader yet (a later batch takes it)";
			return Family::PassResult::LeftOut;
		}
		Modes modes = frame.start;
		for (const auto& scenePass : passes) {
			std::string why;
			const auto result = BuildPass(frame, *shader, scenePass.passEnum, scenePass.shape->object, scenePass.stamp, modes, a_draws.emplace_back(), a_owners, why);
			if (result == Family::PassResult::Drawn)
				continue;
			a_draws.pop_back();
			Refusals().Report(result, std::format("a {} draw of pass {:#x}", a_inputs.view == View::Mask ? "mask" : "surface", scenePass.passEnum), why);
		}
		return Family::PassResult::Drawn;
	}
}
