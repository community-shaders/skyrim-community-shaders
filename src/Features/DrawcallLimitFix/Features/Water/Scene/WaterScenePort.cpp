// The material port for BSWaterShaderProperty with BSWaterShaderMaterial. Every value comes from the functions in Features/Water/Port.
// - capture leaves out kUnderwater, which GetRenderPasses writes from the camera, and the water-type stencil bit (+0x8C), which
//   TESWaterSystem::Update hands out again in every update.
// - derive uses a neutral frame, so a classification never depends on the camera. Port/WaterPasses.h (FrameDescriptors) has the rest.
// - evaluate writes the material's own values, its colours in Linear Lighting's working space. The shader applies the frame's fog, water
//   lighting and SSR values to them from the water frame row (WaterSceneRows.cpp).

#include "Features/DrawcallLimitFix/Features/Water/Draw/WaterDraw.h"
#include "Features/DrawcallLimitFix/Features/Water/Port/WaterPort.h"
#include "Features/DrawcallLimitFix/Features/Water/Scene/WaterScene.h"
#include "Features/DrawcallLimitFix/Integrations/LinearLighting/LinearLighting.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Api/MaterialWrites.h"
#include "SceneRenderer/EngineAccess/Capture/SceneCapture.h"
#include "SceneRenderer/EngineAccess/Capture/SceneEvents.h"
#include "SceneRenderer/EngineAccess/Capture/SceneWriter.h"
#include "SceneRenderer/Extensions/ClassifyInputs.h"
#include "SceneRenderer/Extensions/MaterialPorts.h"
#include "SceneRenderer/Shading/ConstantEvaluator.h"
#include "SceneRenderer/Shading/LightingConstants.h"
#include "SceneRenderer/Shading/LightingDescriptors.h"
#include "SceneRenderer/Shading/MaterialPort.h"
#include "SceneRenderer/Shading/MaterialPortFrame.h"

#include <algorithm>
#include <cstring>
#include <string_view>

namespace DCLF::Features::Water::WaterScene
{
	namespace
	{
		// Water.hlsl's PerMaterial variables under DCLF, and each one's packoffset in floats. The scroll is a frame variable, so its block has none.
		enum VSVariable : std::uint32_t
		{
			kNormalsScroll0,
			kNormalsScroll1,
			kMaterialNormalsScale,
			kVSVariables
		};
		constexpr std::array<std::string_view, kVSVariables> kVSNames{ "NormalsScroll0", "NormalsScroll1", "MaterialNormalsScale" };
		constexpr std::array<std::uint8_t, kVSVariables> kVSPlaces{};
		constexpr std::uint64_t kVSBlock = 1ull << kMaterialNormalsScale;

		enum PSVariable : std::uint32_t
		{
			kMaterialShallowColor,
			kMaterialDeepColor,
			kMaterialReflectionColor,
			kMaterialFresnelRI,
			kBlendRadius,
			kVarAmounts,
			kNormalsAmplitude,
			kWaterParams,
			kMaterialFogAmount,
			kMaterialFogDistances,
			kDepthControl,
			kPSVariables
		};
		constexpr std::array<std::string_view, kPSVariables> kPSNames{ "MaterialShallowColor", "MaterialDeepColor", "MaterialReflectionColor", "MaterialFresnelRI",
			"BlendRadius", "VarAmounts", "NormalsAmplitude", "WaterParams", "MaterialFogAmount", "MaterialFogDistances", "DepthControl" };
		constexpr std::array<std::uint8_t, kPSVariables> kPSPlaces{ 0, 4, 8, 12, 16, 20, 24, 28, 31, 32, 36 };
		constexpr std::uint64_t kPSBlock = (1ull << kPSVariables) - 1;
		constexpr std::pair<std::uint32_t, std::uint32_t> kPSSized[] = { { kWaterParams, 3 }, { kMaterialFogAmount, 1 }, { kMaterialFogDistances, 2 } };

