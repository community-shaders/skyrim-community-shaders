// The water batches' draws computed from the engine's registered passes (WaterNative.h). Render thread.
// The engine functions this follows (AE 1.6.1170): RenderBatches 0x1414b4fe0, its technique walk 0x1414f37c0 and group step
// 0x1414f39c0, the pass draw 0x1414f3dc0, BSWaterShader::SetupTechnique 0x1414e0df0 and SetupGeometry 0x1414e1890 (which also
// binds the textures). The constants are the water port's (Port/WaterPort.h), which the parity observer matched bit for bit.

// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "RenderGraph/Engine/Native/Native.h"
#include "RenderGraph/Engine/Native/WorldPass.h"
#include "Features/DrawcallLimitFix/Core/Gpu/Pipelines/ShaderPrograms.h"
#include "Features/DrawcallLimitFix/Core/Handoff/PassCapture.h"
#include "Features/DrawcallLimitFix/Core/Render/FrameDriver.h"
#include "Features/DrawcallLimitFix/Core/Render/Shadow/ShadowCameras.h"
#include "Features/DrawcallLimitFix/Diagnostics/Zones.h"
#include "Features/DrawcallLimitFix/Features/Water/Port/WaterPort.h"
#include "Features/DrawcallLimitFix/Features/Water/Scene/WaterScene.h"
#include "Features/DrawcallLimitFix/Features/Water/WaterNative.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/Publication.h"

#include "Features/LightLimitFix.h"
#include "Features/LinearLighting.h"
#include "Globals.h"
#include "RenderGraph/Engine/Pipeline/Descriptions.h"
#include "RenderGraph/Engine/Tripwire/Tripwire.h"
#include "RenderGraph/PublishedResources.h"
#include "ShaderCache.h"
#include "State.h"
#include "Utils/Logging.h"
#include "Utils/ShaderDescriptor.h"

#include <rhi_helpers.h>

#include <ankerl/unordered_dense.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <format>

namespace DCLF::Features::Water::Native
{
	namespace
	{
		namespace Pipeline = ::RenderGraph::Engine::Pipeline;
		using ::RenderGraph::Engine::Tripwire::Unwrap;

		namespace Address
		{
			// The engine globals SetupGeometry reads that the water port does not (AE, SE).
			inline constexpr Engine::Offset kWhiteTexture{ { 411503 }, { 525021 } };  // NiSourceTexture*: a normal map slot without a texture
			// std::int32_t: the render target the wading displacement reads at t2, kWATER_DISPLACEMENT or its swap. ImageSpaceEffectWaterDisplacement
			// (vtable slot 1) writes it after each simulation step; BSWaterShader::SetupGeometry reads it (AE 0x1433dcf0c, SE 0x143283adc).
			inline constexpr Engine::Offset kDisplacementTarget{ { 415235 }, { 528285 } };
		}

		template <class T>
		T Field(const void* a_object, std::size_t a_offset)
		{
			T value;
			std::memcpy(&value, static_cast<const std::byte*>(a_object) + a_offset, sizeof(T));
			return value;
		}

		// BSWaterShaderMaterial's texture fields (SetupGeometry): the static cube at +0x38, the normal maps at +0x40..+0x50, the flow
		// normals at +0x58, and the byte that picks the global cube.
		constexpr std::size_t kStaticCube = 0x38, kNormal1 = 0x40, kNormal2 = 0x48, kNormal3 = 0x50, kFlowNormals = 0x58, kGlobalCubeByte = 0x17D;
		// The wading mask passes (the Stencil technique of a wading property).
		constexpr std::uint32_t kWadingMaskFirst = 0x5C00006F, kWadingMaskLast = 0x5C000070;

		/** @brief The D3D11 view of a NiSourceTexture's renderer texture (+0x48, then +0x10), or null. */
		ID3D11ShaderResourceView* ViewOf(const void* a_texture)
		{
			if (!a_texture)
				return nullptr;
			const auto* renderer = Field<const std::byte*>(a_texture, 0x48);
			return renderer ? Unwrap(Field<ID3D11ShaderResourceView*>(renderer, 0x10)) : nullptr;
		}

		std::uint32_t FormatOf(ID3D11RenderTargetView* a_rtv)
		{
			if (!a_rtv)
				return 0;
			D3D11_RENDER_TARGET_VIEW_DESC desc{};
			a_rtv->GetDesc(&desc);
			return static_cast<std::uint32_t>(rhi::helpers::ToRHI(desc.Format));
		}

		/** @brief The batch renderer RenderBatches draws: the accumulator's, or the geometry group's own. */
		std::byte* BatchOf(const BatchInputs& a_inputs)
		{
			auto* batch = reinterpret_cast<std::byte*>(a_inputs.accumulator->GetRuntimeData()->batchRenderer);
			if (batch && a_inputs.group >= 0) {
				auto* group = Field<std::byte*>(batch, 0x70 + static_cast<std::size_t>(a_inputs.group) * 8);
				batch = group ? Field<std::byte*>(group, 0) : nullptr;
			}
			return batch;
		}

