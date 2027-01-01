#include "Deferred.h"
#include "Features/ViewAtmosphere.h"

#include "ShaderCache.h"
#include "State.h"
#include "Utils/Logging.h"

#include "Features/DrawcallLimitFix.h"
#include "Features/DynamicCubemaps.h"
#include "Features/Skylighting.h"
#include "Features/TerrainBlending/TerrainBlendingPasses.h"
#include "Features/Upscaling.h"

#include "DeferredClears.h"
#include "DeferredComposite.h"
#include "EnginePorts/Pipeline/Descriptions.h"
#include "EnginePorts/Targets/DisplayFill.h"
#include "EnginePorts/Targets/EngineTargets.h"
#include "Features/DrawcallLimitFix/Features/Shadows/Native/LightSet.h"
#include "Features/DrawcallLimitFix/Features/Shadows/Native/NativeCasters.h"
#include "Features/DrawcallLimitFix/Native/RenderDepth.h"
#include "Features/DrawcallLimitFix/Native/RenderWorld.h"
#include "RenderGraph/Frame/SegmentId.h"
#include "RenderGraph/FrameAnchors.h"

namespace
{
	/** @brief An engine render target that CS gives a format of its own, at kMAIN's size, with an RTV and an SRV. */
	struct DeferredTarget
	{
		RE::RENDER_TARGET target;
		const char* name;
		DXGI_FORMAT format;
	};

	constexpr UINT kDeferredTargetBinds = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

	constexpr DeferredTarget kDeferredTargets[] = {
		{ ALBEDO, "Deferred::Albedo", DXGI_FORMAT_R10G10B10A2_UNORM },
		{ SPECULAR, "Deferred::Specular", DXGI_FORMAT_R11G11B10_FLOAT },
		{ REFLECTANCE, "Deferred::Reflectance", DXGI_FORMAT_R11G11B10_FLOAT },
		{ NORMALROUGHNESS, "Deferred::NormalRoughness", DXGI_FORMAT_R10G10B10A2_UNORM },
		{ MASKS, "Deferred::Masks", DXGI_FORMAT_R11G11B10_FLOAT },
		// Masks2 holds vertexAO; UNORM16 can be blended.
		{ MASKS2, "Deferred::Masks2", DXGI_FORMAT_R16_UNORM },
		// TAA water history buffers need RGBA16: alpha stores premultiplied coverage for ISWaterBlend.
		{ RE::RENDER_TARGETS::kWATER_1, "Deferred::Water1", DXGI_FORMAT_R16G16B16A16_FLOAT },
		{ RE::RENDER_TARGETS::kWATER_2, "Deferred::Water2", DXGI_FORMAT_R16G16B16A16_FLOAT },
	};
}

void Deferred::SetupResources()
{
	DeferredComposite::Get().Setup();
	DeferredClears::Get().Setup();
	// Upscaling's display client fills the display pair itself, since the upscaler may write it.
	if (!globals::features::upscaling.loaded)
		RenderGraph::Engine::Targets::DisplayFill::Declare();
}

void Deferred::PlanTargets()
{
	for (const auto& target : kDeferredTargets)
		RenderGraph::Engine::Targets::PlanTarget(target.target, { .owner = target.name, .format = target.format, .bindFlags = kDeferredTargetBinds, .mainSize = true, .dropCopy = true });
}

void Deferred::ReflectionsPrepasses()
{
	ZoneScoped;

	auto state = globals::state;

	state->activeReflections = true;
	state->UpdateSharedData(false);

	Feature::ForEachLoadedFeature("ReflectionsPrepass", [](Feature* feature) { feature->ReflectionsPrepass(); });
	FrameAnchors::Run(FrameAnchors::Anchor::ReflectionsPrepass);
}

namespace
{
	Deferred::SunShadow g_sunShadow;

