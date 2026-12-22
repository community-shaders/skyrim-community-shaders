#include "BlockCulling.h"

#include "../../Buffer.h"
#include "../../HiZPyramid.h"
#include "../../Profiler.h"
#include "../../State.h"

namespace
{
	constexpr std::uint32_t kWidth = 192;
	constexpr std::uint32_t kHeight = 108;
	// What's nearer uncovers too much of the distance as the camera moves past it.
	constexpr float kNearestOccluder = 4096.0f;
	// Depth older than this, as after a loading screen, says nothing about the view.
	constexpr std::uint32_t kMaxAge = 8;

	struct alignas(16) Params
	{
		std::uint32_t sourceSize[2];
		std::uint32_t outputSize[2];
		float nearestOccluder;
		float pad[3];
	};
	STATIC_ASSERT_ALIGNAS_16(Params);

	/** @brief The camera a depth was drawn with. */
	struct View
	{
		float4x4 viewProj;  ///< For column vectors, relative to the eye
		float3 eye;
		std::uint32_t frame = 0;
	};

	struct Readback
	{
		winrt::com_ptr<ID3D11Texture2D> texture;
		View view;
		bool pending = false;
	};

	std::unique_ptr<Texture2D> occluders;
	std::unique_ptr<ConstantBuffer> params;
	winrt::com_ptr<ID3D11ComputeShader> shader;
	std::array<Readback, 3> readbacks;
	bool failed = false;

	// The newest depth read back, by rows from the top; empty before the first.
	std::vector<float> depths;
	View depthView;
	std::uint32_t readFrame = UINT32_MAX;
	bool wanted = false;  // LOD was drawn in this frame's main view

	std::uint32_t tested = 0, skipped = 0;
	std::pair<std::uint32_t, std::uint32_t> lastCounts;