		/** @brief The batch renderer's pass group for a technique (its hash map at +0x48, the groups at +8), or null. */
		std::byte* PassGroupOf(std::byte* a_batch, std::uint32_t a_technique)
		{
			auto* buckets = Field<std::byte*>(a_batch, 0x48);
			if (!buckets)
				return nullptr;
			const auto capacity = Field<std::uint32_t>(a_batch, 0x2C);
			auto* sentinel = Field<std::byte*>(a_batch, 0x38);
			auto* entry = buckets + std::size_t((capacity - 1u) & a_technique) * 0x10;
			if (!Field<std::byte*>(entry, 8))
				return nullptr;
			for (;;) {
				if (Field<std::uint32_t>(entry, 0) == a_technique) {
					auto* groups = Field<std::byte*>(a_batch, 8);
					return groups ? groups + std::size_t(Field<std::uint32_t>(entry, 4)) * 0x30 : nullptr;
				}
				entry = Field<std::byte*>(entry, 8);
				if (!entry || entry == sentinel)
					return nullptr;
			}
		}

		/**
		 * @brief Calls a_visit(technique, passGroup) for each technique of the batch in [first, last] with a pass group, in the
		 * engine's order: the batch renderer's sorted technique list (its first node at +0x58, each node a technique and the next).
		 */
		template <class Visit>
		void ForEachTechnique(std::byte* a_batch, std::uint32_t a_first, std::uint32_t a_last, Visit&& a_visit)
		{
			const auto* node = a_batch + 0x58;
			if (!Field<const void*>(node, 8) && !Field<std::uint32_t>(node, 0))
				return;
			for (; node; node = Field<const std::byte*>(node, 8)) {
				const auto technique = Field<std::uint32_t>(node, 0);
				if (technique < a_first)
					continue;
				if (technique > a_last)
					break;
				if (auto* group = PassGroupOf(a_batch, technique))
					if (!a_visit(technique, group))
						return;
			}
		}

		/** @brief Whether every pass of a pass group is a BSWaterShader draw, so the group is the water's to compute and detach. */
		bool WaterGroup(std::byte* a_group)
		{
			bool any = false;
			for (std::uint32_t sub = 0; sub < 5; ++sub)
				for (auto* pass = Field<RE::BSRenderPass*>(a_group, sub * 8); pass; pass = pass->passGroupNext) {
					if (!pass->shader || pass->shader->shaderType.get() != RE::BSShader::Type::Water)
						return false;
					any = true;
				}
			return any;
		}

		Port::ConstantTables TablesOf(const RE::BSGraphics::VertexShader& a_vs, const RE::BSGraphics::PixelShader& a_ps)
		{
			Port::ConstantTables tables;
			std::memcpy(tables.vs.data(), a_vs.constantTable.data(), tables.vs.size());
			std::memcpy(tables.ps.data(), a_ps.constantTable.data(), tables.ps.size());
			return tables;
		}

		template <std::size_t N>
		void PutRows(const std::array<Port::Row, N>& a_rows, float (*a_out)[4])
		{
			for (std::size_t r = 0; r < N; ++r)
				for (std::uint32_t c = 0; c < 4; ++c)
					a_out[r][c] = (a_rows[r].written >> c) & 1u ? a_rows[r].v[c] : 0.0f;
		}

		/** @brief A draw's program and key, by what makes them. A frame's water uses a handful. The program cache never drops one. */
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
		std::vector<CachedProgram> s_programs;  // render thread
		std::uint64_t s_programsEpoch = 0;  // WaterDraws::ProgramEpoch when s_programs was filled

		/** @brief The shadow state's modes a water draw depends on, as the engine leaves them pass by pass. */
		struct Modes
		{
			std::uint32_t depth = 0, stencil = 0, stencilRef = 0, fill = 0, cull = 0, depthBias = 0, scissor = 0;
			std::uint32_t blend = 0, alphaToCoverage = 0, write = 0, blendExtra = 0;

			static Modes Current()
			{
				Modes m;
				// Native's RenderWorld points draw with CS's frame's state.
				if (const auto* world = ::RenderGraph::Engine::Native::WorldPass::Current()) {
					m.depth = world->depthMode;
					m.stencil = world->stencil;
					m.stencilRef = world->stencilRef;
					m.fill = world->fill;
					m.cull = world->cull;
					m.depthBias = world->depthBias;
					m.scissor = world->scissor;
					m.blend = world->blend;
					m.alphaToCoverage = world->alphaToCoverage;
					m.write = world->write;
					m.blendExtra = world->blendExtra;
					return m;
				}
				const auto& rss = CS_ENGINE_READ(ShadowState, RecordTime, RE::BSGraphics::RendererShadowState::GetSingleton())->GetRuntimeData();
				m.depth = static_cast<std::uint32_t>(rss.depthStencilDepthMode);
				m.stencil = rss.depthStencilStencilMode;
				m.stencilRef = rss.stencilRef;
				m.fill = rss.rasterStateFillMode;
				m.cull = rss.rasterStateCullMode;
				m.depthBias = rss.rasterStateDepthBiasMode;
				m.scissor = rss.rasterStateScissorMode;
				m.blend = rss.alphaBlendMode;
				m.alphaToCoverage = rss.alphaBlendAlphaToCoverage;
				m.write = rss.alphaBlendWriteMode;
				m.blendExtra = rss.alphaBlendModeExtra;
				return m;
			}

