// The quad patterns, one for each size asked for.

#include "Features/DrawcallLimitFix/Core/Extensions/QuadPattern.h"
#include "Features/DrawcallLimitFix/Core/Extensions/PaletteRows.h"
#include "Utils/D3D.h"

#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <vector>

namespace DCLF::Extensions
{
	namespace
	{
		struct QuadPattern
		{
			winrt::com_ptr<ID3D11Buffer> indices, vertices;
		};
		std::mutex patternsLock;
		std::map<std::uint32_t, std::unique_ptr<QuadPattern>> patterns;  // by quads

		const QuadPattern* PatternFor(std::uint32_t a_quads)
		{
			std::scoped_lock guard(patternsLock);
			auto& pattern = patterns[a_quads];
			if (pattern)
				return pattern->indices ? pattern.get() : nullptr;
			pattern = std::make_unique<QuadPattern>();
			if (!a_quads || a_quads > kIndexedQuads) {
				logger::error("[DCLF] quad pattern: 16-bit indices name {} quads, not {}", kIndexedQuads, a_quads);
				return nullptr;
			}
			std::vector<std::uint16_t> indices(std::size_t(a_quads) * 6);
			for (std::uint32_t q = 0; q < a_quads; ++q) {
				const auto base = static_cast<std::uint16_t>(q * 4);
				const std::uint16_t quad[6]{ base, static_cast<std::uint16_t>(base + 1), static_cast<std::uint16_t>(base + 2), base,
					static_cast<std::uint16_t>(base + 2), static_cast<std::uint16_t>(base + 3) };
				std::memcpy(&indices[std::size_t(q) * 6], quad, sizeof(quad));
			}
			D3D11_BUFFER_DESC desc{};
			desc.Usage = D3D11_USAGE_IMMUTABLE;
			desc.ByteWidth = static_cast<UINT>(indices.size() * sizeof(std::uint16_t));
			desc.BindFlags = D3D11_BIND_INDEX_BUFFER;
			D3D11_SUBRESOURCE_DATA initial{ indices.data(), desc.ByteWidth, 0 };
			// The vertex buffer only gives the slot a stream of the right size, 4 bytes a vertex.
			std::vector<std::uint32_t> zero(std::size_t(a_quads) * 4, 0u);
			D3D11_BUFFER_DESC vertexDesc{};
			vertexDesc.Usage = D3D11_USAGE_IMMUTABLE;
			vertexDesc.ByteWidth = static_cast<UINT>(zero.size() * sizeof(std::uint32_t));
			vertexDesc.BindFlags = D3D11_BIND_VERTEX_BUFFER;
			D3D11_SUBRESOURCE_DATA vertexInitial{ zero.data(), vertexDesc.ByteWidth, 0 };
			if (!globals::d3d::device || FAILED(globals::d3d::device->CreateBuffer(&desc, &initial, pattern->indices.put())) ||
				FAILED(globals::d3d::device->CreateBuffer(&vertexDesc, &vertexInitial, pattern->vertices.put()))) {
				pattern->indices = nullptr;
				logger::error("[DCLF] quad pattern: the buffers for {} quads could not be made", a_quads);
				return nullptr;
			}
			Util::SetResourceName(pattern->indices.get(), "DCLF::QuadPatternIndices");
			Util::SetResourceName(pattern->vertices.get(), "DCLF::QuadPatternVertices");
			return pattern.get();
		}
	}

	bool QuadPatternSource(std::uint32_t a_quads, Api::PaletteGeometrySource& a_source)
	{
		const auto* pattern = PatternFor(a_quads);
		if (!pattern)
			return false;
		// One stream of 4 bytes a vertex: the stages pull everything from the block.
		constexpr std::uint64_t kVertexDesc = 0x0000200000000001ull;
		a_source.key = pattern;
		a_source.vertexBuffer = pattern->vertices.get();
		a_source.indexBuffer = pattern->indices.get();
		a_source.vertexDesc = kVertexDesc;
		a_source.vertexCount = a_quads * 4;
		a_source.indexCount = a_quads * 6;
		return true;
	}
}
