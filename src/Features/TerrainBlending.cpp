#include "TerrainBlending.h"
#include "GpuFrameTimer.h"
#include "Snapshot/EngineReads.h"

#include "Features/TerrainBlending/ORGTerrainBlending.h"

#include <bit>

#include "Deferred.h"
#include "Diagnostics/Capture/Helpers.h"
#include "ExtendedMaterials.h"
#include "Globals.h"
#include "I18n/I18n.h"
#include "EnginePorts/Engine.h"
#include "EnginePorts/Tripwire/Tripwire.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "ShaderCache.h"
#include "State.h"
#include "Utils/D3D.h"
#include "Utils/GpuBlock.h"

#define I18N_KEY_PREFIX "feature.terrain_blending."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	TerrainBlending::Settings,
	Enabled)

TerrainBlending::TerrainBlending()
{
	settings.Enabled.Bind(CS::SettingRegistry::Declare("TerrainBlending.Enabled"));
}

namespace
{
	using TerrainBlendingGpuBlock = CS::GpuBlock<TerrainBlending::GpuSettings,
		CS::GpuField<&TerrainBlending::Settings::Enabled, &TerrainBlending::GpuSettings::Enabled>>;
}

TerrainBlending::GpuSettings TerrainBlending::GetCommonBufferData() const
{
	auto data = TerrainBlendingGpuBlock::Fill(settings);
	data.Enabled = data.Enabled != 0 ? 1u : 0u;
	return data;
}

bool TerrainBlending::FrameEnabled() const
{
	// Without frame revisions the adopted value is the setting itself.
	return settings.Enabled.Adopted() != 0;
}

void TerrainBlending::DrawSettings()
{
	Util::Checkbox(T(TKEY("enable"), "Enable Terrain Blending"), settings.Enabled);

	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("enable_tooltip"), "Enable seamless blending between terrain and objects."));
	}
}

void TerrainBlending::LoadSettings(json& o_json)
{
	settings = o_json;
}

void TerrainBlending::SaveSettings(json& o_json)
{
	o_json = settings;
}

ID3D11VertexShader* TerrainBlending::GetTerrainVertexShader()
{
	if (!terrainVertexShader) {
		logger::debug("Compiling Utility.hlsl");
		terrainVertexShader = (ID3D11VertexShader*)Util::CompileShader(L"Data\\Shaders\\Utility.hlsl", { { "RENDER_DEPTH", "" } }, "vs_5_0");
	}
	return terrainVertexShader;
}

ID3D11VertexShader* TerrainBlending::GetTerrainOffsetVertexShader()
{
	if (!terrainOffsetVertexShader) {
		logger::debug("Compiling Utility.hlsl");
		terrainOffsetVertexShader = (ID3D11VertexShader*)Util::CompileShader(L"Data\\Shaders\\Utility.hlsl", { { "RENDER_DEPTH", "" }, { "OFFSET_DEPTH", "" } }, "vs_5_0");
	}
	return terrainOffsetVertexShader;
}

ID3D11ComputeShader* TerrainBlending::GetDepthBlendShader()
{
	if (!depthBlendShader) {
		logger::debug("Compiling DepthBlend.hlsl");
		depthBlendShader = (ID3D11ComputeShader*)Util::CompileShader(L"Data\\Shaders\\TerrainBlending\\DepthBlend.hlsl", {}, "cs_5_0");
	}
	return depthBlendShader;
}

namespace
{
	/**
	 * @brief Takes the depth fields' own views again when they wrap the saved ones. InstallHandles (CS_ORG_ENGINE_TARGET_HANDLES)
	 * puts tripwire handles in the fields after SetupResources saved DXVK's views. Restoring those would drop the handles.
	 */
	void RefreshDepthBackups(TerrainBlending& a_singleton)
	{
		using RenderGraph::Engine::Tripwire::Unwrap;
		auto renderer = CS_ENGINE_READ(Renderer, RecordTime, globals::game::renderer);
		auto& mainDepth = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN];
		auto& zPrepassCopy = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY];
		if (mainDepth.depthSRV && Unwrap(mainDepth.depthSRV) == Unwrap(a_singleton.depthSRVBackup))
			a_singleton.depthSRVBackup = REX::W32::AsReal(mainDepth.depthSRV);
		if (zPrepassCopy.depthSRV && Unwrap(zPrepassCopy.depthSRV) == Unwrap(a_singleton.prepassSRVBackup))
			a_singleton.prepassSRVBackup = REX::W32::AsReal(zPrepassCopy.depthSRV);
	}
}