			/**
			 * @brief SetupTechnique for a raw descriptor, after the group step: no culling, the light techniques blend additively, and the
			 * Stencil and Simple passes (0x5C00006B..70) write the mask's channels, the others kMAIN or kRAW_WATER.
			 */
			void Technique(std::uint32_t a_passEnum, std::uint32_t a_descriptor, std::uint32_t a_batchBlend)
			{
				cull = 0;
				const std::uint32_t technique = Port::TechniqueOf(a_descriptor);
				blend = technique >= 1 && technique <= 7 ? 2u : a_batchBlend;
				write = a_passEnum - 0x5C00006Bu < 6 ? 9u : 1u;
			}

			/** @brief SetupGeometry's depth and stencil for a pass of a property with water-type bit a_bit. */
			void Geometry(std::uint32_t a_passEnum, std::uint32_t a_descriptor, std::uint32_t a_bit)
			{
				const std::uint32_t technique = Port::TechniqueOf(a_descriptor);
				// Bit 1 is index 0; anything that is not one bit up to 0x80 takes the stencil off.
				const std::uint32_t index = std::has_single_bit(a_bit) && a_bit <= 0x80 ? static_cast<std::uint32_t>(std::countr_zero(a_bit)) : 0xFFu;
				stencil = 0;
				stencilRef = 0xFF;
				if (a_passEnum - kWadingMaskFirst < 2) {
					// The wading mask increments where a surface wrote the water type's bit: modes 0x20-0x26 for bits 2-0x80.
					depth = 1;
					depthBias = 1;
					if (index >= 1 && index <= 7)
						stencil = 0x1F + index;
				} else if (!(a_descriptor & Port::Flag::kWading)) {
					if (technique == Port::kTechniqueStencil) {
						// The mask writes the water type's bit: modes 2-9 for bits 1-0x80, the bit as reference.
						depth = 3;
						if (index <= 7) {
							stencil = 2 + index;
							stencilRef = a_bit;
						}
					} else {
						depth = 1;
						stencil = 0x1E;
						stencilRef = 1;
					}
				} else {
					// A wading surface draws where its mask incremented the bit: modes 0xE-0x14, reference the bit and 1.
					depth = 1;
					depthBias = 1;
					if (index >= 1 && index <= 7) {
						stencil = 0xD + index;
						stencilRef = a_bit | 1u;
					}
				}
			}
		};

		/** @brief What every pass of a batch reads alike, at the batch's call. */
		struct Frame
		{
			BatchInputs inputs;
			State* state = nullptr;
			Port::FrameInputs port;
			Port::BindingRewrites rewrites;
			Modes start;
			std::array<std::int32_t, 2> targets{ -1, -1 };  // the view's colour targets
			std::array<std::uint8_t, 2> colours{};          // their indices in kMaskTargets or kSurfaceTargets
			std::array<std::uint32_t, 4> colourFormats{};
			std::array<std::byte, kStrictLightBytes> strictLights{};
			bool llf = false;
			int (*roomIndex)(const RE::NiAVObject*) = nullptr;

			bool Read(const BatchInputs& a_inputs, std::string& a_why)
			{
				inputs = a_inputs;
				state = globals::state;
				auto* renderer = CS_ENGINE_READ(Renderer, RecordTime, globals::game::renderer);
				if (!state || !renderer || !globals::shaderCache) {
					a_why = "no CS state";
					return false;
				}
				if (reinterpret_cast<const std::uint8_t*>(a_inputs.accumulator)[0x128]) {
					a_why = "a first-person accumulator";
					return false;
				}
				port = Port::CaptureFrame(a_inputs.accumulator);
				rewrites = Port::EvaluateBindingRewrites(port);
				start = Modes::Current();
				// The mask's targets are set just before its batch (in native's RenderWorld, CS's frame's). The surface's RT0 is
				// SetupTechnique's: kRAW_WATER for ISWaterBlend, else kMAIN.
				if (a_inputs.view == View::Mask) {
					if (const auto* world = ::RenderGraph::Engine::Native::WorldPass::Current())
						targets = { world->colours[0], world->colours[1] };
					else {
						const auto& rss = CS_ENGINE_READ(ShadowState, RecordTime, RE::BSGraphics::RendererShadowState::GetSingleton())->GetRuntimeData();
						targets = { static_cast<std::int32_t>(rss.renderTargets[0]), static_cast<std::int32_t>(rss.renderTargets[1]) };
					}
				} else {
					if (port.renderMode == 0x12) {
						a_why = "the local map's surface";
						return false;
					}
					targets = { port.rawWater ? 88 : 1, -1 };
				}
				const auto& allowed = a_inputs.view == View::Mask ? kMaskTargets : kSurfaceTargets;
				const auto& engineTargets = renderer->GetRuntimeData().renderTargets;
				for (std::uint32_t i = 0; i < TargetsOf(a_inputs.view); ++i) {
					const auto found = std::ranges::find(allowed, targets[i]);
					if (targets[i] < 0 || found == allowed.end()) {
						a_why = std::format("colour target {} its view's client does not import", targets[i]);
						return false;
					}
					colours[i] = static_cast<std::uint8_t>(found - allowed.begin());
					colourFormats[i] = FormatOf(engineTargets[targets[i]].RTV);
					if (!colourFormats[i]) {
						a_why = "a colour target with no format";
						return false;
					}
				}
				// Light Limit Fix's strict lights for water: none, its room and the first-person flag (BSLightingShader_SetupGeometry_Before).
				auto& lightLimitFix = globals::features::lightLimitFix;
				llf = lightLimitFix.loaded;
				if (llf) {
					static_assert(sizeof(LightLimitFix::StrictLightDataCB) == kStrictLightBytes, "Light Limit Fix's PS b3");
					std::memcpy(strictLights.data(), &lightLimitFix.strictLightDataTemp, kStrictLightBytes);
				}
				return true;
			}

