#include "Overlays.h"

#include "../Editor/Files.h"
#include "../Editor/PlayerLayers.h"
#include "Globals.h"
#include "Textures.h"
#include "Utils/D3D.h"

#include <DirectXTex.h>

namespace SkinOverlays
{
	using winrt::com_ptr;

	namespace
	{
		struct BakeConstants
		{
			uint32_t width, height, sourceWidth, sourceHeight;
			uint32_t base, previous, blockOffset, planeBlocks;
			std::array<float, 3> tint;
			float opacity, roughness, metallic;
			uint32_t opaque, firstLayer, firstBlockRow, editTint, padding[2];
			std::array<float, 4> original;
		};
		static_assert(sizeof(BakeConstants) == 96);

		struct Input
		{
			com_ptr<ID3D11ShaderResourceView> view;
			UINT width, height;
			bool opaque;

			ID3D11ShaderResourceView* Bind(const SkinMaterials::Overlay& a_layer, BakeConstants& a_params) const
			{
				a_params.sourceWidth = width;
				a_params.sourceHeight = height;
				a_params.opaque = opaque;
				a_params.tint = a_layer.color;
				a_params.opacity = a_layer.opacity;
				a_params.roughness = a_layer.roughness;
				a_params.metallic = a_layer.metallic;
				return view.get();
			}
		};

		Input Upload(SkinEditor::Bytes a_bytes, bool a_tintMask = false)
		{
			using namespace DirectX;
			ScratchImage image;
			DX::ThrowIfFailed(LoadFromDDSMemory(a_bytes.data(), a_bytes.size(), DDS_FLAGS_IGNORE_MIPS, nullptr, image));
			SkinEditor::Bytes{}.swap(a_bytes);
			const auto meta = image.GetMetadata();
			if (meta.dimension != TEX_DIMENSION_TEXTURE2D || meta.arraySize != 1 || meta.IsCubemap())
				throw std::runtime_error(T("feature.skin.expected_a_single_2d_dds_texture", "Expected a single 2D DDS texture."));
			image.OverrideFormat(a_tintMask ? MakeLinear(meta.format) : MakeSRGB(meta.format));
			Input source{ {}, static_cast<UINT>(meta.width), static_cast<UINT>(meta.height), meta.GetAlphaMode() == TEX_ALPHA_MODE_OPAQUE };
			DX::ThrowIfFailed(CreateShaderResourceView(globals::d3d::device, image.GetImages(), image.GetImageCount(), image.GetMetadata(), source.view.put()));
			com_ptr<ID3D11Resource> resource;
			source.view->GetResource(resource.put());
			Util::SetResourceName(resource.get(), "Skin::OverlaySource");
			Util::SetResourceName(source.view.get(), "Skin::OverlaySource SRV");
			return source;
		}

		SkinEditor::Bytes Save(const DirectX::ScratchImage& image)
		{
			DirectX::Blob blob;
			const auto hr = DirectX::SaveToDDSMemory(image.GetImages(), image.GetImageCount(), image.GetMetadata(), DirectX::DDS_FLAGS_FORCE_DX10_EXT, blob);
			if (FAILED(hr))
				throw std::runtime_error(T("feature.skin.overlay_save_dds", "Could not save the compressed overlay DDS."));
			const auto* data = static_cast<const uint8_t*>(blob.GetBufferPointer());
			return { data, data + blob.GetBufferSize() };
		}
	}

	// The custom stack uses these only during editing. Player tints use them while overridden.
	struct Live
	{
		std::unordered_map<std::string, Input> inputs;
		BakeConstants params{};
		com_ptr<ID3D11DeviceContext> context;
		com_ptr<ID3D11VertexShader> vs;
		com_ptr<ID3D11PixelShader> ps;
		com_ptr<ID3D11Buffer> constants;
		com_ptr<ID3D11BlendState> blend;
		std::array<com_ptr<ID3D11RenderTargetView>, 3> targets;
		std::array<com_ptr<ID3D11ShaderResourceView>, 3> views;
	};