ID3D11ComputeShader* TerrainBlending::GetMergeDepthShader()
{
	if (!mergeDepthShader) {
		logger::debug("Compiling DepthBlend.hlsl MERGE");
		mergeDepthShader = (ID3D11ComputeShader*)Util::CompileShader(L"Data\\Shaders\\TerrainBlending\\DepthBlend.hlsl", { { "MERGE", "" } }, "cs_5_0");
	}
	return mergeDepthShader;
}

void TerrainBlending::MergeSceneDepthIntoBlend()
{
	if (!BlendsDepth() || !blendedDepthTexture || !blendedDepthTexture16 || !depthSRVBackup)
		return;

	auto* shader = GetMergeDepthShader();
	if (!shader)
		return;

	auto context = globals::d3d::context;

	// Main depth must be unbound as a DSV before reading it as an SRV.
	context->OMSetRenderTargets(0, nullptr, nullptr);
	globals::game::stateUpdateFlags->set(RE::BSGraphics::ShaderFlags::DIRTY_RENDERTARGET);

	// The backup SRV still views main depth, including late writes.
	ID3D11ShaderResourceView* views[1] = { depthSRVBackup };
	context->CSSetShaderResources(0, 1, views);

	ID3D11UnorderedAccessView* uavs[2] = { blendedDepthTexture->uav.get(), blendedDepthTexture16->uav.get() };
	context->CSSetUnorderedAccessViews(0, ARRAYSIZE(uavs), uavs, nullptr);

	context->CSSetShader(shader, nullptr, 0);

	auto dispatchCount = Util::RenderDispatchCount();
	context->Dispatch(dispatchCount.x, dispatchCount.y, 1);

	ID3D11ShaderResourceView* nullViews[1] = { nullptr };
	context->CSSetShaderResources(0, 1, nullViews);
	ID3D11UnorderedAccessView* nullUavs[2] = { nullptr, nullptr };
	context->CSSetUnorderedAccessViews(0, ARRAYSIZE(nullUavs), nullUavs, nullptr);
	context->CSSetShader(nullptr, nullptr, 0);
}

void TerrainBlending::SetupResources()
{
	auto renderer = CS_ENGINE_READ(Renderer, Other, globals::game::renderer);
	auto device = globals::d3d::device;

	{
		auto& mainDepth = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN];

		D3D11_TEXTURE2D_DESC texDesc;
		REX::W32::AsReal(mainDepth.texture)->GetDesc(&texDesc);
		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc;
		REX::W32::AsReal(mainDepth.depthSRV)->GetDesc(&srvDesc);
		D3D11_DEPTH_STENCIL_VIEW_DESC dsvDesc;
		REX::W32::AsReal(mainDepth.views[0])->GetDesc(&dsvDesc);

		// In graph mode a graph-owned depth exported to D3D11 (TerrainDepthDSV and SRV), else a D3D11 texture.
		if (!ORGTerrainBlending::Get().MakeTerrainDepth(texDesc, srvDesc.Format, dsvDesc.Format)) {
			DX::ThrowIfFailed(device->CreateTexture2D(&texDesc, NULL, REX::W32::AsReal(&terrainDepth.texture)));
			Util::SetResourceName(REX::W32::AsReal(terrainDepth.texture), "TerrainBlending::TerrainDepth");

			DX::ThrowIfFailed(device->CreateShaderResourceView(REX::W32::AsReal(terrainDepth.texture), &srvDesc, REX::W32::AsReal(&terrainDepth.depthSRV)));
			Util::SetResourceName(REX::W32::AsReal(terrainDepth.depthSRV), "TerrainBlending::TerrainDepth SRV");

			DX::ThrowIfFailed(device->CreateDepthStencilView(REX::W32::AsReal(terrainDepth.texture), &dsvDesc, REX::W32::CastTo<::ID3D11DepthStencilView*>(&terrainDepth.views[0])));
			Util::SetResourceName(REX::W32::AsReal(terrainDepth.views[0]), "TerrainBlending::TerrainDepth DSV");
		}
	}

	{
		auto& mainDepth = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN];
		depthSRVBackup = REX::W32::AsReal(mainDepth.depthSRV);

		auto& zPrepassCopy = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY];
		prepassSRVBackup = REX::W32::AsReal(zPrepassCopy.depthSRV);
	}

	// The ORG path makes its own blended depths; these only outside graph mode.
	if (!ORGTerrainBlending::Get().Setup())
		CreateBlendedDepthTextures();

	{
		D3D11_DEPTH_STENCIL_DESC depthStencilDesc{};
		depthStencilDesc.DepthEnable = true;
		depthStencilDesc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
		depthStencilDesc.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;
		depthStencilDesc.StencilEnable = false;
		DX::ThrowIfFailed(device->CreateDepthStencilState(&depthStencilDesc, &terrainDepthStencilState));
		Util::SetResourceName(terrainDepthStencilState, "TerrainBlending::DepthStencilState");
	}
}