			void StrictLights(int a_roomIndex, std::byte* a_out) const
			{
				std::memcpy(a_out, strictLights.data(), kStrictLightBytes);
				if (!llf)
					return;
				auto data = reinterpret_cast<LightLimitFix::StrictLightDataCB*>(a_out);
				data->NumStrictLights = 0;
				data->ShadowBitMask = 0;
				data->FirstPerson = globals::features::lightLimitFix.localShadowFirstPersonPass ? 1u : 0u;
				data->RoomIndex = a_roomIndex;
			}
		};

		/** @brief A slot's view and sampler modes, as SetupGeometry binds it. A null view reads zero. */
		struct Slot
		{
			ID3D11ShaderResourceView* view = nullptr;
			std::uint32_t address = 0, filter = 0;
		};

		/** @brief SetupGeometry's textures for a raw descriptor, then the cubemap fix's rewrite. Only the surface view samples any. */
		bool SlotsOf(const Frame& a_frame, std::uint32_t a_descriptor, const std::byte* a_material, std::array<Slot, kMaterialSlots>& a_slots, std::string& a_why)
		{
			a_slots = {};
			if (a_frame.inputs.view != View::Surface)
				return true;
			auto* renderer = CS_ENGINE_READ(Renderer, RecordTime, globals::game::renderer);
			const auto& targets = renderer->GetRuntimeData().renderTargets;
			const auto bind = [&](std::uint32_t a_slot, ID3D11ShaderResourceView* a_view, std::uint32_t a_address, std::uint32_t a_filter) {
				a_slots[a_slot] = { Unwrap(a_view), a_address, a_filter };
			};
			const auto* white = Field<const void*>(reinterpret_cast<const void*>(REL::Offset(Address::kWhiteTexture).address()), 0);
			const auto normal = [&](std::uint32_t a_slot, std::size_t a_field) {
				const void* texture = Field<const void*>(a_material, a_field);
				bind(a_slot, ViewOf(texture ? texture : white), 3, 3);
			};
			ID3D11ShaderResourceView* reflections = renderer->GetRendererData().cubemapRenderTargets[RE::RENDER_TARGET_CUBEMAP::kREFLECTIONS].SRV;
			if (a_descriptor & Port::Flag::kReflections) {
				bind(10, targets[RE::RENDER_TARGET::kSSR].SRV, 0, 1);
				bind(11, targets[RE::RENDER_TARGET::kSSR_RAW].SRV, 0, 1);
				// The material's static cube, or the global reflections cube when it has none or its byte picks the global one.
				const void* cube = Field<const void*>(a_material, kStaticCube);
				auto* view = !Field<std::uint8_t>(a_material, kGlobalCubeByte) && cube ? ViewOf(cube) : Unwrap(reflections);
				if (a_frame.rewrites.nullReflectionCube && view == Unwrap(reflections))
					view = nullptr;
				bind(3, view, 0, 1);
			}
			if (a_descriptor & Port::Flag::kRefractions)
				bind(1, targets[RE::RENDER_TARGET::kMAIN].SRVCopy, 0, 1);
			if (a_descriptor & Port::Flag::kWading) {
				if (!Address::kDisplacementTarget.Known()) {
					a_why = "a wading pass on a runtime with no address for the displacement target";
					return false;
				}
				const auto target = Field<std::int32_t>(reinterpret_cast<const void*>(REL::Offset(Address::kDisplacementTarget).address()), 0);
				if (target < 0 || target >= RE::RENDER_TARGET::kTOTAL) {
					a_why = std::format("a wading pass whose displacement target is {}", target);
					return false;
				}
				bind(2, targets[target].SRV, 3, 1);
			}
			if ((a_descriptor & (Port::Flag::kDepth | Port::Flag::kVertexAlphaDepth)) == Port::Flag::kDepth)
				bind(7, renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY].depthSRV, 0, 0);
			const bool flowmap = (a_descriptor & Port::Flag::kFlowmap) != 0;
			if (flowmap) {
				if (const auto offset = Port::Address::kFlowmapSource.Get()) {
					const auto* source = reinterpret_cast<const RE::NiPointer<RE::NiSourceTexture>*>(REL::Module::get().base() + offset)->get();
					if (source)
						bind(8, ViewOf(source), 3, 0);
				}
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

		/**
		 * @brief What a pass's draw reads of its geometry, property and material: from the live pass (an engine batch's registrations)
		 * or from the frame ticket (native's tracked shapes, taken in the game half).
		 */
		struct PassObject
		{
			bool water = false;     // a BSWaterShaderProperty
			bool triShape = false;  // a BSTriShape
			bool material = false;  // with a water material
			Port::ObjectInputs object;
			std::array<std::byte, Port::kMaterialBytes> bytes{};
			const Family::TriShape* shape = nullptr;  // the geometry's renderer data
			std::uint32_t triangles = 0;
			int roomIndex = 0;  // Light Limit Fix's room of the geometry
		};

		/** @brief Takes a_out from a geometry and its property. Reads the engine: an engine batch's pass, or the game half's capture. */
		void TakeObject(const RE::BSGeometry* a_geometry, const RE::BSShaderProperty* a_property, PassObject& a_out)
		{
			a_out = {};
			a_out.water = a_geometry && a_property && a_property->GetRTTI() == globals::rtti::BSWaterShaderPropertyRTTI.get();
			if (!a_out.water)
				return;
			a_out.triShape = a_geometry->GetType().get() == RE::BSGeometry::Type::kTriShape;
			const auto& water = static_cast<const RE::BSWaterShaderProperty&>(*a_property);
			const auto* material = static_cast<const RE::BSWaterShaderMaterial*>(water.material);
			a_out.material = material && material->GetType() == RE::BSShaderMaterial::Type::kWater;
			if (!a_out.triShape || !a_out.material)
				return;
			a_out.object = Port::CaptureObject(water, *a_geometry);
			const auto bytes = Port::BytesOf(*material);
			std::memcpy(a_out.bytes.data(), bytes.data(), bytes.size());
			a_out.shape = reinterpret_cast<const Family::TriShape*>(a_geometry->GetGeometryRuntimeData().rendererData);
			a_out.triangles = static_cast<const RE::BSTriShape*>(a_geometry)->GetTrishapeRuntimeData().triangleCount;
			if (globals::features::lightLimitFix.loaded)
				a_out.roomIndex = globals::features::lightLimitFix.GetRoomIndex(const_cast<RE::BSGeometry*>(a_geometry));
		}

		/**
		 * @brief One pass's draw, as SetupTechnique, SetupMaterial, SetupGeometry and CS's hooks on them would make it, from a_object.
		 * Of a_pass only the shader, the pass enum and its scene lights are read.
		 */
		bool BuildPass(const Frame& a_frame, RE::BSRenderPass* a_pass, const PassObject& a_object, Modes& a_modes, Draw& a_draw, Family::Owners& a_owners,
			std::string& a_why)
		{
			if (!a_object.water) {
				a_why = "a pass that is not a BSWaterShaderProperty's";
				return false;
			}
			if (!a_object.triShape) {
				a_why = "a water pass that is not a TriShape";
				return false;
			}
			if (!a_object.material) {
				a_why = "a water property with no water material";
				return false;
			}
			auto* state = a_frame.state;
			const auto& shader = *a_pass->shader;
			const std::uint32_t descriptor = Port::RawDescriptor(a_pass->passEnum);
			std::uint32_t vertexDescriptor = descriptor, pixelDescriptor = descriptor;
			state->ModifyShaderLookup(shader, vertexDescriptor, pixelDescriptor);
			const auto* vs = globals::shaderCache->GetVertexShader(shader, vertexDescriptor);
			const auto* ps = globals::shaderCache->GetPixelShader(shader, pixelDescriptor);
			if (!vs || !ps) {
				a_why = "a water shader CS has not compiled yet";
				return false;
			}

			a_modes.Technique(a_pass->passEnum, descriptor, a_frame.start.blend);
			a_modes.Geometry(a_pass->passEnum, descriptor, a_object.object.stencilBit);
			auto* depthStencil = Pipeline::EngineDepthStencilState(a_modes.depth, a_modes.stencil);
			auto* blend = Pipeline::EngineBlendState(a_modes.blend, a_modes.alphaToCoverage, a_modes.write, a_modes.blendExtra);
			auto* raster = Pipeline::EngineRasterState(a_modes.fill, a_modes.cull, a_modes.depthBias, a_modes.scissor);
			if (!depthStencil) {
				a_why = "a depth-stencil state with no description";
				return false;
			}
			const ProgramInputs inputs{ .blend = blend, .depthStencil = depthStencil, .raster = raster, .shader = &shader, .descriptor = vertexDescriptor,
				.colourFormats = a_frame.colourFormats, .depthFormat = a_frame.inputs.depthFormat };
			if (const auto epoch = WaterDraws::ProgramEpoch(); epoch != s_programsEpoch) {
				s_programs.clear();
				s_programsEpoch = epoch;
			}
			if (const auto cached = std::ranges::find(s_programs, inputs, &CachedProgram::inputs); cached != s_programs.end()) {
				a_draw.key = cached->key;
				a_draw.program = cached->program;
			} else {
				// The vertex stage reads Wading, which State strips from the pixel descriptor, so the key is the vertex descriptor.
				a_draw.key.descriptor = vertexDescriptor;
				a_draw.key.defineStage = Family::DefineStage::Vertex;
				if (!Family::DescribeStates(a_draw.key, blend, depthStencil, raster)) {
					a_why = "a depth-stencil, blend or rasterizer state with no description";
					return false;
				}
				a_draw.key.colourFormats = a_frame.colourFormats;
				a_draw.key.depthFormat = a_frame.inputs.depthFormat;
				a_draw.program = WaterDraws::Program(a_draw.key, shader);
				if (!a_draw.program) {
					a_why = "its ORG program cannot be built";
					return false;
				}
				// Bounded: the states come from fixed engine tables, so only a changed target format makes new entries.
				if (s_programs.size() >= 256)
					s_programs.clear();
				s_programs.push_back({ inputs, a_draw.key, a_draw.program });
			}
			a_draw.colours = a_frame.colours;
			a_draw.stencilRef = a_modes.stencilRef;

			// The constants: the port's rows, written through the CS shaders' tables as the engine writes them.
			auto frame = a_frame.port;
			frame.linearLighting = globals::features::linearLighting.IsLinearLightingActive();
			const auto& object = a_object.object;
			const Port::MaterialBytes bytes(a_object.bytes.data(), Port::kMaterialBytes);
			const auto rows = Port::Assemble(Port::EvaluateTechnique(descriptor, frame), Port::EvaluateMaterial(bytes, frame), Port::EvaluateObject(object, descriptor, frame),
				Port::EvaluateGeometry(object, descriptor, frame), Port::EvaluateLights(*a_pass, bytes, descriptor, frame), TablesOf(*vs, *ps));
			auto& c = a_draw.latch.constants;
			PutRows(rows.vsTechnique, c.vsTechnique);
			PutRows(rows.vsMaterial, c.vsMaterial);
			PutRows(rows.vsGeometry, c.vsGeometry);
			PutRows(rows.psTechnique, c.psTechnique);
			PutRows(rows.psMaterial, c.psMaterial);
			PutRows(rows.psGeometry, c.psGeometry);
			a_frame.StrictLights(a_object.roomIndex, a_draw.latch.strictLights);
			std::memcpy(a_draw.latch.directionalShadow, a_frame.inputs.directionalShadow, kDirectionalShadowBytes);
			// CS's permutation block, as its BeginTechnique hook sets it. The water shaders read the extra descriptor's InWorld bit.
			const auto& permutation = state->permutationData;
			c.descriptors[0] = descriptor;
			c.descriptors[1] = Util::ShaderDescriptor::UploadedPixelDescriptor(descriptor, pixelDescriptor, State::GetRuntimePixelBits(shader));
			c.descriptors[2] = permutation.ExtraShaderDescriptor;
			c.descriptors[3] = permutation.ExtraFeatureDescriptor;
			c.effectRadius = permutation.EffectRadius;
			c.physSky = a_frame.inputs.physSky;

			// The geometry: the TriShape's buffers and its whole index range, as the dispatcher draws it.
			Family::Geometry latched;
			std::string detail;
			if (const auto result = Family::LatchGeometry(a_object.shape, 0, a_object.triangles, vs->vertexDesc, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST, latched, a_owners, &detail);
				result != Family::GeometryResult::Ok) {
				a_why = std::format("geometry: {} {}", Family::ReasonOf(result), detail);
				return false;
			}
			c.vertexRef = latched.vertexRef;
			c.indexRef = latched.indexRef;
			c.vertexLayout[0] = static_cast<std::uint32_t>(latched.layout);
			c.vertexLayout[1] = static_cast<std::uint32_t>(latched.layout >> 32);
			c.vertexStride = latched.stride;
			c.firstIndex = latched.firstIndex;
			a_draw.indexCount = latched.indexCount;

			// The textures. An unbound slot reads zero, with the first sampler.
			std::array<Slot, kMaterialSlots> slots;
			if (!SlotsOf(a_frame, descriptor, a_object.bytes.data(), slots, a_why))
				return false;
			for (std::uint32_t t = 0; t < kMaterialSlots; ++t) {
				const auto& slot = slots[t];
				GpuTextures::ResolveFailure failure = GpuTextures::ResolveFailure::None;
				const auto result = Family::SlotTexture(slot.view, MaterialKind(t), GpuTextures::Tag(GpuTextures::Source::FrameSlot, t), c.textures[t], a_owners, &failure);
				if (result == Family::SlotResult::Published) {
					// An engine target a graph pass writes is read by published id, so the graph orders the write before the water.
					const auto id = PublishedResources::ExportedId(slot.view);
					if (const auto read = WaterDraws::ReadPublished(a_frame.inputs.view, id, c.textures[t]); read != Family::InputResult::Graph) {
						a_why = std::format("t{} holds '{}': {}", t, id, Family::ReasonOf(read));
						return false;
					}
				} else if (result != Family::SlotResult::Ok) {
					a_why = std::format("t{}: {}", t, GpuTextures::DescribeFailure(slot.view, t, failure));
					return false;
				}
				c.samplers[t] = Family::SlotSampler(slot.address, slot.filter, a_owners);
				if (c.samplers[t] == GpuTextures::kInvalid) {
					a_why = "its sampler modes have no graph sampler";
					return false;
				}
			}
			a_draw.viewport = Family::LatchViewport(a_modes.depthBias);
			return true;
		}
	}