		const StageLayout& VSLayout()
		{
			static const StageLayout layout = MakeStageLayout(kVSVariables, {}, {});
			return layout;
		}

		const StageLayout& PSLayout()
		{
			static const StageLayout layout = MakeStageLayout(kPSVariables, kPSSized, {});
			return layout;
		}

		constexpr Api::MaterialFrameVariable ScrollVariable(std::uint32_t a_variable, std::uint16_t a_first)
		{
			const auto at = [&](std::uint16_t a_component) { return Api::MaterialFrameComponent{ .source = static_cast<std::uint16_t>(a_first + 4 * a_component) }; };
			return { .pixel = false, .variable = a_variable, .first = a_first, .end = static_cast<std::uint16_t>(a_first + 16), .components = { at(0), at(1), at(2), at(3) }, .wraps = true };
		}
		// TESWaterNormals::Update writes the scroll into the material every update, wrapped to [0, 1). No other record value reads those bytes.
		constexpr Api::MaterialFrameVariable kFrameVariables[] = {
			ScrollVariable(kNormalsScroll0, Port::kMaterialNormalScroll),
			ScrollVariable(kNormalsScroll1, Port::kMaterialNormalScroll + 16),
		};

		constexpr std::uint16_t kGlobalCubeByte = 0x17D;
		constexpr std::uint32_t kWrap = 3;         // SetupMaterial's address mode for the normal maps
		constexpr std::uint32_t kAnisotropic = 3;  // and filter mode
		constexpr std::uint32_t kBilinear = 1;     // the cube's filter mode, with address mode 0

		/** @brief Nothing of the camera, a fog of unit range and unit water lighting. */
		const Port::FrameInputs& NeutralFrame()
		{
			static const Port::FrameInputs frame{ .invFrameBufferRange = 1.0f, .renderWidth = 1, .renderHeight = 1, .waterLighting = { 1.0f, 1.0f, 1.0f, 1.0f }, .hasFog = true, .fogFar = 1.0f };
			return frame;
		}

		void CaptureWater(const Api::MaterialPortCapture& a_capture)
		{
			const auto& water = static_cast<const RE::BSWaterShaderProperty&>(a_capture.property);
			const std::uint32_t flags = water.waterFlags.underlying() & ~kWaterFlagUnderwater;
			a_capture.feature = flags & kFeatureFlagsMask;
			// The global cube is read as a frame texture.
			if (const auto* material = reinterpret_cast<const std::byte*>(a_capture.material);
				!material || *reinterpret_cast<const std::uint8_t*>(material + kGlobalCubeByte) || !*reinterpret_cast<void* const*>(material + kMaterialStaticReflection))
				a_capture.feature |= kFeatureGlobalCube;
			a_capture.emissive = nullptr;
			auto& values = a_capture.values;
			values[kValuePlane + 0] = water.plane.normal.x;
			values[kValuePlane + 1] = water.plane.normal.y;
			values[kValuePlane + 2] = water.plane.normal.z;
			values[kValuePlane + 3] = water.plane.constant;
		}

		void DeriveWater(Api::MaterialPortDerivation& a_derivation)
		{
			const auto& leaf = a_derivation.leaf;
			if (leaf.geometry)
				NoteWater(leaf.geometry->key);
			if (RefusalOf(a_derivation.property, leaf) != Refusal::None) {
				a_derivation.reason = Ineligible::WaterVariant;
				return;
			}
			const Port::PassShape shape{ .waterFlags = a_derivation.property.feature & kFeatureFlagsMask,
				.vertexDescLow = leaf.geometry ? static_cast<std::uint32_t>(leaf.geometry->shapeVertexDesc) : 0u };
			const auto passes = Port::DeriveRenderPasses(shape, 0, Port::kNeutralPassFrame);
			auto& out = *a_derivation.out;
			out = {};
			out.port = kMaterialKindWater;
			out.technique = 0;
			out.pass = passes.surfaceDescriptor;
			out.derivedPass = passes.surfaceDescriptor;
			out.rawVertex = passes.surfaceDescriptor;
			out.rawPixel = passes.surfaceDescriptor;
			out.vertex = passes.lookupDescriptor;
			out.pixel = passes.lookupDescriptor;
			a_derivation.reason = Ineligible::None;
		}

