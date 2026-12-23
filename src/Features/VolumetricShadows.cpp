#include "VolumetricShadows.h"
#include "Snapshot/EngineReads.h"

#include "Globals.h"
#include "I18n/I18n.h"
#include "EnginePorts/Tripwire/Tripwire.h"
#include "State.h"
#include "Utils/D3D.h"
#include "Utils/DebugSection.h"
#include "Utils/NativeHooks.h"
#include "Utils/UI.h"
#include "VolumetricShadows/ORGVolumetricShadows.h"

#define I18N_KEY_PREFIX "feature.volumetric_shadows."

namespace
{
	/**
	 * @brief The engine's focus target limit (AE 0x14332a47c, SE 0x1431d0f9c). A CRT initializer copies iNumFocusShadow:Display here
	 * before WinMain, so the INI Setting itself is never read again. The focus target loop (AE 36589, SE 35583, from
	 * Main::SetupSunAndSky on the game thread) clears the targets each frame and adds at most this many. With none, every focus
	 * shadow reader sees a zero target count: the engine's shadow selection, shadow map draws and shadow mask in D3D11,
	 * and Drawcall Limit Fix's and the ports' focus views, maps and mask bits, which read the same count.
	 */
	std::uint32_t& FocusTargetLimit()
	{
		static REL::Relocation<std::uint32_t*> limit{ REL::RelocationID(527699, 414621) };
		return *limit.get();
	}

	/** @brief The focus targets the loop added this frame (AE 0x14332a498, SE 0x1431d0fb8). */
	std::uint32_t FocusTargetCount()
	{
		static REL::Relocation<std::uint32_t*> count{ REL::RelocationID(527703, 414625) };
		return std::atomic_ref<std::uint32_t>(*count.get()).load(std::memory_order_relaxed);
	}
}

void VolumetricShadows::SetupResources()
{
	auto device = globals::d3d::device;

	// Create samplers
	{
		D3D11_SAMPLER_DESC samplerDesc = {};
		samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
		samplerDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
		samplerDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
		samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
		samplerDesc.MaxAnisotropy = 1;
		samplerDesc.MinLOD = 0;
		samplerDesc.MaxLOD = D3D11_FLOAT32_MAX;
		DX::ThrowIfFailed(device->CreateSamplerState(&samplerDesc, &linearSampler));
		Util::SetResourceName(linearSampler, "VolumetricShadows::LinearSampler");
	}

	// Compile compute shaders
	std::vector<std::pair<const char*, const char*>> defines;
	defines.push_back({ "DOWNSAMPLE_SHADOW_MIP0", nullptr });
	downsampleShadowMip0CS = static_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\VolumetricShadows\\DownsampleShadowCS.hlsl", defines, "cs_5_0"));
	defines.clear();
	defines.push_back({ "DOWNSAMPLE_SHADOW_MIP1", nullptr });
	downsampleShadowMip1CS = static_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\VolumetricShadows\\DownsampleShadowCS.hlsl", defines, "cs_5_0"));

	defines.clear();
	defines.push_back({ "BLUR_HORIZONTAL", nullptr });
	blurShadowHorizontalCS = static_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\VolumetricShadows\\BlurShadowCS.hlsl", defines, "cs_5_0"));
	defines.clear();
	defines.push_back({ "BLUR_VERTICAL", nullptr });
	blurShadowVerticalCS = static_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\VolumetricShadows\\BlurShadowCS.hlsl", defines, "cs_5_0"));

	// The render graph's passes, when requested.
	ORGVolumetricShadows::Get().Setup();
}