	bool BuildBatch(const BatchInputs& a_inputs, std::vector<Draw>& a_draws, Family::Owners& a_owners, std::string& a_why)
	{
		DCLF_ZONE("CS.DCLF.Water.Native.Build");
		a_draws.clear();
		auto* batch = a_inputs.accumulator ? BatchOf(a_inputs) : nullptr;
		if (!batch) {
			a_why = "the accumulator has no batch renderer";
			return false;
		}
		Frame frame;
		if (!frame.Read(a_inputs, a_why))
			return false;
		Modes modes = frame.start;
		bool ok = true;
		ForEachTechnique(batch, a_inputs.first, a_inputs.last, [&](std::uint32_t, std::byte* a_group) {
			if (!WaterGroup(a_group))
				return true;
			for (std::uint32_t sub = 0; sub < 5 && ok; ++sub)
				for (auto* pass = Field<RE::BSRenderPass*>(a_group, sub * 8); pass && ok; pass = pass->passGroupNext) {
					CS_ENGINE_READ_MARK(Scene, RecordTime);
					PassObject object;
					TakeObject(pass->geometry, pass->shaderProperty, object);
					ok = BuildPass(frame, pass, object, modes, a_draws.emplace_back(), a_owners, a_why);
				}
			return ok;
		});
		return ok;
	}