	bool SetupResources()
	{
		if (!occluders) {
			D3D11_TEXTURE2D_DESC desc{};
			desc.Width = kWidth;
			desc.Height = kHeight;
			desc.MipLevels = desc.ArraySize = 1;
			desc.Format = DXGI_FORMAT_R32_FLOAT;
			desc.SampleDesc.Count = 1;
			desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
			auto texture = std::make_unique<Texture2D>(desc, "RuntimeDynamicLOD::Occluders");
			D3D11_UNORDERED_ACCESS_VIEW_DESC uav{};
			uav.Format = desc.Format;
			uav.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
			texture->CreateUAV(uav);

			desc.BindFlags = 0;
			desc.Usage = D3D11_USAGE_STAGING;
			desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			for (auto& readback : readbacks) {
				readback.texture = nullptr;
				DX::ThrowIfFailed(globals::d3d::device->CreateTexture2D(&desc, nullptr, readback.texture.put()));
				Util::SetResourceName(readback.texture.get(), "RuntimeDynamicLOD::Occluders Readback");
			}
			params = std::make_unique<ConstantBuffer>(ConstantBufferDesc<Params>(), "RuntimeDynamicLOD::OccluderParams");
			occluders = std::move(texture);
		}
		if (!shader) {
			shader.attach(static_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\RuntimeDynamicLOD\\OccluderDepthCS.hlsl", {}, "cs_5_0")));
			if (shader)
				Util::SetResourceName(shader.get(), "RuntimeDynamicLOD::OccluderDepth CS");
		}
		return shader != nullptr;
	}

	/** @brief Takes in the newest depth the GPU has finished. */
	void Read()
	{
		auto* context = globals::d3d::context;
		for (auto& readback : readbacks) {
			D3D11_MAPPED_SUBRESOURCE mapped{};
			if (!readback.pending || FAILED(context->Map(readback.texture.get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped)))
				continue;
			if (depths.empty() || readback.view.frame > depthView.frame) {
				depths.resize(static_cast<std::size_t>(kWidth) * kHeight);
				for (std::uint32_t y = 0; y < kHeight; ++y)
					std::memcpy(depths.data() + static_cast<std::size_t>(y) * kWidth, static_cast<const std::byte*>(mapped.pData) + static_cast<std::size_t>(y) * mapped.RowPitch, kWidth * sizeof(float));
				depthView = readback.view;
			}
			context->Unmap(readback.texture.get(), 0);
			readback.pending = false;
		}
	}

	/**
	 * @brief A LOD shape's box in the world: its file's, no larger than its bounding sphere's. False without one that agrees.
	 *
	 * Terrain's file has the box in its block, whose corner and size are the shape's transform.
	 *
	 * shortcut: terrain's boxes, and those of other tools' objects, have a top of at least z = 0, so they are hidden less
	 * often in low country than they could be; take the box from the vertices if that leaves too much drawn.
	 */
	bool BoxOf(const RE::BSGeometry& a_shape, bool a_terrain, float3& a_center, float3& a_half)
	{
		constexpr std::uint32_t kAABB = 1;
		auto* node = a_shape.parent ? a_shape.parent->AsMultiBoundNode() : nullptr;
		const auto* bound = node ? node->GetRuntimeData().multiBound.get() : nullptr;
		if (!bound || !bound->data || bound->data->GetType() != kAABB)
			return false;
		const auto& box = *static_cast<const RE::BSMultiBoundAABB*>(bound->data.get());
		const auto& sphere = a_shape.worldBound;
		float3 center{ box.center.x, box.center.y, box.center.z }, half{ box.size.x, box.size.y, box.size.z };
		const float3 sphereCenter{ sphere.center.x, sphere.center.y, sphere.center.z }, radius{ sphere.radius, sphere.radius, sphere.radius };
		if (a_terrain) {
			// Extended Materials moves its vertices onto the real landscape near the loaded cells.
			constexpr float kBlockUnits = 4096.0f, kMoved = 512.0f;
			const auto& world = a_shape.world;
			// Loaded land isn't scaled.
			if (world.scale < 4.0f)
				return false;
			half.x = half.y = kBlockUnits * 0.5f * world.scale;
			center.x = world.translate.x + half.x;
			center.y = world.translate.y + half.y;
			center.z += world.translate.z;
			half.z += kMoved;
			if (std::abs(sphereCenter.x - center.x) > half.x || std::abs(sphereCenter.y - center.y) > half.y)
				return false;
		}
		const auto low = float3::Max(center - half, sphereCenter - radius);
		const auto high = float3::Min(center + half, sphereCenter + radius);
		a_center = (low + high) * 0.5f;
		a_half = (high - low) * 0.5f;
		return sphere.radius > 0 && a_half.x >= 0 && a_half.y >= 0 && a_half.z >= 0;
	}

	bool BehindOccluders(const float3& a_center, const float3& a_half)
	{
		float left = 1, right = -1, bottom = 1, top = -1, nearest = 1;
		for (int corner = 0; corner < 8; ++corner) {
			const float3 at = a_center + float3{ corner & 1 ? a_half.x : -a_half.x, corner & 2 ? a_half.y : -a_half.y, corner & 4 ? a_half.z : -a_half.z };
			const auto row = [&](int a_row) {
				const auto& m = depthView.viewProj.m[a_row];
				return m[0] * at.x + m[1] * at.y + m[2] * at.z + m[3];
			};
			const float w = row(3);
			if (!(w > 1.0f))
				return false;
			const float x = row(0) / w, y = row(1) / w;
			left = std::min(left, x);
			right = std::max(right, x);
			bottom = std::min(bottom, y);
			top = std::max(top, y);
			nearest = std::min(nearest, row(2) / w);
		}
		if (left < -1 || right > 1 || bottom < -1 || top > 1)
			return false;
		// A texel more on every side, for the jitter and rounding.
		const auto texel = [](float a_share, std::uint32_t a_size, int a_more) {
			return static_cast<std::uint32_t>(std::clamp(static_cast<int>(a_share * a_size) + a_more, 0, static_cast<int>(a_size) - 1));
		};
		const auto firstX = texel(left * 0.5f + 0.5f, kWidth, -1), lastX = texel(right * 0.5f + 0.5f, kWidth, 1);
		const auto firstY = texel(0.5f - top * 0.5f, kHeight, -1), lastY = texel(0.5f - bottom * 0.5f, kHeight, 1);
		for (auto y = firstY; y <= lastY; ++y)
			for (auto x = firstX; x <= lastX; ++x)
				if (depths[static_cast<std::size_t>(y) * kWidth + x] >= nearest)
					return false;
		return true;
	}
}

bool BlockCulling::Hidden(const RE::BSGeometry& a_shape, bool a_terrain)
{
	const auto frame = globals::state->frameCount;
	if (readFrame != frame) {
		readFrame = frame;
		lastCounts = { std::exchange(tested, 0), std::exchange(skipped, 0) };
		Read();
	}
	wanted = true;
	++tested;
	if (depths.empty() || frame - depthView.frame > kMaxAge)
		return false;
	float3 center, half;
	if (!BoxOf(a_shape, a_terrain, center, half))
		return false;
	center -= depthView.eye;
	// Past an occluder's edge at kNearestOccluder or farther, a step of the camera uncovers this much at the box's distance.
	const auto& eye = globals::game::frameBufferCached.GetCameraPosAdjust();
	const float moved = (float3{ eye.x, eye.y, eye.z } - depthView.eye).Length();
	const float grown = 1.0f + moved * (1.0f + (center.Length() + half.Length()) / kNearestOccluder);
	if (!BehindOccluders(center, half + float3{ grown, grown, grown }))
		return false;
	++skipped;
	return true;
}

void BlockCulling::Capture()
{
	if (!std::exchange(wanted, false) || failed)
		return;
	const auto slot = std::ranges::find(readbacks, false, &Readback::pending);
	auto* depth = HiZPyramid::GetSourceDepthSRV();
	if (slot == readbacks.end() || !depth)
		return;
	try {
		failed = !SetupResources();
	} catch (const std::exception& error) {
		logger::error("[Runtime Dynamic LOD] Couldn't make the occluder depth: {}", error.what());
		failed = true;
	}
	if (failed) {
		logger::warn("[Runtime Dynamic LOD] Hidden LOD isn't skipped");
		return;
	}

	const auto size = Util::ConvertToDynamic(float2{ static_cast<float>(globals::game::graphicsState->screenWidth), static_cast<float>(globals::game::graphicsState->screenHeight) }, true);
	const auto camera = Util::GetCameraData();
	params->Update(Params{ .sourceSize = { static_cast<std::uint32_t>(size.x), static_cast<std::uint32_t>(size.y) }, .outputSize = { kWidth, kHeight }, .nearestOccluder = (camera.x - camera.w / kNearestOccluder) / camera.z });

	auto* context = globals::d3d::context;
	auto* constants = params->CB();
	auto* uav = occluders->uav.get();
	globals::profiler->BeginPass("RuntimeDynamicLOD::Occluders");
	context->CSSetShader(shader.get(), nullptr, 0);
	context->CSSetConstantBuffers(0, 1, &constants);
	context->CSSetShaderResources(0, 1, &depth);
	context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
	context->Dispatch((kWidth + 7) / 8, (kHeight + 7) / 8, 1);
	ID3D11UnorderedAccessView* noUAV = nullptr;
	ID3D11ShaderResourceView* noSRV = nullptr;
	context->CSSetUnorderedAccessViews(0, 1, &noUAV, nullptr);
	context->CSSetShaderResources(0, 1, &noSRV);
	context->CSSetShader(nullptr, nullptr, 0);
	context->CopyResource(slot->texture.get(), occluders->resource.get());
	globals::profiler->EndPass();

	const auto& frameBuffer = globals::game::frameBufferCached;
	const auto eye = frameBuffer.GetCameraPosAdjust();
	slot->view = { .viewProj = frameBuffer.GetCameraViewProj(), .eye = { eye.x, eye.y, eye.z }, .frame = globals::state->frameCount };
	slot->pending = true;
}

void BlockCulling::ClearShaderCache()
{
	shader = nullptr;
	failed = false;
}

std::pair<std::uint32_t, std::uint32_t> BlockCulling::Counts()
{
	return lastCounts;
}