	/** @brief Keeps the light set's sun, once the shadow maps are rendered. */
	void LatchSunShadow()
	{
		ZoneScoped;
		const auto* set = DCLF::Features::Shadows::Native::RenderSet();
		g_sunShadow.lit = set && set->sun.light;
		// A sunlit interior can draw the cascades without drawing a shadow mask.
		g_sunShadow.map = g_sunShadow.lit && Util::IsInterior() && globals::state->HasDirectionalShadows();
		if (!g_sunShadow.lit)
			return;
		const auto& sun = set->sun;
		auto& light = g_sunShadow.light;
		light = {};
		light.EndSplitDistances = float2{ sun.end[0], sun.end[1] };
		light.StartSplitDistances = float2{ sun.start[0], sun.start[1] };
		const auto transform = [&](std::size_t a_index) { return reinterpret_cast<const DirectX::XMFLOAT4X4*>(sun.descriptors[a_index].lightTransform.data()); };
		constexpr std::size_t distant = std::extent_v<decltype(light.ShadowProj)>;
		for (std::size_t i = 0; i < std::min(sun.descriptors.size(), distant); i++) {
			const auto proj = DirectX::XMLoadFloat4x4(transform(i));
			DirectX::XMStoreFloat4x4(&light.ShadowProj[i], proj);
			DirectX::XMStoreFloat4x4(&light.InvShadowProj[i], DirectX::XMMatrixInverse(nullptr, proj));
		}
		if (sun.maps > distant && sun.descriptors.size() > distant) {
			light.DistantEndSplit = sun.end[distant];
			light.DistantShadowProj = *transform(distant);
		}
	}
}

void Deferred::EarlyPrepasses()
{
	ZoneScoped;

	sceneDepthFinal = false;

	globals::state->UpdateSharedData(false);

	LatchSunShadow();

	Feature::ForEachLoadedFeature("EarlyPrepass", [](Feature* feature) { feature->EarlyPrepass(); });
	FrameAnchors::Run(FrameAnchors::Anchor::EarlyPrepass);
}

void Deferred::PrepassPasses()
{
	ZoneScoped;

	{
		ZoneScopedN("CS.ViewAtmosphere.Prepare");
		globals::features::viewAtmosphere.Prepare();
	}
	Feature::ForEachLoadedFeature("Prepass", [](Feature* feature) { feature->Prepass(); });
	FrameAnchors::Run(FrameAnchors::Anchor::Prepass);
}

void Deferred::DeferredPasses()
{
	ZoneScoped;

	// The pre-main stage ends here at the latest. This stage's first pass copies the finished opaque depth (the skeleton's opaque-depth-copy).
	(void)FrameAnchors::TapPoint(RenderGraph::Frame::SegmentId::PreMain);
	sceneDepthFinal = true;
	FrameAnchors::Run(FrameAnchors::Anchor::DeferredPasses);

	// Deferred Composite
	{
		ZoneScopedN("CS.Deferred.CompositeInputs");
		if (!FrameAnchors::Run(FrameAnchors::Anchor::DeferredComposite).committed) {
			static Util::ReasonLog s_lag("[ORG] Deferred composite: the stage's schedule does not hold it; nothing composites this frame");
			s_lag.Report("no place");
		}
	}

	if (auto& dynamicCubemaps = globals::features::dynamicCubemaps; dynamicCubemaps.loaded) {
		ZoneScopedN("CS.Deferred.CubemapPostDeferred");
		dynamicCubemaps.PostDeferred();
	}

	FrameAnchors::Run(FrameAnchors::Anchor::PostComposite);
}

