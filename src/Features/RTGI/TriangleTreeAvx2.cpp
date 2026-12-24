#include "TriangleTreeAvx2.h"

// The compiler has the instructions without being told to use them everywhere: what this shares with other files
// must still run on any processor. Its own name keeps this TinyBVH apart from the other one
#pragma warning(push, 0)
#if !defined(__AVX2__)
#	define __AVX__
#	define __AVX2__
#endif
#define tinybvh tinybvhAvx2
#define TINYBVH_IMPLEMENTATION
#define NO_THREADED_BUILDS
#include <tiny_bvh.h>
#pragma warning(pop)

namespace RTGIScene
{
	void BuildTriangleTreeAvx2(const float* a_corners, std::uint32_t a_count, std::uint32_t a_optimizations, std::uint32_t a_leafSize, void* a_user, ReceiveTree a_receive)
	{
		tinybvh::BVH tree;
		tree.BuildHQ(reinterpret_cast<const tinybvh::bvhvec4*>(a_corners), a_count);
		tree.Optimize(a_optimizations);
		tree.SplitLeafs(a_leafSize);
		a_receive(a_user, tree.bvhNode, tree.usedNodes, tree.primIdx, tree.idxCount);
	}
}