void VolumetricShadows::ClearShaderCache()
{
	if (downsampleShadowMip0CS) {
		downsampleShadowMip0CS->Release();
		downsampleShadowMip0CS = nullptr;
	}
	if (downsampleShadowMip1CS) {
		downsampleShadowMip1CS->Release();
		downsampleShadowMip1CS = nullptr;
	}
	if (blurShadowHorizontalCS) {
		blurShadowHorizontalCS->Release();
		blurShadowHorizontalCS = nullptr;
	}
	if (blurShadowVerticalCS) {
		blurShadowVerticalCS->Release();
		blurShadowVerticalCS = nullptr;
	}

	std::vector<std::pair<const char*, const char*>> defines;
	defines.push_back({ "DOWNSAMPLE_SHADOW_MIP0", nullptr });
	downsampleShadowMip0CS = static_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\VolumetricShadows\\DownsampleShadowCS.hlsl", defines, "cs_5_0"));
	defines.clear();
	defines.push_back({ "DOWNSAMPLE_SHADOW_MIP1", nullptr });
	downsampleShadowMip1CS = static_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\VolumetricShadows\\DownsampleShadowCS.hlsl", defines, "cs_5_0"));

	defines.clear();
	defines.push_back({ "BLUR_HORIZONTAL", nullptr });
	blurShadowHorizontalCS = static_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\VolumetricShadows\\BlurShadowCS.hlsl", defines, "cs_5_0"));
	defines.clear();
	defines.push_back({ "BLUR_VERTICAL", nullptr });
	blurShadowVerticalCS = static_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\VolumetricShadows\\BlurShadowCS.hlsl", defines, "cs_5_0"));
}