void TerrainBlending::CreateBlendedDepthTextures()
{
	if (blendedDepthTexture)
		return;
	auto renderer = CS_ENGINE_READ(Renderer, Other, globals::game::renderer);
	{
		auto main = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN];

		D3D11_TEXTURE2D_DESC texDesc{};
		REX::W32::AsReal(main.texture)->GetDesc(&texDesc);
		texDesc.Format = DXGI_FORMAT_R32_FLOAT;
		texDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;

		blendedDepthTexture = new Texture2D(texDesc, "TerrainBlending::BlendedDepth");

		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
		REX::W32::AsReal(main.SRV)->GetDesc(&srvDesc);
		srvDesc.Format = texDesc.Format;
		blendedDepthTexture->CreateSRV(srvDesc);

		D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc = {};
		REX::W32::AsReal(main.UAV)->GetDesc(&uavDesc);
		uavDesc.Format = texDesc.Format;
		blendedDepthTexture->CreateUAV(uavDesc);

		texDesc.Format = DXGI_FORMAT_R16_UNORM;
		srvDesc.Format = texDesc.Format;
		uavDesc.Format = texDesc.Format;

		blendedDepthTexture16 = new Texture2D(texDesc, "TerrainBlending::BlendedDepth16");
		blendedDepthTexture16->CreateSRV(srvDesc);
		blendedDepthTexture16->CreateUAV(uavDesc);
	}
}

ID3D11ShaderResourceView* TerrainBlending::GetBlendedDepthSRV(bool a_16bit) const
{
	if (auto* view = ORGTerrainBlending::Get().BlendedDepthSRV(a_16bit))
		return view;
	const auto* texture = a_16bit ? blendedDepthTexture16 : blendedDepthTexture;
	return texture ? texture->srv.get() : nullptr;
}

ID3D11ShaderResourceView* TerrainBlending::GetMaskSRV() const
{
	if (auto* view = ORGTerrainBlending::Get().MaskSRV())
		return view;
	if (auto* view = ORGTerrainBlending::Get().TerrainDepthSRV())
		return view;
	return REX::W32::AsReal(terrainDepth.depthSRV);
}

ID3D11DepthStencilView* TerrainBlending::GetTerrainDepthDSV() const
{
	if (auto* view = ORGTerrainBlending::Get().TerrainDepthDSV())
		return view;
	return REX::W32::AsReal(terrainDepth.views[0]);
}

void TerrainBlending::UseD3D11BlendedDepth()
{
	CreateBlendedDepthTextures();
	// While the depth table names a blended depth (from the depth pass to the terrain passes), it names the D3D11 texture's.
	auto renderer = CS_ENGINE_READ(Renderer, RecordTime, globals::game::renderer);
	auto& mainDepth = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN];
	auto& zPrepassCopy = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY];
	using RenderGraph::Engine::Tripwire::Unwrap;
	if (Unwrap(mainDepth.depthSRV) != Unwrap(depthSRVBackup))
		mainDepth.depthSRV = REX::W32::AsW32(blendedDepthTexture->srv.get());
	if (Unwrap(zPrepassCopy.depthSRV) != Unwrap(prepassSRVBackup))
		zPrepassCopy.depthSRV = REX::W32::AsW32(blendedDepthTexture->srv.get());
}

void TerrainBlending::PostPostLoad()
{
	Hooks::Install();
	Diagnostics::Capture::RegisterSnapshot("terrain-blending.json", Diagnostics::Capture::Thread::Render, Diagnostics::Capture::Moment::StartAndEnd,
		[](std::string_view) { return globals::features::terrainBlending.DescribeState(); });
}

std::string TerrainBlending::DescribeState() const
{
	const auto& graph = ORGTerrainBlending::Get();
	const auto& extendedMaterials = globals::features::extendedMaterials;
	json j;
	j["enabledThisFrame"] = FrameEnabled();
	j["blendsDepth"] = BlendsDepth();
	// The terrain virtual texture replaces the depth blend.
	j["terrainVT"] = { { "used", useTerrainVT }, { "active", extendedMaterials.loaded && extendedMaterials.TerrainVTActive() } };
	j["onGraph"] = graph.IsActive();
	j["graphHoldsBlend"] = graph.IsActive() && graph.Holds();
	j["terrainDepthCleared"] = graph.IsActive() && graph.TerrainDepthCleared();
	j["eye"] = { eyePosition.x, eyePosition.y, eyePosition.z };
	return j.dump(1);
}