		bool EvaluateWater(Api::MaterialPortEvaluation& a_port)
		{
			if (a_port.Port() != kMaterialKindWater || a_port.Size() < Port::kMaterialBytes || !a_port.FrameSampled())
				return false;
			a_port.ResetRecord(kMaterialKindWater);
			const auto bytes = a_port.At<std::array<std::byte, Port::kMaterialBytes>>(0);
			Port::MaterialRow rows = Port::EvaluateMaterial(Port::MaterialBytes(bytes), NeutralFrame());
			if (const auto* space = Integrations::LinearLighting::FrameWorkingSpace(a_port.frame.contributors))
				for (std::size_t colour = 0; colour < 3; ++colour)
					Integrations::LinearLighting::ToWorking(*space, rows.ps[colour].data());
			const auto put = [](const StageLayout& a_layout, float* a_floats, std::uint32_t a_variable, const float* a_values) {
				std::copy_n(a_values, a_layout.size[a_variable], a_floats + a_layout.offset[a_variable]);
			};
			// A frame variable's first value. The frame's rows have the later ones.
			put(VSLayout(), a_port.VSFloats(), kNormalsScroll0, rows.vs[3].data());
			put(VSLayout(), a_port.VSFloats(), kNormalsScroll1, rows.vs[4].data());
			put(VSLayout(), a_port.VSFloats(), kMaterialNormalsScale, rows.vs[5].data());
			const auto putPS = [&](PSVariable a_variable, const float* a_values) { put(PSLayout(), a_port.PSFloats(), a_variable, a_values); };
			putPS(kMaterialShallowColor, rows.ps[0].data());
			putPS(kMaterialDeepColor, rows.ps[1].data());
			putPS(kMaterialReflectionColor, rows.ps[2].data());
			putPS(kMaterialFresnelRI, rows.ps[3].data());
			putPS(kBlendRadius, rows.ps[4].data());
			putPS(kVarAmounts, rows.ps[5].data());
			putPS(kNormalsAmplitude, rows.ps[6].data());
			putPS(kWaterParams, rows.ps[7].data());
			putPS(kMaterialFogAmount, &rows.ps[8][3]);
			putPS(kMaterialFogDistances, &rows.ps[10][2]);
			putPS(kDepthControl, rows.ps[11].data());

			// t1, t2, t7, t8 and the global cube at t3 are frame textures.
			const std::uint32_t pass = a_port.passDescriptor;
			if (!a_port.At<std::uint8_t>(kGlobalCubeByte) && a_port.HasTexture(kMaterialStaticReflection)) {
				a_port.BindTexture(3, a_port.View(kMaterialStaticReflection), 0);
				a_port.SetFilterMode(3, kBilinear);
			}
			const auto bindNormal = [&](std::uint32_t a_slot, std::uint16_t a_field) {
				// An empty slot would unpack to a normal that points down, so it reads white, as SetupGeometry binds it.
				if (a_port.HasTexture(a_field))
					a_port.BindTexture(a_slot, a_port.View(a_field), kWrap);
				else if (auto* white = a_port.frame.vanilla.defaultWhiteView)
					a_port.BindTexture(a_slot, white, kWrap);
				a_port.SetFilterMode(a_slot, kAnisotropic);
			};
			// SetupGeometry's samplers for the frame textures. The default is clamped and point-sampled.
			if (pass & Port::Flag::kReflections) {
				a_port.SetSamplerModes(10, 0, kBilinear);
				a_port.SetSamplerModes(11, 0, kBilinear);
			}
			// Every technique but LOD refracts under water, whatever its own Refractions bit.
			if ((pass & Port::Flag::kRefractions) || Port::TechniqueOf(pass) != Port::kTechniqueLod)
				a_port.SetSamplerModes(1, 0, kBilinear);
			const bool flowmap = (pass & Port::Flag::kFlowmap) != 0;
			if (flowmap)
				bindNormal(9, kMaterialFlowNormals);
			bindNormal(4, kMaterialNormal1);
			// A flowmap without BlendNormals binds only t4 for the surface, underwater and LOD techniques.
			const std::uint32_t technique = Port::TechniqueOf(pass);
			const bool onlyFirst = flowmap && !(pass & Port::Flag::kBlendNormals) && (technique == 0 || technique >= 8);
			if (!onlyFirst) {
				bindNormal(5, kMaterialNormal2);
				bindNormal(6, kMaterialNormal3);
			}
			return true;
		}