void VolumetricShadows::CopyShadowLightData(ID3D11ShaderResourceView* a_shadowMap)
{
	ZoneScoped;
	CS_GPU_ZONE(globals::state->tracyCtx, "VolumetricShadows::CopyShadowLightData");

	auto context = globals::d3d::context;

	{
		if (!globals::state->HasDirectionalShadows()) {
			SetSharedShadowMapSRV(context, nullptr);
			return;
		}

		// The render graph path, in graph mode: its passes ran at EarlyPrepass; only the binding happens here.
		if (auto& orgPath = ORGVolumetricShadows::Get(); orgPath.IsActive()) {
			ID3D11ShaderResourceView* shadowMap = a_shadowMap;
			if (shadowMap)
				shadowMap->AddRef();
			orgPath.CheckShadowMaskInput(shadowMap);
			const bool active = orgPath.IsActive();
			if (active)
				SetSharedShadowMapSRV(context, shadowMap ? orgPath.SharedShadowMapSRV() : nullptr);
			if (shadowMap)
				shadowMap->Release();
			if (active)
				return;
		}

		shadowView = a_shadowMap;
		if (shadowView)
			shadowView->AddRef();

		// Downsample shadow texture array to fixed 512x512 (mip1: 256x256)
		if (shadowView) {
			constexpr uint32_t SHADOW_COPY_SIZE = 512;

			// Lazily create fixed-size output textures
			if (!shadowCopyTexture) {
				shadowCopyWidth = SHADOW_COPY_SIZE;
				shadowCopyHeight = SHADOW_COPY_SIZE;

				D3D11_TEXTURE2D_DESC copyDesc{};
				copyDesc.Width = SHADOW_COPY_SIZE;
				copyDesc.Height = SHADOW_COPY_SIZE;
				copyDesc.MipLevels = 2;
				copyDesc.ArraySize = 1;
				copyDesc.Format = DXGI_FORMAT_R16G16_UNORM;
				copyDesc.SampleDesc.Count = 1;
				copyDesc.SampleDesc.Quality = 0;
				copyDesc.Usage = D3D11_USAGE_DEFAULT;
				copyDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_RENDER_TARGET;
				copyDesc.MiscFlags = 0;

				auto device = globals::d3d::device;
				DX::ThrowIfFailed(device->CreateTexture2D(&copyDesc, nullptr, &shadowCopyTexture));
				Util::SetResourceName(shadowCopyTexture, "VolumetricShadows::ShadowCopy");

				D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
				srvDesc.Format = copyDesc.Format;
				srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
				srvDesc.Texture2D.MostDetailedMip = 0;
				srvDesc.Texture2D.MipLevels = 2;
				DX::ThrowIfFailed(device->CreateShaderResourceView(shadowCopyTexture, &srvDesc, &shadowCopySRV));
				Util::SetResourceName(shadowCopySRV, "VolumetricShadows::ShadowCopy SRV");

				// Create mip-specific SRVs for blur passes
				srvDesc.Texture2D.MostDetailedMip = 0;
				srvDesc.Texture2D.MipLevels = 1;
				DX::ThrowIfFailed(device->CreateShaderResourceView(shadowCopyTexture, &srvDesc, &shadowCopyMip0SRV));
				Util::SetResourceName(shadowCopyMip0SRV, "VolumetricShadows::ShadowCopy SRV mip0");

				srvDesc.Texture2D.MostDetailedMip = 1;
				srvDesc.Texture2D.MipLevels = 1;
				DX::ThrowIfFailed(device->CreateShaderResourceView(shadowCopyTexture, &srvDesc, &shadowCopyMip1SRV));
				Util::SetResourceName(shadowCopyMip1SRV, "VolumetricShadows::ShadowCopy SRV mip1");

				D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
				uavDesc.Format = copyDesc.Format;
				uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
				uavDesc.Texture2D.MipSlice = 0;
				DX::ThrowIfFailed(device->CreateUnorderedAccessView(shadowCopyTexture, &uavDesc, &shadowCopyMip0UAV));
				Util::SetResourceName(shadowCopyMip0UAV, "VolumetricShadows::ShadowCopy UAV mip0");

				uavDesc.Texture2D.MipSlice = 1;
				DX::ThrowIfFailed(device->CreateUnorderedAccessView(shadowCopyTexture, &uavDesc, &shadowCopyMip1UAV));
				Util::SetResourceName(shadowCopyMip1UAV, "VolumetricShadows::ShadowCopy UAV mip1");

				// Create temporary texture for blur intermediate result
				DX::ThrowIfFailed(device->CreateTexture2D(&copyDesc, nullptr, &shadowBlurTempTexture));
				Util::SetResourceName(shadowBlurTempTexture, "VolumetricShadows::ShadowBlurTemp");

				// Create mip-specific SRVs for blur temp texture
				srvDesc.Texture2D.MostDetailedMip = 0;
				srvDesc.Texture2D.MipLevels = 1;
				DX::ThrowIfFailed(device->CreateShaderResourceView(shadowBlurTempTexture, &srvDesc, &shadowBlurTempMip0SRV));
				Util::SetResourceName(shadowBlurTempMip0SRV, "VolumetricShadows::ShadowBlurTemp SRV mip0");

				srvDesc.Texture2D.MostDetailedMip = 1;
				srvDesc.Texture2D.MipLevels = 1;
				DX::ThrowIfFailed(device->CreateShaderResourceView(shadowBlurTempTexture, &srvDesc, &shadowBlurTempMip1SRV));
				Util::SetResourceName(shadowBlurTempMip1SRV, "VolumetricShadows::ShadowBlurTemp SRV mip1");

				uavDesc.Texture2D.MipSlice = 0;
				DX::ThrowIfFailed(device->CreateUnorderedAccessView(shadowBlurTempTexture, &uavDesc, &shadowBlurTempMip0UAV));
				Util::SetResourceName(shadowBlurTempMip0UAV, "VolumetricShadows::ShadowBlurTemp UAV mip0");

				uavDesc.Texture2D.MipSlice = 1;
				DX::ThrowIfFailed(device->CreateUnorderedAccessView(shadowBlurTempTexture, &uavDesc, &shadowBlurTempMip1UAV));
				Util::SetResourceName(shadowBlurTempMip1UAV, "VolumetricShadows::ShadowBlurTemp UAV mip1");
			}

			// Get input dimensions for dispatch sizing
			ID3D11Resource* shadowResource = nullptr;
			shadowView->GetResource(&shadowResource);

			if (shadowResource) {
				ID3D11Texture2D* shadowTexture = nullptr;
				shadowResource->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&shadowTexture));

				if (shadowTexture && !(downsampleShadowMip0CS && downsampleShadowMip1CS && blurShadowHorizontalCS && blurShadowVerticalCS)) {
					const float lit[4] = { 1.0f, 1.0f, 0.0f, 0.0f };
					context->ClearUnorderedAccessViewFloat(shadowCopyMip0UAV, lit);
					context->ClearUnorderedAccessViewFloat(shadowCopyMip1UAV, lit);
					shadowTexture->Release();
					shadowTexture = nullptr;
				}

				if (shadowTexture) {
					D3D11_TEXTURE2D_DESC srcDesc;
					shadowTexture->GetDesc(&srcDesc);

					// Dispatch downsample compute shader
					auto renderer = CS_ENGINE_READ(Renderer, RecordTime, globals::game::renderer);
					auto& esramDepthStencil = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kVOLUMETRIC_LIGHTING_SHADOWMAPS_ESRAM];

					// Engine target fields can be tripwire handles: DXVK takes the wrapped object.
					ID3D11ShaderResourceView* csSrvs[2]{ shadowView, RenderGraph::Engine::Tripwire::Unwrap(esramDepthStencil.depthSRV) };
					context->CSSetShaderResources(0, 2, csSrvs);

					context->CSSetSamplers(0, 1, &linearSampler);

					// A group spans 16 source texels; a 32x reduction gathers twice per thread.
					auto dispatchSize = [&](uint32_t outputSize) {
						return srcDesc.Width / 16 / std::max(srcDesc.Width / outputSize / 16, 1u);
					};
					auto mip0Groups = dispatchSize(SHADOW_COPY_SIZE);
					auto mip1Groups = dispatchSize(SHADOW_COPY_SIZE / 2);

					// Mip 0 (cascade 1)
					ID3D11UnorderedAccessView* csUavs[1]{ shadowCopyMip0UAV };
					context->CSSetUnorderedAccessViews(0, 1, csUavs, nullptr);
					context->CSSetShader(downsampleShadowMip0CS, nullptr, 0);
					globals::profiler->BeginPass("VolumetricShadows::DownsampleMip0");
					context->Dispatch(mip0Groups, mip0Groups, 1);
					globals::profiler->EndPass();

					// Mip 1 (cascade 0)
					csUavs[0] = shadowCopyMip1UAV;
					context->CSSetUnorderedAccessViews(0, 1, csUavs, nullptr);
					context->CSSetShader(downsampleShadowMip1CS, nullptr, 0);
					globals::profiler->BeginPass("VolumetricShadows::DownsampleMip1");
					context->Dispatch(mip1Groups, mip1Groups, 1);
					globals::profiler->EndPass();

					// Unbind SRVs before blur passes
					csSrvs[0] = nullptr;
					csSrvs[1] = nullptr;
					context->CSSetShaderResources(0, 2, csSrvs);
					csUavs[0] = nullptr;
					context->CSSetUnorderedAccessViews(0, 1, csUavs, nullptr);

					constexpr uint32_t mip0Size = SHADOW_COPY_SIZE;
					constexpr uint32_t mip1Size = SHADOW_COPY_SIZE / 2;

					// 11x11 separable blur for Mip 0
					{
						const uint32_t GROUP_SIZE = 128;

						// Horizontal pass: shadowCopy mip0 -> shadowBlurTemp mip0
						ID3D11ShaderResourceView* blurSrvs[1]{ shadowCopyMip0SRV };
						context->CSSetShaderResources(0, 1, blurSrvs);
						csUavs[0] = shadowBlurTempMip0UAV;
						context->CSSetUnorderedAccessViews(0, 1, csUavs, nullptr);
						context->CSSetShader(blurShadowHorizontalCS, nullptr, 0);
						globals::profiler->BeginPass("VolumetricShadows::BlurHMip0");
						context->Dispatch((mip0Size + GROUP_SIZE - 1) / GROUP_SIZE, mip0Size, 1);
						globals::profiler->EndPass();

						// Unbind for next pass
						blurSrvs[0] = nullptr;
						context->CSSetShaderResources(0, 1, blurSrvs);
						csUavs[0] = nullptr;
						context->CSSetUnorderedAccessViews(0, 1, csUavs, nullptr);

						// Vertical pass: shadowBlurTemp mip0 -> shadowCopy mip0
						blurSrvs[0] = shadowBlurTempMip0SRV;
						context->CSSetShaderResources(0, 1, blurSrvs);
						csUavs[0] = shadowCopyMip0UAV;
						context->CSSetUnorderedAccessViews(0, 1, csUavs, nullptr);
						context->CSSetShader(blurShadowVerticalCS, nullptr, 0);
						globals::profiler->BeginPass("VolumetricShadows::BlurVMip0");
						context->Dispatch(mip0Size, (mip0Size + GROUP_SIZE - 1) / GROUP_SIZE, 1);
						globals::profiler->EndPass();

						// Unbind
						blurSrvs[0] = nullptr;
						context->CSSetShaderResources(0, 1, blurSrvs);
						csUavs[0] = nullptr;
						context->CSSetUnorderedAccessViews(0, 1, csUavs, nullptr);
					}

					// 11x11 separable blur for Mip 1
					{
						const uint32_t GROUP_SIZE = 128;

						// Horizontal pass: shadowCopy mip1 -> shadowBlurTemp mip1
						ID3D11ShaderResourceView* blurSrvs[1]{ shadowCopyMip1SRV };
						context->CSSetShaderResources(0, 1, blurSrvs);
						csUavs[0] = shadowBlurTempMip1UAV;
						context->CSSetUnorderedAccessViews(0, 1, csUavs, nullptr);
						context->CSSetShader(blurShadowHorizontalCS, nullptr, 0);
						globals::profiler->BeginPass("VolumetricShadows::BlurHMip1");
						context->Dispatch((mip1Size + GROUP_SIZE - 1) / GROUP_SIZE, mip1Size, 1);
						globals::profiler->EndPass();

						// Unbind for next pass
						blurSrvs[0] = nullptr;
						context->CSSetShaderResources(0, 1, blurSrvs);
						csUavs[0] = nullptr;
						context->CSSetUnorderedAccessViews(0, 1, csUavs, nullptr);

						// Vertical pass: shadowBlurTemp mip1 -> shadowCopy mip1
						blurSrvs[0] = shadowBlurTempMip1SRV;
						context->CSSetShaderResources(0, 1, blurSrvs);
						csUavs[0] = shadowCopyMip1UAV;
						context->CSSetUnorderedAccessViews(0, 1, csUavs, nullptr);
						context->CSSetShader(blurShadowVerticalCS, nullptr, 0);
						globals::profiler->BeginPass("VolumetricShadows::BlurVMip1");
						context->Dispatch(mip1Size, (mip1Size + GROUP_SIZE - 1) / GROUP_SIZE, 1);
						globals::profiler->EndPass();

						// Unbind
						blurSrvs[0] = nullptr;
						context->CSSetShaderResources(0, 1, blurSrvs);
						csUavs[0] = nullptr;
						context->CSSetUnorderedAccessViews(0, 1, csUavs, nullptr);
					}

					// Cleanup CS state
					ID3D11SamplerState* nullSampler = nullptr;
					context->CSSetSamplers(0, 1, &nullSampler);
					context->CSSetShader(nullptr, nullptr, 0);

					shadowTexture->Release();
				}
				shadowResource->Release();
			}
		}

		auto* srv = shadowView ? (shadowCopySRV ? shadowCopySRV : shadowView) : nullptr;
		SetSharedShadowMapSRV(context, srv);

		if (shadowView)
			shadowView->Release();
		shadowView = nullptr;
	}
}

