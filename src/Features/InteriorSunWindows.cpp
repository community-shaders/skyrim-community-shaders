#include "InteriorSun.h"
#include "InteriorSunOpenings.h"
#include "InteriorSunWindows.h"

#include "Features/DrawcallLimitFix/Integrations/InteriorSun/WindowEntries.h"

#include "Buffer.h"
#include "EngineFixes/ShadowCascadeCacheFix.h"
#include "EnginePorts/Engine.h"
#include "I18n/I18n.h"
#include "Menu.h"
#include "Menu/ThemeManager.h"
#include "Profiler.h"
#include "RenderGraph/Native/Native.h"
#include "SceneRenderer/EngineAccess/EngineReleases.h"
#include "Snapshot/Holders.h"
#include "State.h"
#include "Utils/D3D.h"
#include "Utils/DebugSection.h"
#include "Utils/ExternalEmittance.h"
#include "Utils/FileSystem.h"
#include "Utils/Format.h"
#include "Utils/Game.h"
#include "Utils/NativeHooks.h"

#define I18N_KEY_PREFIX "feature.interior_sun."

namespace
{
	constexpr size_t kCascadeCount = 3;
	// Mirrors the NearEntry/FarEntry/DistantEntry and CasterEntry registers in Common/WindowShadow.hlsli.
	constexpr std::array<UINT, kCascadeCount> kReceiverSlots{ 75, 104, 107 };
	constexpr UINT kCasterSlot = 108;
	constexpr wchar_t kShader[] = L"Data\\Shaders\\InteriorSun\\WindowShadow.hlsl";
	constexpr wchar_t kUtilityShader[] = L"Data\\Shaders\\Utility.hlsl";
	constexpr auto kRescanInterval = std::chrono::seconds(2);

	struct Pane
	{
		RE::NiPointer<RE::BSGeometry> geometry;  // holder: InteriorSun.Windows
		RE::NiSourceTexturePtr mask;
		std::string sourcePath;
		bool transmitOnly{};
	};

	struct LoadedReference
	{
		RE::NiPointer<RE::NiAVObject> root;                 // holder: InteriorSun.Windows
		std::vector<Pane> panes;
		std::vector<RE::NiPointer<RE::BSGeometry>> shell;  // holder: InteriorSun.Windows
		std::string meshPath;
		bool seen{};
	};

	struct WindowTextureRule
	{
		RE::NiSourceTexturePtr mask;
		bool useDiffuseMask{};
		bool transmitOnly{};
		std::uint8_t code{};  // InteriorSunWindows::RuleCode
		std::optional<std::vector<std::string>> whitelist;
		std::vector<std::string> blacklist;

		bool Matches(const std::string& mesh) const
		{
			return (!whitelist || std::ranges::find(*whitelist, mesh) != whitelist->end()) &&
			       std::ranges::find(blacklist, mesh) == blacklist.end();
		}
	};

	struct alignas(16) PaneConstants
	{
		float alphaReference;
		uint32_t transmitOnly;
		float padding[2]{};
		DirectX::XMFLOAT4X4 worldViewProj;
		float4 uvTransform;
	};

	struct Cascade
	{
		winrt::com_ptr<ID3D11RenderTargetView> rtv;
		winrt::com_ptr<ID3D11ShaderResourceView> srv;
		UINT width{}, height{};
		bool written{};
		bool held{};           // the entries match the depth the shadow map slice currently holds
		uint32_t drawCount{};  // the shadow map draw the entries were made for
		bool detectOpenings{};
		InteriorSunOpenings::Projection openings;
	};

	struct Pipeline
	{
		winrt::com_ptr<ID3DBlob> bytecode;
		winrt::com_ptr<ID3D11VertexShader> paneVS, fullscreenVS;
		winrt::com_ptr<ID3D11PixelShader> panePS, initializePS, opaquePS;
		winrt::com_ptr<ID3D11RasterizerState> raster;
		winrt::com_ptr<ID3D11BlendState> furthestPane;
		winrt::com_ptr<ID3D11DepthStencilState> writeDepth;
		std::array<winrt::com_ptr<ID3D11SamplerState>, 4> samplers;
		std::unique_ptr<ConstantBuffer> constants;
		std::unordered_map<UINT, winrt::com_ptr<ID3D11InputLayout>> layouts;
		std::array<std::unordered_map<uint32_t, winrt::com_ptr<ID3D11PixelShader>>, 2> utilityCasters;

		bool Initialize();
		ID3D11InputLayout* Layout(UINT uvOffset);
		ID3D11PixelShader* UtilityCaster(const RE::BSShader& shader, uint32_t descriptor, bool opaque);
	};

	struct WindowState
	{
		std::unordered_map<std::string, WindowTextureRule> masks;
		// DCLF's view of the rules, built with them at DataLoaded and read-only after: each rule's source diffuse texture (held so its
		// view stays the one materials bind), the views a pane draws by, and the listed rules by mesh group.
		std::vector<RE::NiSourceTexturePtr> diffuses;
		std::unordered_map<const ID3D11ShaderResourceView*, InteriorSunWindows::PaneTexture> paneTextures;
		std::unordered_map<std::string, std::uint8_t> meshClasses;  // by mesh path; a mesh no list names is class 0
		std::array<std::bitset<InteriorSunWindows::kMeshClasses>, InteriorSunWindows::kRuleCodes> passes;  // by rule code, then mesh class
		std::bitset<InteriorSunWindows::kRuleCodes> transmitCodes;
		std::vector<std::string> inexactRules;
		std::vector<Pane> panes;
		std::unordered_map<RE::FormID, LoadedReference> references;
		std::unordered_set<const RE::BSGeometry*> geometries;
		// Panes drawn into the current camera's entries; a transmit-only pane keeps its native caster.
		std::unordered_set<const RE::BSGeometry*> skippedCasters;
		std::array<Cascade, kCascadeCount> cascades;
		Cascade volumetricCasterEntry;
		Cascade mergedEntry;
		InteriorSunOpenings::Detector detector;
		float3 shellMin{}, shellMax{};
		std::unique_ptr<InteriorSunOpenings::ShadowMapPreview> preview;
		RE::TESObjectCELL* cell{};
		std::chrono::steady_clock::time_point nextScan{};
		Pipeline pipeline;
		bool detectionFailed{};
		bool failed{}, shadowPhase{}, receiverBound{}, casterBound{};
		UINT target{}, slice{};
		Cascade* current{};
		uint32_t idleFrames{};
		winrt::com_ptr<ID3D11PixelShader> savedPS;
		ID3D11PixelShader* overridePS{};
	};
	WindowState windows;
	thread_local bool renderThread = false;

	void BindReceivers(ID3D11ShaderResourceView* const (&entries)[kCascadeCount])
	{
		auto context = globals::d3d::context;
		for (size_t i = 0; i < kCascadeCount; ++i) {
			context->PSSetShaderResources(kReceiverSlots[i], 1, &entries[i]);
			context->CSSetShaderResources(kReceiverSlots[i], 1, &entries[i]);
		}
	}

	std::string AssetPath(const char* path, std::string_view directory)
	{
		if (!path || !*path)
			return {};
		auto normalized = Util::FixFilePath(path);
		if (normalized.starts_with('/'))
			normalized.erase(0, 1);
		if (normalized.starts_with("data/"))
			normalized.erase(0, 5);
		if (!normalized.starts_with(directory))
			normalized.insert(0, directory);
		return normalized;
	}