ID3D11BlendState* Deferred::BlendState(std::uint32_t a_mode, std::uint32_t a_alphaToCoverage, std::uint32_t a_writeMode, std::uint32_t a_extra)
{
	namespace Pipeline = RenderGraph::Engine::Pipeline;
	constexpr std::uint32_t kModes = 7, kWriteModes = 13;
	static const auto s_states = [] {
		std::array<ID3D11BlendState*, kModes * 2 * kWriteModes * 2> states{};
		std::size_t next = 0;
		for (std::uint32_t mode = 0; mode < kModes; ++mode)
			for (std::uint32_t alphaToCoverage = 0; alphaToCoverage < 2; ++alphaToCoverage)
				for (std::uint32_t writeMode = 0; writeMode < kWriteModes; ++writeMode)
					for (std::uint32_t extra = 0; extra < 2; ++extra) {
						auto& state = states[next++];
						auto* engine = Pipeline::EngineBlendState(mode, alphaToCoverage, writeMode, extra);
						if (!engine)
							continue;
						D3D11_BLEND_DESC desc;
						engine->GetDesc(&desc);
						desc.IndependentBlendEnable = true;
						for (int i = 1; i < 8; i++)
							desc.RenderTarget[i] = desc.RenderTarget[0];
						// Normals and motion vectors must use alpha blending
						for (int i = 1; i < 3; i++)
							desc.RenderTarget[i] = { desc.RenderTarget[0].BlendEnable, D3D11_BLEND_SRC_ALPHA, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_OP_ADD,
								D3D11_BLEND_SRC_ALPHA, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_OP_ADD, D3D11_COLOR_WRITE_ENABLE_ALL };
						DX::ThrowIfFailed(globals::d3d::device->CreateBlendState(&desc, &state));
					}
		return states;
	}();
	if (a_mode >= kModes || a_alphaToCoverage >= 2 || a_writeMode >= kWriteModes || a_extra >= 2)
		return nullptr;
	return s_states[((a_mode * 2 + a_alphaToCoverage) * kWriteModes + a_writeMode) * 2 + a_extra];
}

const Deferred::SunShadow& Deferred::Sun() { return g_sunShadow; }

void Deferred::NoteSunMask()
{
	g_sunShadow.map = g_sunShadow.lit && globals::state->HasDirectionalShadows();
}

void Deferred::Hooks::Main_RenderShadowMaps::thunk()
{
	if (PluginsOnly::active)
		return;
	// The scene graph and the main culling are final here, and the shadow views are drawn inside the call.
	globals::features::drawcallLimitFix.BeforeShadowMaps();
	// Set up and cleared before the shadow maps' own state. DCLF's shadow epoch below draws them with the shadow views.
	globals::features::skylighting.RenderOcclusionAtShadowMaps();
	globals::features::drawcallLimitFix.RenderPrecipitationAtShadowMaps();
	// CS renders the kept lights' shadow maps itself; the engine's function is not entered.
	DCLF::Features::Shadows::Native::RenderShadowMaps();
	globals::features::drawcallLimitFix.AfterShadowMaps();
	globals::deferred->EarlyPrepasses();
};

void Deferred::Hooks::Main_RenderWorld::thunk(bool)
{
	auto* const state = globals::state;
	state->permutationData.ExtraShaderDescriptor |= static_cast<uint32_t>(State::ExtraShaderDescriptors::InWorld);
	// CS drives Main::RenderWorld's work itself; the engine's function is not entered.
	RenderGraph::Engine::Native::RenderWorld();
	state->permutationData.ExtraShaderDescriptor &= ~static_cast<uint32_t>(State::ExtraShaderDescriptors::InWorld);
};

void Deferred::WorldStart()
{
	sceneDepthFinal = false;
	globals::state->UpdateSharedData(true);
	PrepassPasses();
	globals::features::drawcallLimitFix.BeforeOpaquePass();
}

void Deferred::WorldOpaqueEnd()
{
	// DCLF draws its objects where the engine would have, before anything that blends onto or tests against them.
	globals::features::drawcallLimitFix.AfterOpaquePass();

	TerrainBlendingPasses::Get().EndOpaque();

	DeferredPasses();

	// The main pass's membrane group (AE 106587) follows the blended decals.
	globals::features::drawcallLimitFix.DrawMembranes();
}

void Deferred::Hooks::Main_RenderFirstPersonView::thunk(bool, bool)
{
	auto* const state = globals::state;
	state->permutationData.ExtraShaderDescriptor |= static_cast<uint32_t>(State::ExtraShaderDescriptors::InWorld);
	// CS draws first person itself; the engine's function is not entered.
	RenderGraph::Engine::Native::RenderFirstPersonView();
	state->permutationData.ExtraShaderDescriptor &= ~static_cast<uint32_t>(State::ExtraShaderDescriptors::InWorld);
}