	static std::shared_ptr<Live> PrepareTargets(const SkinMaterials::Overlays& a_layers, bool a_face, bool a_color = true)
	{
		auto* device = globals::d3d::device;
		if (!device || (device->GetCreationFlags() & D3D11_CREATE_DEVICE_SINGLETHREADED))
			return {};
		auto live = std::make_shared<Live>();
		auto& params = live->params;
		// The live path keeps all inputs resident. Larger stacks use the streaming bake.
		size_t remaining = 512 * 1024 * 1024;
		for (const auto& layer : a_layers) {
			if (live->inputs.contains(layer.source))
				continue;
			// Resolve the DDS through BSResource, including masks packed in a BSA.
			// An engine fallback texture would turn a missing mask into full-face coverage.
			std::optional<SkinEditor::Bytes> bytes;
			try {
				bytes = SkinEditor::FindResource(layer.source);
				if (!bytes)
					throw std::runtime_error(layer.source);
				if (!a_face) {
					size_t size;
					SkinTextures::OverlayMetadata(*bytes, size);
					if (size > remaining)
						return {};
					remaining -= size;
				}
			} catch (const std::runtime_error&) {
				if (a_face)
					throw;
				// The final bake skips bad sources and reports them in the editor.
				continue;
			}
			auto& input = live->inputs[layer.source];
			input = Upload(std::move(*bytes), a_face);
			if (input.width * input.height > params.width * params.height ||
				(input.width * input.height == params.width * params.height && input.width > params.width)) {
				params.width = input.width;
				params.height = input.height;
			}
		}
		if (!params.width || (!a_face && (params.width % 4 || params.height % 4)))
			return {};
		// Native FaceTint masks are separate from the full-resolution custom stack.
		while (a_face && std::max(params.width, params.height) > 4096) {
			params.width = std::max(1u, params.width / 2);
			params.height = std::max(1u, params.height / 2);
		}
		live->vs.attach(static_cast<ID3D11VertexShader*>(Util::CompileShader(L"Data\\Shaders\\Skin\\OverlayBake.cs.hlsl", {}, "vs_5_0", "LiveVS")));
		if (!a_color)
			live->ps.attach(static_cast<ID3D11PixelShader*>(Util::CompileShader(L"Data\\Shaders\\Skin\\OverlayBake.cs.hlsl", {}, "ps_5_0", "TintSurfacePS")));
		else if (a_face)
			live->ps.attach(static_cast<ID3D11PixelShader*>(Util::CompileShader(L"Data\\Shaders\\Skin\\OverlayBake.cs.hlsl", {}, "ps_5_0", "TintPS")));
		else
			live->ps.attach(static_cast<ID3D11PixelShader*>(Util::CompileShader(L"Data\\Shaders\\Skin\\OverlayBake.cs.hlsl", {}, "ps_5_0", "LivePS")));
		if (!live->vs || !live->ps)
			return {};
		DX::ThrowIfFailed(device->CreateDeferredContext(0, live->context.put()));
		Util::SetResourceName(live->context.get(), "Skin::LiveContext");
		const D3D11_BUFFER_DESC cb{ sizeof(params), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER };
		DX::ThrowIfFailed(device->CreateBuffer(&cb, nullptr, live->constants.put()));
		Util::SetResourceName(live->constants.get(), "Skin::LiveCB");
		D3D11_BLEND_DESC desc{};
		desc.RenderTarget[0] = { TRUE, D3D11_BLEND_ONE, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_OP_ADD,
			D3D11_BLEND_ONE, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_OP_ADD, D3D11_COLOR_WRITE_ENABLE_ALL };
		DX::ThrowIfFailed(device->CreateBlendState(&desc, live->blend.put()));
		Util::SetResourceName(live->blend.get(), "Skin::LiveBlend");
		for (size_t i = a_color ? 0 : 2; i < (a_face ? 3u : 2u); ++i) {
			const D3D11_TEXTURE2D_DESC target{ params.width, params.height, 0, 1, i && !a_face ? DXGI_FORMAT_R8G8_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM, { 1, 0 },
				D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0, D3D11_RESOURCE_MISC_GENERATE_MIPS };
			com_ptr<ID3D11Texture2D> texture;
			DX::ThrowIfFailed(device->CreateTexture2D(&target, nullptr, texture.put()));
			Util::SetResourceName(texture.get(), "Skin::Live%u", static_cast<UINT>(i));
			DX::ThrowIfFailed(device->CreateRenderTargetView(texture.get(), nullptr, live->targets[i].put()));
			Util::SetResourceName(live->targets[i].get(), "Skin::Live%u RTV", static_cast<UINT>(i));
			DX::ThrowIfFailed(device->CreateShaderResourceView(texture.get(), nullptr, live->views[i].put()));
			Util::SetResourceName(live->views[i].get(), "Skin::Live%u SRV", static_cast<UINT>(i));
		}
		return live;
	}