void VolumetricShadows::SetSharedShadowMapSRV(ID3D11DeviceContext* a_context, ID3D11ShaderResourceView* a_srv)
{
	boundSharedShadowMap = a_srv;
	a_context->PSSetShaderResources(kSharedShadowMapShaderSlot, 1, &a_srv);
}

void VolumetricShadows::DrawDebugSection()
{
	Util::DebugSection section;
	if (!section)
		return;

	ImGui::Text(T(TKEY("focus_targets"), "Focus shadow targets: %u"), FocusTargetCount());

	static float debugRescale = .3f;
	ImGui::SliderFloat(T(TKEY("view_resize"), "View Resize"), &debugRescale, 0.f, 1.f);

	auto DisplayRT = [&](const char* label, ID3D11Texture2D* tex, ID3D11ShaderResourceView* srv, uint32_t mip) {
		if (srv && tex) {
			D3D11_TEXTURE2D_DESC desc;
			tex->GetDesc(&desc);
			const uint32_t width = std::max(desc.Width >> mip, 1u);
			const uint32_t height = std::max(desc.Height >> mip, 1u);
			char buf[128];
			snprintf(buf, sizeof(buf), "%s (%ux%u)", label, width, height);
			if (ImGui::TreeNode(buf)) {
				ImGui::Image(srv, { width * debugRescale, height * debugRescale });
				ImGui::TreePop();
			}
		}
	};

	// Mip 0 holds cascade 1, mip 1 holds cascade 0.
	DisplayRT(T(TKEY("buffer_cascade_0"), "VSM Cascade 0"), shadowCopyTexture, shadowCopyMip1SRV, 1);
	DisplayRT(T(TKEY("buffer_cascade_1"), "VSM Cascade 1"), shadowCopyTexture, shadowCopyMip0SRV, 0);
	DisplayRT(T(TKEY("buffer_render_graph"), "VSM (render graph)"), ORGVolumetricShadows::Get().SharedShadowMapTexture(), ORGVolumetricShadows::Get().SharedShadowMapSRV(), 0);
}

