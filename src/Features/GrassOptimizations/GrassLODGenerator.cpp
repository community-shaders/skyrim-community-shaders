#include "GrassLODGenerator.h"

#include "Features/GrassLighting.h"
#include "GrassClump.h"
#include "Utils/VertexView.h"

#include <DirectXPackedVector.h>
#include <DirectXTex.h>

namespace
{
	// Large enough to tell a blade from the gap beside it.
	constexpr size_t kMaxTextureSize = 256;
	constexpr std::string_view kDataPrefix = "data\\";

	/** @brief Lowercase, backslashed path relative to Data, as BSResourceNiBinaryStream expects. */
	std::string ResourcePath(std::string_view path)
	{
		std::string result(path);
		std::ranges::transform(result, result.begin(), [](unsigned char c) { return c == '/' ? '\\' : static_cast<char>(std::tolower(c)); });
		if (result.starts_with(kDataPrefix))
			result.erase(0, kDataPrefix.size());
		return result;
	}

	/** @brief Decodes to R8G8B8A8, keeping the texels as stored. */
	bool Decode(DirectX::Image image, DirectX::ScratchImage& decoded)
	{
		constexpr auto kFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
		image.format = DirectX::MakeLinear(image.format);
		if (image.format == kFormat)
			return SUCCEEDED(decoded.InitializeFromImage(image));

		// WIC needs COM, which the loader thread does not initialize.
		constexpr auto kFilter = DirectX::TEX_FILTER_DEFAULT | DirectX::TEX_FILTER_FORCE_NON_WIC;
		return SUCCEEDED(DirectX::IsCompressed(image.format) ? DirectX::Decompress(image, kFormat, decoded) :
															   DirectX::Convert(image, kFormat, kFilter, DirectX::TEX_THRESHOLD_DEFAULT, decoded));
	}

	/** @brief Runs DetectComplexCS's test: a complex grass atlas stores normals in its lower half. */
	bool IsComplex(DirectX::Image image, float threshold)
	{
		// Decode only the last block row's first block.
		constexpr size_t kBlockSize = 4;
		if (image.width < kBlockSize || image.height < kBlockSize)
			return false;

		image.pixels += (DirectX::ComputeScanlines(image.format, image.height) - DirectX::ComputeScanlines(image.format, kBlockSize)) * image.rowPitch;
		image.width = image.height = kBlockSize;
		DirectX::ScratchImage decoded;
		if (!Decode(image, decoded))
			return false;

		const auto* corner = decoded.GetImage(0, 0, 0);
		const auto* texel = corner->pixels + (corner->height - 1) * corner->rowPitch;
		const auto axis = [&](size_t channel) { return texel[channel] / 255.0f * 2.0f - 1.0f; };
		return axis(2) > 0.0f && std::abs(std::hypot(axis(0), axis(1), axis(2)) - 1.0f) < threshold;
	}

	/** @brief Reads a small mip of the diffuse texture, without the normals of a complex grass atlas. */
	std::optional<GrassClump::Texture> ReadDiffuse(const GrassLODGenerator::Source& source)
	{
		RE::BSResourceNiBinaryStream stream(source.diffusePath);
		if (!stream.good())
			return std::nullopt;

		std::vector<uint8_t> bytes(stream.stream->totalSize);
		if (bytes.empty() || !stream.read(bytes.data(), static_cast<uint32_t>(bytes.size())))
			return std::nullopt;

		DirectX::ScratchImage file;
		if (FAILED(DirectX::LoadFromDDSMemory(bytes.data(), bytes.size(), DirectX::DDS_FLAGS_NONE, nullptr, file)))
			return std::nullopt;

		const auto& metadata = file.GetMetadata();
		size_t mip = 0;
		while (mip + 1 < metadata.mipLevels && std::max(metadata.width, metadata.height) >> mip > kMaxTextureSize)
			++mip;

		DirectX::ScratchImage decoded;
		if (!Decode(*file.GetImage(mip, 0, 0), decoded))
			return std::nullopt;

		const auto* image = decoded.GetImage(0, 0, 0);
		const bool complex = source.mayBeComplex && IsComplex(*file.GetImage(0, 0, 0), source.complexThreshold);
		GrassClump::Texture texture{
			.width = static_cast<uint32_t>(image->width),
			.height = static_cast<uint32_t>(complex ? std::max<size_t>(image->height / 2, 1) : image->height),
			.alphaRef = source.alphaRef
		};
		for (uint32_t y = 0; y < texture.height; ++y) {
			const auto* row = image->pixels + y * image->rowPitch;
			texture.texels.insert(texture.texels.end(), row, row + 4 * static_cast<size_t>(texture.width));
		}
		return texture;
	}

	template <class T>
	winrt::com_ptr<ID3D11Buffer> CreateMeshBuffer(const std::vector<T>& data, UINT bindFlags, const char* name)
	{
		const CD3D11_BUFFER_DESC desc{ static_cast<UINT>(data.size() * sizeof(T)), bindFlags, D3D11_USAGE_IMMUTABLE };
		const D3D11_SUBRESOURCE_DATA init{ data.data(), 0, 0 };
		winrt::com_ptr<ID3D11Buffer> buffer;
		if (SUCCEEDED(globals::d3d::device->CreateBuffer(&desc, &init, buffer.put())))
			Util::SetResourceName(buffer.get(), name);

		return buffer;
	}
}