		// Written by the water object's per-frame update (SWF_HOOK_WATER_NORMALS_UPDATE).
		constexpr std::size_t kWaterNormalsMaterial = 0x28;  // BSWaterShaderMaterial*

		const RE::BSShaderMaterial* WaterNormalsMaterial(const void* a_object)
		{
			return a_object ? *reinterpret_cast<const RE::BSShaderMaterial* const*>(static_cast<const std::byte*>(a_object) + kWaterNormalsMaterial) : nullptr;
		}

		void TexturesInto(const RE::BSShaderMaterial* a_material, std::uintptr_t* a_out)
		{
			for (std::size_t i = 0; i < std::size(kMaterialTextureFields); ++i)
				a_out[i] = a_material ? *reinterpret_cast<const std::uintptr_t*>(reinterpret_cast<const std::byte*>(a_material) + kMaterialTextureFields[i]) : 0;
		}

		/**
		 * @brief The engine stores the normal textures into the material in place once they load, seconds after its capture. A change of the
		 * material or a texture is reported as a write. The normal scroll, written in every call, is a frame variable.
		 */
		void OnWaterNormalsUpdate(const SWF_EventHeader* a_event, std::uintptr_t* a_scratch, void*)
		{
			static_assert(1 + std::size(kMaterialTextureFields) <= SWF_SCRATCH_WORDS);
			const auto* material = WaterNormalsMaterial(SceneWriter::Arg<const void*>(a_event, 0));
			if (SceneWriter::IsPre(a_event)) {
				a_scratch[0] = reinterpret_cast<std::uintptr_t>(material);
				TexturesInto(material, a_scratch + 1);
				return;
			}
			std::array<std::uintptr_t, std::size(kMaterialTextureFields)> after{};
			TexturesInto(material, after.data());
			if (material && (reinterpret_cast<std::uintptr_t>(material) != a_scratch[0] || !std::equal(after.begin(), after.end(), a_scratch + 1)))
				Api::NoteMaterialWritten(material);
		}

		/**
		 * @brief The engine's water setup writes a shape's plane and flags into its property inline: TESWaterSystem::AddWater, then the cell
		 * attach's flowmap setup. A cell's water is attached and captured before both, so without this the record would keep a zero plane and the
		 * old flags for as long as the cell stays loaded.
		 */
		void PushWaterProperty(RE::NiAVObject* a_object)
		{
			auto* geometry = a_object ? a_object->AsGeometry() : nullptr;
			const auto* property = geometry ? geometry->GetGeometryRuntimeData().shaderProperty.get() : nullptr;
			if (!property || !netimmerse_cast<const RE::BSWaterShaderProperty*>(property))
				return;
			Scene::PushPropertyChange(property, SceneCapture::PropertyRecord::kFlags | SceneCapture::PropertyRecord::kMaterialOther |
													SceneCapture::PropertyRecord::kProjected);
		}

