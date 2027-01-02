// The menu scenes' draws: what a menu scene's Lighting draws bind,
// computed by CS from the menu's scene graph, its scene node's lights and camera, through DCLF's ports (EvaluateTechnique,
// MaterialPort, GeometryPort) and Light Limit Fix's light rows. No engine setup function runs. Addresses are AE 1.6.1170's.
// This is a second evaluation beside the scene's: a menu's objects have no scene record, which is what the scene's evaluator reads. A change
// to a shader's constants goes into both.

#include <DirectXTex.h>

#include "Features/DrawcallLimitFix/Features/Effects/EffectConstants.h"
#include "Features/DrawcallLimitFix/Features/Effects/EffectDescriptors.h"
#include "Features/DrawcallLimitFix/Features/MenuViews/MenuScenes.h"
#include "Features/DrawcallLimitFix/Features/MenuViews/MenuViews.h"
#include "Features/DrawcallLimitFix/Features/MenuViews/SceneWalk.h"
#include "Features/DrawcallLimitFix/Features/Particles/ParticleSnapshots.h"
#include "Features/DrawcallLimitFix/Features/ShadowMask/ShadowMask.h"
#include "Features/DrawcallLimitFix/Integrations/LinearLighting/LinearLighting.h"
#include "SceneRenderer/Api/LightVolumes.h"
#include "SceneRenderer/EngineAccess/Capture/SceneCapture.h"
#include "SceneRenderer/EngineAccess/Family/DrawHelpers.h"
#include "SceneRenderer/EngineAccess/Lifetime.h"
#include "SceneRenderer/EngineAccess/SkinMesh.h"
#include "SceneRenderer/EngineAccess/SkinPalettes.h"
#include "SceneRenderer/Extensions/MaterialPorts.h"
#include "SceneRenderer/Extensions/ObjectContributors.h"
#include "SceneRenderer/Extensions/PaletteRows.h"
#include "SceneRenderer/Extensions/QuadPattern.h"
#include "SceneRenderer/Gpu/FrameValues.h"
#include "SceneRenderer/Gpu/GpuResources.h"
#include "SceneRenderer/Gpu/Pipelines/EngineStates.h"
#include "SceneRenderer/Handoff/ShadowViews.h"
#include "SceneRenderer/Render/FrameDriver.h"
#include "SceneRenderer/Render/Resources/GpuLayouts.h"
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
#include "Snapshot/ShadowCameras.h"