std::optional<GrassLODGenerator::Source> GrassLODGenerator::Capture(const GrassDrawResources& resources)
{
	using Vertex = RE::BSGraphics::Vertex;

	const auto& geometry = resources.proxy->GetGeometryRuntimeData();
	const auto& triShape = resources.proxy->GetTrishapeRuntimeData();
	Util::VertexView vertices;
	if (!Util::GetVertices(resources.proxy.get(), vertices) || vertices.stride != VertexStrideFromDesc(resources.key.vertexDesc))
		return std::nullopt;

	const auto* data = geometry.rendererData;
	const auto& desc = data->vertexDesc;
	if (!data->rawIndexData || !triShape.triangleCount || !desc.HasFlag(Vertex::VF_UV))
		return std::nullopt;

	const auto& draw = resources.key.draw;
	const auto* alpha = geometry.alphaProperty.get();

	Source source;
	source.vertices.assign(vertices.raw, vertices.raw + static_cast<size_t>(vertices.stride) * vertices.count);
	source.indices.assign(data->rawIndexData, data->rawIndexData + 3 * static_cast<size_t>(triShape.triangleCount));
	if (std::ranges::any_of(source.indices, [&](uint16_t index) { return index >= vertices.count; }))
		return std::nullopt;

	source.uvOffset = desc.GetAttributeOffset(Vertex::VA_TEXCOORD0);
	source.diffusePath = ResourcePath(resources.diffuseTexture->name);
	source.alphaRef = alpha && alpha->GetAlphaTesting() ? alpha->alphaThreshold / 255.0f : 0.0f;
	source.mayBeComplex = !draw.pbrMaterial;
	source.complexThreshold = globals::features::grassLighting.settings.ComplexGrassThreshold;

	// Keep the source's height and wind so shading does not jump between tiers.
	source.lod.canopyHeight = draw.canopyHeight;
	source.lod.pinBase = draw.pinBase;
	source.lod.vertexDesc = resources.key.vertexDesc;
	source.lod.vertexStride = vertices.stride;
	return source;
}

void GrassLODGenerator::Build(Source& source, const std::string& stem)
{
	using namespace DirectX::PackedVector;

	const auto texture = ReadDiffuse(source);
	if (!texture) {
		logger::warn("[GRASS OPTIMIZATIONS] Cannot read {}; {} keeps its full mesh", source.diffusePath, stem);
		return;
	}

	auto& lod = source.lod;
	const size_t stride = lod.vertexStride;
	GrassClump::Mesh clump{ .indices = std::move(source.indices) };
	for (uint32_t i = 0; i < source.vertices.size() / stride; ++i) {
		auto& vertex = clump.vertices.emplace_back(GrassClump::Vertex{ .source = i });
		XMHALF2 uv;
		std::memcpy(&vertex.position, &source.vertices[i * stride], sizeof(vertex.position));
		std::memcpy(&uv, &source.vertices[i * stride + source.uvOffset], sizeof(uv));
		DirectX::XMStoreFloat2(&vertex.uv, XMLoadHalf2(&uv));
	}

	const auto simple = GrassClump::Simplify(clump, *texture);
	if (simple.indices.empty()) {
		logger::debug("[GRASS OPTIMIZATIONS] {} keeps its full mesh of {} vertices", stem, clump.vertices.size());
		return;
	}

	const DirectX::XMVECTOR middle = DirectX::XMVectorSet(0.0f, 0.0f, 0.5f * std::abs(lod.canopyHeight), 0.0f);
	std::vector<uint8_t> vertices(simple.vertices.size() * stride);
	for (size_t i = 0; i < simple.vertices.size(); ++i) {
		const auto& vertex = simple.vertices[i];
		auto* out = &vertices[i * stride];
		std::memcpy(out, &source.vertices[vertex.source * stride], stride);

		XMHALF2 uv;
		XMStoreHalf2(&uv, DirectX::XMLoadFloat2(&vertex.uv));
		std::memcpy(out, &vertex.position, sizeof(vertex.position));
		std::memcpy(out + source.uvOffset, &uv, sizeof(uv));

		const auto position = DirectX::XMLoadFloat3(&vertex.position);
		lod.boundExtent = std::max(lod.boundExtent, DirectX::XMVectorGetX(DirectX::XMVector3Length(position)));
		lod.occlusionRadius = std::max(lod.occlusionRadius, DirectX::XMVectorGetX(DirectX::XMVector3Length(DirectX::XMVectorSubtract(position, middle))));
	}

	lod.vertexBuffer = CreateMeshBuffer(vertices, D3D11_BIND_VERTEX_BUFFER, "GrassOptimizations::GeneratedLODVertices");
	lod.indexBuffer = CreateMeshBuffer(simple.indices, D3D11_BIND_INDEX_BUFFER, "GrassOptimizations::GeneratedLODIndices");
	lod.indexCount = static_cast<uint32_t>(simple.indices.size());
	if (!lod.vertexBuffer || !lod.indexBuffer)
		return;

	lod.state = GrassMeshLibrary::LoadState::kReady;
	logger::debug("[GRASS OPTIMIZATIONS] {} has a generated LOD, {} to {} vertices", stem, clump.vertices.size(), simple.vertices.size());
}
