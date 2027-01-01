#pragma once

#include "SceneRenderer/Api/AncestorValues.h"

#include <ankerl/unordered_dense.h>

#include <cstddef>
#include <cstdint>

namespace SceneRenderer::Extensions
{
	// Key node to value. The render thread posts a copy to the scene lane.
	using AncestorValueMap = ankerl::unordered_dense::map<const void*, std::int32_t>;
}

namespace SceneRenderer::Api
{
	class AncestorMapSink
	{
	public:
		explicit AncestorMapSink(Extensions::AncestorValueMap& a_out) :
			out(a_out) {}

		void Reserve(std::size_t a_count) { out.reserve(a_count); }
		// A node put twice keeps its first value.
		void Put(const void* a_node, std::int32_t a_value) { out.emplace(a_node, a_value); }

	private:
		Extensions::AncestorValueMap& out;
	};
}