void TerrainBlending::DataLoaded()
{
	auto bEnableLandFade = CS_ENGINE_READ(Ini, Other, RE::GetINISetting("bEnableLandFade:Display"));
	bEnableLandFade->data.b = false;
}

void TerrainBlending::TerrainShaderHacks()
{
	if (renderTerrainDepth) {
		auto renderer = CS_ENGINE_READ(Renderer, RecordTime, globals::game::renderer);
		auto context = globals::d3d::context;
		if (renderAltTerrain) {
			// Engine target fields can be tripwire handles: DXVK takes the wrapped object.
			auto dsv = RenderGraph::Engine::Tripwire::Unwrap(renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN].views[0]);
			context->OMSetRenderTargets(0, nullptr, dsv);
			context->VSSetShader(GetTerrainOffsetVertexShader(), NULL, NULL);
		} else {
			auto dsv = GetTerrainDepthDSV();
			context->OMSetRenderTargets(0, nullptr, dsv);
			auto shadowState = CS_ENGINE_READ(ShadowState, RecordTime, globals::game::shadowState);
			auto& currentVertexShader = shadowState->GetRuntimeData().currentVertexShader;
			context->VSSetShader(RenderGraph::Engine::Tripwire::Unwrap((ID3D11VertexShader*)currentVertexShader->shader), NULL, NULL);
		}
		renderAltTerrain = !renderAltTerrain;
	}
}

void TerrainBlending::ResetDepth()
{
	// The EarlyPrepass anchor's pass cleared it this frame (ORGTerrainBlending).
	if (ORGTerrainBlending::Get().TerrainDepthCleared())
		return;
	CS_GPU_ZONE(globals::state->tracyCtx, "Terrain Blending - Reset Depth");
	auto context = globals::d3d::context;

	auto dsv = GetTerrainDepthDSV();
	globals::profiler->BeginPass("TerrainBlending::ClearDepth");
	context->ClearDepthStencilView(dsv, D3D11_CLEAR_DEPTH, 1.0f, 0u);
	globals::profiler->EndPass();
}

void TerrainBlending::ResetTerrainDepth()
{
	CS_GPU_ZONE(globals::state->tracyCtx, "Terrain Blending - Reset Terrain Depth");
	if (globals::state->frameAnnotations)
		globals::state->BeginPerfEvent("Terrain Blending - Reset Terrain Depth");

	auto context = globals::d3d::context;

	auto stateUpdateFlags = CS_ENGINE_READ(Shaders, Other, globals::game::stateUpdateFlags);
	stateUpdateFlags->set(RE::BSGraphics::ShaderFlags::DIRTY_RENDERTARGET);

	auto currentVertexShader = *CS_ENGINE_READ(Shaders, Other, globals::game::currentVertexShader);
	context->VSSetShader(RenderGraph::Engine::Tripwire::Unwrap((ID3D11VertexShader*)currentVertexShader->shader), NULL, NULL);

	if (globals::state->frameAnnotations)
		globals::state->EndPerfEvent();
}