	bool ReadMeshList(const json& list, std::vector<std::string>& meshes)
	{
		if (!list.is_array())
			return false;
		for (const auto& item : list) {
			if (!item.is_string())
				return false;
			auto mesh = AssetPath(item.get_ref<const std::string&>().c_str(), "meshes/");
			if (!mesh.ends_with(".nif"))
				return false;
			meshes.push_back(std::move(mesh));
		}
		return true;
	}

	const WindowTextureRule* FindTextureRule(const char* path)
	{
		if (!path || !*path)
			return nullptr;
		thread_local std::map<std::string, const WindowTextureRule*, std::less<>> cache;
		if (const auto cached = cache.find(path); cached != cache.end())
			return cached->second;
		const auto key = AssetPath(path, "textures/");
		auto it = windows.masks.find(key);
		constexpr std::string_view pbr = "textures/pbr/";
		if (it == windows.masks.end() && key.starts_with(pbr))
			it = windows.masks.find("textures/" + key.substr(pbr.size()));
		const auto* rule = it != windows.masks.end() ? &it->second : nullptr;
		cache.emplace(path, rule);
		return rule;
	}

	const WindowTextureRule* FindWindowTexture(RE::BSShaderMaterial* material, RE::NiSourceTexture*& diffuse, std::string* sourcePath = nullptr)
	{
		const char* path{};
		if (material->GetType() == RE::BSShaderMaterial::Type::kLighting) {
			auto lighting = static_cast<RE::BSLightingShaderMaterialBase*>(material);
			diffuse = lighting->diffuseTexture.get();
			path = lighting->textureSet ? lighting->textureSet->GetTexturePath(RE::BSTextureSet::Texture::kDiffuse) : nullptr;
		} else if (material->GetType() == RE::BSShaderMaterial::Type::kEffect) {
			auto effect = static_cast<RE::BSEffectShaderMaterial*>(material);
			diffuse = effect->sourceTexture.get();
			path = effect->sourceTexturePath.c_str();
		}
		for (const char* candidate : { diffuse ? diffuse->name.c_str() : nullptr, path }) {
			if (const auto* rule = FindTextureRule(candidate)) {
				if (sourcePath)
					*sourcePath = AssetPath(candidate, "textures/");
				return rule;
			}
		}
		return nullptr;
	}

	std::string MeshPath(RE::TESObjectREFR* ref)
	{
		auto* base = ref ? ref->GetBaseObject() : nullptr;
		auto* model = base ? base->As<RE::TESModel>() : nullptr;
		return AssetPath(model ? model->GetModel() : nullptr, "meshes/");
	}

	float WindowGlowMultiplier(const RE::BSRenderPass* pass)
	{
		const auto& sun = globals::features::interiorSun;
		if (!sun.loaded || sun.settings.WindowGlowMultiplier == 1.0f || !globals::game::tes || !globals::game::tes->interiorCell ||
			!pass || !ExternalEmittance::UsesOwnEmit(*pass) || !pass->shaderProperty->material || windows.masks.empty())
			return 1.0f;
		RE::NiSourceTexture* diffuse{};
		const auto* rule = FindWindowTexture(pass->shaderProperty->material, diffuse);
		if (!rule || ((rule->whitelist || !rule->blacklist.empty()) && !rule->Matches(MeshPath(pass->geometry->GetUserData()))))
			return 1.0f;
		return sun.settings.WindowGlowMultiplier;
	}