	namespace
	{
		// The accumulation hint the accumulator files into geometry group 10, which FinishAccumulatingPostResolveDepth draws just before
		// the water batch (the wading surface).
		constexpr std::uint8_t kGroup10Hint = 13;
		// BSWaterShaderProperty +0xC0: the stencil pass id GetRenderPasses cached the first time.
		constexpr std::size_t kCachedStencilPass = 0xC0;

		/** @brief One tracked water shape as the game half took it: what the main camera's batch reads of it. */
		struct SceneShape
		{
			const RE::BSGeometry* geometry = nullptr;  // a key: the claims' lookup
			RE::NiBound bound;
			std::uint32_t cachedStencil = 0;  // GetRenderPasses' cached stencil pass id, or 0
			std::uint32_t sub = 0;            // the pass group's sub-group
			PassObject object;
		};

		/** @brief The tracked water shapes the main camera's cull would reach, taken once per game update (TicketPart::WaterScene). */
		struct SceneShapes
		{
			std::vector<SceneShape> shapes;
		};

		/**
		 * @brief Whether the main camera's cull would reach an object: it hangs under the world root, and neither it nor an ancestor is
		 * app-culled (NiAVObject::Cull skips such an object with everything under it). A shape detached by a cell change stays tracked
		 * until Core lets it go, and is not reached. Each node's answer is kept for one capture: the tracked shapes share their
		 * ancestors (about 1,400 water tiles hang under a few nodes), so each ancestor is walked once a capture, not once per shape.
		 */
		class ReachedMemo
		{
		public:
			void Clear(const RE::NiAVObject* a_worldRoot)
			{
				answers.clear();
				worldRoot = a_worldRoot;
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
					if (a_object->GetFlags().any(RE::NiAVObject::Flag::kHidden))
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
		};