void TerrainBlending::BlendPrepassDepths()
{
	ZoneScoped;
	CS_GPU_ZONE(globals::state->tracyCtx, "Terrain Blending - Blend Prepass Depths");
	if (globals::state->frameAnnotations)
		globals::state->BeginPerfEvent("Terrain Blending - Blend Prepass Depths");

	auto context = globals::d3d::context;
	context->OMSetRenderTargets(0, nullptr, nullptr);

	// Writes: the dirty render-target flag, so the engine re-binds its targets.
	auto stateUpdateFlags = CS_ENGINE_READ(Shaders, Other, globals::game::stateUpdateFlags);

	// The ORG path: the DepthDone anchor's pass blends and writes the mask (ORGTerrainBlending).
	if (ORGTerrainBlending::Get().Blend()) {
		stateUpdateFlags->set(RE::BSGraphics::ShaderFlags::DIRTY_RENDERTARGET);
		if (globals::state->frameAnnotations)
			globals::state->EndPerfEvent();
		return;
	}
	// Outside graph mode: blend into the D3D11 textures, which the depth table then names. Graph mode never comes here.
	if (ORGTerrainBlending::On())
		RenderGraph::Frame::Driver::NoteTapError(RenderGraph::Frame::Driver::TapError::D3D11Path, RenderGraph::Frame::SegmentId::Count,
			"Terrain Blending's depth blend (cs.terrain-blending) ran on D3D11");
	UseD3D11BlendedDepth();

	auto dispatchCount = Util::RenderDispatchCount();

	{
		CS_GPU_ZONE(globals::state->tracyCtx, "Terrain Blending - Depth Blend CS");

		ID3D11ShaderResourceView* views[2] = { RenderGraph::Engine::Tripwire::Unwrap(depthSRVBackup), REX::W32::AsReal(terrainDepth.depthSRV) };
		context->CSSetShaderResources(0, ARRAYSIZE(views), views);

		ID3D11UnorderedAccessView* uavs[2] = { blendedDepthTexture->uav.get(), blendedDepthTexture16->uav.get() };
		context->CSSetUnorderedAccessViews(0, ARRAYSIZE(uavs), uavs, nullptr);

		context->CSSetShader(GetDepthBlendShader(), nullptr, 0);

		globals::profiler->BeginPass("TerrainBlending::DepthBlend");
		context->Dispatch(dispatchCount.x, dispatchCount.y, 1);
		globals::profiler->EndPass();
	}

	ID3D11ShaderResourceView* views[2] = { nullptr, nullptr };
	context->CSSetShaderResources(0, ARRAYSIZE(views), views);

	ID3D11UnorderedAccessView* uavs[2] = { nullptr, nullptr };
	context->CSSetUnorderedAccessViews(0, ARRAYSIZE(uavs), uavs, nullptr);

	ID3D11ComputeShader* shader = nullptr;
	context->CSSetShader(shader, nullptr, 0);

	stateUpdateFlags->set(RE::BSGraphics::ShaderFlags::DIRTY_RENDERTARGET);

	auto renderer = CS_ENGINE_READ(Renderer, RecordTime, globals::game::renderer);
	auto& mainDepth = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN];

	globals::profiler->BeginPass("TerrainBlending::CopyDepth");
	context->CopyResource(REX::W32::AsReal(terrainDepth.texture), RenderGraph::Engine::Tripwire::Unwrap(mainDepth.texture));
	globals::profiler->EndPass();

	if (globals::state->frameAnnotations)
		globals::state->EndPerfEvent();
}

void TerrainBlending::ClearShaderCache()
{
	if (terrainVertexShader) {
		terrainVertexShader->Release();
		terrainVertexShader = nullptr;
	}
	if (terrainOffsetVertexShader) {
		terrainOffsetVertexShader->Release();
		terrainOffsetVertexShader = nullptr;
	}
	if (depthBlendShader) {
		depthBlendShader->Release();
		depthBlendShader = nullptr;
	}
	Util::ReleaseAndNull(mergeDepthShader);
}

void TerrainBlending::Hooks::Main_RenderDepth::thunk(bool a1, bool a2)
{
	ZoneScopedS(8);
	// Native's RenderDepth driver runs the work around its own depth pass.
	if (RenderGraph::Engine::DrivesFrame()) {
		func(a1, a2);
		return;
	}
	globals::features::terrainBlending.AroundDepthPass(func.get(), a1, a2);
}

void TerrainBlending::AroundDepthPass(void (*a_render)(bool, bool), bool a1, bool a2)
{
	const GpuFrameTimer::Section gpuSection("Depth prepass");
	auto& singleton = *this;
	auto shaderCache = globals::shaderCache;
	auto renderer = CS_ENGINE_READ(Renderer, CapturePoint, globals::game::renderer);

	auto& mainDepth = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN];
	auto& zPrepassCopy = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY];

	// A write into the engine's camera state for its depth pass. Native's RenderDepth reads CS's frame, so nothing there reads it.
	if (!RenderGraph::Engine::DrivesFrame())
		CS_ENGINE_READ(GraphicsState, Other, globals::game::graphicsState)->SetCameraData(CS_ENGINE_READ(Camera, Other, RE::Main::WorldRootCamera()), 1);

	RefreshDepthBackups(singleton);
	singleton.eyePosition = Util::GetEyePosition();
	auto& extendedMaterials = globals::features::extendedMaterials;
	singleton.useTerrainVT = extendedMaterials.loaded && extendedMaterials.TerrainVTActive();
	// In graph mode the blend stops in the revision whose readers take the engine's depth instead.
	if (RenderGraph::Engine::GraphMode())
		singleton.useTerrainVT = ORGTerrainBlending::AdoptPages(singleton.useTerrainVT);

	if (shaderCache->IsEnabled() && singleton.BlendsDepth()) {
		// Before the depth table names the blended depth: the ORG path imports the main depth through it.
		ORGTerrainBlending::Get().Observe();
		if (!ORGTerrainBlending::Get().BeforeDepth())
			singleton.CreateBlendedDepthTextures();
		auto* blendedDepth = singleton.GetBlendedDepthSRV();
		mainDepth.depthSRV = REX::W32::AsW32(blendedDepth);
		zPrepassCopy.depthSRV = REX::W32::AsW32(blendedDepth);

		singleton.renderDepth = true;
		singleton.ResetDepth();

		{
			ZoneScopedN("Terrain Depth - Game Render");
			a_render(a1, a2);
		}

		singleton.renderDepth = false;

		if (singleton.renderTerrainDepth) {
			singleton.renderTerrainDepth = false;
			singleton.ResetTerrainDepth();
		}

		singleton.BlendPrepassDepths();
	} else {
		// Without this feature loaded there are no backups, and nothing replaced the SRVs.
		if (singleton.loaded) {
			mainDepth.depthSRV = REX::W32::AsW32(singleton.depthSRVBackup);
			zPrepassCopy.depthSRV = REX::W32::AsW32(singleton.prepassSRVBackup);
			// Imported while off too, so the first enable's revision has the inputs for the blend's client.
			ORGTerrainBlending::Get().Observe();
		}

		{
			ZoneScopedN("Terrain Depth - Game Render");
			a_render(a1, a2);
		}
	}
}