#include "EnginePorts/ImageSpace/ImageSpace.h"
#include "EnginePorts/Pipeline/Descriptions.h"
#include "EnginePorts/Scaleform/Scaleform.h"
#include "EnginePorts/Skeleton/Skeleton.h"
#include "EnginePorts/Textures/GpuTextures.h"
#include "EnginePorts/Tripwire/Tripwire.h"
#include "EnginePorts/UiTargets.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "Features/HairSpecular.h"
#include "Features/LightLimitFix.h"
#include "Features/LinearLighting.h"
#include "Globals.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/MemoryDemand.h"
#include "RenderGraph/Frame/TapErrors.h"
#include "RenderGraph/Frame/Variables.h"
#include "RenderGraph/FrameClock.h"
#include "RenderGraph/Native/Native.h"
#include "RenderGraph/Native/WorldPass.h"
#include "SceneRenderer/Render/Dropped.h"
#include "SceneRenderer/Settings/Switches.h"
#include "ShaderCache.h"
#include "Snapshot/CoreFrame.h"
#include "Snapshot/EngineReads.h"
#include "State.h"
#include "TruePBR.h"
#include "Utils/Logging.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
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
		/** @brief A Lighting draw's constants and material record. */
		struct LightingResult
		{
			LightingSceneConstants constants{};
			MaterialRecord record{};
		};

		/** @brief CS's permutation block for a draw: the extra shader descriptor and Linear Lighting's two words, as CS's hooks set them. */
		struct Permutation
		{
			std::uint32_t extra = 0, baseTextureIsWorking = 0, renderToUI = 0;
		};

		/** @brief The engine's Lighting shader object. Null before the engine makes it. */
		RE::BSShader* LightingShader()
		{
			static const REL::Relocation<RE::BSShader**> shader{ REL::Offset(Engine::Address::kLightingShader) };
			return *shader.get();
		}

		/** @brief The engine's Effect shader object. Null before the engine makes it. */
		RE::BSShader* EffectShader()
		{
			static const REL::Relocation<RE::BSShader**> shader{ REL::Offset(Effects::Address::kEffectShader) };
			return *shader.get();
		}

		/** @brief The FrameBuffer rows after the camera's: the frame's ratios, and row 42's inverse gamma. */
		void FrameTailRows(float (*a_out)[4])
		{
			Snapshot::FrameCamera::WriteFullSizeRatios(Snapshot::Core().drClampOffset, &a_out[0][0]);
			const float params[4]{ Snapshot::Core().inverseGamma, 1.0f, 0.0f, 0.0f };
			std::memcpy(a_out[42], params, sizeof(params));
		}

		/** @brief Packs one constant group into rows at a_table's places. */
		void Pack(const ConstantBlock& a_block, const StageLayout& a_layout, std::span<const std::uint8_t> a_table, std::uint64_t a_group, std::uint32_t a_first,
			float (*a_rows)[4], std::uint32_t a_count)
		{
			std::array<std::byte, 1024> bytes{};
			PackConstantGroup(a_block, a_layout, a_table, a_group, a_first, bytes);
			std::memcpy(a_rows, bytes.data(), a_count * 16);
		}

		/**
		 * @brief SetupGeometry's World with Community Shaders' world-space patch: rotation times scale, the translation less a_eye. A
		 * particle system's model centre a_centre is folded into the translation, as ParticleSnapshots' placement does.
		 */
		void WorldRows(const RE::NiTransform& a_world, const RE::NiPoint3& a_eye, float* a_out, const RE::NiPoint3& a_centre = {})
		{
			const auto& r = a_world.rotate.entry;
			const float s = a_world.scale;
			const float c[3]{ a_centre.x, a_centre.y, a_centre.z };
			const float t[3]{ a_world.translate.x, a_world.translate.y, a_world.translate.z };
			const float e[3]{ a_eye.x, a_eye.y, a_eye.z };
			for (int i = 0; i < 3; ++i) {
				a_out[i * 4 + 0] = r[i][0] * s;
				a_out[i * 4 + 1] = r[i][1] * s;
				a_out[i * 4 + 2] = r[i][2] * s;
				a_out[i * 4 + 3] = (r[i][0] * c[0] + r[i][1] * c[1] + r[i][2] * c[2]) * s + t[i] - e[i];
			}
		}

		/** @brief a_point in the model space of a_world: the inverse world (AE 76220) applied to it. */
		std::array<float, 3> ModelPoint(const RE::NiTransform& a_world, const RE::NiPoint3& a_point)
		{
			const auto& r = a_world.rotate.entry;
			const auto offset = a_point - a_world.translate;
			const float inverseScale = 1.0f / a_world.scale;
			std::array<float, 3> out;
			for (int i = 0; i < 3; ++i)
				out[i] = (r[0][i] * offset.x + r[1][i] * offset.y + r[2][i] * offset.z) * inverseScale;
			return out;
		}

		/**
		 * @brief The alpha test reference the batch renderer sets for an alpha property (AE 108317): its threshold times the shader property's
		 * alpha, whole, times the exe's 1/255 (0x3B808081).
		 */
		float AlphaRefOf(const RE::NiAlphaProperty& a_alpha, float a_propertyAlpha = 1.0f)
		{
			return std::trunc(static_cast<float>(a_alpha.alphaThreshold) * a_propertyAlpha) * std::bit_cast<float>(0x3B808081u);
		}

		/**
		 * @brief The alpha test reference with the exe's bias: the threshold times 1/255 plus a bias just under it (the constants at
		 * AE 188104 and AE 255217); a threshold of 4 adds 1/255 more.
		 */
		float BiasedAlphaRefOf(std::uint8_t a_threshold)
		{
			constexpr float kStep = std::bit_cast<float>(0x3B808081u), kBias = std::bit_cast<float>(0x3B80802Cu);
			float ref = static_cast<float>(a_threshold) * kStep + kBias;
			if (a_threshold == 4)
				ref += kStep;
			return ref;
		}

		float BiasedAlphaRefOf(const RE::NiAlphaProperty& a_alpha)
		{
			return BiasedAlphaRefOf(a_alpha.alphaThreshold);
		}

		/** @brief Whether a_geometry is a particle system, of camera-facing quads or of strips. */
		bool IsParticles(const RE::BSGeometry& a_geometry, std::uint32_t a_pass)
		{
			namespace EF = Effects::EffectFlag;
			return (a_pass & (EF::Particles | EF::StripParticles)) && netimmerse_cast<const RE::NiParticleSystem*>(&a_geometry) != nullptr;
		}

		/** @brief The point light rows (c15, c22, c29.xy) for a pass outside the world, with Light Limit Fix's values, or the engine's (AE 107313)
		 * in Linear Lighting's working space while that is off. Returns the shadow lights' mask channels, each at its light's row: a light Light Limit Fix has turned off takes no row. */
		std::array<float, 4> PointLightRows(const Lights& a_lights, const RE::NiPoint3& a_eye, LightingSceneConstants& a_out)
		{
			std::array<float, 4> channels{};
			const auto channelOf = [&](std::uint32_t a_light) {
				return static_cast<float>(static_cast<const RE::BSShadowLight*>(a_lights.lights[a_light])->GetRuntimeData().maskIndex);
			};
			auto& llf = globals::features::lightLimitFix;
			constexpr std::uint32_t kPositions = 15, kColours = 22, kCount = 29, kMaxLights = 7;
			std::uint32_t count = 0, shadows = 0;
			for (std::uint32_t i = 1; i < a_lights.count && count < kMaxLights; ++i) {
				auto* bsLight = a_lights.lights[i];
				auto* niLight = bsLight ? bsLight->light.get() : nullptr;
				if (!niLight)
					continue;
				const auto& engine = niLight->GetLightRuntimeData();
				float radius = engine.radius.x, fade = engine.fade;
				const auto& linear = globals::features::linearLighting;
				const auto diffuse = linear.loaded ? linear.LightColorToWorking(niLight) : engine.diffuse;
				float3 colour{ diffuse.red, diffuse.green, diffuse.blue };
				if (llf.loaded) {
					const auto light = llf.ProcessLight(bsLight, niLight);
					if (light.lightFlags.any(LightLimitFix::LightFlags::Disabled))
						continue;
					radius = light.radius;
					fade = light.fade;
					colour = light.color;
				}
				fade *= bsLight->lodDimmer;
				const auto position = niLight->world.translate - a_eye;
				const float row0[4]{ position.x, position.y, position.z, radius };
				const float row1[4]{ colour.x * fade, colour.y * fade, colour.z * fade, 0.0f };
				std::memcpy(a_out.psGeometry[kPositions + count], row0, 16);
				std::memcpy(a_out.psGeometry[kColours + count], row1, 16);
				// The shadow lights come first, from place 1.
				if (i <= a_lights.shadow) {
					if (count < channels.size())
						channels[count] = channelOf(i);
					++shadows;
				}
				++count;
			}
			a_out.psGeometry[kCount][0] = static_cast<float>(count);
			// The technique's count (GeometryPort) includes the shadow lights that took no row, and the shader masks that many of the first rows.
			a_out.psGeometry[kCount][1] = std::min(a_out.psGeometry[kCount][1], static_cast<float>(shadows));
			return channels;
		}
	}

	Inputs SampleInputs(const RE::UI3DSceneManager& a_manager, const RE::NiCamera& a_camera, bool a_shadowMaps)
	{
		// DirLightColor scales by the ImageSpace data's HDR multiplier. MistMenu's scenes (main menu, loading model) have no world update
		// behind them, so the engine's draws read the override's (manager +0xB0), which its last render copied into the current data
		// (AE 105687). Over a world, the game's blend replaces the current data each update.
		const auto* imageSpace = RE::ImageSpaceManager::GetSingleton();
		const auto* override = imageSpace && a_manager.GetSchemeData().currentlightScheme == RE::INTERFACE_LIGHT_SCHEME::kLoading ?
		                           imageSpace->GetOverrideBaseData() :
		                           nullptr;
		auto in = SampleSceneInputs(a_manager.GetRuntimeData().shadowSceneNode, a_camera, override ? &override->hdr.sunlightScale : nullptr);
		in.shadowMaps = a_shadowMaps;
		// NiAlphaAccumulator::sortByClosestPoint (+0x51) of the colour pass's accumulator.
		const auto* accumulator = a_manager.unk10.get();
		in.closestPoint = accumulator && reinterpret_cast<const std::uint8_t*>(accumulator)[0x51] != 0;
		return in;
	}

	Inputs SampleSceneInputs(const RE::ShadowSceneNode* a_sceneNode, const RE::NiCamera& a_camera, const float* a_hdrOverride,
		GeometryPort::Units a_units)
	{
		Inputs in;
		in.eye = a_camera.world.translate;
		in.sceneNode = a_sceneNode;
		in.technique = SampleTechniqueInputs();
		// A menu scene draws at the display size after the upscale, and its shadow mask fills the render-sized kSHADOW_MASK: the mask's
		// coordinates are the pixel's over the display.
		if (in.technique.shadowMaskSized) {
			const auto display = ::RenderGraph::Frame::Vars::Written(::RenderGraph::Frame::Vars::DisplaySize());
			if (display.width && display.height)
				in.technique.shadowMaskInverseSize = { 1.0f / static_cast<float>(display.width), 1.0f / static_cast<float>(display.height) };
		}
		// The engine's render makes the menu's scene node the current scene graph for its draws; SetupTechnique's fog is that node's.
		SampleFog(in.sceneNode, in.technique);
		in.pipeline = GeometryPort::SamplePipelineFrame(in.sceneNode ? in.sceneNode->GetRuntimeData().sunLight : nullptr, a_hdrOverride, a_units);
		// The material port reads the engine's Lighting shader object, which DCLF captures only in a world frame.
		if (!EngineShaders::Lighting())
			if (auto* lighting = LightingShader(); lighting && lighting->shaderType.get() == RE::BSShader::Type::Lighting)
				EngineShaders::SetLighting(lighting);
		in.material = MaterialPort::SampleFrame();
		if (a_units == GeometryPort::Units::Engine)
			Integrations::LinearLighting::DropWorkingSpace(in.material.contributors);
		Snapshot::FrameCamera::Capture(a_camera, in.camera);
		return in;
	}

	namespace
	{
		/**
		 * @brief TextureProj's rows for a pass without a projection of its own: the columns of World x the ProjectedUV projection, or, for
		 * an Envmap pass, of the projection alone. World is absolute, as SetupGeometry (AE 107300) puts the eye back into it.
		 */
		std::array<float, 12> ProjectionRows(const RE::NiTransform& a_world, bool a_projectionAlone)
		{
			constexpr auto& projection = kProjectedUvProjection;
			std::array<float, 12> rows{};
			float world[12];
			WorldRows(a_world, {}, world);
			for (std::uint32_t c = 0; c < 3; ++c)
				for (std::uint32_t k = 0; k < 4; ++k) {
					float& out = rows[c * 4 + k];
					if (a_projectionAlone)
						out = projection[k * 4 + c];
					else
						for (std::uint32_t j = 0; j < 3; ++j)
							out += world[j * 4 + k] * projection[j * 4 + c];
				}
			return rows;
		}

		/** @brief A draw's lights as GetRenderPasses gives a menu pass: the scene node's sun, its shadow lights, then its point lights. */
		void SelectLights(const Inputs& a_in, const RE::BSGeometry& a_geometry, Lights& a_out)
		{
			a_out = {};
			if (!a_in.sceneNode)
				return;
			const auto& data = a_in.sceneNode->GetRuntimeData();
			const auto push = [&](RE::BSLight* a_light) {
				if (a_out.count < a_out.lights.size())
					a_out.lights[a_out.count++] = a_light;
			};
			// A light reaches a geometry whose bound its radius touches.
			const auto lights = [&](const RE::BSLight& a_light) {
				const auto* niLight = a_light.light.get();
				const auto d = niLight->world.translate - a_geometry.worldBound.center;
				const float reach = niLight->GetLightRuntimeData().radius.x + a_geometry.worldBound.radius;
				return d.x * d.x + d.y * d.y + d.z * d.z <= reach * reach;
			};
			push(data.sunLight);
			// The local map's land passes take no other light (their point light rows stay empty).
			if (a_in.localMap)
				return;
			for (const auto& light : data.activeShadowLights)
				if (light && light->light && lights(*light)) {
					push(light.get());
					++a_out.shadow;
				}
			for (const auto& light : data.activeLights)
				if (light && light->light && lights(*light))
					push(light.get());
		}
	}

	void FrameRows(const Inputs& a_in, float (*a_out)[4])
	{
		CameraFrameRows(a_in.camera.view, a_in.camera.proj, a_in.camera.viewProj, a_in.eye, a_out);
	}

	void CameraFrameRows(const std::array<float, 16>& a_view, const std::array<float, 16>& a_proj, const std::array<float, 16>& a_viewProj, const RE::NiPoint3& a_eye,
		float (*a_out)[4])
	{
		std::memset(a_out, 0, kFrameBytes);
		Snapshot::FrameCamera::WriteCamera(a_view, a_proj, a_viewProj, a_eye, { 0.0f, 0.0f }, nullptr, &a_out[0][0]);
		FrameTailRows(a_out);
	}

	namespace
	{
		/**
		 * @brief The alpha GetRenderPasses gives a Lighting property: its material's. The engine also multiplies the fade node's fade in,
		 * which follows the world camera's distance and is not updated for a menu's scene here.
		 */
		float LightingAlphaOf(const RE::BSShaderProperty& a_property)
		{
			const auto* material = static_cast<const RE::BSLightingShaderMaterialBase*>(a_property.material);  // lifetime-ok: the held property's own material
			return material ? material->materialAlpha : 1.0f;
		}
	}

	bool LightingFactsOf(const Inputs& a_in, const RE::BSGeometry& a_geometry, LightingFacts& a_out, std::string& a_why, bool a_layer)
	{
		a_out = {};
		const auto* property = netimmerse_cast<const RE::BSLightingShaderProperty*>(a_layer ? LayerPropertyOf(a_geometry) : a_geometry.GetGeometryRuntimeData().shaderProperty.get());
		if (!property || !property->material) {
			a_why = "not a Lighting property with a material";
			return false;
		}

		// The pass descriptor: derived from the scene graph, with the shadow lights' bits GetRenderPasses adds from the pass's lights.
		SelectLights(a_in, a_geometry, a_out.lights);
		{
			SceneCapture::LiveLeaf leaf(a_geometry);
			const auto* record = a_layer ? leaf.view.layer : leaf.view.property;
			LightingDescriptors derived{};
			const auto reason = record ? DeriveLightingDescriptors(*record, leaf.view, nullptr, derived, a_layer) : Ineligible::NotLightingShader;
			if (derived.derivedPass == kNotDerived) {
				a_out.emptyOverlay = reason == Ineligible::EmptyOverlay;
				a_why = std::format("no pass descriptor ({})", kIneligibleNames[static_cast<std::size_t>(reason)]);
				return false;
			}
			a_out.pass = derived.derivedPass;
			a_out.rawPixel = derived.rawPixel;
			const Api::LightingJoinView join{ *record, leaf.view, leaf.view.node->facts, record->contributorBits };
			a_out.extraFeature = Api::LightingKeyPermutation(Api::LightingKeyBitsOf(join));
			if (a_out.pass & ::TruePBR::PassPbrMato)
				a_out.materialObject = static_cast<std::uint32_t>(Api::ProjectedValueOf(join));
			if (a_out.pass & static_cast<std::uint32_t>(SIE::ShaderCache::LightingShaderFlags::ProjectedUV)) {
				auto& projected = a_out.projected.emplace();
				projected.rows[kExtraRowLandBlend * 4] = WriteProjectedRows(leaf.view, *record, (a_out.pass >> 24) & 0x3f, projected.rows);
				std::array<float, 3> landBlend;
				CaptureExtrasInputs(landBlend, projected.globals);
				projected.textures = Scene::FrameView::ProjectedTextures::Of(CS_ENGINE_READ(GraphicsState, RE::BSGraphics::State::GetSingleton()));
				if (projected.textures.valid) {
					D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
					projected.textures.views[0]->GetDesc(&desc);
					projected.diffuseSRGB = DirectX::IsSRGB(desc.Format);
				}
			}
			// Without shadow maps a shadow light is a plain light of the pass (GetRenderPasses reads the colour accumulator's +0x178). The raw
			// pixel descriptor takes the same bits: DefShadow reaches the shader through CS's permutation block.
			if (a_out.lights.shadow && a_in.shadowMaps) {
				const std::uint32_t bits = (1u << 14) | ((a_out.lights.shadow & 7u) << 6);
				a_out.pass |= bits;
				a_out.rawPixel |= bits;
			}
		}
		LightingShaderDescriptors(a_out.pass, false, a_out.vertex, a_out.pixel);
		// The land build has no glints, and Landscape Seams never runs in an ORG Lighting build (LandscapeSeams::IsActive). Their bits would only
		// name a second, identical program.
		if (a_in.localMap && property->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kMultiTextureLandscape)) {
			using LF = SIE::ShaderCache::LightingShaderFlags;
			constexpr auto kUnused = static_cast<std::uint32_t>(LF::LandscapeSeams) | static_cast<std::uint32_t>(LF::AnisoLighting);
			for (auto* d : { &a_out.pass, &a_out.pixel, &a_out.rawPixel })
				*d &= ~kUnused;
		}
		if (!MaterialPort::Capture(*property->material, a_out.material, &a_out.materialOwners)) {
			a_why = "the material port does not cover its material";
			return false;
		}
		a_out.world = a_geometry.world;
		a_out.previousWorld = a_geometry.previousWorld;
		a_out.radius = a_geometry.worldBound.radius;
		SampleShading(&a_geometry, *property, a_out.pass, false, a_out.shading, a_in.localMap);
		a_out.shading.shading.materialData[2] = LightingAlphaOf(*property);
		a_out.hairNormalFlow = HairSpecular::HasNormalFlow(property);
		a_out.waterReflection = static_cast<const RE::BSLightingShaderMaterialBase*>(property->material)->diffuseRenderTargetSourceIndex == RE::RENDER_TARGETS::kWATER_REFLECTIONS;
		return true;
	}

	namespace
	{
		/**
		 * @brief The Lighting draw of a_facts as SetupTechnique, SetupMaterial and SetupGeometry would bind it. False, with why, when it
		 * cannot be made.
		 */
		bool ComputeLighting(const Inputs& a_in, const LightingFacts& a_facts, LightingResult& a_out, std::string& a_why)
		{
			a_out = {};
			const auto vsTable = LightingVSPlaces();
			const auto psTable = LightingPSPlaces(a_facts.pixel);
			auto& c = a_out.constants;
			const auto& vsLayout = LightingVSLayout();
			const auto& psLayout = LightingPSLayout();

			// PerTechnique (SetupTechnique).
			TechniqueConstants technique{};
			EvaluateTechnique(a_facts.pass, a_in.technique, technique);
			Pack(technique.vs, vsLayout, vsTable, kVSGroups[kPerTechnique], kVSFirstVariable[kPerTechnique], c.vsTechnique, kLightingVSTechniqueRows);
			Pack(technique.ps, psLayout, psTable, kPSGroups[kPerTechnique], kPSFirstVariable[kPerTechnique], c.psTechnique, kLightingPSTechniqueRows);

			// PerMaterial (SetupMaterial, with Community Shaders' hooks as the port's contributors, Linear Lighting's SpecularColor among them).
			if (!MaterialPort::Evaluate(a_facts.material, a_facts.pass, a_in.material, a_out.record)) {
				a_why = "the material port does not cover its material";
				return false;
			}
			Pack(a_out.record.vs, vsLayout, vsTable, kVSGroups[kPerMaterial], kVSFirstVariable[kPerMaterial], c.vsMaterial, kLightingVSMaterialRows);
			Pack(a_out.record.ps, psLayout, psTable, kPSGroups[kPerMaterial], kPSFirstVariable[kPerMaterial], c.psMaterial, kLightingPSMaterialRows);

			// PerGeometry (SetupGeometry): the pipeline's frame values from the menu's scene node, then the object's.
			GeometryConstants geometry{};
			if (!GeometryPort::PipelineGeometryConstants(a_facts.pass, a_in.pipeline, geometry)) {
				a_why = "the menu's scene node has no sun light";
				return false;
			}
			WorldRows(a_facts.world, a_in.eye, &geometry.vs.floats[vsLayout.offset[kVSWorld]]);
			WorldRows(a_facts.previousWorld, a_in.previousEye, &geometry.vs.floats[vsLayout.offset[kVSPreviousWorld]]);
			const auto& shading = a_facts.shading;
			for (std::uint32_t i = 0; i < 4; ++i)
				if (shading.written & (1u << i))
					geometry.ps.floats[psLayout.offset[kPSMaterialData] + i] = shading.shading.materialData[i];
			for (std::uint32_t i = 0; i < 3; ++i)
				if (shading.written & (0x10u << i))
					geometry.ps.floats[psLayout.offset[kPSEmitColor] + i] = shading.shading.emitColor[i];
			if (shading.written & 0x80u)
				geometry.ps.floats[psLayout.offset[kPSSSRParams] + 3] = shading.shading.ssrSpecular;
			if (const auto& projected = a_facts.projected) {
				const float mode = projected->rows[kExtraRowLandBlend * 4];
				const auto made = ProjectionRows(a_facts.world, mode == kTextureProjProjection);
				const float* rows = mode == kTextureProjShape ? &projected->rows[kExtraRowTextureProj * 4] : made.data();
				std::copy_n(rows, 12, &geometry.vs.floats[vsLayout.offset[kVSTextureProj]]);
				const float* params = &projected->rows[kExtraRowProjectedParams * 4];
				for (std::uint32_t i = 0; i < 2; ++i)
					std::copy_n(params + i * 4, 4, &geometry.ps.floats[psLayout.offset[kPSProjectedUVParams + i]]);
				std::copy_n(projected->globals.data(), 4, &geometry.ps.floats[psLayout.offset[kPSProjectedUVParams + 2]]);
				// A slot SetupMaterial wrote keeps its texture, as in DCLF's main pass.
				for (std::size_t i = 0; projected->textures.valid && i < projected->textures.kSlots.size(); ++i) {
					const std::uint32_t slot = projected->textures.kSlots[i];
					if ((a_out.record.textureWritten >> slot) & 1)
						continue;
					a_out.record.textures[slot] = projected->textures.views[i];
					a_out.record.addressModes[slot] = 3;
					a_out.record.filterModes[slot] = 1;
					a_out.record.textureWritten |= 1u << slot;
				}
			}
			Pack(geometry.vs, vsLayout, vsTable, kVSGroups[kPerGeometry], kVSFirstVariable[kPerGeometry], c.vsGeometry, kLightingVSGeometryRows);
			Pack(geometry.ps, psLayout, psTable, kPSGroups[kPerGeometry], kPSFirstVariable[kPerGeometry], c.psGeometry, kLightingPSGeometryRows);
			// The point light rows replace what the pipeline block left there.
			for (std::uint32_t r = 15; r < 29; ++r)
				for (std::uint32_t i = 0; i < 4; ++i)
					c.psGeometry[r][i] = 0.0f;
			const auto maskChannels = PointLightRows(a_facts.lights, a_in.eye, c);
			if (a_in.shadowMaps && a_facts.lights.shadow)
				// The point light routine (AE 107313) zeroes ShadowLightMaskSelect, then gives each shadow light its mask channel.
				std::ranges::copy(maskChannels, &c.psGeometry[0][0] + psTable[kPSShadowLightMaskSelect]);
			// An actor's shape keeps its character light in a menu. Its t11 is the world's adapted luminance, which the lighting does not
			// sample (only projected UV noise does), so the slot is null, as DCLF's main pass has it.
			constexpr std::uint32_t kCharacterLightSlot = 11;
			if (MaterialSources::FrameCharacterLight(a_facts.pass))
				a_out.record.textures[kCharacterLightSlot] = nullptr;
			// A pass with shadow bits reads the shadow mask in t14 (SetupTechnique): clamped, with the technique's filter.
			if (technique.shadowMask && technique.shadowMaskTexture) {
				a_out.record.textures[kShadowMaskSlot] = technique.shadowMaskTexture;
				a_out.record.addressModes[kShadowMaskSlot] = 0;
				a_out.record.filterModes[kShadowMaskSlot] = technique.filterModes[kShadowMaskSlot];
				a_out.record.textureWritten |= 1u << kShadowMaskSlot;
			}
			return true;
		}

		/** @brief CS's permutation block every menu draw starts from: the frame's bits, without those that are a draw's own. */
		Permutation MenuPermutation()
		{
			using Extra = State::ExtraShaderDescriptors;
			Permutation out;
			out.extra = globals::state->permutationData.ExtraShaderDescriptor &
			            ~(static_cast<std::uint32_t>(Extra::InWorld) | static_cast<std::uint32_t>(Extra::SourceAlphaBlend) | static_cast<std::uint32_t>(Extra::ProjectedTextureIsSRGB) | static_cast<std::uint32_t>(Extra::HairNormalFlow));
			// A menu scene is shown as UI, so with linear lighting its shaders write display values.
			auto& linear = globals::features::linearLighting;
			out.renderToUI = linear.loaded && linear.IsLinearLightingActive() ? 1u : 0u;
			return out;
		}

		/** @brief The permutation block of a Lighting draw. */
		Permutation PermutationOf(const LightingFacts& a_facts)
		{
			auto out = MenuPermutation();
			if (a_facts.hairNormalFlow)
				out.extra |= static_cast<std::uint32_t>(State::ExtraShaderDescriptors::HairNormalFlow);
			if (a_facts.projected && a_facts.projected->diffuseSRGB)
				out.extra |= static_cast<std::uint32_t>(State::ExtraShaderDescriptors::ProjectedTextureIsSRGB);
			// With RenderToUI set only a water reflection source is in working space.
			out.baseTextureIsWorking = out.renderToUI && a_facts.waterReflection;
			return out;
		}

		/** @brief The permutation block of an Effect draw of a_geometry, whose properties a_facts holds when it is a membrane. */
		Permutation EffectPermutationOf(const RE::BSGeometry& a_geometry, const MembraneFacts* a_facts)
		{
			auto out = MenuPermutation();
			if (!out.renderToUI)
				return out;
			bool decodes = false;
			if (a_facts)
				decodes = a_facts->alpha && LinearLighting::DecodesSourceAlpha(a_facts->flags, a_facts->alphaFlags);
			else {
				const auto& runtime = a_geometry.GetGeometryRuntimeData();
				const auto* property = runtime.shaderProperty.get();
				const auto* alpha = runtime.alphaProperty.get();
				decodes = property && alpha && LinearLighting::DecodesSourceAlpha(property->flags.underlying(), alpha->alphaFlags);
			}
			if (decodes)
				out.extra |= static_cast<std::uint32_t>(State::ExtraShaderDescriptors::SourceAlphaBlend);
			return out;
		}
	}

	std::vector<float> BoneRows(const RE::BSGeometry& a_geometry)
	{
		std::vector<float> out;
		auto* skin = a_geometry.GetGeometryRuntimeData().skinInstance.get();
		if (!skin)
			return out;
		// The update also makes the matrices: a skin no engine draw reads has none before it.
		SkinPalettes::Update(skin, a_geometry.world);
		const std::uint32_t rows = skin->numMatrices * SkinPalettes::kRowsPerBone;
		const float *current = nullptr, *previous = nullptr;
		if (!SkinPalettes::Fits(rows) || !SkinPalettes::Of(a_geometry, rows, current, previous))
			return out;
		out.reserve(std::size_t(rows) * 8);
		for (std::uint32_t row = 0; row < rows; ++row) {
			out.insert(out.end(), previous + row * 4, previous + row * 4 + 4);
			out.insert(out.end(), current + row * 4, current + row * 4 + 4);
		}
		return out;
	}

	namespace
	{
		/** @brief An Effect constant variable's floats in a block. */
		float* Variable(ConstantBlock& a_block, const StageLayout& a_layout, std::uint32_t a_variable)
		{
			return &a_block.floats[a_layout.offset[a_variable]];
		}

		/** @brief BSEffectShader::SetupTechnique's rows (AE 107524): the scene graph's fog, as Lighting's, and FilteringParam. */
		void EffectTechnique(const Inputs& a_in, const StageLayout& a_psLayout, EffectSceneConstants& a_c)
		{
			if (a_in.technique.fog) {
				// FogParam, FogNearColor and FogFarColor, a row each (kEffectVSPlaces).
				FrameFog fog{};
				WriteFrameFog(a_in.technique, fog);
				static_assert(sizeof(fog) == sizeof(a_c.vsTechnique));
				std::memcpy(a_c.vsTechnique, fog.data(), sizeof(fog));
			}
			ConstantBlock ps0;
			ps0.Reset();
			std::ranges::copy(a_in.technique.effectFiltering, Variable(ps0, a_psLayout, Effects::kEffectPSFilteringParam));
			Pack(ps0, a_psLayout, Effects::kEffectPSPlaces, Effects::kEffectPSGroups[0], Effects::kEffectPSFirstVariable[0], a_c.psTechnique, kEffectPSTechniqueRows);
		}

		/**
		 * @brief A lit Effect pass's light rows (SetupGeometry, AE 107527): up to four point lights' PLightPosition (in model space, or less the
		 * eye for a skinned pass), PLightingRadiusInverseSquared (of the radius over the world scale, unskinned) and PLightColor (LOD dimmer
		 * times fade times diffuse); the rest zero. Linear Lighting converts the colours. DLightColor, light 0's, is not read by the shader.
		 */
		void EffectLightRows(const Inputs& a_in, const RE::BSGeometry& a_geometry, std::uint32_t a_pass, bool a_linear, ConstantBlock& a_block, const StageLayout& a_layout)
		{
			Lights lights;
			SelectLights(a_in, a_geometry, lights);
			if (!lights.count || !lights.lights[0] || !lights.lights[0]->light)
				return;
			auto& linear = globals::features::linearLighting;
			const bool skinned = a_pass & Effects::EffectFlag::Skinned;
			const std::uint32_t count = (std::min)(lights.count, 5u);
			for (std::uint32_t i = 1; i < 5; ++i) {
				std::array<float, 3> position{}, rgb{};
				float radius = 0.0f;
				const auto* bsLight = i < count ? lights.lights[i] : nullptr;
				const auto* light = bsLight ? bsLight->light.get() : nullptr;
				if (light) {
					const auto& data = light->GetLightRuntimeData();
					const float dimmer = bsLight->lodDimmer;
					const auto colour = (a_linear ? linear.LightColorToWorking(light) : data.diffuse) * (data.fade * dimmer);
					rgb = { colour.red, colour.green, colour.blue };
					const auto& p = light->world.translate;
					if (!skinned) {
						position = ModelPoint(a_geometry.world, p);
						radius = data.radius.x / a_geometry.world.scale;
					} else {
						position = { p.x - a_in.eye.x, p.y - a_in.eye.y, p.z - a_in.eye.z };
						radius = data.radius.x;
					}
					radius = 1.0f / (radius * radius);
				}
				const float values[7]{ position[0], position[1], position[2], radius, rgb[0], rgb[1], rgb[2] };
				for (std::uint32_t v = 0; v < 7; ++v)
					Variable(a_block, a_layout, Effects::kEffectPSPLightPositionX + v)[i - 1] = values[v];
			}
		}

		/**
		 * @brief EffectLightRows for a scene object, whose lights come from the frame's point lights because the render half reads no engine
		 * light: the four that reach a_bound the furthest, their positions less the eye.
		 */
		void EffectObjectLightRows(const Inputs& a_in, const RE::NiBound& a_bound, bool a_linear, ConstantBlock& a_block, const StageLayout& a_layout)
		{
			std::array<Api::PointLight, Draws::kPointLightTableLights> lights;
			const auto count = Api::SamplePointLights(lights.data(), static_cast<std::uint32_t>(lights.size()));
			struct Reach
			{
				float depth;  // how far the light's sphere goes into the bound
				const Api::PointLight* light;
			};
			std::vector<Reach> reaching;
			for (const auto& light : std::span(lights).first(count)) {
				const RE::NiPoint3 offset{ light.position[0] - a_bound.center.x, light.position[1] - a_bound.center.y, light.position[2] - a_bound.center.z };
				if (const float depth = light.radius + a_bound.radius - offset.Length(); light.radius > 0.0f && depth >= 0.0f)
					reaching.push_back({ depth, &light });
			}
			const auto taken = (std::min)(reaching.size(), std::size_t(4));
			std::ranges::partial_sort(reaching, reaching.begin() + static_cast<std::ptrdiff_t>(taken), std::greater{}, &Reach::depth);
			for (std::size_t i = 0; i < taken; ++i) {
				const auto& light = *reaching[i].light;
				RE::NiColor rgb{ light.color[0], light.color[1], light.color[2] };
				if (a_linear) {
					// The fade is in the colour already and stays a plain factor.
					const float scale = (std::max)({ rgb.red, rgb.green, rgb.blue, 1.0f });
					rgb = globals::features::linearLighting.SRGBToWorking({ rgb.red / scale, rgb.green / scale, rgb.blue / scale }) * scale;
				}
				const float values[7]{ light.position[0] - a_in.eye.x, light.position[1] - a_in.eye.y, light.position[2] - a_in.eye.z, 1.0f / (light.radius * light.radius),
					rgb.red, rgb.green, rgb.blue };
				for (std::uint32_t v = 0; v < 7; ++v)
					Variable(a_block, a_layout, Effects::kEffectPSPLightPositionX + v)[i] = values[v];
			}
		}
	}

	bool EffectFactsOf(const RE::BSGeometry& a_geometry, bool a_skyObject, EffectFacts& a_out, std::string& a_why)
	{
		a_out = {};
		const auto* property = netimmerse_cast<const RE::BSEffectShaderProperty*>(a_geometry.GetGeometryRuntimeData().shaderProperty.get());
		if (!property || !property->material) {
			a_why = "not an Effect property with a material";
			return false;
		}
		{
			SceneCapture::LiveLeaf leaf(a_geometry);
			LightingDescriptors derived{};
			const auto reason = !leaf.view.property ? Ineligible::NotLightingShader :
			                    a_skyObject         ? Effects::DeriveSkyEffectDescriptors(*leaf.view.property, leaf.view, derived) :
			                                          Effects::DeriveEffectDescriptors(*leaf.view.property, leaf.view, derived);
			if (derived.derivedPass == kNotDerived || (reason != Ineligible::None && derived.pass == 0)) {
				a_why = std::format("no pass descriptor ({})", kIneligibleNames[static_cast<std::size_t>(reason)]);
				return false;
			}
			a_out.pass = derived.pass;
			a_out.vertex = derived.vertex;
			a_out.pixel = derived.pixel;
			a_out.rawPixel = derived.rawPixel;
			if (a_out.pass & Effects::EffectFlag::ProjectedUv) {
				// SetupGeometry (AE 107527) copies MatProj from where a multi-index shape has its projection, and so from past the end of
				// any other shape. Those take a Lighting pass's projection instead, as DCLF's own draws do (Effect.hlsl, EffectProjectionRow).
				if (MultiIndexGeometryType(leaf.view.Type())) {
					std::array<float, kExtraRows * 4> rows{};
					WriteProjectedRows(leaf.view, *leaf.view.property, 0, rows);
					std::copy_n(&rows[kExtraRowTextureProj * 4], a_out.projection.size(), a_out.projection.begin());
				} else
					a_out.projection = ProjectionRows(a_geometry.world, false);
				a_out.projectedNoise = Scene::FrameView::ProjectedTextures::Of(CS_ENGINE_READ(GraphicsState, RE::BSGraphics::State::GetSingleton()))
				                           .views[Scene::FrameView::ProjectedTextures::kNoise];
			}
		}
		if (!MaterialPort::Capture(*property->material, a_out.material) || a_out.material.port != Effects::kMaterialKindEffect) {
			a_why = "the Effect material port does not cover its material";
			return false;
		}
		if (const auto* emittance = property->emittanceColor)
			a_out.emittance = *emittance;
		a_out.alpha = property->alpha;
		a_out.world = a_geometry.world;
		a_out.previousWorld = a_geometry.previousWorld;
		a_out.particles = IsParticles(a_geometry, a_out.pass);
		if (a_out.particles && !(a_out.pass & Effects::EffectFlag::StripParticles))
			a_out.modelCentre = a_geometry.GetModelData().modelBound.center;
		return true;
	}

	/** @brief The Effect draw of a_facts as BSEffectShader's Setup functions would bind it. A membrane is not one (ComputeMembrane). */
	bool ComputeEffect(const Inputs& a_in, const EffectFacts& a_facts, EffectResult& a_out, std::string& a_why)
	{
		namespace EF = Effects::EffectFlag;
		a_out = {};
		a_out.pass = a_facts.pass;
		a_out.vertex = a_facts.vertex;
		a_out.pixel = a_facts.pixel;
		a_out.rawPixel = a_facts.rawPixel;
		// A particle system's quads are expanded by CS (ParticleSnapshots::ExpandNow); their subtexture rects are resolved there. A skinned
		// draw's bones are its palettes (BoneRows).
		const bool particles = a_facts.particles;
		constexpr std::uint32_t kParticles = EF::Particles | EF::StripParticles | EF::TexCoordIndex;
		if (a_out.pass & (EF::Membrane | (particles ? 0u : kParticles))) {
			a_why = std::format("an Effect variant the native menu scene does not draw (pass {:#x})", a_out.pass);
			return false;
		}
		// A copy holds no lights or alpha property: the lit and weapon blood passes read them where the scene is written.
		if (!a_facts.live && (a_out.pass & (EF::Lighting | EF::Blood | EF::Particles | EF::StripParticles))) {
			a_why = std::format("a lit, weapon blood or particle Effect pass from a copy (pass {:#x})", a_out.pass);
			return false;
		}
		const auto& space = Extensions::MaterialSpaceOf(Effects::kMaterialKindEffect);
		const auto& vsLayout = space.vs.layout;
		const auto& psLayout = space.ps.layout;
		auto& c = a_out.constants;
		EffectTechnique(a_in, psLayout, c);

		// PerMaterial (the Effect material port, which converts BaseColor into Linear Lighting's working space).
		if (!MaterialPort::Evaluate(a_facts.material, a_out.pass, a_in.material, a_out.record)) {
			a_why = "the Effect material port does not cover its material";
			return false;
		}
		auto& linear = globals::features::linearLighting;
		const bool linearOn = linear.loaded && linear.IsLinearLightingActive();
		Pack(a_out.record.vs, vsLayout, Effects::kEffectVSPlaces, Effects::kEffectVSGroups[1], Effects::kEffectVSFirstVariable[1], c.vsMaterial, kEffectVSMaterialRows);
		Pack(a_out.record.ps, psLayout, Effects::kEffectPSPlaces, Effects::kEffectPSGroups[1], Effects::kEffectPSFirstVariable[1], c.psMaterial, kEffectPSMaterialRows);

		// PerGeometry (SetupGeometry, AE 107527): World and PreviousWorld less posAdjust, and PropertyColor.
		ConstantBlock vs2, ps2;
		vs2.Reset();
		ps2.Reset();
		// A quad system's World folds its model bound's centre into the translation (SetupGeometry, AE 107527). A skinned pass
		// writes no World: its palettes place it.
		if (!(a_out.pass & EF::Skinned)) {
			const auto& centre = a_facts.modelCentre;
			WorldRows(a_facts.world, a_in.eye, Variable(vs2, vsLayout, Effects::kEffectVSWorld), centre);
			// A particle system's PreviousWorld is its World (SetupGeometry copies the rows).
			if (particles)
				WorldRows(a_facts.world, a_in.eye, Variable(vs2, vsLayout, Effects::kEffectVSPreviousWorld), centre);
			else
				WorldRows(a_facts.previousWorld, a_in.previousEye, Variable(vs2, vsLayout, Effects::kEffectVSPreviousWorld), centre);
		}
		if (a_out.pass & EF::ProjectedUv) {
			std::ranges::copy(a_facts.projection, Variable(vs2, vsLayout, Effects::kEffectVSMatProj));
			if (a_facts.projectedNoise) {
				a_out.record.textures[Effects::kEffectProjectedNoiseSlot] = a_facts.projectedNoise;
				a_out.record.addressModes[Effects::kEffectProjectedNoiseSlot] = 3;
				a_out.record.filterModes[Effects::kEffectProjectedNoiseSlot] = 3;
				a_out.record.textureWritten |= 1u << Effects::kEffectProjectedNoiseSlot;
			}
		}
		{
			float* colour = Variable(ps2, psLayout, Effects::kEffectPSPropertyColor);
			RE::NiColor rgb = a_facts.emittance;
			// Linear Lighting converts it, unless the pass maps greyscale to colour.
			if (linearOn && !(a_out.rawPixel & EF::GrayscaleToColor))
				rgb = linear.SRGBToWorking(rgb);
			colour[0] = rgb.red;
			colour[1] = rgb.green;
			colour[2] = rgb.blue;
			colour[3] = a_facts.alpha;
		}
		if (a_out.pass & EF::Lighting)
			EffectLightRows(a_in, *a_facts.live, a_out.pass, linearOn, ps2, psLayout);
		// Weapon blood's AlphaTestRef (SetupGeometry's Blood branch): the alpha property's threshold times the exe's 1/255, then the two
		// globals BSTempEffectWeaponBlood writes. w is left as the last draw wrote it; the shader does not read it.
		if (a_out.pass & EF::Blood) {
			static const REL::Relocation<const float*> blood{ REL::Offset(Effects::Address::kEffectBlood) };
			const auto* alpha = a_facts.live->GetGeometryRuntimeData().alphaProperty.get();
			float* ref = Variable(ps2, psLayout, Effects::kEffectPSAlphaTestRef);
			ref[0] = alpha ? AlphaRefOf(*alpha) : 0.0f;
			ref[1] = blood.get()[0];
			ref[2] = blood.get()[1];
		}
		Pack(vs2, vsLayout, Effects::kEffectVSPlaces, Effects::kEffectVSGroups[2], Effects::kEffectVSFirstVariable[2], c.vsGeometry, kEffectVSGeometryRows);
		Pack(ps2, psLayout, Effects::kEffectPSPlaces, Effects::kEffectPSGroups[2], Effects::kEffectPSFirstVariable[2], c.psGeometry, kEffectPSGeometryRows);
		return true;
	}

	namespace
	{
		/** @brief ComputeEffect of a menu scene's geometry, read where its scene is written. */
		bool ComputeEffect(const Inputs& a_in, const RE::BSGeometry& a_geometry, EffectResult& a_out, std::string& a_why)
		{
			EffectFacts facts;
			if (!EffectFactsOf(a_geometry, false, facts, a_why)) {
				a_out = {};
				return false;
			}
			facts.live = &a_geometry;
			return ComputeEffect(a_in, facts, a_out, a_why);
		}
	}

	bool FadedAway(const RE::NiAVObject& a_object)
	{
		if (a_object.GetFadeAmount() != 0.0f)
			return false;
		const auto* fade = const_cast<RE::NiAVObject&>(a_object).AsFadeNode();
		constexpr std::uint8_t kTypeBits = 0xF, kIgnoresAmount = 6;
		return fade && (fade->GetRuntimeData().unk153 & kTypeBits) != kIgnoresAmount;
	}

	MembraneFacts FactsOf(const RE::BSGeometry& a_geometry)
	{
		MembraneFacts f;
		f.geometry = &a_geometry;
		f.bound = a_geometry.worldBound;
		const auto& runtime = a_geometry.GetGeometryRuntimeData();
		if (const auto* property = netimmerse_cast<const RE::BSLightingShaderProperty*>(runtime.shaderProperty.get())) {
			f.flags = property->flags.underlying();
			f.data = property->effectData.get();
			f.material = property->material != nullptr;
			f.materialAlpha = LightingAlphaOf(*property);
			if (const auto* fadeNode = SceneRenderer::Engine::Lifetime::FadeNodeOf(a_geometry, property))
				f.fadeBound = fadeNode->worldBound;
			if (const auto* material = static_cast<const RE::BSLightingShaderMaterialBase*>(property->material)) {
				f.normalTexture = material->normalTexture.get();
				f.diffuseTexture = material->diffuseTexture.get();
				if (f.data && f.data->blockOutTexture) {
					const auto* shaders = CS_ENGINE_READ(ShaderManagerState, globals::game::smState);
					const std::uint32_t buffer = shaders ? shaders->textureTransformCurrentBuffer & 1u : 0u;
					const auto &offset = material->texCoordOffset[buffer], &scale = material->texCoordScale[buffer];
					f.textureTransform = { offset.x, offset.y, scale.x, scale.y };
				}
			}
		}
		if (const auto* alpha = runtime.alphaProperty.get()) {
			f.alpha = true;
			f.alphaFlags = alpha->alphaFlags;
			f.alphaThreshold = alpha->alphaThreshold;
		}
		return f;
	}

	std::uint32_t MembranePassOf(const MembraneFacts& a_facts)
	{
		namespace EF = Effects::EffectFlag;
		// Property flag bit 17 (kEyeReflect) adds none.
		const std::uint64_t flags = a_facts.flags;
		if (!a_facts.data || (flags & (1ull << 17)) || a_facts.materialAlpha == 0.0f)
			return 0;
		const auto& data = *a_facts.data;
		std::uint32_t d = EF::Membrane | EF::Texture | EF::TexCoord;
		if (flags & (1ull << 37))  // vertex colours
			d |= EF::Vc;
		if (flags & (1ull << 1))  // skinned
			d |= EF::Skinned;
		if (!(flags & (1ull << 12)))  // not model-space normals
			d |= EF::Normals | EF::BinormalTangent;
		if (data.grayscaleToColor)
			d |= EF::GrayscaleToColor;
		if (data.grayscaleToAlpha)
			d |= EF::GrayscaleToAlpha;
		if (data.ignoreTextureAlpha)
			d |= EF::IgnoreTexAlpha;
		if (data.baseTextureProjectedUVs)
			d |= EF::ProjectedUv;
		if (!data.ignoreBaseGeomTexAlpha && a_facts.AlphaTesting())
			d |= EF::AlphaTest;
		if (data.lighting)
			d |= EF::Lighting;
		if (data.destBlend == RE::NiAlphaProperty::AlphaFunction::kOne)
			d |= EF::AddBlend;
		return d;
	}

	bool CutsHoles(const MembraneFacts& a_facts)
	{
		return a_facts.data && a_facts.data->blockOutTexture;
	}

	namespace
	{
		/**
		 * @brief The membrane pass of a_geometry as BSEffectShader's Setup functions would bind it (the material is the Lighting property's).
		 * With a_holes, the pass of its block-out texture's holes instead: the same vertex stage, so both land on the same depth, with that
		 * texture under the material's own texture transform.
		 */
		bool ComputeMembrane(const Inputs& a_in, const MembraneFacts& a_facts, EffectResult& a_out, std::string& a_why, bool a_holes = false)
		{
			namespace EF = Effects::EffectFlag;
			a_out = {};
			a_out.holes = a_holes;
			std::uint32_t d = MembranePassOf(a_facts);
			if (a_holes)
				d &= EF::Membrane | EF::Texture | EF::TexCoord | EF::Vc | EF::Skinned | EF::Normals | EF::BinormalTangent;
			if (!d || !a_facts.material || !a_facts.fadeBound) {
				a_why = "not a membrane pass of a Lighting property with a material and a fade node";
				return false;
			}
			const auto& data = *a_facts.data;
			// The descriptors as SetupTechnique splits them (AE 108972, AE 108973) and State::ModifyShaderLookup clears them.
			constexpr std::uint32_t kPermutationBits = EF::GrayscaleToColor | EF::GrayscaleToAlpha | EF::IgnoreTexAlpha;
			a_out.pass = d;
			a_out.rawPixel = d & ~EF::SkyObject;
			a_out.vertex = (d & 0xffc7ffffu) & ~kPermutationBits;
			a_out.pixel = a_out.rawPixel & ~kPermutationBits;
			const auto& space = Extensions::MaterialSpaceOf(Effects::kMaterialKindEffect);
			const auto& vsLayout = space.vs.layout;
			const auto& psLayout = space.ps.layout;
			auto& c = a_out.constants;
			EffectTechnique(a_in, psLayout, c);

			// SetupMaterial (AE 107525) writes no constants for a membrane; it binds the Lighting material's textures. SetupTechnique set
			// the base texture's filter.
			auto& record = a_out.record;
			record.kind = Effects::kMaterialKindEffect;
			record.vs.Reset();
			record.ps.Reset();
			record.filterModes.fill(kUnwrittenFilterMode);
			const auto bind = [&](std::uint32_t a_slot, const void* a_texture, std::uint32_t a_address, std::uint32_t a_filter) {
				record.textures[a_slot] = MaterialPort::ViewOf(a_texture);
				record.addressModes[a_slot] = a_address;
				record.filterModes[a_slot] = a_filter;
				record.textureWritten |= 1u << a_slot;
			};
			bind(0, a_holes ? data.blockOutTexture.get() : data.baseTexture.get(), 3, 3);
			if (!(d & EF::Normals))
				bind(1, a_facts.normalTexture, 3, 3);
			if (d & EF::AlphaTest)
				bind(2, a_facts.diffuseTexture, 3, 3);
			if (d & (EF::GrayscaleToColor | EF::GrayscaleToAlpha))
				bind(4, data.paletteTexture.get(), 0, 1);

			// SetupGeometry (AE 107527) and its membrane setup (AE 107529).
			ConstantBlock vs2, ps2;
			vs2.Reset();
			ps2.Reset();
			// A scene object's placement is read by slot.
			if (!(d & EF::Skinned) && !a_facts.object) {
				WorldRows(a_facts.geometry->world, a_in.eye, Variable(vs2, vsLayout, Effects::kEffectVSWorld));
				WorldRows(a_facts.geometry->previousWorld, a_in.previousEye, Variable(vs2, vsLayout, Effects::kEffectVSPreviousWorld));
			}
			if (!a_facts.object) {
				// EyePosition: the accumulator's eye in the geometry's model space (the inverse world). The vertex stage makes it from an
				// object's placement.
				std::ranges::copy(ModelPoint(a_facts.geometry->world, a_in.eye), Variable(vs2, vsLayout, Effects::kEffectVSEyePosition));
			}
			{
				float* texcoord = Variable(vs2, vsLayout, Effects::kEffectVSTexcoordOffsetMembrane);
				const std::array<float, 4> transform = a_holes ? a_facts.textureTransform : std::array<float, 4>{ data.uOffset, data.vOffset, data.uScale, data.vScale };
				std::ranges::copy(transform, texcoord);
				// PosAdjust: the fade node's bound bottom and height, then the camera offset's z.
				const auto& bound = *a_facts.fadeBound;
				float* posAdjust = Variable(vs2, vsLayout, Effects::kEffectVSPosAdjust);
				posAdjust[0] = bound.center.z - bound.radius;
				posAdjust[1] = bound.radius + bound.radius;
				posAdjust[2] = a_in.eye.z;
			}
			{
				auto& linear = globals::features::linearLighting;
				const bool linearOn = linear.loaded && linear.IsLinearLightingActive();
				float* colour = Variable(ps2, psLayout, Effects::kEffectPSPropertyColor);
				float* vars = Variable(ps2, psLayout, Effects::kEffectPSMembraneVars);
				vars[0] = data.edgeExponent;
				const auto& fill = data.fillColor;
				if (d & EF::GrayscaleToColor) {
					colour[0] = fill.red;
					colour[1] = fill.green;
					colour[2] = fill.blue;
					colour[3] = fill.alpha;
					vars[2] = data.baseFillScale;
				} else {
					// Linear Lighting converts the fill colour.
					const auto rgb = linearOn ? linear.SRGBToWorking({ fill.red, fill.green, fill.blue }) * data.baseFillScale :
					                            RE::NiColor{ fill.red * data.baseFillScale, fill.green * data.baseFillScale, fill.blue * data.baseFillScale };
					colour[0] = rgb.red;
					colour[1] = rgb.green;
					colour[2] = rgb.blue;
					colour[3] = fill.alpha * data.baseFillScale;
				}
				float* rim = Variable(ps2, psLayout, Effects::kEffectPSMembraneRimColor);
				rim[0] = data.rimColor.red;
				rim[1] = data.rimColor.green;
				rim[2] = data.rimColor.blue;
				rim[3] = data.rimColor.alpha;
				if (d & EF::AlphaTest)
					Variable(ps2, psLayout, Effects::kEffectPSAlphaTestRef)[0] = BiasedAlphaRefOf(a_facts.alphaThreshold);
				if ((d & EF::Lighting) && a_facts.object)
					EffectObjectLightRows(a_in, a_facts.bound, linearOn, ps2, psLayout);
				else if (d & EF::Lighting)
					EffectLightRows(a_in, *a_facts.geometry, d, linearOn, ps2, psLayout);
			}
			Pack(vs2, vsLayout, Effects::kEffectVSPlaces, Effects::kEffectVSGroups[2], Effects::kEffectVSFirstVariable[2], c.vsGeometry, kEffectVSGeometryRows);
			Pack(ps2, psLayout, Effects::kEffectPSPlaces, Effects::kEffectPSGroups[2], Effects::kEffectPSFirstVariable[2], c.psGeometry, kEffectPSGeometryRows);
			if (a_facts.object)
				std::memcpy(c.vsGeometry, &*a_facts.object, sizeof(EffectObjectRows));
			return true;
		}

		/**
		 * @brief The states of the membrane pass of a_facts, which has effect data. The membrane group (accumulation hint 3, AE 106587) tests
		 * depth without write, with bias mode 10, or 11 with the closest point sort. The membrane setup culls back faces and turns the alpha
		 * test off, and SetupGeometry writes mode 11.
		 */
		DrawState MembraneStateOf(const MembraneFacts& a_facts, bool a_closestPoint)
		{
			DrawState state;
			// The membrane setup's blend from the effect data's pair. It knows fewer pairs than the alpha property's setup and keeps the
			// previous draw's blend for the others, so those take the closest mode here too.
			state.blend = DrawnBlendModeOf(static_cast<std::uint16_t>((std::to_underlying(a_facts.data->srcBlend) << 1) | (std::to_underlying(a_facts.data->destBlend) << 5)));
			state.depth = 1;
			// With a block-out texture the membrane takes accumulation hint 16 instead. That group writes mode 1, and the membrane setup
			// gives it bias mode 1, the holes' own.
			const bool cuts = CutsHoles(a_facts);
			state.depthBias = cuts ? 1u : a_closestPoint ? 11u :
			                                               10u;
			state.write = cuts ? 1u : 11u;
			return state;
		}

		/**
		 * @brief The states a menu model's Utility draw is drawn with: depth test and write and no colour, the property's culling, and the
		 * alpha property's test.
		 */
		DrawState UtilityStateOf(const RE::BSGeometry& a_geometry, const RE::BSShaderProperty& a_property)
		{
			using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
			DrawState state;
			state.depth = 3;
			state.write = 0;
			state.cull = a_property.flags.any(Flag::kTwoSided) ? 0u : 1u;
			const auto* alpha = a_geometry.GetGeometryRuntimeData().alphaProperty.get();
			if (alpha && alpha->GetAlphaTesting())
				state.alphaRef = AlphaRefOf(*alpha);
			return state;
		}

		/**
		 * @brief Whether a_geometry's pass has accumulation hint 1, the accumulator's blended list (AE 107669, batch renderer +0xF0), as
		 * GetRenderPasses gives it. BSEffectShaderProperty (AE 106876): not a decal or billboard, and the property's alpha below one,
		 * the alpha property blending, a particle system or falloff. BSLightingShaderProperty: the material's alpha below one, or the alpha
		 * property blending.
		 */
		bool BlendedList(const RE::BSGeometry& a_geometry)
		{
			using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
			const auto* property = a_geometry.GetGeometryRuntimeData().shaderProperty.get();
			const auto* alpha = a_geometry.GetGeometryRuntimeData().alphaProperty.get();
			const bool blending = alpha && alpha->GetAlphaBlending();
			if (netimmerse_cast<const RE::BSEffectShaderProperty*>(property)) {
				if (property->flags.any(Flag::kDecal, Flag::kDynamicDecal, Flag::kBillboard))
					return false;
				const bool particles = netimmerse_cast<const RE::NiParticleSystem*>(&a_geometry) != nullptr;
				return property->alpha < 1.0f || blending || particles || property->flags.any(Flag::kFalloff);
			}
			if (!property || property->flags.any(Flag::kDecal, Flag::kDynamicDecal))
				return false;
			return blending || (netimmerse_cast<const RE::BSLightingShaderProperty*>(property) && LightingAlphaOf(*property) < 1.0f);
		}

		/**
		 * @brief Whether a_geometry's own pass draws nothing in a menu. A Lighting material with alpha zero registers no pass, and a
		 * refracting property registers one refraction pass, which the engine draws for the world and first person only (AE 106599).
		 */
		bool Undrawn(const RE::BSGeometry& a_geometry)
		{
			using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
			const auto* property = netimmerse_cast<const RE::BSLightingShaderProperty*>(a_geometry.GetGeometryRuntimeData().shaderProperty.get());
			return property && (property->flags.any(Flag::kRefraction, Flag::kTempRefraction) || LightingAlphaOf(*property) <= 0.0f);
		}

		/**
		 * @brief A decal's group as GetRenderPasses gives it: 2 for an opaque decal (hint 2), 3 for a blended one (hint 3), 0 for anything
		 * else. The engine draws both groups after every plain batch: a face's paint, brows and hairline over the face, a blade's blood
		 * over the blade. A Lighting decal (DCLF's world rule, MembershipPass) is blended when its material alpha is below one or the alpha
		 * property blends; a refracting one is one Utility pass instead. An Effect decal (AE 106876) is blended when the alpha property
		 * blends, nothing else counts; kTempRefraction with kDynamicDecal makes no pass.
		 */
		std::uint32_t DecalGroup(const RE::BSGeometry& a_geometry)
		{
			const auto* shaderProperty = a_geometry.GetGeometryRuntimeData().shaderProperty.get();
			const auto* alpha = a_geometry.GetGeometryRuntimeData().alphaProperty.get();
			const bool blending = alpha && alpha->GetAlphaBlending();
			if (netimmerse_cast<const RE::BSEffectShaderProperty*>(shaderProperty)) {
				using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
				const auto& flags = shaderProperty->flags;
				if (!flags.any(Flag::kDecal, Flag::kDynamicDecal) || flags.all(Flag::kTempRefraction, Flag::kDynamicDecal))
					return 0;
				return blending ? 3u : 2u;
			}
			const auto* property = netimmerse_cast<const RE::BSLightingShaderProperty*>(shaderProperty);
			if (!property || !property->material)
				return 0;
			const std::uint64_t flags = property->flags.underlying();
			if ((flags & 0x8004ull) || !(flags & 0xc000000ull))
				return 0;
			return blending || LightingAlphaOf(*property) < 1.0f ? 3u : 2u;
		}

		/**
		 * @brief An Effect decal's states in its group's function. SetupGeometry keeps the group's depth mode for a decal pass: the opaque
		 * group (AE 106586) tests and writes depth; the blended group (AE 106587) tests only, with bias mode 10, or 11 with the
		 * closest point sort. The blended group's render flag 4 applies the alpha property's blend and test.
		 */
		void EffectDecalState(std::uint32_t a_group, bool a_closestPoint, DrawState& a_state)
		{
			if (a_group == 2)
				a_state.depth = 3;
			else if (a_group == 3) {
				a_state.depth = 1;
				a_state.depthBias = a_closestPoint ? 11u : 10u;
			}
		}
	}

	void UtilityFrameRows(const ShadowCameras::Camera& a_matrices, float (*a_out)[4])
	{
		CameraFrameRows(a_matrices.view, a_matrices.proj, a_matrices.viewProj, { a_matrices.eye[0], a_matrices.eye[1], a_matrices.eye[2] }, a_out);
	}

	bool ComputeUtility(const UtilityView& a_view, const RE::BSGeometry& a_geometry, UtilityResult& a_out, std::string& a_why)
	{
		using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
		a_out = {};
		a_why.clear();
		const auto* property = netimmerse_cast<const RE::BSLightingShaderProperty*>(a_geometry.GetGeometryRuntimeData().shaderProperty.get());
		if (!property || !property->material)
			return false;
		const std::uint64_t flags = property->flags.underlying();
		const auto* alpha = a_geometry.GetGeometryRuntimeData().alphaProperty.get();
		const bool testing = alpha && alpha->GetAlphaTesting();
		const bool blending = alpha && alpha->GetAlphaBlending();
		// The passes GetRenderPasses registers: the depth pass takes what writes depth and is not blended, a shadow map its casters.
		std::uint32_t technique = 0;
		if (a_view.view == View::MenuDepth) {
			// A block-out host is drawn after its holes, so it is in no depth pass.
			if (!property->flags.any(Flag::kZBufferWrite) || BlendedList(a_geometry) || property->flags.any(Flag::kDecal, Flag::kDynamicDecal) ||
				(property->effectData && property->effectData->blockOutTexture))
				return false;
			technique = ShadowUtilityTechnique(flags, testing) | ShadowModeBits(0xC);
		} else if (a_view.view == View::LocalMap) {
			// GetRenderPasses_LocalMap (vtable 0x2C, AE 106518, SE 99873) in render mode 0x12: none for a skinned or refracting
			// property, a blended one, or one whose fade times material alpha is below 1 (the constant at SE 228662).
			if ((flags & 0x8002) || blending)
				return false;
			auto* fadeNode = SceneRenderer::Engine::Lifetime::FadeNodeOf(a_geometry, property);
			const float fade = fadeNode ? fadeNode->GetRuntimeData().currentFade : 1.0f;
			if (fade * static_cast<const RE::BSLightingShaderMaterialBase*>(property->material)->materialAlpha < 1.0f)
				return false;
			technique = UtilityShaderDecl(flags) | (testing ? 0x80u : 0u) | static_cast<std::uint32_t>(SIE::ShaderCache::UtilityShaderFlags::RenderBaseTexture);
			// The map is in gamma space and a PBR base texture is linear, so the shader converts it.
			if (TruePBR::IsPBRShaderProperty(property))
				technique |= static_cast<std::uint32_t>(SIE::ShaderCache::UtilityShaderFlags::TruePbr);
		} else if (a_view.view == View::LocalMapFog) {
			// The same function in render mode 0x13 (the fog of war): every property, no alpha test bit.
			technique = UtilityShaderDecl(flags) | static_cast<std::uint32_t>(SIE::ShaderCache::UtilityShaderFlags::LocalMapFogOfWar);
		} else {
			const auto type = static_cast<std::uint8_t>(a_geometry.GetType().underlying());
			if (ShadowCasterReject(flags, type, blending, property->alpha) != ShadowReject::None)
				return false;
			technique = ShadowUtilityTechnique(flags, testing) | ShadowModeBits(a_view.renderMode);
		}
		a_out.technique = technique;
		a_out.vertex = ShadowMask::Native::VertexDescriptorOf(technique);
		auto& c = a_out.constants;
		const std::uint32_t t = a_out.vertex;
		// SetupTechnique: a paraboloid's ParabolaParam (VS c1).
		if ((t & 0x20004000u) == 0x4000u && (t & 0x10000u)) {
			c.vsTechnique[1][0] = a_view.parabola[0];
			c.vsTechnique[1][1] = a_view.parabola[1];
		}
		// SetupMaterial: a textured technique's TexcoordOffset, and t0 the diffuse with the material's clamp mode.
		const auto* material = static_cast<const RE::BSLightingShaderMaterialBase*>(property->material);
		if ((t & 0x2u) && (t & 0x2040280u)) {
			const std::uint32_t buffer = a_view.textureTransformBuffer & 1;
			c.vsMaterial[0][0] = material->texCoordOffset[buffer].x;
			c.vsMaterial[0][1] = material->texCoordOffset[buffer].y;
			c.vsMaterial[0][2] = material->texCoordScale[buffer].x;
			c.vsMaterial[0][3] = material->texCoordScale[buffer].y;
			if (t & 0x2040080u) {
				if (property->material->GetType() != RE::BSShaderMaterial::Type::kLighting) {
					a_why = "a textured Utility pass of a material that is not a Lighting material";
					return false;
				}
				a_out.textured = material->diffuseTexture != nullptr;
				a_out.texture = MaterialPort::ViewOf(material->diffuseTexture.get());
				a_out.address = static_cast<std::uint32_t>(material->textureClampMode);
				a_out.filter = 3;
			}
		}
		// SetupGeometry: World (VS c1-c4) less the eye, unskinned only; a skinned draw's palettes place it.
		if (!(t & 0x4u)) {
			WorldRows(a_geometry.world, a_view.eye, c.vsGeometry[1]);
			c.vsGeometry[4][3] = 1.0f;
		}
		if (t & 0x200u) {
			a_why = std::format("a Utility technique with an eye position row ({:#x})", t);
			return false;
		}
		// AlphaTestRef.x (PS c2), which only the depth pass's pixel shader declares: 0x3F7EFEFF while the alpha property blends, else the
		// threshold over 255 plus the exe's bias.
		// The fog of war's pixel shader has no PerGeometry: the engine writes no row there.
		if ((a_view.view == View::MenuDepth || a_view.view == View::LocalMap) && alpha && (blending || (t & 0x80u) || (t & 0x14000u) == 0x10000u))
			c.psGeometry[2][0] = blending ? std::bit_cast<float>(0x3F7EFEFFu) : BiasedAlphaRefOf(*alpha);
		a_out.state = UtilityStateOf(a_geometry, *property);
		// The local map's states (LocalMapRenderer::Render): the base textures write colour (mode 1); the fog of war writes alpha only
		// (mode 8) with no depth test and no culling.
		if (a_view.view == View::LocalMap || a_view.view == View::LocalMapFog)
			a_out.state.stencil = 0;
		if (a_view.view == View::LocalMap)
			a_out.state.write = 1;
		else if (a_view.view == View::LocalMapFog) {
			a_out.state.write = 8;
			a_out.state.depth = 0;
			a_out.state.cull = 0;
		}
		c.alphaTestRef = a_out.state.alphaRef;
		return true;
	}

	namespace
	{
		namespace Pipeline = ::RenderGraph::Engine::Pipeline;

		using ::RenderGraph::Engine::Tripwire::Unwrap;

		/**
		 * @brief The draw's states as the engine's batch leaves them: the alpha property's blend (AE 108321) and test, the depth flags,
		 * two-sided culling, and the write mode the menu render left (1 after a depth pass and for kMAIN, 12 into the back buffer).
		 */
		DrawState StateOf(const RE::BSGeometry& a_geometry, const RE::BSShaderProperty& a_property, bool a_effect, std::int32_t a_target)
		{
			using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
			DrawState state;
			const auto* alpha = a_geometry.GetGeometryRuntimeData().alphaProperty.get();
			// The engine's blend mode for the property's pair: blood decals multiply (Zero, SrcColor), so their white texels leave the skin
			// as it is.
			if (alpha && alpha->GetAlphaBlending())
				state.blend = DrawnBlendModeOf(alpha->alphaFlags);
			else if (const auto* material = a_effect ? static_cast<const RE::BSEffectShaderMaterial*>(a_property.material) : nullptr;  // lifetime-ok: the property holds it
				material && material->baseColor.alpha < 1.0f && a_property.flags.none(Flag::kDecal, Flag::kDynamicDecal))
				state.blend = 1;  // a material alpha below one blends alpha over
			else if (!a_effect && LightingAlphaOf(a_property) < 1.0f)
				state.blend = 1;
			if (alpha && alpha->GetAlphaTesting())
				state.alphaRef = AlphaRefOf(*alpha, a_effect ? a_property.alpha : LightingAlphaOf(a_property));
			const bool test = a_property.flags.any(Flag::kZBufferTest), write = a_property.flags.any(Flag::kZBufferWrite);
			// SetupGeometry applies the depth flags to every pass but a decal's, which keeps its group's mode.
			const bool lightingDecal = !a_effect && a_property.flags.any(Flag::kDecal, Flag::kDynamicDecal);
			state.depth = lightingDecal ? 3u : test ? (write ? 3u : 1u) :
			                                          0u;
			state.cull = a_property.flags.any(Flag::kTwoSided) ? 0u : 1u;
			// A blended Lighting draw into kMAIN writes the first target alone (mode 11), as the engine's do (the eyes and the blended decals).
			state.write = a_effect ? 11u : a_target == kFramebufferTarget ? 12u :
			                           state.blend                        ? 11u :
			                                                                1u;
			return state;
		}

		/** @brief Maps a_targets into a_view's client's imports. Null when mapped. */
		const char* MapColours(View a_view, const std::array<std::int32_t, kMaxColours>& a_targets, Draw& a_draw)
		{
			const auto imports = TargetsOf(a_view);
			a_draw.colourCount = 0;
			for (std::uint32_t i = 0; i < kMaxColours && a_targets[i] >= 0; ++i) {
				// The interface's target follows HDR.
				const bool hdrUi = a_targets[i] == kFramebufferTarget && ::RenderGraph::Engine::UiTargets::DrawsIntoHdrUi();
				a_draw.intoHdrUi = a_draw.intoHdrUi || hdrUi;
				const auto found = std::ranges::find(imports, hdrUi ? kHdrUiTarget : a_targets[i]);
				if (found == imports.end())
					return "a colour target its view's client does not import";
				const auto index = static_cast<std::uint32_t>(found - imports.begin());
				a_draw.colours[i] = static_cast<std::uint8_t>(index);
				a_draw.key.colourFormats[i] = SceneDraws::ColourFormat(a_view, index);
				if (!a_draw.key.colourFormats[i])
					return "a colour target with no format";
				++a_draw.colourCount;
			}
			a_draw.key.depthFormat = SceneDraws::DepthFormat(a_view);
			return a_draw.key.depthFormat ? nullptr : "no depth import";
		}
	}

	namespace
	{
		/**
		 * @brief Copies a dynamic shape's positions (a face's or hair's, which expressions move) into a_run's latch. ~0u while it has none.
		 */
		std::uint32_t AppendPositions(const RE::BSGeometry& a_geometry, Run& a_run)
		{
			auto& shape = const_cast<RE::BSDynamicTriShape&>(static_cast<const RE::BSDynamicTriShape&>(a_geometry));
			auto& dynamic = shape.GetDynamicTrishapeRuntimeData();
			const RE::BSSpinLockGuard locker(dynamic.lock);
			if (!dynamic.dynamicData || !dynamic.dataSize)
				return ~0u;
			return a_run.Append(std::span<const std::byte>(static_cast<const std::byte*>(dynamic.dynamicData), dynamic.dataSize));
		}
	}

	namespace
	{
		/** @brief The triangle shapes the engine draws from their buffers alone, but land LOD's, whose hidden segments no menu or local map draw knows. */
		constexpr bool MenuGeometryType(std::uint8_t a_type)
		{
			constexpr auto kLand = static_cast<std::uint8_t>(RE::BSGeometry::Type::kSubIndexLandTriShape);
			return IndexedGeometryType(a_type) && !LineGeometryType(a_type) && a_type != kLand;
		}
	}

	ShapeFacts ShapeFactsOf(const RE::BSGeometry& a_geometry, bool a_layer)
	{
		ShapeFacts out;
		const auto type = static_cast<std::uint8_t>(a_geometry.GetType().get());
		out.triShape = MenuGeometryType(type);
		auto* const triShape = const_cast<RE::BSGeometry&>(a_geometry).AsTriShape();
		if (!triShape)
			return out;
		const auto& runtime = a_geometry.GetGeometryRuntimeData();
		if (const auto* shape = reinterpret_cast<const Family::TriShape*>(runtime.rendererData)) {
			out.vertexBuffer.copy_from(shape->vertexBuffer);
			out.indexBuffer.copy_from(shape->indexBuffer);
			out.vertexDesc = shape->vertexDesc;
			out.triangles = triShape->GetTrishapeRuntimeData().triangleCount;
			if (LevelGeometryType(type) || a_layer) {
				// All three levels of a shape with its own, as the engine draws one at its highest detail.
				const auto record = SceneCapture::CaptureGeometry(a_geometry, false);
				out.triangles = a_layer ? record.altPrimCount : record.triangleCount;
				if (a_layer)
					out.indexBuffer = record.altIndexHeld;
			}
			return out;
		}
		const auto* skin = runtime.skinInstance.get();
		if (!skin || !skin->skinPartition)
			return out;
		out.skinMesh = true;
		const auto mesh = SkinMesh::Capture(a_geometry, *skin->skinPartition);
		const auto shown = SkinMesh::ShownOf(*skin);
		const auto* list = mesh->EndsOf(shown).back() ? mesh->ListOf(shown) : nullptr;
		if (!list)
			return out;
		out.vertexBuffer.copy_from(mesh->VertexBuffer());
		out.indexBuffer = list->indexBuffer;
		out.vertexDesc = mesh->VertexDesc();
		out.triangles = list->ends.back() / 3;
		return out;
	}

	namespace
	{
		/** @brief Leases a_shape's buffers and gives a draw and its constants their refs, layout and range. */
		template <class Constants>
		NotDrawn LatchShape(const ShapeFacts& a_shape, bool a_dynamic, Run& a_run, Draw& a_draw, Constants& a_constants, std::string& a_detail)
		{
			const Family::TriShape shape{ a_shape.vertexBuffer.get(), a_shape.indexBuffer.get(), a_shape.vertexDesc };
			const auto result = Family::LatchTriangles(&shape, a_shape.triangles, Family::kEveryAttribute, a_draw, a_constants, a_run.owners, a_detail);
			if (result == Family::GeometryResult::Missing)
				return kNoBuffers;
			if (result != Family::GeometryResult::Ok)
				return "its geometry could not be used";
			if (a_dynamic) {
				auto& high = a_constants.vertexLayout[1];
				high = (high & ~static_cast<std::uint32_t>(Draws::kPositionInFirstStream >> 32)) | static_cast<std::uint32_t>(Draws::kPositionInSecondStream >> 32);
			}
			return nullptr;
		}

		/** @brief What a draw takes its buffers from: a geometry read now, or a copied shape. */
		struct DrawnShape
		{
			const RE::BSGeometry* live = nullptr;
			const ShapeFacts* copied = nullptr;
			bool layer = false;               // live's second index list
			std::uint32_t positionsAt = ~0u;  // a copied dynamic shape's positions in the run's latch
		};

		/**
		 * @brief a_shape's buffers by device address for a_draw, whose constants a_constants take their refs, and its index count. A menu
		 * scene's draw reads its geometry: Render runs right after the root's update on the same thread, under the manager's lock, so the
		 * palette update and the skin are read where the scene is written, as the engine's own render reads them. A skin whose palette update
		 * makes no matrices (a first-person hand on a loading model) is left out.
		 */
		template <class Constants>
		NotDrawn AddShape(const DrawnShape& a_shape, Run& a_run, Draw& a_draw, Constants& a_constants, std::string& a_detail)
		{
			if (a_shape.copied) {
				const bool dynamic = a_shape.positionsAt != ~0u;
				if (!a_shape.copied->triShape && !dynamic)
					return "not a BSTriShape";
				a_draw.positionsAt = a_shape.positionsAt;
				return LatchShape(*a_shape.copied, dynamic, a_run, a_draw, a_constants, a_detail);
			}
			const auto& geometry = *a_shape.live;
			const auto shape = ShapeFactsOf(geometry, a_shape.layer);
			// Only the Lighting and Effect builds read latched positions.
			const bool dynamic = geometry.GetType().get() == RE::BSGeometry::Type::kDynamicTriShape && requires { a_constants.positionsOffset; };
			if (!shape.triShape && !dynamic)
				return "not a BSTriShape";
			if (dynamic) {
				a_draw.positionsAt = AppendPositions(geometry, a_run);
				if (a_draw.positionsAt == ~0u)
					return kNoPositions;
			}
			if (shape.skinMesh) {
				auto* skin = geometry.GetGeometryRuntimeData().skinInstance.get();
				SkinPalettes::Update(skin, geometry.world);
				if (!skin->numMatrices || !skin->boneMatrices)
					return kNoBuffers;
			}
			return LatchShape(shape, dynamic, a_run, a_draw, a_constants, a_detail);
		}

		/** @brief Points constants about to be appended to a_run at the positions of a_draw's dynamic shape, which it holds. */
		template <class Constants>
		void PlacePositions(const Draw& a_draw, const Run& a_run, Constants& a_constants)
		{
			if constexpr (requires { a_constants.positionsOffset; })
				if (a_draw.positionsAt != ~0u)
					a_constants.positionsOffset = a_draw.positionsAt - static_cast<std::uint32_t>(a_run.NextOffset());
		}

		/** @brief Slot a_slot's texture and sampler in a draw's constants. Null a_view: a slot the material leaves unwritten reads the null view. */
		template <class Constants>
		NotDrawn AddTexture(ID3D11ShaderResourceView* a_view, std::uint32_t a_address, std::uint32_t a_filter, std::uint32_t a_slot, Run& a_run, Constants& a_constants,
			std::string& a_detail, Kind a_kind = Kind::Texture2D)
		{
			// A target a graph pass writes, such as the shadow mask, is read by its published id.
			const auto read = [&](const std::string& a_id, std::uint32_t& a_index, std::string&) {
				const auto result = SceneDraws::Clients().ReadPublished(a_id, a_index, a_run.view);
				if (result == Family::InputResult::Graph)
					return true;
				// A plugin can put any of the world's objects in a menu. A target the client cannot read is the null texture there.
				static Util::ReasonLog s_unread("[DCLF] menu scenes: a slot reads the null texture", spdlog::level::warn);
				s_unread.Report(std::format("t{} holds '{}': {}", a_slot, a_id, Family::ReasonOf(result)));
				a_index = GpuTextures::Get().NullIndex(a_kind);
				return true;
			};
			// The local map draws every loaded cell from far above. Full windows of all their textures would cost far more than it shows,
			// and waiting for them would leave holes in it.
			const bool map = a_run.view == View::LocalMap || a_run.view == View::LocalMapFog;
			switch (Family::BindSlot(Unwrap(a_view), a_kind, a_slot, a_address, a_filter, read, a_constants, a_run.owners, a_detail,
				map ? Family::SlotWindow::Current : Family::SlotWindow::Full)) {
			case Family::PassResult::Drawn:
				return nullptr;
			case Family::PassResult::LeftOut:
				return kStreaming;
			default:
				return "one of its textures could not be used";
			}
		}

		/** @brief The frame rows a draw reads (b12), appended once per run. */
		std::uint32_t FrameOffset(const Inputs& a_in, Run& a_run)
		{
			if (a_run.frameRows != ~0u)
				return a_run.frameRows;
			float rows[kFrameRows][4]{};
			// A world view's draws read the block of the pass they lie on: its jitter and previous camera.
			if (DrawsInWorld(a_run.view))
				std::memcpy(rows, a_in.frameBlock.data(), kFrameBytes);
			else
				FrameRows(a_in, rows);
			a_run.frameRows = a_run.Append(std::as_bytes(std::span<const float[4]>(rows, kFrameRows)));
			return a_run.frameRows;
		}

		/** @brief A skinned draw's palettes, appended to the run's latch. */
		const char* AddBones(const RE::BSGeometry& a_geometry, Run& a_run, Draw& a_draw, std::string& a_detail)
		{
			const auto bones = BoneRows(a_geometry);
			if (bones.empty()) {
				const auto* skin = a_geometry.GetGeometryRuntimeData().skinInstance.get();
				a_detail = skin ? std::format("{} matrices ({} rows fit), palettes {} and {}", skin->numMatrices, SkinPalettes::kMaxRows, skin->boneMatrices != nullptr,
									  skin->prevBoneMatrices != nullptr) :
				                  std::string("no skin instance");
				return "a skinned draw whose palettes could not be computed";
			}
			a_draw.bonesOffset = a_run.Append(std::as_bytes(std::span(bones)));
			return nullptr;
		}

		/**
		 * @brief Makes a draw into HDR's UI texture write in the alpha how much of the scene it hides, which the HDR composite reads
		 * (Engine::UiTargets). Drawn over: the draw's own alpha is added. Multiplied or added light: the alpha stays. Unblended: the
		 * shader's alpha is written, which the opaque variants make 1.
		 */
		void WriteCoverage(Family::ProgramKey& a_key)
		{
			// The first target's words (ProgramKey::blend), in D3D11_RENDER_TARGET_BLEND_DESC's order.
			auto* target = &a_key.blend[2];
			if (target[0]) {
				const bool over = target[2] == D3D11_BLEND_INV_SRC_ALPHA;
				target[4] = over ? D3D11_BLEND_ONE : D3D11_BLEND_ZERO;
				target[5] = over ? D3D11_BLEND_INV_SRC_ALPHA : D3D11_BLEND_ONE;
				target[6] = D3D11_BLEND_OP_ADD;
			}
			target[7] |= D3D11_COLOR_WRITE_ENABLE_ALPHA;
		}

		/** @brief a_draw's states, for the targets MapColours gave it. */
		const char* DescribeStates(Draw& a_draw, const DrawState& a_state)
		{
			a_draw.stencilRef = a_state.stencilRef;
			if (!Family::DescribeStates(a_draw.key, Pipeline::EngineBlendState(a_state.blend, 0, a_state.write, 0), Pipeline::EngineDepthStencilState(a_state.depth, a_state.stencil),
					Pipeline::EngineRasterState(0, a_state.cull, a_state.depthBias, 0)))
				return "a depth-stencil, blend or rasterizer state with no description";
			// A draw that writes no colour covers nothing.
			if (a_draw.intoHdrUi && a_state.write)
				WriteCoverage(a_draw.key);
			return nullptr;
		}

		/** @brief The dimension Lighting.hlsl declares t<a_slot> with, which a null view must have too. t4 is the environment map except under True PBR. */
		Kind LightingSlotKind(std::uint32_t a_pixel, std::uint32_t a_slot)
		{
			using enum SIE::ShaderCache::LightingShaderTechniques;
			if (a_slot != 4 || (a_pixel & static_cast<std::uint32_t>(SIE::ShaderCache::LightingShaderFlags::TruePbr)))
				return Kind::Texture2D;
			const auto technique = SIE::ShaderCache::GetLightingTechnique(a_pixel);
			return technique == Envmap || technique == MultilayerParallax || technique == Eye ? Kind::Cube : Kind::Texture2D;
		}

		/** @brief The Lighting draw a_facts make, with a_shape's buffers. */
		NotDrawn DrawLighting(const Inputs& a_in, const LightingFacts& a_facts, const DrawnShape& a_shape, Run& a_run, std::string& a_detail)
		{
			LightingResult r;
			if (!ComputeLighting(a_in, a_facts, r, a_detail))
				return "its Lighting constants could not be computed";
			Draw draw{};
			constexpr auto kVertexInputs = static_cast<std::uint32_t>(SIE::ShaderCache::LightingShaderFlags::VC) | static_cast<std::uint32_t>(SIE::ShaderCache::LightingShaderFlags::Skinned);
			draw.key.descriptor = (a_facts.pixel & ~kVertexInputs) | (a_facts.vertex & kVertexInputs);
			draw.key.defineStage = Family::DefineStage::Pixel;
			// ISHDR passes a main or loading menu's model through untonemapped under Linear Lighting, so the menu models keep its pipeline:
			// the vanilla build's output would show untonemapped.
			if (a_run.view == View::MenuColour)
				draw.key.variant = kLightingLinearVariant;
			if (const char* why = MapColours(a_run.view, a_run.targets, draw))
				return why;
			const auto& state = a_facts.state;
			if (const char* why = DescribeStates(draw, state))
				return why;
			if (draw.intoHdrUi && !state.blend)
				draw.key.variant = kLightingOpaqueVariant;
			LightingSceneConstants c = r.constants;
			c.alphaTestRef = state.alphaRef;
			// CS's permutation block (Hooks.cpp's shader setup): the raw descriptors, the lookup's runtime bits off the pixel one.
			c.descriptors[0] = a_facts.vertex;
			c.descriptors[1] = a_facts.rawPixel & ~a_facts.pixel;
			const auto permutation = PermutationOf(a_facts);
			c.descriptors[2] = permutation.extra;
			c.descriptors[3] = a_facts.extraFeature;
			c.effectRadius = a_facts.radius;
			c.baseTextureIsWorking = permutation.baseTextureIsWorking;
			// RenderToUI is for menu scenes, not the local map.
			c.renderToUI = a_run.view == View::LocalMap ? 0u : permutation.renderToUI;
			if (const NotDrawn why = AddShape(a_shape, a_run, draw, c, a_detail))
				return why;
			c.nullTexture = GpuTextures::Get().NullIndex();
			for (std::uint32_t t = 0; t < kLightingSlots; ++t) {
				const bool written = (r.record.textureWritten >> t) & 1;
				const std::uint32_t filter = r.record.filterModes[t] == kUnwrittenFilterMode ? 0u : r.record.filterModes[t];
				if (const NotDrawn why = AddTexture(written ? r.record.textures[t] : nullptr, r.record.addressModes[t], filter, t, a_run, c, a_detail,
						LightingSlotKind(a_facts.pixel, t)))
					return why;
			}
			bool building = false;
			draw.program = SceneDraws::LightingPrograms().Get(draw.key, &building);
			if (!draw.program)
				return building ? kBuilding : "its ORG program cannot be built";
			if (a_facts.vertex & static_cast<std::uint32_t>(SIE::ShaderCache::LightingShaderFlags::Skinned)) {
				if (!a_shape.live)
					return "a skinned draw of a copied shape";
				if (const char* why = AddBones(*a_shape.live, a_run, draw, a_detail))
					return why;
			}
			draw.frameOffset = FrameOffset(a_in, a_run);
			LightingFeatureConstants features{};
			const bool hasFeatures = a_run.view == View::MenuColour;
			if (hasFeatures) {
				if (!a_shape.live)
					return "a menu model's draw of a copied shape";
				if (const char* why = FillLightingFeatures(*a_shape.live, a_shape.layer, a_facts.materialObject, c, a_run, features))
					return why;
			}
			PlacePositions(draw, a_run, c);
			draw.latchOffset = a_run.Append(std::as_bytes(std::span<const LightingSceneConstants, 1>(&c, 1)));
			// One struct to the shader. The first part's size is a multiple of the latch's alignment, so the second follows it directly.
			if (hasFeatures)
				a_run.Append(std::as_bytes(std::span<const LightingFeatureConstants, 1>(&features, 1)));
			draw.viewport = MenuViewport(a_run.targets[0], state);
			a_run.draws.push_back(std::move(draw));
			return nullptr;
		}

		/** @brief A menu model's Lighting draw, read from its geometry now. */
		NotDrawn AddLighting(const Inputs& a_in, const RE::BSGeometry& a_geometry, Run& a_run, std::string& a_detail)
		{
			LightingFacts facts;
			if (!LightingFactsOf(a_in, a_geometry, facts, a_detail))
				return facts.emptyOverlay ? nullptr : "its Lighting constants could not be computed";
			auto& state = facts.state;
			state = StateOf(a_geometry, *a_geometry.GetGeometryRuntimeData().shaderProperty.get(), false, a_run.targets[0]);
			const auto group = DecalGroup(a_geometry);
			if (group == 2)
				state.depthBias = DecalDepthBiasMode(1, a_in.closestPoint);
			// A blended decal (hint 3) draws in the membrane group's state (AE 106587): depth tested, not written, bias mode 10, one
			// more with the closest point sort.
			// A block-out host is in the hosts' group instead, with depth written and no bias.
			if (group == 3 && !CutsHoles(Native::FactsOf(a_geometry))) {
				state.depth = 1;
				state.depthBias = a_in.closestPoint ? 11u : 10u;
			}
			return DrawLighting(a_in, facts, { .live = &a_geometry }, a_run, a_detail);
		}

		/** @brief The draw of a multi-index shape's layer (accumulation hint 12), in the opaque decals' state and without the alpha property (AE 106586). */
		NotDrawn AddLayer(const Inputs& a_in, const RE::BSGeometry& a_geometry, Run& a_run, std::string& a_detail)
		{
			LightingFacts facts;
			if (!LightingFactsOf(a_in, a_geometry, facts, a_detail, true))
				return "its layer's Lighting constants could not be computed";
			auto& state = facts.state;
			state = {};
			state.depthBias = DecalDepthBiasMode(3, a_in.closestPoint);
			state.cull = LayerPropertyOf(a_geometry)->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kTwoSided) ? 0u : 1u;
			state.write = a_run.targets[0] == kFramebufferTarget ? 12u : 1u;
			return DrawLighting(a_in, facts, { .live = &a_geometry, .layer = true }, a_run, a_detail);
		}

		/**
		 * @brief A particle system's quads as the engine draws them (AE 77463): CS expands the system's state, read right after the
		 * update half, faced to the menu camera, and the draw pulls them by a quad index list. A strip system's ribbons
		 * (AE 77464) take two quads a point. a_block gets the latch region: room for the constants, the indexed
		 * texture coordinates (row 0 the identity rect, the rects being resolved per particle), then five rows a particle or strip point.
		 * No particles leaves the draw's index count 0.
		 */
		const char* AddParticles(const Inputs& a_in, const RE::NiParticleSystem& a_system, Run& a_run, Draw& a_draw, EffectSceneConstants& a_constants,
			std::vector<std::byte>& a_block)
		{
			namespace Snapshots = Particles::ParticleSnapshots;
			a_draw.indexCount = 0;
			const bool isStrips = a_system.GetType().get() == RE::BSGeometry::Type::kStripParticles;
			const auto strips = isStrips ? Snapshots::StripsNow(a_system) : std::vector<float>{};
			std::uint32_t count = static_cast<std::uint32_t>(strips.size() / (std::size_t(Snapshots::kRowsPerStripPoint) * 4));
			if (const auto* data = static_cast<const RE::NiParticles&>(a_system).GetParticlesRuntimeData().particleData.get(); data && !isStrips)
				count = (std::min)(static_cast<std::uint32_t>(data->GetParticlesRuntimeData().numVertices), Snapshots::kMaxQuads);
			if (!count)
				return nullptr;
			// One list a power of two, since a list stays once made.
			Api::PaletteGeometrySource pattern{};
			auto leased = Extensions::QuadPatternSource(std::bit_ceil(isStrips ? count * 2 : count), pattern) ? GpuResources::Acquire(pattern.indexBuffer) : std::nullopt;
			if (!leased || !leased->buffer.ref)
				return "the particles' quad index list could not be leased";
			constexpr std::size_t kRowsAt = sizeof(EffectSceneConstants) + kEffectIndexedTexCoordBytes;
			static_assert(Snapshots::kRowsPerStripPoint == Snapshots::kRowsPerParticle);
			a_block.assign(kRowsAt + std::size_t(count) * Snapshots::kRowsPerParticle * 16, std::byte{ 0 });
			constexpr float kIdentityRect[4]{ 0.0f, 1.0f, 0.0f, 1.0f };
			std::memcpy(a_block.data() + sizeof(EffectSceneConstants), kIdentityRect, sizeof(kIdentityRect));
			a_constants.vertexRef = {};
			a_constants.vertexStride = 0;
			a_constants.vertexLayout[0] = a_constants.vertexLayout[1] = 0;
			a_constants.indexRef = leased->buffer.ref;
			a_constants.firstIndex = 0;
			a_run.owners.push_back(std::move(leased->owner));
			if (isStrips) {
				std::memcpy(a_block.data() + kRowsAt, strips.data(), strips.size() * sizeof(float));
				a_draw.indexCount = count * 12;
				return nullptr;
			}
			Snapshots::Camera camera;
			const auto& r = a_in.camera.rotation.entry;
			for (int i = 0; i < 3; ++i) {
				camera.forward[i] = r[i][0];
				camera.up[i] = r[i][1];
				camera.right[i] = r[i][2];
			}
			camera.eye[0] = a_in.eye.x;
			camera.eye[1] = a_in.eye.y;
			camera.eye[2] = a_in.eye.z;
			camera.valid = true;
			a_draw.indexCount = Snapshots::ExpandNow(a_system, camera, count, reinterpret_cast<float*>(a_block.data() + kRowsAt)) * 6;
			return nullptr;
		}

		/**
		 * @brief An Effect draw from its computed constants and states: an Effect property's pass, or the membrane of a Lighting property
		 * with a_facts. Of a copied membrane's geometry it reads nothing the game changes.
		 */
		NotDrawn AddEffect(const Inputs& a_in, const RE::BSGeometry& a_geometry, const EffectResult& a_result, const DrawState& a_state, Run& a_run,
			std::string& a_detail, const MembraneFacts* a_facts = nullptr)
		{
			Draw draw{};
			draw.key.descriptor = a_result.pixel | (a_result.vertex & Effects::EffectFlag::Skinned);
			draw.key.defineStage = Family::DefineStage::Pixel;
			if (const char* why = MapColours(a_run.view, a_run.targets, draw))
				return why;
			if (const char* why = DescribeStates(draw, a_state))
				return why;
			auto* shader = EffectShader();
			if (!shader)
				return "no Effect shader";
			EffectSceneConstants c = a_result.constants;
			c.alphaTestRef = a_state.alphaRef;
			c.descriptors[0] = a_result.vertex;
			c.descriptors[1] = a_result.rawPixel & ~a_result.pixel;
			const auto permutation = EffectPermutationOf(a_geometry, a_facts);
			c.descriptors[2] = permutation.extra;
			c.descriptors[3] = globals::state->permutationData.ExtraFeatureDescriptor;
			const bool copied = a_facts && a_facts->shape;
			c.effectRadius = a_facts ? a_facts->bound.radius : a_geometry.worldBound.radius;
			c.baseTextureIsWorking = permutation.baseTextureIsWorking;
			c.renderToUI = permutation.renderToUI;
			// A world view is drawn inside Main::RenderWorld or RenderFirstPersonView: InWorld stays set, and RenderToUI
			// is for menu scenes only.
			if (DrawsInWorld(a_run.view)) {
				c.descriptors[2] |= globals::state->permutationData.ExtraShaderDescriptor & static_cast<std::uint32_t>(State::ExtraShaderDescriptors::InWorld);
				c.renderToUI = 0;
			}
			const bool particles = IsParticles(a_geometry, a_result.pass);
			std::vector<std::byte> quads;
			if (particles) {
				if (const char* why = AddParticles(a_in, static_cast<const RE::NiParticleSystem&>(a_geometry), a_run, draw, c, quads))
					return why;
				// No particles: the engine draws nothing.
				if (!draw.indexCount)
					return nullptr;
			} else if (const NotDrawn why = AddShape(copied ? DrawnShape{ .copied = a_facts->shape, .positionsAt = a_facts->positionsAt } : DrawnShape{ .live = &a_geometry }, a_run,
						   draw, c, a_detail))
				return why;
			c.nullTexture = GpuTextures::Get().NullIndex();
			for (std::uint32_t t = 0; t < kEffectSlots; ++t) {
				const bool written = t < kEffectSlotsRead && ((a_result.record.textureWritten >> t) & 1);
				const std::uint32_t filter = a_result.record.filterModes[t] == kUnwrittenFilterMode ? 0u : a_result.record.filterModes[t];
				if (const NotDrawn why = AddTexture(written ? a_result.record.textures[t] : nullptr, written ? a_result.record.addressModes[t] : 0u, written ? filter : 0u, t, a_run, c,
						a_detail))
					return why;
			}
			if (copied)
				draw.key.variant = kEffectObjectRowsVariant;
			else if (draw.intoHdrUi && !a_state.blend && !a_result.holes)
				draw.key.variant = kEffectOpaqueVariant;
			if (a_result.holes)
				draw.key.variant |= kEffectHolesVariant;
			bool building = false;
			draw.program = SceneDraws::EffectPrograms().Get(draw.key, &building);
			if (!draw.program)
				return building ? kBuilding : "its ORG program cannot be built";
			if (a_result.vertex & Effects::EffectFlag::Skinned) {
				// The render half never reads the skin: the game may be writing it.
				if (copied) {
					if (!a_facts->object->paletteRows)
						return kHidden;
				} else if (const char* why = AddBones(a_geometry, a_run, draw, a_detail))
					return why;
			}
			draw.frameOffset = FrameOffset(a_in, a_run);
			if (particles) {
				// The constants, then the quads' block (AddParticles), one latch region.
				std::memcpy(quads.data(), &c, sizeof(c));
				draw.latchOffset = a_run.Append(quads);
			} else {
				PlacePositions(draw, a_run, c);
				draw.latchOffset = a_run.Append(std::as_bytes(std::span<const EffectSceneConstants, 1>(&c, 1)));
			}
			if (DrawsInWorld(a_run.view)) {
				draw.viewport = a_in.viewport;
				draw.viewport.depthRange[1] -= Family::DepthBiasViewportOffset(a_state.depthBias);
			} else
				draw.viewport = MenuViewport(a_run.targets[0], a_state);
			a_run.draws.push_back(std::move(draw));
			return nullptr;
		}
	}

	NotDrawn AddMembrane(const Inputs& a_in, const MembraneFacts& a_facts, Run& a_run, std::string& a_detail)
	{
		EffectResult result;
		if (!ComputeMembrane(a_in, a_facts, result, a_detail))
			return "its membrane constants could not be computed";
		auto state = MembraneStateOf(a_facts, a_in.closestPoint);
		// A world view draws after the deferred composite, where nothing reads the stencil its membranes would write.
		if (DrawsInWorld(a_run.view))
			state.stencil = 0;
		return AddEffect(a_in, *a_facts.geometry, result, state, a_run, a_detail, &a_facts);
	}

	NotDrawn AddHoles(const Inputs& a_in, const MembraneFacts& a_facts, Run& a_run, std::string& a_detail)
	{
		EffectResult result;
		if (!ComputeMembrane(a_in, a_facts, result, a_detail, true))
			return "its block-out constants could not be computed";
		// BSUtilityShader::SetupGeometry's states for GRAYSCALE_MASK (AE 107762): bias mode 1, depth tested and written, no colour, the
		// property's culling, and the data's reference.
		DrawState state;
		state.write = 0;
		state.depth = 3;
		state.depthBias = 1;
		state.cull = a_facts.flags & static_cast<std::uint64_t>(RE::BSShaderProperty::EShaderPropertyFlag::kTwoSided) ? 0u : 1u;
		state.alphaRef = static_cast<float>(static_cast<std::uint8_t>(a_facts.data->alphaTestRef)) / 255.0f;
		if (DrawsInWorld(a_run.view))
			state.stencil = 0;
		return AddEffect(a_in, *a_facts.geometry, result, state, a_run, a_detail, &a_facts);
	}

	namespace
	{
		/** @brief The menu scene places this frame's renders took (kMenuScenePlaces). Render owner. */
		struct ScenePlaces
		{
			std::uint64_t frame = ~0ull;
			std::uint32_t used = 0;
		} g_places;
	}

	namespace
	{
		/** @brief The Utility draw a_result makes in a_view, with a_shape's buffers. */
		NotDrawn DrawUtility(const UtilityView& a_view, const UtilityResult& a_result, const DrawnShape& a_shape, Run& a_run, std::string& a_detail)
		{
			const auto& r = a_result;
			Draw draw{};
			draw.key.descriptor = r.vertex;
			draw.key.defineStage = Family::DefineStage::Vertex;
			if (const char* why = MapColours(a_view.view, a_run.targets, draw))
				return why;
			draw.depthSlice = a_view.slice;
			if (const char* why = DescribeStates(draw, r.state))
				return why;
			UtilitySceneConstants c = r.constants;
			if (const NotDrawn why = AddShape(a_shape, a_run, draw, c, a_detail))
				return why;
			// UTILITY_ORG_SCENE reads t0 and t7; every other slot, and t0 without a texture, gets the null view and the first sampler.
			for (std::uint32_t slot = 0; slot < kUtilitySlots; ++slot) {
				if (slot == 0 && r.textured) {
					if (const NotDrawn why = AddTexture(r.texture, r.address, r.filter, slot, a_run, c, a_detail))
						return why;
					continue;
				}
				if (Family::SlotTexture(nullptr, UtilitySlotKind(slot), GpuTextures::Tag(GpuTextures::Source::FrameSlot, slot), c.textures[slot], a_run.owners) !=
					Family::SlotResult::Ok)
					return "no null view";
				c.samplers[slot] = Family::SlotSampler(0, 0, a_run.owners);
				if (c.samplers[slot] == GpuTextures::kInvalid)
					return "its sampler modes have no graph sampler";
			}
			bool building = false;
			draw.program = SceneDraws::UtilityPrograms().Get(draw.key, &building);
			if (!draw.program)
				return building ? kBuilding : "its ORG program cannot be built";
			if (r.vertex & 0x4u) {
				if (!a_shape.live)
					return "a skinned draw of a copied shape";
				if (const char* why = AddBones(*a_shape.live, a_run, draw, a_detail))
					return why;
			}
			// Draws of one camera share its rows: the previous draw's are taken when they are the same.
			const auto frame = std::as_bytes(std::span<const float[4]>(a_view.frame, kFrameRows));
			const auto* previous = a_run.draws.empty() ? nullptr : &a_run.draws.back();
			const bool same = previous && previous->frameOffset + frame.size() <= a_run.latch.size() &&
			                  std::memcmp(a_run.latch.data() + previous->frameOffset, frame.data(), frame.size()) == 0;
			draw.frameOffset = same ? previous->frameOffset : a_run.Append(frame);
			draw.latchOffset = a_run.Append(std::as_bytes(std::span<const UtilitySceneConstants, 1>(&c, 1)));
			draw.viewport = a_view.viewport;
			draw.viewport.depthRange[1] -= Family::DepthBiasViewportOffset(r.state.depthBias);
			a_run.draws.push_back(std::move(draw));
			return nullptr;
		}
	}

	NotDrawn AddUtility(const UtilityView& a_view, const RE::BSGeometry& a_geometry, Run& a_run, std::string& a_detail)
	{
		UtilityResult result;
		if (!ComputeUtility(a_view, a_geometry, result, a_detail))
			return a_detail.empty() ? nullptr : "its Utility constants could not be computed";
		return DrawUtility(a_view, result, { .live = &a_geometry }, a_run, a_detail);
	}

	NotDrawn AddUtility(const UtilityView& a_view, const UtilityResult& a_result, const ShapeFacts& a_shape, Run& a_run, std::string& a_detail)
	{
		return DrawUtility(a_view, a_result, { .copied = &a_shape }, a_run, a_detail);
	}

	DrawState LandStateOf(const RE::BSGeometry& a_geometry)
	{
		auto state = StateOf(a_geometry, *a_geometry.GetGeometryRuntimeData().shaderProperty.get(), false, kLocalMapSwapTarget);
		state.stencil = 0;
		return state;
	}

	NotDrawn AddLand(const Inputs& a_in, const LightingFacts& a_facts, const ShapeFacts& a_shape, Run& a_run, std::string& a_detail)
	{
		return DrawLighting(a_in, a_facts, { .copied = &a_shape }, a_run, a_detail);
	}

	Family::Viewport MenuViewport(std::int32_t a_target, const DrawState& a_state)
	{
		return Family::MenuViewport(a_target, static_cast<std::int32_t>(RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN), a_state.depthBias);
	}

	void Refuse(const char* a_scene, std::string_view a_batch, const char* a_name, NotDrawn a_why, const std::string& a_detail)
	{
		if (a_why.LeftOut()) {
			static ankerl::unordered_dense::set<std::string_view> leftOut;
			if (leftOut.insert(a_scene).second)
				logger::info("[DCLF] {}: {} draw {} is left out of this render: {} ({})", a_scene, a_batch, a_name, a_why.Text(), a_detail);
			return;
		}
		// A plugin can put anything in a menu's scene, so a draw CS cannot compute is no reason to stop the game.
		// Once per object and reason, so one bad object does not hide the next.
		static Util::ReasonLog s_refused("[DCLF] An object in a menu is not drawn", spdlog::level::warn);
		s_refused.Report(std::format("'{}' ({}, {}): {}", a_name, a_scene, a_batch, a_why.Text()), a_detail);
		NoteDropped("menu scenes", a_why.Text(), std::format("{}' in '{}", a_name, a_scene));
	}

	void SceneGeometry(RE::NiAVObject* a_root, const RE::NiCamera& a_camera, bool a_closestPoint, std::vector<ScenePass>& a_out)
	{
		a_out.clear();
		ShadowCameras::Planes planes;
		ShadowCameras::FrustumPlanes(a_camera.GetRuntimeData2().viewFrustum, a_camera.world, planes);
		struct Visible
		{
			RE::BSGeometry* geometry = nullptr;
			std::int32_t group = -1;
		};
		std::vector<Visible> visible;
		std::vector<const RE::NiNode*> groupNodes;
		WalkScene(
			a_root, { .billboards = &a_camera, .groups = &groupNodes },
			[&](const RE::NiAVObject& a_object) { return !FadedAway(a_object) && !Family::Outside(a_object.worldBound, planes); },
			[&](RE::BSGeometry& a_geometry, std::int32_t a_group) { visible.push_back({ &a_geometry, a_group }); });

		// The batches first, in registration (scene) order, then the decal groups, then the membrane group (FinishAccumulating's
		// AE 106587), then the block-out holes, their membranes and their hosts (AE 106584), before the blended list.
		using PassKind = ScenePass::Kind;
		std::vector<RE::BSGeometry*> list;
		std::vector<std::vector<RE::BSGeometry*>> groups(groupNodes.size());
		std::array<std::vector<RE::BSGeometry*>, 2> decals;  // the opaque and the blended decal groups
		std::vector<RE::BSGeometry*> layers;                 // the multi-index shapes with a layer
		std::array<std::vector<RE::BSGeometry*>, 2> hosts;   // with holes: the opaque ones, and the blended decals over them
		for (const auto& v : visible) {
			if (Undrawn(*v.geometry))
				continue;
			// A shape's layer is registered after its own passes, and only when it has some.
			if (const auto* layer = netimmerse_cast<const RE::BSLightingShaderProperty*>(LayerPropertyOf(*v.geometry)); layer && LightingAlphaOf(*layer) > 0.0f)
				layers.push_back(v.geometry);
			const auto facts = FactsOf(*v.geometry);
			const bool holes = CutsHoles(facts) && MembranePassOf(facts);
			if (const auto group = DecalGroup(*v.geometry))
				(holes && group == 3 ? hosts[1] : decals[group - 2]).push_back(v.geometry);
			else if (!BlendedList(*v.geometry)) {
				if (holes)
					hosts[0].push_back(v.geometry);
				else
					a_out.push_back({ v.geometry });
			} else if (v.group >= 0)
				groups[static_cast<std::size_t>(v.group)].push_back(v.geometry);
			else
				list.push_back(v.geometry);
		}
		// The decal groups after every batch, opaque then blended, each in reverse scene order (the engine draws a decal chain in
		// reverse registration order). A decal drawn before its host writes or tests depth with no host there yet. Within a group the
		// buckets go by pass enum, so its Effect decals (0x4000002C +) precede its Lighting ones (0x4800002D +).
		const auto isEffect = [](const RE::BSGeometry* a_geometry) {
			return netimmerse_cast<const RE::BSEffectShaderProperty*>(a_geometry->GetGeometryRuntimeData().shaderProperty.get()) != nullptr;
		};
		const auto addDecals = [&](std::vector<RE::BSGeometry*>& a_group, PassKind a_kind) {
			std::ranges::reverse(a_group);
			std::ranges::stable_partition(a_group, isEffect);
			for (auto* geometry : a_group)
				a_out.push_back({ geometry, a_kind });
		};
		addDecals(decals[0], PassKind::Own);
		addDecals(layers, PassKind::Layer);  // the engine (AE 106586) draws their group after the opaque decals', the same way
		addDecals(decals[1], PassKind::Own);
		std::vector<RE::BSGeometry*> cut;
		for (const auto& v : visible)
			if (const auto facts = FactsOf(*v.geometry); MembranePassOf(facts)) {
				if (CutsHoles(facts))
					cut.push_back(v.geometry);
				else
					a_out.push_back({ v.geometry, PassKind::Membrane });
			}
		for (const auto kind : { PassKind::Holes, PassKind::Membrane })
			for (auto* geometry : cut)
				a_out.push_back({ geometry, kind });
		for (const auto& group : hosts)
			for (auto* geometry : group)
				a_out.push_back({ geometry });
		// The blended list, merge sorted far to near (a stable sort), drawn with the ordered groups (AE 107673): the last opened
		// group is the stack's top, drawn whole, in registration order, before the list's head when its bound lies farther.
		const auto key = [&](const RE::NiBound& a_bound) {
			const auto& r = a_camera.world.rotate.entry;
			const auto& c = a_bound.center;
			const float k = r[1][0] * c.y + r[0][0] * c.x + r[2][0] * c.z;
			return a_closestPoint ? k - a_bound.radius : k;
		};
		std::stable_sort(list.begin(), list.end(), [&](const RE::BSGeometry* a_a, const RE::BSGeometry* a_b) { return key(a_a->worldBound) > key(a_b->worldBound); });
		std::size_t head = 0;
		std::size_t top = groups.size();
		while (head < list.size() || top > 0) {
			if (top > 0 && (head == list.size() || key(groupNodes[top - 1]->worldBound) > key(list[head]->worldBound))) {
				--top;
				for (auto* geometry : groups[top])
					a_out.push_back({ geometry });
			} else
				a_out.push_back({ list[head++] });
		}
	}

	NotDrawn AddWater(const Water::Port::FrameInputs& a_frame, const WaterFacts& a_facts, const ShapeFacts& a_shape, const UtilityView& a_view, Run& a_run, std::string& a_detail)
	{
		WaterResult r;
		if (!ComputeWater(a_frame, a_facts, r, a_detail))
			return "its water constants could not be computed";
		Draw draw{};
		// The vertex stage reads Wading, which State strips from the pixel descriptor, so the key is the vertex descriptor (the water
		// family's rule).
		draw.key.descriptor = r.vertex;
		draw.key.defineStage = Family::DefineStage::Vertex;
		if (const char* why = MapColours(a_run.view, a_run.targets, draw))
			return why;
		if (const char* why = DescribeStates(draw, r.state))
			return why;
		auto& c = r.constants;
		if (const NotDrawn why = AddShape(DrawnShape{ .copied = &a_shape }, a_run, draw, c, a_detail))
			return why;
		// LOD's pixel stage reads the normal map in t4 (and t3 with Reflections, which the local map's passes never carry); every other slot
		// is null.
		for (std::uint32_t t = 0; t < Water::kMaterialSlots; ++t) {
			const bool normals = t == 4;
			const std::uint32_t mode = normals ? 3u : 0u;
			if (const NotDrawn why = AddTexture(normals ? a_facts.normals : nullptr, mode, mode, t, a_run, c, a_detail, Water::MaterialKind(t)))
				return why;
		}
		bool building = false;
		draw.program = SceneDraws::WaterPrograms().Get(draw.key, &building);
		if (!draw.program)
			return building ? kBuilding : "its ORG program cannot be built";
		const auto frame = std::as_bytes(std::span<const float[4]>(a_view.frame, kFrameRows));
		draw.frameOffset = a_run.Append(frame);
		draw.latchOffset = a_run.Append(std::as_bytes(std::span<const Water::DrawConstants, 1>(&c, 1)));
		draw.viewport = MenuViewport(a_run.targets[0], r.state);
		a_run.draws.push_back(std::move(draw));
		return nullptr;
	}

	void QueueLocalMapPrograms()
	{
		// The programs need only their keys. The engine's shader objects tell whether it has made its shaders yet: CS's setup can come
		// first, and then the first render of a menu scene or a local map queues them.
		const bool shadersMade = RE::BSUtilityShader::GetSingleton() && LightingShader() && WaterShader();
		static bool s_done = false;
		if (s_done || !shadersMade)
			return;
		s_done = true;
		std::uint32_t queued = 0;
		const auto queue = [&](View a_view, Family::EngineDrawPrograms& a_programs, std::uint32_t a_descriptor, Family::DefineStage a_stage, std::uint32_t a_variant, const DrawState& a_state) {
			Draw draw{};
			draw.key.descriptor = a_descriptor;
			draw.key.defineStage = a_stage;
			draw.key.variant = a_variant;
			if (MapColours(a_view, { kLocalMapSwapTarget, -1, -1 }, draw) || DescribeStates(draw, a_state))
				return;
			a_programs.Get(draw.key);
			++queued;
		};
		using UF = SIE::ShaderCache::UtilityShaderFlags;
		// The base texture passes: GetRenderPasses_LocalMap's technique for the property flags it reads (model space normals, vertex colours,
		// tree animation), with and without the alpha test and True PBR, both culling modes.
		for (const std::uint64_t normals : { 0ull, 0x1000ull })
			for (const std::uint64_t colours : { 0ull, 0x20'0000'0000ull })
				for (const std::uint64_t tree : { 0ull, 0x2000'0000'0000'0000ull })
					for (const std::uint32_t test : { 0u, 0x80u })
						for (const std::uint32_t pbr : { 0u, static_cast<std::uint32_t>(UF::TruePbr) })
							for (const std::uint32_t cull : { 0u, 1u }) {
								const auto technique = UtilityShaderDecl(normals | colours | tree) | test | pbr | static_cast<std::uint32_t>(UF::RenderBaseTexture);
								queue(View::LocalMap, SceneDraws::UtilityPrograms(), ShadowMask::Native::VertexDescriptorOf(technique), Family::DefineStage::Vertex, 0,
									DrawState{ .write = 1, .depth = 3, .cull = cull, .stencil = 0 });
							}
		// The fog of war's overlay (model space normals and vertex colours).
		queue(View::LocalMapFog, SceneDraws::UtilityPrograms(), ShadowMask::Native::VertexDescriptorOf(UtilityShaderDecl(0x1000ull | 0x20'0000'0000ull) | static_cast<std::uint32_t>(UF::LocalMapFogOfWar)),
			Family::DefineStage::Vertex, 0, DrawState{ .write = 8, .depth = 0, .cull = 0, .stencil = 0 });
		// The land: MTLand and MTLandLODBlend with vertex colours and True PBR, in the plain variant.
		using LF = SIE::ShaderCache::LightingShaderFlags;
		for (const std::uint32_t technique : { 8u, 19u })
			for (const std::uint32_t pbr : { 0u, static_cast<std::uint32_t>(LF::TruePbr) })
				queue(View::LocalMap, SceneDraws::LightingPrograms(), (technique << 24) | static_cast<std::uint32_t>(LF::VC) | pbr, Family::DefineStage::Pixel, 0,
					DrawState{ .write = 1, .depth = 3, .cull = 1, .stencil = 0 });
		// The water's LOD pass, with and without vertex colours.
		for (const std::uint32_t descriptor : { 0x4802u, 0x4803u })
			queue(View::LocalMap, SceneDraws::WaterPrograms(), descriptor, Family::DefineStage::Vertex, 0, DrawState{ .write = 1, .depth = 1, .cull = 0, .stencil = 30, .stencilRef = 1 });
		logger::info("[DCLF] local map: {} programs queued at setup", queued);
	}

	DWORD Render(RE::UI3DSceneManager* a_manager, std::int32_t a_scheme, RE::NiCamera* a_camera, bool a_keepDepth)
	{
		QueueLocalMapPrograms();
		RE::BSSpinLockGuard locker(a_manager->GetRuntimeData().lock);
		const auto scheme = static_cast<std::int32_t>(a_manager->GetSchemeData().currentlightScheme);
		static const REL::Relocation<bool (*)(void*)> uiShowing{ RELOCATION_ID(79939, 82076) };
		// The journal asks for scheme 0, which has no 3D scene. The engine draws nothing for it, whichever scheme is current.
		if (a_scheme == 0 || scheme != a_scheme || !uiShowing(RE::UI::GetSingleton()))
			return 0;
		if (scheme < 0 || scheme >= static_cast<std::int32_t>(RE::INTERFACE_LIGHT_SCHEME::kTotal))
			return 0;
		auto* root = a_manager->GetMenuObjects()[scheme].get();
		if (!root)
			return 0;
		// The page targets get their memory once the book is open. Until its pages are drawn the book would show empty ones.
		if (scheme == static_cast<std::int32_t>(RE::INTERFACE_LIGHT_SCHEME::kBook) && !::RenderGraph::Engine::Scaleform::BookPagesDrawn())
			return 0;
		// No menu pushes scheme 5 (the light scheme push, AE 52735, has callers for 0 to 4, 6 and 7 only). What the engine would set
		// for such a scene (its targets, its TAA) is not known here.
		if (scheme == 5) {
			if (!root->GetChildren().empty())
				::RenderGraph::Frame::Driver::NoteTapError(::RenderGraph::Frame::Driver::TapError::NoPass, ::RenderGraph::Frame::SegmentId::Ui,
					std::format("a menu's 3D scene has light scheme {}, which no menu of the game draws one with; it is not drawn", scheme));
			return 0;
		}

		// A plugin may render the scene again in a frame. A later render draws over the back buffer at the next place in the UI stage. What
		// the stage has once, a loading screen's targets and shadows and the HDR effect, only the first can use. A render without a place
		// returns here, before its clears could erase what an earlier one drew.
		const auto hdr = ::RenderGraph::Engine::ImageSpace::ReadMenuOverride();
		if (const auto now = ::RenderGraph::FrameClock::BeginFrame(); std::exchange(g_places.frame, now) != now)
			g_places.used = 0;
		const bool first = g_places.used == 0;
		if (!first && (g_places.used >= kMenuScenePlaces || scheme == 4 || hdr)) {
			static Util::ReasonLog s_further("[DCLF] menu scenes: a further render of a menu's 3D scene in one frame is left out", spdlog::level::warn);
			s_further.Report(g_places.used >= kMenuScenePlaces ? "the UI stage has no place left for it" :
							 scheme == 4                       ? "a loading screen's scene is drawn once a frame" :
																 "the menu's HDR effect runs once a frame");
			return 0;
		}

		// The update half, as UI3DSceneManager::Render (AE 52727) runs it before it draws: the scheme's lights into the menu's
		// scene node, the root's update, the camera, and the scene node's light update.
		static const REL::Relocation<void (*)(RE::MenuLight*)> addLightChain{ RELOCATION_ID(51876, 52749) };
		static const REL::Relocation<void (*)(RE::ShadowSceneNode*, RE::BSLight*)> addLight{ RELOCATION_ID(99707, 106341) };
		static const REL::Relocation<void (*)(RE::ShadowSceneNode*, RE::BSCullingProcess*)> updateLights{ RELOCATION_ID(99701, 106335) };
		if (static_cast<std::uint32_t>(scheme) < a_manager->GetSchemeData().menuLights.size())
			if (auto* light = a_manager->GetSchemeData().menuLights[scheme]) {
				if (light->last)
					addLightChain(light->last);
				addLight(a_manager->GetRuntimeData().shadowSceneNode, light->light.get());
			}
		RE::NiUpdateData update{};
		root->Update(update);
		auto* camera = a_camera ? a_camera : a_manager->GetRuntimeData().camera.get();
		if (!camera)
			camera = RE::Main::WorldRootCamera();
		if (!camera)
			return 0;
		// The light update dims each light by the culling process's frustum and camera (AE 108278), which the engine's cull of its
		// last render left on the menu's culling process. CS does not cull with it, so it sets them for the menu camera first.
		if (auto* culler = a_manager->cullingProcess) {
			culler->camera = camera;
			culler->SetFrustum(&camera->GetRuntimeData2().viewFrustum);
		}
		// The menu scenes' scene graph is the shader manager's second (State +0x8, AE 390952), whose queued lights become active here.
		updateLights(CS_ENGINE_READ(ShaderManagerState, RE::BSShaderManager::State::GetSingleton()).shadowSceneNode[1], a_manager->cullingProcess);

		// The draw half: the colour pass from the scene graph into CS's frame.
		// Scheme 4 with its depth pass renders the shadow lights' maps (RenderShadowsAndDepth); otherwise they are plain lights of their passes.
		const bool shadowMaps = scheme == 4 && a_keepDepth;
		const auto in = SampleInputs(*a_manager, *camera, shadowMaps);
		std::vector<ScenePass> passes;
		SceneGeometry(root, *camera, in.closestPoint, passes);

		// kMAIN's depth and stencil clear comes before the draws, as at the render's start.
		// A later render's pass clears the depth itself, at its own place.
		if (first)
			::RenderGraph::Engine::Skeleton::ClearDepth(RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN, D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL);
		// Scheme 4 draws into kMAIN, which the render binds with a clear to black and zero alpha first (SetRenderTarget(0, kMAIN, clear)
		// after the clear colour (0, 0, 0, 0)); kMAIN otherwise holds the last frame's image.
		constexpr float kBlack[4]{ 0.0f, 0.0f, 0.0f, 0.0f };
		if (scheme == 4)
			::RenderGraph::Engine::Skeleton::ClearColour(RE::RENDER_TARGET::kMAIN, kBlack);
		// The shadow maps, the depth pass the colour pass keeps, and the masks its Lighting draws read.
		if (shadowMaps)
			RenderShadowsAndDepth(*a_manager, *camera, root, in, passes);
		else
			DimShadowLights(*a_manager, *camera);
		auto run = std::make_shared<Run>();
		run->view = View::MenuColour;
		// The engine binds motion vectors and a TAA mask beside kMAIN. After the upscale kMAIN is display-sized and those two are not, and
		// nothing reads them there, as TAA is off around the UI.
		run->targets[0] = scheme == 4 ? kMainTarget : kFramebufferTarget;
		for (const auto& [geometry, kind] : passes) {
			const auto* property = geometry->GetGeometryRuntimeData().shaderProperty.get();
			if (!property)
				continue;
			std::string detail;
			NotDrawn why = nullptr;
			if (kind == ScenePass::Kind::Holes)
				why = AddHoles(in, FactsOf(*geometry), *run, detail);
			else if (kind == ScenePass::Kind::Membrane)
				why = AddMembrane(in, FactsOf(*geometry), *run, detail);
			else if (kind == ScenePass::Kind::Layer)
				why = AddLayer(in, *geometry, *run, detail);
			else if (netimmerse_cast<const RE::BSLightingShaderProperty*>(property))
				why = AddLighting(in, *geometry, *run, detail);
			else if (netimmerse_cast<const RE::BSEffectShaderProperty*>(property)) {
				EffectResult result;
				auto state = StateOf(*geometry, *property, true, run->targets[0]);
				EffectDecalState(DecalGroup(*geometry), in.closestPoint, state);
				why = ComputeEffect(in, *geometry, result, detail) ?
				          AddEffect(in, *geometry, result, state, *run, detail) :
				          "its Effect constants could not be computed";
			} else
				why = "a shader the native menu scene has no program for";
			// A draw whose program still builds or whose texture streams in is left out until a later render can take it, as the engine
			// draw families do.
			if (why)
				Refuse("menu scenes", std::format("scheme {} {}", scheme, magic_enum::enum_name(static_cast<RE::INTERFACE_LIGHT_SCHEME>(scheme))), LogName(*geometry), why, detail);
		}
		// A render with nothing to draw takes no place from one that has.
		if ((!run->draws.empty() || scheme == 4) && SceneDraws::Hand(std::move(run)))
			++g_places.used;
		// A light scheme with an ImageSpace override (manager +0xB0) runs the HDR effect from kMAIN into the back buffer, as the engine's
		// RenderEndOfFrameEffects(1, 0) here does. Without one, scheme 4's picture is copied there as it is: Enderal's game data names no
		// ImageSpace for the loading screens and the main menu. The other schemes draw into the back buffer themselves.
		if (hdr) {
			if (!::RenderGraph::Engine::ImageSpace::MenuSceneHdr(kMainTarget, kFramebufferTarget, *hdr))
				::RenderGraph::Fatal("menu scenes", std::format("scheme {}: the menu scene's HDR effect could not be staged", scheme));
		} else if (scheme == 4) {
			::RenderGraph::Engine::ImageSpace::MenuSceneCopy(kMainTarget, kFramebufferTarget);
		}
		return 0;
	}
}