		/**
		 * @brief AddWater ends by copying the shape's plane, flags and material to the displacement mesh, which may have been captured before that.
		 * The mesh is only reachable from the shape's new water object.
		 */
		void OnWaterAdd(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			auto* system = SceneWriter::Arg<RE::TESWaterSystem*>(a_event, 0);
			auto* shape = SceneWriter::Arg<RE::NiAVObject*>(a_event, 1);
			PushWaterProperty(shape);
			if (!system || !shape)
				return;
			RE::BSSpinLockGuard guard(system->lock);  // recursive: the call takes it too
			const auto& objects = system->waterObjects;
			for (auto i = objects.size(); i-- > 0;)
				if (const auto& object = objects[i]; object && object->shape.get() == shape) {
					if (object->displacement)
						PushWaterProperty(object->displacement->displacementGeometry.get());
					return;
				}
		}

		void OnWaterFlowmap(const SWF_EventHeader* a_event, std::uintptr_t*, void*) { PushWaterProperty(SceneWriter::Arg<RE::NiAVObject*>(a_event, 2)); }

		void SampleWaterShading(Api::MaterialPortShading& a_shading)
		{
			auto& row = a_shading.out;
			row.shading = {};
			row.written = 0;
			row.padding = 0u;
			std::fill(std::begin(row.featureBlock), std::end(row.featureBlock), 0.0f);
		}
	}

	Refusal RefusalOf(const SceneCapture::PropertyRecord& a_property, const SceneCapture::LeafView& a_leaf)
	{
		if (a_leaf.Skinned())
			return Refusal::Skinned;
		if (a_property.feature & kWaterFlagWading)
			return Refusal::Wading;
		return Extensions::ClassifyInputOn(Api::ClassifyInput::LightLimitFix) ? Refusal::None : Refusal::NoLightLimitFix;
	}

	void RegisterPort(Api::InstallContext& a_context)
	{
		static const Api::MaterialPortContribution port{
			.kind = kMaterialKindWater,
			.name = "water",
			.shaderType = static_cast<std::uint8_t>(RE::BSShader::Type::Water),
			.propertyRtti = []() -> const void* { return REL::Relocation<const RE::NiRTTI*>{ RE::BSWaterShaderProperty::Ni_RTTI }.get(); },
			.materialVtable = []() -> const void* { return reinterpret_cast<const void*>(RE::VTABLE_BSWaterShaderMaterial[0].address()); },
			.materialBytes = static_cast<std::uint32_t>(Port::kMaterialBytes),
			.textureFields = kMaterialTextureFields,
			.vs = { .variables = kVSVariables, .groups = { 0, kVSBlock, 0 }, .first = { 0, kMaterialNormalsScale, 0 }, .names = kVSNames, .places = kVSPlaces },
			.ps = { .variables = kPSVariables, .sized = kPSSized, .groups = { 0, kPSBlock, 0 }, .first = { 0, kMaterialShallowColor, 0 }, .names = kPSNames, .places = kPSPlaces },
			.rules = { .passEnumBase = Port::kSurfacePassBase, .cubeSlots = 1u << 3, .techniqueRows = false, .rawPermutation = true },
			.frameVariables = kFrameVariables,
			.capture = &CaptureWater,
			.derive = &DeriveWater,
			.evaluate = &EvaluateWater,
			.shading = &SampleWaterShading,
		};
		a_context.RegisterMaterialPort(port);
		SceneWriter::FollowCall(SWF_HOOK_WATER_NORMALS_UPDATE, &OnWaterNormalsUpdate);
		SceneWriter::FollowCall(SWF_HOOK_WATER_ADD, &OnWaterAdd, SWF_PHASE_POST);
		SceneWriter::FollowCall(SWF_HOOK_WATER_FLOWMAP, &OnWaterFlowmap, SWF_PHASE_POST);
	}
}