void TerrainBlending::Hooks::BSBatchRenderer__RenderPassImmediately::thunk(RE::BSRenderPass* a_pass, uint32_t a_technique, bool a_alphaTest, uint32_t a_renderFlags)
{
	auto& singleton = globals::features::terrainBlending;
	auto shaderCache = globals::shaderCache;

	// The terrain virtual texture needs the terrain passes collected even with blending off or not loaded.
	if (shaderCache->IsEnabled() && ((singleton.loaded && singleton.FrameEnabled()) || singleton.useTerrainVT)) {
		if (singleton.renderDepth) {
			// Entering or exiting terrain depth section
			const bool inTerrain = a_pass->shaderProperty && a_pass->shaderProperty->flags.all(RE::BSShaderProperty::EShaderPropertyFlag::kMultiTextureLandscape) &&
			                       singleton.IsNearTerrain(a_pass);

			if (singleton.renderTerrainDepth != inTerrain) {
				if (!inTerrain)
					singleton.ResetTerrainDepth();
				singleton.renderTerrainDepth = inTerrain;
			}

			if (inTerrain) {
				globals::profiler->BeginPass("TerrainBlending::TerrainDepth");
				func(a_pass, a_technique, a_alphaTest, a_renderFlags);  // Run terrain twice
				globals::profiler->EndPass();
			}
		} else if (globals::state->inWorld) {
			singleton.DropStalePasses();
			if (auto shaderProperty = a_pass->shaderProperty) {
				if (a_pass->shader->shaderType.get() == RE::BSShader::Type::Lighting) {
					if (shaderProperty->flags.all(RE::BSShaderProperty::EShaderPropertyFlag::kMultiTextureLandscape)) {
						RenderPass call{ a_pass, a_technique, a_alphaTest, a_renderFlags, globals::game::shadowState->GetRuntimeData().rasterStateCullMode };
						if (singleton.IsNearTerrain(a_pass))
							singleton.terrainRenderPasses.push_back(call);
						else
							singleton.farTerrainRenderPasses.push_back(call);
						return;
					}

					// Detect meshes which should not get terrain blending using an unused flag (kNoTransparencyMultiSample)
					// and, with the virtual texture, anything that moves over the ground: actors (skinned tangent-space
					// meshes reach the pixel shader without SKINNED) and loose items.
					if (singleton.useTerrainVT && (shaderProperty->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kNoTransparencyMultiSample) || IsMovable(a_pass))) {
						// They draw in place; the flag tells their shader not to fade into the ground.
						auto& descriptor = globals::state->permutationData.ExtraFeatureDescriptor;
						descriptor |= static_cast<uint32_t>(State::ExtraFeatureDescriptors::TerrainNoBlend);
						func(a_pass, a_technique, a_alphaTest, a_renderFlags);
						descriptor &= ~static_cast<uint32_t>(State::ExtraFeatureDescriptors::TerrainNoBlend);
						return;
					}
					if (shaderProperty->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kNoTransparencyMultiSample)) {
						RenderPass call{ a_pass, a_technique, a_alphaTest, a_renderFlags, globals::game::shadowState->GetRuntimeData().rasterStateCullMode };
						singleton.renderPasses.push_back(call);
						return;
					}
				}
			}
		}
	}
	func(a_pass, a_technique, a_alphaTest, a_renderFlags);
}

