#pragma once

namespace RTGIScene
{
	using ReceiveTree = void (*)(void* a_user, const void* a_nodes, std::uint32_t a_nodeCount, const std::uint32_t* a_order, std::uint32_t a_orderCount);

	/** @brief Builds a TinyBVH tree over triangles of three float4 corners each and passes it to a_receive. Requires AVX2. */
	void BuildTriangleTreeAvx2(const float* a_corners, std::uint32_t a_count, std::uint32_t a_optimizations, std::uint32_t a_leafSize, void* a_user, ReceiveTree a_receive);
}