		/** @brief Whether a bound lies wholly outside a plane of the set (NiCullingProcess's test). */
		bool Outside(const RE::NiBound& a_bound, const ShadowCameras::Planes& a_planes)
		{
			for (std::uint32_t p = 0; p < 6; ++p) {
				if (!(a_planes.mask & (1u << p)))
					continue;
				const auto& plane = a_planes.plane[p];
				if (plane[0] * a_bound.center.x + plane[1] * a_bound.center.y + plane[2] * a_bound.center.z - plane[3] < -a_bound.radius)
					return true;
			}
			return false;
		}

		/** @brief The game half's capture (TicketPart::WaterScene): every tracked water shape under the world root, not hidden. Native only. */
		std::shared_ptr<const void> CaptureSceneShapes()
		{
			if (!::RenderGraph::Engine::Native::Active())
				return nullptr;
			// Game half: kept between updates. The census copies its shapes only when they changed.
			static std::vector<const void*> tracked;
			static std::uint64_t trackedVersion = 0;
			WaterScene::TrackedShapes(tracked, trackedVersion);
			CS_ENGINE_READ_MARK(Scene, CapturePoint);
			const auto* worldRoot = static_cast<const RE::NiAVObject*>(CS_ENGINE_READ(Data, CapturePoint, RE::Main::WorldRootNode()));
			static ReachedMemo reached;
			reached.Clear(worldRoot);
			// A capture the renders let go is filled again: no allocation of about 1,400 shapes per update.
			static std::array<std::shared_ptr<SceneShapes>, 4> spares;
			std::shared_ptr<SceneShapes> out;
			for (auto& spare : spares) {
				if (spare && spare.use_count() == 1) {
					out = spare;
					break;
				}
				if (!spare) {
					out = spare = std::make_shared<SceneShapes>();
					break;
				}
			}
			if (!out)
				out = std::make_shared<SceneShapes>();
			out->shapes.clear();
			out->shapes.reserve(tracked.size());
			for (const void* entry : tracked) {
				const auto* geometry = static_cast<const RE::BSGeometry*>(entry);
				const auto* property = geometry ? geometry->GetGeometryRuntimeData().shaderProperty.get() : nullptr;
				if (!property || property->GetRTTI() != globals::rtti::BSWaterShaderPropertyRTTI.get() || !reached(geometry))
					continue;
				auto& shape = out->shapes.emplace_back();
				shape.geometry = geometry;
				shape.bound = geometry->worldBound;
				shape.cachedStencil = Field<std::uint32_t>(property, kCachedStencilPass);
				shape.sub = PassCapture::SubPassOf(geometry, property->flags.underlying());
				TakeObject(geometry, property, shape.object);
			}
			return out;
		}

		/** @brief A water shape's pass as the main camera's registration would hold it. */
		struct ScenePass
		{
			const SceneShape* shape = nullptr;
			std::uint32_t passEnum = 0;
			std::uint8_t hint = 0;
		};

