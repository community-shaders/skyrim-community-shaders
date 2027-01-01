#include "TriangleTreeAvx2.h"

#include <stdexcept>

// Enables TinyBVH's AVX2 code through its macros instead of /arch:AVX2, which could leak AVX2 versions of shared inline
// functions into other files. The renamed namespace keeps it separate from the copy in SceneBvh.cpp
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
		tinybvh::tinybvh_set_fatal_error_handler([](const char* a_message) { throw std::runtime_error(a_message); });
		tinybvh::BVH tree;
		tree.BuildHQ(reinterpret_cast<const tinybvh::bvhvec4*>(a_corners), a_count);
		tree.Optimize(a_optimizations);
		tree.SplitLeafs(a_leafSize);
		a_receive(a_user, tree.bvhNode, tree.usedNodes, tree.primIdx, tree.idxCount);
	}
}