void VolumetricShadows::DrawSettings()
{
	if (ImGui::Checkbox(T(TKEY("focus_shadows"), "Focus Shadows"), &settings.FocusShadows))
		ApplyFocusShadows();
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("focus_shadows_tooltip"),
							  "Gives the player and nearby actors their own high-resolution shadow maps, so their shadows stay sharp.\n"
							  "When off, they cast shadows from the regular shadow maps only. Applies immediately."));
	}
}

void VolumetricShadows::LoadSettings(json& o_json)
{
	settings = {};
	if (o_json.is_object())
		if (const auto it = o_json.find("FocusShadows"); it != o_json.end() && it->is_boolean())
			settings.FocusShadows = it->get<bool>();
	ApplyFocusShadows();
}

void VolumetricShadows::SaveSettings(json& o_json)
{
	o_json["FocusShadows"] = settings.FocusShadows;
}

void VolumetricShadows::RestoreDefaultSettings()
{
	settings = {};
	ApplyFocusShadows();
}

void VolumetricShadows::DataLoaded()
{
	engineFocusLimit = FocusTargetLimit();
	logger::info("[VolumetricShadows] engine focus target limit {}, focus shadows {}", *engineFocusLimit, settings.FocusShadows ? "on" : "off");
	ApplyFocusShadows();
}