		/**
		 * @brief The passes the main camera's registration would hold in a batch's range and group: each water shape of the frame ticket
		 * DCLF's epochs do not draw this frame (refused, or not claimed yet) in the render frame's main frustum (the snapshot's camera,
		 * turned by late look), with GetRenderPasses' passes, in the batch's draw order (technique, then sub-group). False, with a_why,
		 * without a main camera.
		 */
		bool ScenePasses(const SceneShapes& a_scene, const BatchInputs& a_inputs, const Port::FrameInputs& a_port, std::vector<ScenePass>& a_out, std::string& a_why)
		{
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
			// The frame's claims: a shape DCLF draws, or waits to draw, in the main phase is its epochs', not the batch's.
			const auto claims = PassCapture::Get().CurrentSet();
			const bool group10 = a_inputs.group == 10;
			for (const auto& shape : a_scene.shapes) {
				if ((claims && (claims->WithheldPhasesOf(shape.geometry) & kSetMain)) || Outside(shape.bound, planes))
					continue;
				const auto passes = Port::DeriveRenderPasses(shape.object.object, a_port.renderMode, 0, a_port);
				if (passes.none || passes.localMap)
					continue;
				auto stencil = passes.stencil;
				if (shape.cachedStencil)
					stencil.passEnum = shape.cachedStencil;
				for (const auto& spec : { stencil, passes.surface, passes.lights }) {
					if (!spec.present || spec.passEnum < a_inputs.first || spec.passEnum > a_inputs.last || group10 != (spec.accumulationHint == kGroup10Hint))
						continue;
					a_out.push_back({ &shape, spec.passEnum, spec.accumulationHint });
				}
			}
			std::ranges::stable_sort(a_out, [](const ScenePass& a_left, const ScenePass& a_right) {
				return a_left.passEnum != a_right.passEnum ? a_left.passEnum < a_right.passEnum : a_left.shape->sub < a_right.shape->sub;
			});
			return true;
		}
	}

	namespace
	{
		/** @brief A batch's scene passes, computed once per batch call: SceneHasPasses' test and BuildScene share them. Render thread. */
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
			const auto* scene = static_cast<const SceneShapes*>(TicketPartOf(TicketPart::WaterScene));
			if (!scene) {
				batch.ok = false;
				batch.why = "the frame's ticket holds no water shapes";
				return batch;
			}
			batch.ok = ScenePasses(*scene, a_inputs, a_port, batch.passes, batch.why);
			return batch;
		}
	}

	void RegisterSceneCapture()
	{
		RegisterTicketPart(TicketPart::WaterScene, &CaptureSceneShapes);
	}

	bool SceneHasPasses(const BatchInputs& a_inputs)
	{
		const auto& batch = SceneBatchOf(a_inputs, Port::CaptureFrame(a_inputs.accumulator));
		return !batch.ok || !batch.passes.empty();
	}

	bool BuildScene(const BatchInputs& a_inputs, std::vector<Draw>& a_draws, Family::Owners& a_owners, std::string& a_why)
	{
		DCLF_ZONE("CS.DCLF.Water.Native.BuildScene");
		a_draws.clear();
		Frame frame;
		if (!frame.Read(a_inputs, a_why))
			return false;
		const auto& batch = SceneBatchOf(a_inputs, frame.port);
		if (!batch.ok) {
			a_why = batch.why;
			return false;
		}
		const auto& passes = batch.passes;
		auto* shader = const_cast<RE::BSShader*>(ShaderPrograms::FamilyShader(Api::ProgramFamily::Water));
		if (!passes.empty() && !shader) {
			a_why = "no BSWaterShader handed over yet";
			return false;
		}
		Modes modes = frame.start;
		for (const auto& scenePass : passes) {
			// BuildPass reads only the shader, the pass enum and the scene lights (none here) of the pass.
			RE::BSRenderPass pass{};
			pass.shader = shader;
			pass.passEnum = scenePass.passEnum;
			pass.accumulationHint = scenePass.hint;
			if (!BuildPass(frame, &pass, scenePass.shape->object, modes, a_draws.emplace_back(), a_owners, a_why))
				return false;
		}
		return true;
	}

	Detached DetachBatch(const BatchInputs& a_inputs)
	{
		Detached detached;
		auto* batch = a_inputs.accumulator ? BatchOf(a_inputs) : nullptr;
		if (!batch)
			return detached;
		detached.restore = !Field<bool>(batch, 0x6C);
		ForEachTechnique(batch, a_inputs.first, a_inputs.last, [&](std::uint32_t, std::byte* a_group) {
			if (!WaterGroup(a_group))
				return true;
			Detached::Entry entry;
			entry.group = a_group;
			auto* heads = reinterpret_cast<RE::BSRenderPass**>(a_group);
			for (std::uint32_t sub = 0; sub < 5; ++sub)
				entry.heads[sub] = std::exchange(heads[sub], nullptr);
			entry.bits = std::exchange(*reinterpret_cast<std::uint32_t*>(a_group + 0x28), 0u);
			detached.entries.push_back(entry);
			return true;
		});
		return detached;
	}

	void Reattach(Detached& a_detached)
	{
		if (!a_detached.restore)
			return;
		for (const auto& entry : a_detached.entries) {
			auto* group = static_cast<std::byte*>(entry.group);
			auto* heads = reinterpret_cast<RE::BSRenderPass**>(group);
			for (std::uint32_t sub = 0; sub < 5; ++sub)
				heads[sub] = entry.heads[sub];
			*reinterpret_cast<std::uint32_t*>(group + 0x28) = entry.bits;
		}
		a_detached.entries.clear();
	}
}