	static void DrawTargets(Live& a_live, const SkinMaterials::Overlays& a_layers, const SkinMaterials::Overlays& a_original)
	{
		auto* ctx = a_live.context.get();
		auto& params = a_live.params;
		const D3D11_VIEWPORT viewport{ 0, 0, static_cast<float>(params.width), static_cast<float>(params.height), 0, 1 };
		ctx->RSSetViewports(1, &viewport);
		ID3D11RenderTargetView* targets[]{ a_live.targets[0].get(), a_live.targets[1].get(), a_live.targets[2].get() };
		constexpr float clear[4]{};
		constexpr float neutral[]{ 0.5f, 0.5f, 0.5f, 1 };
		const UINT count = a_original.empty() ? 2 : 3;
		for (UINT i = 0; i < count; ++i)
			if (targets[i])
				ctx->ClearRenderTargetView(targets[i], count == 3 && i < 2 ? neutral : clear);
		ctx->OMSetRenderTargets(count, targets, nullptr);
		ctx->OMSetBlendState(a_live.blend.get(), nullptr, UINT_MAX);
		ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx->VSSetShader(a_live.vs.get(), nullptr, 0);
		ctx->PSSetShader(a_live.ps.get(), nullptr, 0);
		auto* cb = a_live.constants.get();
		ctx->PSSetConstantBuffers(0, 1, &cb);
		for (size_t i = 0; i < a_layers.size(); ++i) {
			const auto& layer = a_layers[i];
			const auto found = a_live.inputs.find(layer.source);
			if (found == a_live.inputs.end())
				continue;
			if (!a_original.empty()) {
				const auto& src = a_original[i];
				params.original = { src.color[0], src.color[1], src.color[2], src.opacity };
				params.editTint = layer.enabled;
			}
			auto* input = found->second.Bind(layer, params);
			ctx->PSSetShaderResources(0, 1, &input);
			ctx->UpdateSubresource(cb, 0, nullptr, &params, 0, 0);
			ctx->Draw(3, 0);
		}
		ctx->OMSetRenderTargets(0, nullptr, nullptr);
		for (UINT i = 0; i < count; ++i)
			if (a_live.views[i])
				ctx->GenerateMips(a_live.views[i].get());
		com_ptr<ID3D11CommandList> list;
		DX::ThrowIfFailed(ctx->FinishCommandList(FALSE, list.put()));
		Util::SetResourceName(list.get(), "Skin::LiveDraw");
		globals::d3d::context->ExecuteCommandList(list.get(), TRUE);
	}

	std::shared_ptr<Live> PrepareLive(const SkinMaterials::Overlays& a_layers)
	{
		return PrepareTargets(a_layers, false);
	}

	Views DrawLive(Live& a_live, const SkinMaterials::Overlays& a_layers)
	{
		DrawTargets(a_live, a_layers, {});
		return { a_live.views[0], a_live.views[1] };
	}

	void FaceTints::Update(RE::PlayerCharacter& a_player, const std::map<std::string, SkinMaterials::Overlay>& a_overrides)
	{
		SkinEditor::PlayerLayers masks;
		SkinEditor::ReadFaceTints(a_player, masks);
		SkinMaterials::Overlays before, after;
		bool active = false, color = false;
		for (const auto& mask : masks) {
			const auto& source = mask.original;
			before.push_back(source);
			const auto it = a_overrides.find(mask.slot);
			const bool match = it != a_overrides.end() && it->second.source == source.source;
			auto& layer = after.emplace_back(match ? it->second : source);
			layer.enabled = match;
			active |= match;
			color |= layer.color != source.color || layer.opacity != source.opacity;
		}
		if (!active) {
			*this = {};
			return;
		}
		if (views[2] && before == original && after == edited)
			return;
		const bool sameSources = std::ranges::equal(before, original, {}, &SkinMaterials::Overlay::source, &SkinMaterials::Overlay::source);
		// A missing mask invalidates the whole colour delta. Retry on a source change or resource reload.
		if (sameSources && !views[2])
			return;
		if (color != recolored || !sameSources)
			gpu.reset();
		original = std::move(before);
		edited = std::move(after);
		views = {};
		try {
			if (!gpu)
				gpu = PrepareTargets(original, true, color);
			if (gpu) {
				DrawTargets(*gpu, edited, original);
				views = gpu->views;
				recolored = color;
			}
		} catch (const std::exception& error) {
			gpu.reset();
			logger::warn("[Advanced Skin] FaceTint: {}", error.what());
		}
	}