	struct BSLightingShaderProperty_SetupGeometry
	{
		static bool thunk(RE::BSLightingShaderProperty* property, RE::BSGeometry* geometry)
		{
			ExternalEmittance::RecordOwnEmit(*property, geometry);
			return func(property, geometry);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct BSLightingShader_SetupGeometry
	{
		static void thunk(RE::BSShader* shader, RE::BSRenderPass* pass, uint32_t renderFlags)
		{
			globals::state->permutationData.MaterialEmissiveMultiplier = WindowGlowMultiplier(pass);
			func(shader, pass, renderFlags);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	/** @brief Moves a reference's engine objects (its root, panes and shell) onto a_out for the engine release lane. */
	void TakeReferences(LoadedReference& a_reference, std::vector<RE::NiPointer<RE::NiRefObject>>& a_out)
	{
		a_out.emplace_back(std::move(a_reference.root));
		for (auto& pane : a_reference.panes)
			a_out.emplace_back(std::move(pane.geometry));
		for (auto& geometry : a_reference.shell)
			a_out.emplace_back(std::move(geometry));
		a_reference.panes.clear();
		a_reference.shell.clear();
	}

	/** @brief Lets go of every engine object the window state holds, through the engine release lane. Render thread. */
	void ReleaseWindowObjects()
	{
		std::vector<RE::NiPointer<RE::NiRefObject>> released;
		for (auto& [id, reference] : windows.references)
			TakeReferences(reference, released);
		for (auto& pane : windows.panes)
			released.emplace_back(std::move(pane.geometry));
		SceneRenderer::EngineReleases::PushReferences(std::move(released));
		windows.references.clear();
		windows.panes.clear();
		windows.geometries.clear();
		windows.detector.SetShell({});
		windows.cell = nullptr;
	}

	void CollectPanes(RE::TESObjectCELL* cell)
	{
		std::vector<RE::NiPointer<RE::NiRefObject>> released;
		std::vector<Pane> panes;
		std::vector<InteriorSunOpenings::ShellShape> shell;
		float3 shellMin{ FLT_MAX }, shellMax{ -FLT_MAX };
		std::unordered_set<const RE::BSGeometry*> geometries;
		if (windows.cell != cell) {
			for (auto& [id, reference] : windows.references)
				TakeReferences(reference, released);
			windows.references.clear();
			// A merge failure belongs to the cell whose shell caused it; give the next cell a fresh attempt.
			windows.detectionFailed = false;
		}
		cell->ForEachReference([&](RE::TESObjectREFR* ref) {
			auto root = ref->Get3D();
			if (!root || ref->IsDisabled())
				return RE::BSContainer::ForEachResult::kContinue;
			auto& reference = windows.references[ref->GetFormID()];
			reference.seen = true;
			if (reference.root.get() != root) {
				TakeReferences(reference, released);
				reference.root.reset(root);
				auto base = ref->GetBaseObject();
				reference.meshPath = MeshPath(ref);
				RE::BSVisit::TraverseScenegraphGeometries(root, [&](RE::BSGeometry* geometry) {
					auto& data = geometry->GetGeometryRuntimeData();
					auto property = data.shaderProperty.get();
					if (!data.skinInstance && geometry->AsTriShape() && property && property->material &&
						data.vertexDesc.HasFlag(RE::BSGraphics::Vertex::VF_UV)) {
						std::string path;
						RE::NiSourceTexture* diffuse{};
						const auto* rule = FindWindowTexture(property->material, diffuse, &path);
						if (rule && rule->Matches(reference.meshPath)) {
							auto* mask = rule->useDiffuseMask ? diffuse : rule->mask.get();
							if (mask)
								reference.panes.push_back({ RE::NiPointer<RE::BSGeometry>(geometry), RE::NiSourceTexturePtr(mask), std::move(path), rule->transmitOnly });
						}
					}
					if (base && base->Is(RE::FormType::Static, RE::FormType::StaticCollection) && !data.skinInstance &&
						geometry->AsTriShape() && property && property->material && property->material->GetType() == RE::BSShaderMaterial::Type::kLighting &&
						property->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kCastShadows) && geometry->worldBound.radius > 0 &&
						(!data.alphaProperty || !data.alphaProperty->GetAlphaBlending() || data.alphaProperty->GetAlphaTesting()))
						reference.shell.emplace_back(geometry);
					return RE::BSVisit::BSVisitControl::kContinue;
				});
			}
			for (const auto& geometry : reference.shell)
				if (geometry->GetGeometryRuntimeData().rendererData && !geometry->GetAppCulled()) {
					shell.push_back({ geometry, geometry->world });
					const auto& bound = geometry->worldBound;
					const float3 center{ bound.center.x, bound.center.y, bound.center.z };
					shellMin = float3::Min(shellMin, center - float3(bound.radius));
					shellMax = float3::Max(shellMax, center + float3(bound.radius));
				}
			for (const auto& pane : reference.panes)
				if (geometries.insert(pane.geometry.get()).second)
					panes.push_back(pane);
			return RE::BSContainer::ForEachResult::kContinue;
		});
		std::erase_if(windows.references, [&](auto& pair) {
			if (pair.second.seen)
				return false;
			TakeReferences(pair.second, released);
			return true;
		});
		for (auto& [id, reference] : windows.references)
			reference.seen = false;
		if (windows.cell != cell || geometries != windows.geometries)
			logger::info("[Interior Sun] Cell {:08X}: {} mapped window shapes", cell->GetFormID(), panes.size());
		windows.shellMin = shellMin;
		windows.shellMax = shellMax;
		windows.detector.SetShell(std::move(shell));
		windows.cell = cell;
		for (auto& pane : windows.panes)
			released.emplace_back(std::move(pane.geometry));
		SceneRenderer::EngineReleases::PushReferences(std::move(released));
		windows.panes = std::move(panes);
		windows.geometries = std::move(geometries);
		windows.nextScan = std::chrono::steady_clock::now() + kRescanInterval;
	}

	bool Pipeline::Initialize()
	{
		auto device = globals::d3d::device;
		paneVS.attach(static_cast<ID3D11VertexShader*>(Util::CompileShader(kShader, {}, "vs_5_0", "PaneVS", bytecode.put())));
		if (!paneVS || !bytecode)
			return false;
		Util::SetResourceName(paneVS.get(), "InteriorSun::Pane VS");
		fullscreenVS.attach(static_cast<ID3D11VertexShader*>(Util::CompileShader(kShader, {}, "vs_5_0", "FullscreenVS")));
		const std::vector<std::pair<const char*, const char*>> paneDefines{
			{ "INTERIOR_WINDOW_PANE", "1" }, { "RENDER_SHADOWMAP", "1" }, { "TEXTURE", "1" }, { "ALPHA_TEST", "1" },
			{ "SHADOWFILTER", "0" }, { "SHADOWSPLITCOUNT", "3" }
		};
		panePS.attach(static_cast<ID3D11PixelShader*>(Util::CompileShader(kUtilityShader, paneDefines, "ps_5_0")));
		initializePS.attach(static_cast<ID3D11PixelShader*>(Util::CompileShader(kShader, {}, "ps_5_0", "InitializeDepthPS")));
		opaquePS.attach(static_cast<ID3D11PixelShader*>(Util::CompileShader(kShader, {}, "ps_5_0", "OpaqueCasterPS")));
		if (!fullscreenVS || !panePS || !initializePS || !opaquePS)
			return false;
		Util::SetResourceName(fullscreenVS.get(), "InteriorSun::Fullscreen VS");
		Util::SetResourceName(panePS.get(), "InteriorSun::Pane PS");
		Util::SetResourceName(initializePS.get(), "InteriorSun::InitializeDepth PS");
		Util::SetResourceName(opaquePS.get(), "InteriorSun::OpaqueCaster PS");

		D3D11_RASTERIZER_DESC rs{};
		rs.FillMode = D3D11_FILL_SOLID;
		// Only the sun-facing side admits light into the room.
		rs.CullMode = D3D11_CULL_BACK;
		rs.DepthClipEnable = true;
		DX::ThrowIfFailed(device->CreateRasterizerState(&rs, raster.put()));
		Util::SetResourceName(raster.get(), "InteriorSun::WindowRaster");
		D3D11_BLEND_DESC blend{};
		auto& rt = blend.RenderTarget[0];
		rt.BlendEnable = true;
		rt.SrcBlend = rt.DestBlend = rt.SrcBlendAlpha = rt.DestBlendAlpha = D3D11_BLEND_ONE;
		rt.BlendOp = rt.BlendOpAlpha = D3D11_BLEND_OP_MAX;
		rt.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED;
		DX::ThrowIfFailed(device->CreateBlendState(&blend, furthestPane.put()));
		Util::SetResourceName(furthestPane.get(), "InteriorSun::FurthestPane");
		D3D11_DEPTH_STENCIL_DESC depth{};
		depth.DepthEnable = true;
		depth.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
		depth.DepthFunc = D3D11_COMPARISON_ALWAYS;
		DX::ThrowIfFailed(device->CreateDepthStencilState(&depth, writeDepth.put()));
		Util::SetResourceName(writeDepth.get(), "InteriorSun::WriteWindowDepth");
		D3D11_SAMPLER_DESC sampling{};
		sampling.Filter = D3D11_FILTER_ANISOTROPIC;
		sampling.MaxAnisotropy = D3D11_MAX_MAXANISOTROPY;
		sampling.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
		sampling.MaxLOD = D3D11_FLOAT32_MAX;
		for (UINT mode = 0; mode < samplers.size(); ++mode) {
			sampling.AddressU = (mode & 2) ? D3D11_TEXTURE_ADDRESS_WRAP : D3D11_TEXTURE_ADDRESS_CLAMP;
			sampling.AddressV = (mode & 1) ? D3D11_TEXTURE_ADDRESS_WRAP : D3D11_TEXTURE_ADDRESS_CLAMP;
			DX::ThrowIfFailed(device->CreateSamplerState(&sampling, samplers[mode].put()));
			Util::SetResourceName(samplers[mode].get(), "InteriorSun::WindowSampler %u", mode);
		}
		constants = std::make_unique<ConstantBuffer>(ConstantBufferDesc<PaneConstants>(), "InteriorSun::PaneConstants");
		return true;
	}

	ID3D11InputLayout* Pipeline::Layout(UINT uvOffset)
	{
		auto [it, inserted] = layouts.try_emplace(uvOffset);
		if (inserted) {
			D3D11_INPUT_ELEMENT_DESC elements[]{
				{ "POSITION", 0, uvOffset < 16 ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 },
				{ "TEXCOORD", 0, DXGI_FORMAT_R16G16_FLOAT, 0, uvOffset, D3D11_INPUT_PER_VERTEX_DATA, 0 }
			};
			DX::ThrowIfFailed(globals::d3d::device->CreateInputLayout(elements, ARRAYSIZE(elements), bytecode->GetBufferPointer(), bytecode->GetBufferSize(), it->second.put()));
			Util::SetResourceName(it->second.get(), "InteriorSun::WindowLayout");
		}
		return it->second.get();
	}

	ID3D11PixelShader* Pipeline::UtilityCaster(const RE::BSShader& shader, uint32_t descriptor, bool opaque)
	{
		auto [it, inserted] = utilityCasters[opaque].try_emplace(descriptor);
		if (inserted) {
			auto defines = SIE::ShaderCache::GetTechniqueDefines(shader, descriptor);
			defines.emplace_back("INTERIOR_WINDOW_CASTER", "1");
			it->second.attach(static_cast<ID3D11PixelShader*>(Util::CompileShader(kUtilityShader, defines, "ps_5_0", opaque ? "ClipWindowCaster" : "main")));
		}
		return it->second.get();
	}

	// Frees the window entry maps once interior sun shadows have stopped drawing; SizeCascade recreates them.
	void ReleaseCascades()
	{
		if (std::exchange(windows.receiverBound, false)) {
			ID3D11ShaderResourceView* entries[kCascadeCount]{};
			BindReceivers(entries);
		}
		auto release = [](Cascade& cascade) {
			cascade.rtv = nullptr;
			cascade.srv = nullptr;
			cascade.width = cascade.height = 0;
			cascade.written = cascade.held = false;
		};
		for (auto& cascade : windows.cascades)
			release(cascade);
		release(windows.volumetricCasterEntry);
		release(windows.mergedEntry);
		windows.current = nullptr;
	}

	void SizeCascade(Cascade& cascade, UINT width, UINT height)
	{
		if (cascade.width == width && cascade.height == height && cascade.srv)
			return;
		auto device = globals::d3d::device;
		D3D11_TEXTURE2D_DESC desc{};
		desc.Width = width;
		desc.Height = height;
		desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
		desc.Format = DXGI_FORMAT_R32_FLOAT;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
		winrt::com_ptr<ID3D11Texture2D> texture;
		DX::ThrowIfFailed(device->CreateTexture2D(&desc, nullptr, texture.put()));
		Util::SetResourceName(texture.get(), "InteriorSun::WindowEntry");
		Cascade sized;
		DX::ThrowIfFailed(device->CreateRenderTargetView(texture.get(), nullptr, sized.rtv.put()));
		DX::ThrowIfFailed(device->CreateShaderResourceView(texture.get(), nullptr, sized.srv.put()));
		Util::SetResourceName(sized.rtv.get(), "InteriorSun::WindowEntry RTV");
		Util::SetResourceName(sized.srv.get(), "InteriorSun::WindowEntry SRV");
		sized.width = width;
		sized.height = height;
		cascade = std::move(sized);
	}

	bool DrawPane(const Pane& pane, const RE::BSGraphics::ViewData& eye, const RE::NiPoint3& adjust)
	{
		auto geometry = pane.geometry.get();
		auto& data = geometry->GetGeometryRuntimeData();
		auto mesh = data.rendererData;
		auto source = pane.mask->rendererTexture;
		if (!mesh || !mesh->vertexBuffer || !mesh->indexBuffer || !source || !source->resourceView || !data.shaderProperty || !data.shaderProperty->material)
			return false;
		auto& pipeline = windows.pipeline;
		auto context = globals::d3d::context;
		const auto count = geometry->AsTriShape()->GetTrishapeRuntimeData().triangleCount * 3u;
		const auto uvOffset = data.vertexDesc.GetAttributeOffset(RE::BSGraphics::Vertex::VA_TEXCOORD0);
		const UINT stride = UINT(std::bit_cast<uint64_t>(data.vertexDesc) & 0xfu) * sizeof(float);
		if (!count || uvOffset < 8 || uvOffset + sizeof(uint32_t) > stride)
			return false;
		auto transform = geometry->world;
		transform.translate -= adjust;
		alignas(16) DirectX::XMFLOAT3X4 world;
		Util::StoreTransform3x4NoScale(world, transform);
		const float4x4 viewProj = eye.viewProjMat;
		PaneConstants cb{};
		DirectX::XMStoreFloat4x4(&cb.worldViewProj, DirectX::XMMatrixScaling(transform.scale, transform.scale, transform.scale) *
														DirectX::XMLoadFloat3x4(&world) * DirectX::XMLoadFloat4x4(&viewProj));
		auto material = data.shaderProperty->material;
		cb.uvTransform = float4{ material->texCoordScale[0].x, material->texCoordScale[0].y, material->texCoordOffset[0].x, material->texCoordOffset[0].y };
		cb.alphaReference = data.alphaProperty && data.alphaProperty->GetAlphaTesting() ? data.alphaProperty->alphaThreshold / 255.0f : 0.5f;
		cb.transmitOnly = pane.transmitOnly;
		pipeline.constants->Update(cb);
		context->IASetInputLayout(pipeline.Layout(uvOffset));
		auto vertices = REX::W32::AsReal(mesh->vertexBuffer);
		const UINT offset = 0;
		context->IASetVertexBuffers(0, 1, &vertices, &stride, &offset);
		context->IASetIndexBuffer(REX::W32::AsReal(mesh->indexBuffer), DXGI_FORMAT_R16_UINT, 0);
		auto mask = REX::W32::AsReal(source->resourceView);
		const auto mode = material->GetType() == RE::BSShaderMaterial::Type::kEffect ?
		                      UINT(static_cast<RE::BSEffectShaderMaterial*>(material)->effectClampMode.get()) :
		                      UINT(static_cast<RE::BSLightingShaderMaterialBase*>(material)->textureClampMode);
		auto sampler = pipeline.samplers[mode & 3u].get();
		context->PSSetSamplers(0, 1, &sampler);
		context->PSSetShaderResources(0, 1, &mask);
		context->DrawIndexed(count, 0, 0);
		return true;
	}

	void UnbindCaster()
	{
		if (!windows.casterBound)
			return;
		auto context = globals::d3d::context;
		ID3D11ShaderResourceView* none{};
		context->PSSetShaderResources(kCasterSlot, 1, &none);
		winrt::com_ptr<ID3D11PixelShader> bound;
		context->PSGetShader(bound.put(), nullptr, nullptr);
		if (windows.overridePS && bound.get() == windows.overridePS)
			context->PSSetShader(windows.savedPS.get(), nullptr, 0);
		windows.overridePS = nullptr;
		windows.savedPS = nullptr;
		windows.casterBound = false;
	}

	bool IsCurrentTarget()
	{
		if (!windows.current)
			return false;
		const auto& state = globals::game::shadowState->GetRuntimeData();
		return state.depthStencil == windows.target && state.depthStencilSlice == windows.slice;
	}

	bool Rasterize(Cascade& cascade, const RE::BSGraphics::ViewData& eye, const RE::NiPoint3& adjust, ID3D11DepthStencilView* dsv)
	{
		auto context = globals::d3d::context;
		auto& pipeline = windows.pipeline;
		globals::profiler->BeginPass("InteriorSun::WindowShadow");
		const SKSE::stl::scope_exit endPass([]() noexcept { globals::profiler->EndPass(); });
		Util::FullscreenPassScope scope(context);
		D3D11_VIEWPORT viewport{ eye.viewPort[0] * cascade.width, (1.0f - eye.viewPort[2]) * cascade.height,
			(eye.viewPort[1] - eye.viewPort[0]) * cascade.width, (eye.viewPort[2] - eye.viewPort[3]) * cascade.height, 0.0f, 1.0f };
		if (viewport.Width <= 0 || viewport.Height <= 0)
			return false;
		context->RSSetViewports(1, &viewport);
		context->RSSetState(pipeline.raster.get());
		context->GSSetShader(nullptr, nullptr, 0);
		context->HSSetShader(nullptr, nullptr, 0);
		context->DSSetShader(nullptr, nullptr, 0);
		context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		const float clear[4]{};
		context->ClearRenderTargetView(cascade.rtv.get(), clear);
		auto rtv = cascade.rtv.get();
		context->OMSetRenderTargets(1, &rtv, nullptr);
		context->OMSetBlendState(pipeline.furthestPane.get(), nullptr, UINT_MAX);
		context->VSSetShader(pipeline.paneVS.get(), nullptr, 0);
		context->PSSetShader(pipeline.panePS.get(), nullptr, 0);
		auto cb = pipeline.constants->CB();
		context->VSSetConstantBuffers(0, 1, &cb);
		// Utility.hlsl reads AlphaTestRefRS from b11, the first float of the pane constants.
		context->PSSetConstantBuffers(11, 1, &cb);
		bool drew = false;
		for (auto& pane : windows.panes) {
			if (!DrawPane(pane, eye, adjust))
				continue;
			drew = true;
			if (!pane.transmitOnly)
				windows.skippedCasters.insert(pane.geometry.get());
		}
		// The volumetric pass intersects both depth maps, so only the main map should impose the pane's alpha.
		if (cascade.detectOpenings || !drew || !dsv)
			return drew || cascade.detectOpenings;

		context->OMSetRenderTargets(0, nullptr, dsv);
		context->OMSetDepthStencilState(pipeline.writeDepth.get(), 0);
		context->OMSetBlendState(nullptr, nullptr, UINT_MAX);
		context->IASetInputLayout(nullptr);
		context->VSSetShader(pipeline.fullscreenVS.get(), nullptr, 0);
		context->PSSetShader(pipeline.initializePS.get(), nullptr, 0);
		auto entry = cascade.srv.get();
		context->PSSetShaderResources(0, 1, &entry);
		context->Draw(3, 0);
		return true;
	}

	bool DrawCascade(UINT index, UINT target, UINT slice, const RE::BSGraphics::ViewData& eye, const RE::NiPoint3& adjust)
	{
		auto& targets = globals::game::renderer->GetDepthStencilData().depthStencils;
		if (target >= RE::RENDER_TARGETS_DEPTHSTENCIL::kTOTAL || slice >= std::size(targets[target].views) || !targets[target].texture)
			return false;
		winrt::com_ptr<ID3D11DepthStencilView> dsv;
		globals::d3d::context->OMGetRenderTargets(0, nullptr, dsv.put());
		if (!dsv || dsv.get() != REX::W32::AsReal(targets[target].views[slice]))
			return false;
		D3D11_TEXTURE2D_DESC desc;
		REX::W32::AsReal(targets[target].texture)->GetDesc(&desc);
		const bool auxiliary = target == RE::RENDER_TARGETS_DEPTHSTENCIL::kVOLUMETRIC_LIGHTING_SHADOWMAPS_ESRAM;
		if (auxiliary && windows.panes.empty())
			return false;
		auto& cascade = auxiliary ? windows.volumetricCasterEntry : windows.cascades[index];
		SizeCascade(cascade, desc.Width, desc.Height);
		const auto& settings = globals::features::interiorSun.settings;
		cascade.detectOpenings = !auxiliary && settings.DetectOpenings && !windows.detectionFailed &&
		                         windows.detector.Prepare(cascade.openings, target, slice, eye, adjust, settings.MinimumOpeningWidth, settings.MaximumOpeningWidth, settings.MinimumDepthDrop, settings.MinimumRimCoverage, settings.ForceDoubleSidedRendering, settings.TraceOpeningRims);
		if (windows.preview && !cascade.detectOpenings && !auxiliary) {
			cascade.openings.target = target;
			cascade.openings.slice = slice;
		}
		const bool written = windows.panes.empty() ? cascade.detectOpenings : Rasterize(cascade, eye, adjust, auxiliary ? nullptr : dsv.get());
		if (!written)
			return false;
		windows.current = &cascade;
		windows.target = target;
		windows.slice = slice;
		cascade.written = true;
		return true;
	}

	void BeginCamera(RE::NiCamera* camera)
	{
		UnbindCaster();
		windows.current = nullptr;
		windows.skippedCasters.clear();
		auto scene = globals::game::smState->shadowSceneNode[0];
		auto sun = scene ? scene->GetRuntimeData().sunShadowDirLight : nullptr;
		if (!sun)
			return;
		auto& descriptors = sun->GetRuntimeData().shadowmapDescriptors;
		auto& state = globals::game::shadowState->GetRuntimeData();
		for (UINT i = 0; i < std::min({ sun->shadowMapCount, descriptors.size(), UINT(kCascadeCount) }); ++i) {
			auto& descriptor = descriptors[i];
			if (descriptor.camera.get() == camera && DrawCascade(i, descriptor.renderTarget, descriptor.shadowmapIndex, state.cameraData.getEye(), state.posAdjust.getEye()))
				return;
		}
	}
}

void InteriorSun::InstallWindowGlowHooks()
{
	stl::write_vfunc<0x27, BSLightingShaderProperty_SetupGeometry>(RE::VTABLE_BSLightingShaderProperty[0]);
	stl::write_vfunc<0x6, BSLightingShader_SetupGeometry>(RE::VTABLE_BSLightingShader[0]);
	NativeHooks::ReplacedBy<BSLightingShaderProperty_SetupGeometry, BSLightingShader_SetupGeometry>("the pane glow object bit (Integrations/InteriorSun)");
}

void InteriorSun::InstallWindowShadowHooks()
{
	if (!InteriorSunWindows::Wanted())
		return;
	stl::write_vfunc<0x25, StartShadowCamera>(RE::VTABLE_BSShaderAccumulator[0]);
	NativeHooks::ReplacedBy<StartShadowCamera>("the window shadow entries (Integrations/InteriorSun/WindowEntries.cpp)");
}

void InteriorSun::LoadWindowTextures()
{
	auto path = Util::PathHelpers::GetCommunityShaderPath() / "InteriorSun" / "InteriorSunWindows.json";
	std::error_code ec;
	if (!std::filesystem::exists(path, ec))
		return;
	auto config = Util::FileHelpers::ReadJsonObject(path, "Interior Sun window textures");
	if (!config)
		return;
	for (const auto& [source, value] : config->items()) {
		auto key = AssetPath(source.c_str(), "textures/");
		auto original = std::filesystem::path(key);
		if (original.has_root_path() || std::ranges::find(original, "..") != original.end() || original.extension() != ".dds")
			continue;
		WindowTextureRule rule;
		const json* mask = &value;
		if (value.is_object()) {
			if ((value.contains("whitelist") && !ReadMeshList(value.at("whitelist"), rule.whitelist.emplace())) ||
				(value.contains("blacklist") && !ReadMeshList(value.at("blacklist"), rule.blacklist))) {
				logger::warn("[Interior Sun] Invalid mesh list for {}", source);
				continue;
			}
			if (const auto it = value.find("transmitOnly"); it != value.end()) {
				if (!it->is_boolean()) {
					logger::warn("[Interior Sun] Invalid transmitOnly value for {}", source);
					continue;
				}
				rule.transmitOnly = it->get<bool>();
			}
			mask = value.contains("mask") ? &value.at("mask") : nullptr;
		}
		if (!mask || mask->is_null()) {
			rule.useDiffuseMask = true;
			windows.masks.emplace(key, std::move(rule));
			continue;
		}
		if (!mask->is_string())
			continue;
		auto file = std::filesystem::path(mask->get<std::string>());
		if (!file.has_filename() || file != file.filename() || Util::FixFilePath(file.extension().string()) != ".dds") {
			logger::warn("[Interior Sun] Invalid sibling DDS mapping for {}", source);
			continue;
		}
		auto replacement = (original.parent_path() / file).make_preferred().string();
		RE::NiPointer<RE::NiTexture> texture;
		if (RE::BSResourceNiBinaryStream(replacement).good())
			RE::BSShaderManager::GetTexture(replacement.c_str(), true, texture, false);
		if (!texture || texture->GetRTTI() != globals::rtti::NiSourceTextureRTTI.get()) {
			logger::warn("[Interior Sun] Could not load window shadow texture {}", replacement);
		} else {
			rule.mask.reset(static_cast<RE::NiSourceTexture*>(texture.get()));
		}
		windows.masks.emplace(key, std::move(rule));
	}
	logger::info("[Interior Sun] Loaded {} window texture mappings", windows.masks.size());
	if (InteriorSunWindows::Wanted())
		IndexWindowRules();
}

void InteriorSun::SetupResources()
{
	if (InteriorSunWindows::Wanted())
		DCLF::Integrations::InteriorSun::WindowEntries::Setup();
}

void InteriorSun::IndexWindowRules()
{
	namespace W = InteriorSunWindows;
	std::vector<std::pair<const std::string*, WindowTextureRule*>> rules;
	for (auto& [key, rule] : windows.masks)
		rules.emplace_back(&key, &rule);
	std::ranges::sort(rules, [](const auto& a, const auto& b) { return *a.first < *b.first; });

	// Codes: listed rules take one each in path order until the shared codes.
	std::vector<std::pair<const std::string*, WindowTextureRule*>> listed;
	std::uint32_t nextCode = W::kRuleCodeFirstListed;
	for (auto& [key, rule] : rules) {
		if (!rule->whitelist && rule->blacklist.empty()) {
			rule->code = static_cast<std::uint8_t>(rule->transmitOnly ? W::kRuleCodeTransmitUnlisted : 1u);
			continue;
		}
		listed.emplace_back(key, rule);
		if (nextCode < W::kRuleCodeShared) {
			rule->code = static_cast<std::uint8_t>(nextCode++);
		} else {
			rule->code = static_cast<std::uint8_t>(rule->transmitOnly ? W::kRuleCodeSharedTransmit : W::kRuleCodeShared);
			windows.inexactRules.push_back(*key);
		}
		windows.transmitCodes[rule->code] = rule->transmitOnly;
	}
	windows.transmitCodes[W::kRuleCodeTransmitUnlisted] = true;
	windows.transmitCodes[W::kRuleCodeSharedTransmit] = true;

	// Mesh classes: meshes that pass the same listed rules share a class. Class 0 is what a mesh no list names passes.
	const auto passesOf = [&](const std::string& a_mesh) {
		std::vector<bool> passes(listed.size());
		for (std::size_t r = 0; r < listed.size(); ++r)
			passes[r] = listed[r].second->Matches(a_mesh);
		return passes;
	};
	std::set<std::string> named;
	for (const auto& [key, rule] : listed) {
		if (rule->whitelist)
			named.insert(rule->whitelist->begin(), rule->whitelist->end());
		named.insert(rule->blacklist.begin(), rule->blacklist.end());
	}
	std::map<std::vector<bool>, std::uint8_t> classes{ { passesOf({}), std::uint8_t(0) } };
	std::vector<std::vector<bool>> classPasses{ passesOf({}) };
	for (const auto& mesh : named) {
		auto passes = passesOf(mesh);
		auto it = classes.find(passes);
		if (it == classes.end()) {
			if (classPasses.size() == W::kMeshClasses) {
				// Past the last class, the last class passes what any of its meshes passes.
				auto& last = classPasses.back();
				for (std::size_t r = 0; r < passes.size(); ++r)
					if (passes[r] != last[r]) {
						last[r] = last[r] || passes[r];
						windows.inexactRules.push_back(*listed[r].first);
					}
				windows.meshClasses.emplace(mesh, std::uint8_t(W::kMeshClasses - 1));
				continue;
			}
			it = classes.emplace(passes, static_cast<std::uint8_t>(classPasses.size())).first;
			classPasses.push_back(std::move(passes));
		}
		if (it->second != 0)
			windows.meshClasses.emplace(mesh, it->second);
	}
	windows.passes[1].set();
	windows.passes[W::kRuleCodeTransmitUnlisted].set();
	for (std::size_t c = 0; c < classPasses.size(); ++c)
		for (std::size_t r = 0; r < listed.size(); ++r)
			if (classPasses[c][r])
				windows.passes[listed[r].second->code][c] = true;
	std::ranges::sort(windows.inexactRules);
	windows.inexactRules.erase(std::ranges::unique(windows.inexactRules).begin(), windows.inexactRules.end());
	if (!windows.inexactRules.empty())
		logger::warn("[Interior Sun] Drawcall Limit Fix applies the mesh lists of {} window rules inexactly: a pane passes when its mesh passes any rule sharing its code or class",
			windows.inexactRules.size());

	// The diffuse a material binds is the texture the engine loaded from a rule's path, or from its PBR twin.
	for (auto& [key, rule] : rules) {
		constexpr std::string_view textures = "textures/";
		for (const auto& path : { *key, "textures/pbr/" + key->substr(textures.size()) }) {
			auto file = std::filesystem::path(path).make_preferred().string();
			RE::NiPointer<RE::NiTexture> texture;
			if (RE::BSResourceNiBinaryStream(file).good())
				RE::BSShaderManager::GetTexture(file.c_str(), true, texture, false);
			if (!texture || texture->GetRTTI() != globals::rtti::NiSourceTextureRTTI.get())
				continue;
			auto* diffuse = static_cast<RE::NiSourceTexture*>(texture.get());
			auto* mask = rule->useDiffuseMask ? diffuse : rule->mask.get();
			auto* diffuseView = diffuse->rendererTexture ? REX::W32::AsReal(diffuse->rendererTexture->resourceView) : nullptr;
			auto* maskView = mask && mask->rendererTexture ? REX::W32::AsReal(mask->rendererTexture->resourceView) : nullptr;
			if (!diffuseView || !maskView)
				continue;
			windows.diffuses.emplace_back(diffuse);
			windows.paneTextures.emplace(diffuseView, InteriorSunWindows::PaneTexture{ .mask = maskView, .transmitOnly = rule->transmitOnly });
		}
	}
}

namespace InteriorSunWindows
{
	bool Wanted()
	{
		return globals::features::interiorSun.loaded;
	}

	std::uint32_t RuleCode(const RE::BSShaderProperty& a_property)
	{
		if (windows.masks.empty() || !a_property.material)
			return 0;
		RE::NiSourceTexture* diffuse{};
		const auto* rule = FindWindowTexture(a_property.material, diffuse);
		return rule ? rule->code : 0u;
	}

	bool TransmitOnly(std::uint32_t a_code) { return a_code < kRuleCodes && windows.transmitCodes[a_code]; }

	std::uint32_t MeshClassOf(const RE::TESObjectREFR& a_reference)
	{
		if (windows.meshClasses.empty())
			return 0;
		const auto it = windows.meshClasses.find(MeshPath(const_cast<RE::TESObjectREFR*>(&a_reference)));
		return it != windows.meshClasses.end() ? it->second : 0u;
	}

	bool Passes(std::uint32_t a_code, std::uint32_t a_class) { return a_code < kRuleCodes && a_class < kMeshClasses && windows.passes[a_code][a_class]; }

	const PaneTexture* PaneTextureOf(const ID3D11ShaderResourceView* a_diffuse)
	{
		const auto it = windows.paneTextures.find(a_diffuse);
		return it != windows.paneTextures.end() ? &it->second : nullptr;
	}

	bool HasRules() { return !windows.masks.empty(); }

	const std::vector<std::string>& InexactRules() { return windows.inexactRules; }
}

void InteriorSun::OnShaderSourceChanged(const std::filesystem::path&)
{
	// Utility.hlsl pulls in most of Common/, so any watched shader edit can change the window pipeline.
	windowShadersChanged.store(true, std::memory_order_release);
}

void InteriorSun::ExtendOpeningDepth(RE::TESObjectCELL* cell, RE::BSShadowDirectionalLight& light)
{
	if (windows.cell != cell || windows.failed || windows.detectionFailed || windows.shellMin.x > windows.shellMax.x)
		return;
	auto& maps = light.GetRuntimeData().shadowmapDescriptors;
	const auto count = std::min({ light.shadowMapCount, maps.size(), UINT(kCascadeCount) });
	if (!count || !maps[0].camera || !globals::game::player)
		return;
	const auto& nearSplit = maps[0].camera->GetRuntimeData2().viewFrustum;
	const float receiverReach = (nearSplit.fFar - nearSplit.fNear) * 0.5f;
	const auto player = globals::game::player->GetPosition();
	for (UINT i = 0; i < count; ++i) {
		auto& map = maps[i];
		if (!map.camera)
			continue;
		auto& camera = *map.camera;
		auto& frustum = camera.GetRuntimeData2().viewFrustum;
		auto& depth = camera.GetRuntimeData().worldToCam[2];
		const float range = frustum.fFar - frustum.fNear;
		if (!frustum.bOrtho || !(range > 0))
			continue;
		// Looking up can push nearby receivers beyond the far plane, invalidating their roof openings.
		const float3 axis{ depth[0], depth[1], depth[2] };
		const float receiver = axis.Dot(float3{ player.x, player.y, player.z }) + depth[3] + receiverReach / range;
		const auto farCorner = float3::Max(axis * windows.shellMin, axis * windows.shellMax);
		const float shell = farCorner.x + farCorner.y + farCorner.z + depth[3];
		constexpr float maxRangeScale = 2.0f;  // Limit shadow depth precision loss to one bit.
		const float extent = std::min({ receiver, shell, maxRangeScale });
		if (!(extent > 1.0f))
			continue;
		frustum.fFar = frustum.fNear + range * extent;
		for (auto& value : depth)
			value /= extent;
	}
}

void InteriorSun::PreShadowMaps()
{
	if (windowShadersChanged.load(std::memory_order_relaxed) && windowShadersChanged.exchange(false, std::memory_order_acquire))
		ClearShaderCache();
	renderThread = true;
	if (windows.receiverBound) {
		ID3D11ShaderResourceView* none[kCascadeCount]{};
		BindReceivers(none);
		windows.receiverBound = false;
	}
	// The graph modes' window maps are Drawcall Limit Fix's (DCLF::Integrations::InteriorSun::WindowEntries), so the scan and the
	// window rasterization here run on D3D11 only, on the game's own thread. The render thread never reads the cell.
	if (RenderGraph::Engine::GraphMode())
		return;
	auto cell = globals::game::tes ? globals::game::tes->interiorCell : nullptr;
	if (!settings.WindowShadows || (windows.masks.empty() && !settings.DetectOpenings) || !IsInteriorWithSun(cell) || !globals::shaderCache->IsEnabled() ||
		!globals::state->ShaderEnabled(RE::BSShader::Type::Utility)) {
		if (windows.cell)
			OnSceneTransitionReset(true);
		return;
	}
	if (windows.cell != cell || std::chrono::steady_clock::now() >= windows.nextScan)
		CollectPanes(cell);
	if ((windows.panes.empty() && !settings.DetectOpenings) || windows.failed)
		return;
	try {
		if (!windows.pipeline.constants && !windows.pipeline.Initialize()) {
			windows.failed = true;
			return;
		}
		windows.shadowPhase = true;
		for (auto& cascade : windows.cascades)
			cascade.written = false;
	} catch (const std::exception& e) {
		logger::error("[Interior Sun] Could not initialize window shadows: {}", e.what());
		windows.failed = true;
	}
}

void InteriorSun::StartShadowCamera::thunk(RE::BSShaderAccumulator* accumulator, RE::NiCamera* camera)
{
	if (renderThread && windows.shadowPhase && !windows.failed && camera) {
		try {
			BeginCamera(camera);
		} catch (const std::exception& e) {
			logger::error("[Interior Sun] Could not draw window shadow map: {}", e.what());
			windows.failed = true;
		}
	}
	func(accumulator, camera);
}

void InteriorSun::OnDraw()
{
	if (!renderThread || !windows.shadowPhase || windows.panes.empty())
		return;
	if (windows.failed || !IsCurrentTarget()) {
		UnbindCaster();
		return;
	}
	auto context = globals::d3d::context;
	if (!windows.casterBound) {
		auto srv = windows.current->srv.get();
		context->PSSetShaderResources(kCasterSlot, 1, &srv);
		windows.casterBound = true;
	}
	winrt::com_ptr<ID3D11PixelShader> bound;
	context->PSGetShader(bound.put(), nullptr, nullptr);
	if (!windows.overridePS || bound.get() != windows.overridePS)
		windows.savedPS = bound;
	auto replacement = windows.pipeline.opaquePS.get();
	auto state = globals::state;
	if (state->currentShader && state->currentShader->shaderType.get() == RE::BSShader::Type::Utility)
		replacement = windows.pipeline.UtilityCaster(*state->currentShader, windows.savedPS ? state->modifiedPixelDescriptor : state->modifiedVertexDescriptor, !windows.savedPS);
	else if (windows.savedPS)
		replacement = windows.savedPS.get();
	if (!replacement) {
		windows.failed = true;
		UnbindCaster();
		return;
	}
	if (replacement != bound.get())
		context->PSSetShader(replacement, nullptr, 0);
	windows.overridePS = replacement;
}

bool InteriorSun::ShouldSkipRenderPass(const RE::BSRenderPass* pass)
{
	return renderThread && windows.shadowPhase && !windows.failed && !windows.skippedCasters.empty() && IsCurrentTarget() &&
	       windows.skippedCasters.contains(pass->geometry);
}

void InteriorSun::PostShadowMaps()
{
	if (!InteriorSunWindows::Wanted())
		return;
	auto* preview = windows.preview.get();
	for (size_t i = 0; i < kCascadeCount; ++i) {
		auto& cascade = windows.cascades[i];
		// A reused cascade's entries and preview stay valid with its depth, unless it was drawn while shaders were off.
		cascade.held = cascade.held && windows.shadowPhase && !cascade.written && ShadowCascadeCacheFix::IsReused(i) &&
		               cascade.drawCount == ShadowCascadeCacheFix::DrawCount(i);
		if (preview && !cascade.held)
			preview->cascades[i].drawn = false;
	}
	if (!windows.shadowPhase) {
		constexpr uint32_t kIdleReleaseFrames = 600;
		if (++windows.idleFrames == kIdleReleaseFrames)
			ReleaseCascades();
		return;
	}
	windows.idleFrames = 0;
	UnbindCaster();
	windows.current = nullptr;
	windows.shadowPhase = false;
	ID3D11ShaderResourceView* entries[kCascadeCount]{};
	for (size_t i = 0; i < kCascadeCount; ++i) {
		auto& cascade = windows.cascades[i];
		if (cascade.written) {
			if (cascade.detectOpenings) {
				try {
					auto panes = windows.panes.empty() ? nullptr : cascade.srv.get();
					auto& merged = panes ? windows.mergedEntry : cascade;
					if (panes)
						SizeCascade(merged, cascade.width, cascade.height);
					auto& pipeline = windows.pipeline;
					windows.detector.Draw(cascade.openings, panes, merged.rtv.get(), merged.srv.get(),
						pipeline.fullscreenVS.get(), pipeline.raster.get(), pipeline.writeDepth.get(), pipeline.samplers, preview, i);
					if (panes) {
						std::swap(cascade.srv, merged.srv);
						std::swap(cascade.rtv, merged.rtv);
					}
				} catch (const std::exception& e) {
					logger::error("[Interior Sun] Could not combine physical openings: {}", e.what());
					windows.detectionFailed = true;
					cascade.detectOpenings = false;
					if (windows.panes.empty())
						continue;
					// Rasterize left the depth close to the detector, so close it with the authored panes alone.
					Util::FullscreenPassScope scope(globals::d3d::context);
					auto& pipeline = windows.pipeline;
					windows.detector.CloseShadowDepth(cascade.openings, cascade.srv.get(), pipeline.fullscreenVS.get(), pipeline.raster.get(), pipeline.writeDepth.get());
				}
			}
			if (preview && !cascade.detectOpenings)
				preview->Draw(i, cascade.openings, cascade.srv.get(), windows.pipeline.fullscreenVS.get(), windows.pipeline.raster.get());
			cascade.held = true;
			cascade.drawCount = ShadowCascadeCacheFix::DrawCount(i);
		}
		if (cascade.held) {
			entries[i] = cascade.srv.get();
			windows.receiverBound = true;
		}
	}
	BindReceivers(entries);
}

void InteriorSun::OnSceneTransitionReset(bool)
{
	// The shadow maps still hold the previous cell, which a load that opens and closes between frames hides from the cache.
	for (auto& cascade : windows.cascades)
		cascade.held = false;
	ShadowCascadeCacheFix::Invalidate();
	windows.preview.reset();
	ReleaseWindowObjects();
}

namespace
{
	namespace H = ::Snapshot::Holders;
	// The mapped windows' scan keeps the interior's references, pane geometry and shell. It runs on the render thread before the
	// engine's shadow maps (D3D11 only), and a world's end lets go of all of it.
	[[maybe_unused]] const bool g_windowHolders = H::Register({ .name = "InteriorSun.Windows", .bound = H::Bound::World, .side = H::Side::Render,
		.count = [] { return H::Count{ .items = static_cast<std::uint32_t>(windows.references.size() + windows.panes.size()) }; },
		.holds = "the mapped windows' cell references, pane geometry and opening shell", .end = [] { ReleaseWindowObjects(); },
		.endSide = H::Side::Render });
	// The rules' masks and source diffuses, loaded at DataLoaded so a material's diffuse view finds its pane mask.
	[[maybe_unused]] const bool g_windowRuleHolders = H::Register({ .name = "InteriorSun.WindowRules", .bound = H::Bound::Process, .side = H::Side::Any,
		.count = [] { return H::Count{ .items = static_cast<std::uint32_t>(windows.masks.size() + windows.diffuses.size()) }; },
		.limit = "fixed: a mask and up to two diffuses per rule, loaded once", .holds = "the window rules' mask and diffuse textures" });
}

void InteriorSun::ClearShaderCache()
{
	UnbindCaster();
	windows.pipeline = {};
	windows.detector = {};
	windows.preview.reset();
	windows.nextScan = {};
	windows.detectionFailed = false;
	windows.failed = false;
}

void InteriorSun::DrawDebugSection()
{
	Util::DebugSection section;
	if (!section)
		return;
	if (const auto& inexact = InteriorSunWindows::InexactRules(); !inexact.empty()) {
		const auto& theme = Menu::GetSingleton()->GetTheme();
		ImGui::TextColored(theme.StatusPalette.Warning, T(TKEY("inexact_mesh_lists"),
			"Drawcall Limit Fix applies the mesh lists of %u window rules inexactly: their panes pass when the mesh passes any rule sharing their code or class."),
			unsigned(inexact.size()));
		for (const auto& rule : inexact)
			ImGui::BulletText("%s", rule.c_str());
	}
	if (RenderGraph::Engine::Native::Requested()) {
		ImGui::TextDisabled("%s", T(TKEY("shadow_map_d3d11"), "The shadow map preview needs the D3D11 renderer."));
		return;
	}
	section.Hint(T(TKEY("shadow_map_legend"), "Gray shows shadow depth. Orange marks detected openings and open parts of mapped windows."));
	if (windows.receiverBound) {
		if (!windows.preview) {
			windows.preview = std::make_unique<InteriorSunOpenings::ShadowMapPreview>(kCascadeCount);
			// Previews need the depth from before openings close it, so reused cascades must be drawn again.
			ShadowCascadeCacheFix::Invalidate();
		}
		auto& preview = *windows.preview;
		preview.visibleThisFrame = true;
		const auto count = std::ranges::count(preview.cascades, true, &InteriorSunOpenings::ShadowMapPreview::Cascade::drawn);
		const float gap = 2.0f * ImGui::GetStyle().CellPadding.x;
		const float rowWidth = float(count) * preview.kPreviewSize + float(count - 1) * gap;
		if (count && ImGui::BeginTable("##ShadowMaps", int(count), ImGuiTableFlags_SizingStretchSame, { std::min(rowWidth, ImGui::GetContentRegionAvail().x), 0 })) {
			for (size_t i = 0; i < preview.cascades.size(); ++i) {
				const auto& cascade = preview.cascades[i];
				if (!cascade.drawn || !ImGui::TableNextColumn())
					continue;
				ImGui::Text(T(TKEY("shadow_cascade"), "Shadow Cascade %u"), unsigned(i));
				const float size = std::clamp(ImGui::GetContentRegionAvail().x, 1.0f, float(cascade.image->desc.Width));
				ImGui::Image(cascade.image->srv.get(), { size, size });
			}
			ImGui::EndTable();
		}
		if (count)
			return;
	}
	ImGui::TextDisabled("%s", T(TKEY("shadow_map_unavailable"), "Waiting for an interior sun shadow map."));
}

void InteriorSun::Reset()
{
	if (windows.preview && !std::exchange(windows.preview->visibleThisFrame, false))
		windows.preview.reset();
}
#undef I18N_KEY_PREFIX