void VolumetricShadows::ApplyFocusShadows() const
{
	if (!engineFocusLimit)
		return;
	// The game thread reads the limit once a frame; a 32-bit store is all it can see change.
	std::atomic_ref<std::uint32_t>(FocusTargetLimit()).store(settings.FocusShadows ? *engineFocusLimit : 0u, std::memory_order_relaxed);
}

struct CreateDepthStencil_VolumetricLighting
{
	static void thunk(RE::BSGraphics::Renderer* This, uint32_t a_target, RE::BSGraphics::DepthStencilTargetProperties* a_properties)
	{
		NativeHooks::Fired<CreateDepthStencil_VolumetricLighting>();
		RE::BSGraphics::DepthStencilTargetProperties properties = *a_properties;
		a_properties->height = 1024;
		a_properties->width = 1024;
		func(This, a_target, &properties);
	}
	static inline REL::Relocation<decltype(thunk)> func;
};

void VolumetricShadows::EarlyPrepass()
{
	ORGVolumetricShadows::Get().UpdateImports();
}

void VolumetricShadows::PostPostLoad()
{
	stl::write_thunk_call<CreateDepthStencil_VolumetricLighting>(REL::RelocationID(100458, 107175).address() + REL::Relocate(0x9DC, 0x9DC));
	NativeHooks::Reached<CreateDepthStencil_VolumetricLighting>();
}

bool VolumetricShadows::HasShaderDefine(RE::BSShader::Type)
{
	return true;
}

#undef I18N_KEY_PREFIX