bool TerrainBlending::IsMovable(const RE::BSRenderPass* a_pass)
{
	const auto* ref = a_pass->geometry ? a_pass->geometry->GetUserData() : nullptr;
	if (!ref)
		return false;
	if (ref->IsActor())
		return true;
	const auto* base = ref->GetBaseObject();
	return base && base->IsInventoryObject();
}

bool TerrainBlending::IsNearTerrain(const RE::BSRenderPass* a_pass) const
{
	if (!a_pass->geometry)
		return true;
	const auto& bound = a_pass->geometry->worldBound;
	return (bound.center.GetDistance(eyePosition) - bound.radius) <= kBlendDistance;
}

void TerrainBlending::DropStalePasses()
{
	if (passesFrame == globals::state->frameCount)
		return;
	passesFrame = globals::state->frameCount;
	terrainRenderPasses.clear();
	farTerrainRenderPasses.clear();
	renderPasses.clear();
}

void TerrainBlending::RenderTerrainBlendingPasses()
{
	ZoneScoped;
	DropStalePasses();

	RefreshDepthBackups(*this);
	if (!(loaded && FrameEnabled()) && !useTerrainVT) {
		renderDepth = false;
		renderTerrainDepth = false;
		renderAltTerrain = false;
		terrainRenderPasses.clear();
		farTerrainRenderPasses.clear();
		renderPasses.clear();
		auto renderer = CS_ENGINE_READ(Renderer, RecordTime, globals::game::renderer);
		auto& mainDepth = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN];
		auto& zPrepassCopy = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY];
		if (loaded) {
			mainDepth.depthSRV = REX::W32::AsW32(depthSRVBackup);
			zPrepassCopy.depthSRV = REX::W32::AsW32(prepassSRVBackup);
		}
		return;
	}

	auto renderer = CS_ENGINE_READ(Renderer, RecordTime, globals::game::renderer);
	auto context = globals::d3d::context;
	// Writes: the blend and depth modes of the engine's terrain draws, and their dirty flags.
	auto shadowState = CS_ENGINE_READ(ShadowState, Other, globals::game::shadowState);
	auto stateUpdateFlags = CS_ENGINE_READ(Shaders, Other, globals::game::stateUpdateFlags);

	if (!useTerrainVT) {
		auto* mask = GetMaskSRV();
		context->PSSetShaderResources(55, 1, &mask);
	}

	if (auto& extendedMaterials = globals::features::extendedMaterials; extendedMaterials.loaded) {
		// A quad's geometry with its position, so a reused allocation at another cell reads as new.
		static std::vector<TerrainVTBake::TerrainPass> bakePasses;
		static std::vector<const RenderPass*> bakeRenderPasses;
		bakePasses.clear();
		bakeRenderPasses.clear();
		for (auto* passes : { &terrainRenderPasses, &farTerrainRenderPasses }) {
			for (auto& renderPass : *passes) {
				const auto& bound = renderPass.a_pass->geometry->worldBound;
				const uint64_t position = (static_cast<uint64_t>(std::bit_cast<uint32_t>(bound.center.x)) << 32) | std::bit_cast<uint32_t>(bound.center.y);
				const uint64_t key = std::hash<const void*>{}(renderPass.a_pass->geometry) ^ (position * 0x9E3779B97F4A7C15ull);
				bakePasses.push_back({ key, bound.center.x - bound.radius, bound.center.y - bound.radius, bound.center.x + bound.radius, bound.center.y + bound.radius });
				bakeRenderPasses.push_back(&renderPass);
			}
		}
		const auto replay = [&](size_t index) {
			const auto* renderPass = bakeRenderPasses[index];
			Hooks::BSBatchRenderer__RenderPassImmediately::func(renderPass->a_pass, renderPass->a_technique, renderPass->a_alphaTest, renderPass->a_renderFlags);
		};
		extendedMaterials.BakeTerrainVT(bakePasses, replay);
	}

	const uint64_t terrainPassCount = static_cast<uint64_t>(terrainRenderPasses.size());
	const uint64_t farTerrainPassCount = static_cast<uint64_t>(farTerrainRenderPasses.size());
	const uint64_t noBlendPassCount = static_cast<uint64_t>(renderPasses.size());

	if (terrainPassCount != 0 || farTerrainPassCount != 0 || noBlendPassCount != 0) {
		CS_GPU_ZONE(globals::state->tracyCtx, "Terrain Blending - Render Passes");
		if (globals::state->frameAnnotations)
			globals::state->BeginPerfEvent("Terrain Blending - Render Passes");

		auto& alphaBlendMode = shadowState->GetRuntimeData().alphaBlendMode;
		auto& alphaBlendWriteMode = shadowState->GetRuntimeData().alphaBlendWriteMode;
		auto& depthStencilDepthMode = shadowState->GetRuntimeData().depthStencilDepthMode;

		auto& alphaTestEnabled = shadowState->GetRuntimeData().alphaTestEnabled;
		auto& cullMode = shadowState->GetRuntimeData().rasterStateCullMode;
		const auto previousAlphaTestEnabled = alphaTestEnabled;
		const auto previousCullMode = cullMode;

		// The engine sets these per batch, outside RenderPassImmediately
		const auto setBatchState = [&](bool a_alphaTest, uint32_t a_cullMode) {
			if (alphaTestEnabled != a_alphaTest) {
				alphaTestEnabled = a_alphaTest;
				stateUpdateFlags->set(RE::BSGraphics::ShaderFlags::DIRTY_ALPHA_TEST_REF);
			}
			if (cullMode != a_cullMode) {
				cullMode = a_cullMode;
				stateUpdateFlags->set(RE::BSGraphics::ShaderFlags::DIRTY_RASTER_CULL_MODE);
			}
		};
		const auto replay = [&](const std::vector<RenderPass>& a_passes) {
			for (const auto& renderPass : a_passes) {
				setBatchState(renderPass.a_alphaTest, renderPass.cullMode);
				Hooks::BSBatchRenderer__RenderPassImmediately::func(renderPass.a_pass, renderPass.a_technique, renderPass.a_alphaTest, renderPass.a_renderFlags);
			}
		};

		// Reset alpha write
		alphaBlendWriteMode = 1;

		if (useTerrainVT) {
			// Objects already fade into the ground themselves: terrain draws opaque against its own prepass depth.
			alphaBlendMode = 0;
			stateUpdateFlags->set(RE::BSGraphics::ShaderFlags::DIRTY_ALPHA_BLEND);
			depthStencilDepthMode = RE::BSGraphics::DepthStencilDepthMode::kTestEqual;
			stateUpdateFlags->set(RE::BSGraphics::ShaderFlags::DIRTY_DEPTH_MODE);
			globals::profiler->BeginPass("TerrainBlending::TerrainPasses");
			replay(terrainRenderPasses);
			replay(farTerrainRenderPasses);
			globals::profiler->EndPass();
		} else {
			// Enable rendering for depth below the surface
			context->OMSetDepthStencilState(terrainDepthStencilState, 0xFF);

			// Terrain that can blend over objects. Drawn first so the depth it writes rejects the far terrain behind it.
			alphaBlendMode = 1;
			stateUpdateFlags->set(RE::BSGraphics::ShaderFlags::DIRTY_ALPHA_BLEND);

			globals::profiler->BeginPass("TerrainBlending::TerrainPasses");
			replay(terrainRenderPasses);
			globals::profiler->EndPass();

			// Far terrain has no terrain depth pass, so the mask depth at each pixel it draws is its own depth
			// and its blend alpha is exactly 1: blending would only add a read of every render target.
			// This also resets alpha blending for the no-blend passes below.
			alphaBlendMode = 0;
			stateUpdateFlags->set(RE::BSGraphics::ShaderFlags::DIRTY_ALPHA_BLEND);

			globals::profiler->BeginPass("TerrainBlending::FarTerrainPasses");
			replay(farTerrainRenderPasses);
			globals::profiler->EndPass();

			// Reset depth testing
			depthStencilDepthMode = RE::BSGraphics::DepthStencilDepthMode::kTestEqual;
			stateUpdateFlags->set(RE::BSGraphics::ShaderFlags::DIRTY_DEPTH_MODE);

			globals::profiler->BeginPass("TerrainBlending::NoBlendPasses");
			replay(renderPasses);
			globals::profiler->EndPass();
		}

		setBatchState(previousAlphaTestEnabled, previousCullMode);

		terrainRenderPasses.clear();
		farTerrainRenderPasses.clear();
		renderPasses.clear();

		if (globals::state->frameAnnotations)
			globals::state->EndPerfEvent();
	}

	// Without this feature loaded nothing replaced the SRVs, and there are no backups.
	if (!loaded)
		return;
	auto& mainDepth = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN];
	mainDepth.depthSRV = REX::W32::AsW32(depthSRVBackup);
	// Point the prepass copy back at its own texture: Deferred copies the final depth into it,
	// and everything after this pass (water included) should read that rather than blended prepass depth.
	auto& zPrepassCopy = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY];
	zPrepassCopy.depthSRV = REX::W32::AsW32(prepassSRVBackup);
}
#undef I18N_KEY_PREFIX