	// One outstanding command list at a time bounds the number of uploaded layers.
	// The worker owns the list and destination buffers until the prepass signals completion.
	struct Baker::Dispatch
	{
		com_ptr<ID3D11CommandList> commands;
		com_ptr<ID3D11Buffer> readback;
		std::array<uint8_t*, 2> planes{};
		size_t planeSize = 0, copied = 0;
		HRESULT result = S_OK;
	};

	void Baker::Submit(Dispatch& a_dispatch, const std::weak_ptr<Entry>& a_owner)
	{
		using namespace std::chrono_literals;
		std::unique_lock lock(mutex);
		pending = &a_dispatch;
		while (pending && !stopped && !a_owner.expired())
			completed.wait_for(lock, 10ms);
		if (pending || stopped) {
			pending = nullptr;
			throw std::runtime_error("Overlay request cancelled");
		}
		Check(a_dispatch.result);
	}

	void Baker::Cancel()
	{
		std::lock_guard lock(mutex);
		stopped = true;
		completed.notify_one();
	}

	void Baker::Update(ID3D11DeviceContext* a_context)
	{
		std::unique_lock lock(mutex, std::try_to_lock);
		if (!lock || !pending || stopped)
			return;
		auto& job = *pending;
		if (!a_context) {
			job.result = E_POINTER;
		} else if (job.commands) {
			a_context->ExecuteCommandList(job.commands.get(), TRUE);
			job.commands = nullptr;
			if (job.readback)
				return;
		} else {
			// Never wait for the GPU here. Only compressed blocks cross back to the CPU.
			D3D11_MAPPED_SUBRESOURCE mapped{};
			job.result = a_context->Map(job.readback.get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
			if (job.result == DXGI_ERROR_WAS_STILL_DRAWING)
				return;
			if (SUCCEEDED(job.result)) {
				const size_t bytes = std::min<size_t>(job.planeSize - job.copied, 4 * 1024 * 1024);
				for (size_t i = 0; i < job.planes.size(); ++i)
					std::memcpy(job.planes[i] + job.copied, static_cast<const uint8_t*>(mapped.pData) + i * job.planeSize + job.copied, bytes);
				a_context->Unmap(job.readback.get(), 0);
				job.copied += bytes;
				if (job.copied < job.planeSize)
					return;
			}
		}
		pending = nullptr;
		completed.notify_one();
	}

	std::array<SkinEditor::Bytes, 2> Baker::Bake(std::span<const SkinMaterials::Overlay* const> a_layers, uint32_t a_width, uint32_t a_height, const std::weak_ptr<Entry>& a_owner)
	{
		using namespace DirectX;
		auto* device = globals::d3d::device;
		if (!device || (device->GetCreationFlags() & D3D11_CREATE_DEVICE_SINGLETHREADED))
			throw std::runtime_error(T("feature.skin.overlay_device", "GPU overlay baking requires a multithreaded D3D11 device."));
		if (!composite)
			composite.attach(static_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\Skin\\OverlayBake.cs.hlsl", {}, "cs_5_0", "Composite")));
		if (!downsample)
			downsample.attach(static_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\Skin\\OverlayBake.cs.hlsl", {}, "cs_5_0", "Downsample")));
		if (!encode)
			encode.attach(static_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\Skin\\OverlayBake.cs.hlsl", {}, "cs_5_0", "Encode")));
		if (!composite || !downsample || !encode)
			throw std::runtime_error(T("feature.skin.overlay_shader", "Could not compile the Skin Overlays compute shaders."));

		com_ptr<ID3D11DeviceContext> context;
		Check(device->CreateDeferredContext(0, context.put()));
		Util::SetResourceName(context.get(), "Skin::OverlayBakeContext");
		BakeConstants params{};
		params.width = a_width;
		params.height = a_height;
		D3D11_BUFFER_DESC cbDesc{ sizeof(params), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER };
		com_ptr<ID3D11Buffer> constants;
		Check(device->CreateBuffer(&cbDesc, nullptr, constants.put()));
		Util::SetResourceName(constants.get(), "Skin::OverlayBakeCB");

		auto storage = [&](UINT size, UINT stride, const char* name, com_ptr<ID3D11Buffer>& buffer) {
			D3D11_BUFFER_DESC desc{ size, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS, 0, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, stride };
			Check(device->CreateBuffer(&desc, nullptr, buffer.put()));
			Util::SetResourceName(buffer.get(), "Skin::%s", name);
			com_ptr<ID3D11UnorderedAccessView> view;
			Check(device->CreateUnorderedAccessView(buffer.get(), nullptr, view.put()));
			Util::SetResourceName(view.get(), "Skin::%s UAV", name);
			return view;
		};
		com_ptr<ID3D11Buffer> canvas, blocks;
		auto canvasView = storage((a_width * a_height + (a_width / 2) * (a_height / 2)) * 8, 8, "OverlayCanvas", canvas);
		com_ptr<ID3D11UnorderedAccessView> blockView;
		auto dispatch = [&](ID3D11ComputeShader* shader, UINT width, UINT height) {
			context->UpdateSubresource(constants.get(), 0, nullptr, &params, 0, 0);
			auto* cb = constants.get();
			ID3D11UnorderedAccessView* views[] = { canvasView.get(), blockView.get() };
			context->CSSetConstantBuffers(0, 1, &cb);
			context->CSSetUnorderedAccessViews(0, 2, views, nullptr);
			context->CSSetShader(shader, nullptr, 0);
			context->Dispatch((width + 7) / 8, (height + 7) / 8, 1);
		};
		auto submit = [&](Dispatch& work) {
			Check(context->FinishCommandList(FALSE, work.commands.put()));
			Util::SetResourceName(work.commands.get(), "Skin::OverlayCommands");
			Submit(work, a_owner);
		};

		params.firstLayer = 1;
		for (const auto* layer : a_layers) {
			if (a_owner.expired())
				return {};
			auto bytes = SkinEditor::FindResource(layer->source);
			if (!bytes || Util::ContentHash::HashBytes(bytes->data(), bytes->size()) != sources.at(layer->source).hash) {
				sources.erase(layer->source);
				throw std::runtime_error(T("feature.skin.overlay_dds_changed", "Overlay source changed during composition. Reload skin resources."));
			}
			const auto source = Upload(std::move(*bytes));
			auto* input = source.Bind(*layer, params);
			context->CSSetShaderResources(0, 1, &input);
			dispatch(composite.get(), params.width, params.height);
			Dispatch pass;
			submit(pass);
			params.firstLayer = 0;
		}

		// Both formats use 16 bytes per block with the same mip layout.
		ScratchImage color, surface;
		Check(color.Initialize2D(DXGI_FORMAT_BC7_UNORM, a_width, a_height, 1, 0));
		Check(surface.Initialize2D(DXGI_FORMAT_BC5_UNORM, a_width, a_height, 1, 0));
		Dispatch result;
		result.planes = { color.GetPixels(), surface.GetPixels() };
		result.planeSize = color.GetPixelsSize();
		params.planeBlocks = static_cast<UINT>(result.planeSize / 16);
		const UINT bytes = static_cast<UINT>(result.planeSize * 2);
		blockView = storage(bytes, 16, "OverlayBlocks", blocks);
		for (size_t mip = 0; mip < color.GetImageCount(); ++mip) {
			if (mip) {
				params.previous = params.base;
				params.base = params.base == 0 ? a_width * a_height : 0;
				params.sourceWidth = params.width;
				params.sourceHeight = params.height;
				params.width = std::max(1u, params.width / 2);
				params.height = std::max(1u, params.height / 2);
				dispatch(downsample.get(), params.width, params.height);
			}
			const UINT columns = (params.width + 3) / 4;
			const UINT rows = (params.height + 3) / 4;
			// Split large mips across prepasses. Keep the strip height aligned to thread groups.
			const UINT strip = (256 * 1024 / columns) & ~7u;
			for (UINT row = 0; row < rows; row += strip) {
				params.firstBlockRow = row;
				dispatch(encode.get(), columns, std::min(strip, rows - row));
				if (row + strip < rows) {
					Dispatch pass;
					submit(pass);
				}
			}
			params.blockOffset += columns * rows;
		}

		D3D11_BUFFER_DESC staging{ bytes, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ };
		Check(device->CreateBuffer(&staging, nullptr, result.readback.put()));
		Util::SetResourceName(result.readback.get(), "Skin::OverlayReadback");
		context->CopyResource(result.readback.get(), blocks.get());
		submit(result);
		return { Save(color), Save(surface) };
	}
}
