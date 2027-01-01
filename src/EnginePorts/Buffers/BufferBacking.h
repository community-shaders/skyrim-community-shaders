#pragma once

#include <d3d11.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <winrt/base.h>

namespace org
{
	class RangeItem;
}

namespace RenderGraph::Engine::Buffers::detail
{
	/** @brief The engine functions that make vertex and index buffers. Each is detoured, and its CreateBuffer calls are served on ORG. */
	enum class Creator : std::uint8_t
	{
		TriShape,            // SE 75473 / AE 77259: a NIF's VB and IB, from the stream
		TriShapeFromMemory,  // SE 75474 / AE 77260: VB and IB from memory (Utility::CreateTriShape: sun, moons, converted legacy shapes)
		LandTriShape,        // SE 75475 / AE 77261: a land quadrant's VB over the shared land IB
		SharedVertices,      // SE 75476 / AE 77262: a skin partition's IB over its set's VB
		DynamicData,         // SE 75481 / AE 77268: a dynamic TriShape's static VB and IB, from the stream
		DynamicFromMemory,   // SE 75482 / AE 77269: the same from memory (Utility::CreateDynamicTriShape)
		SharedVertexBuffer,  // SE 75502 / AE 77293: a skin partition set's VB, and the weight-blended actor parts
		IndexBuffer,         // SE 75503 / AE 77294: the shared land IB, and effect particle geometry's IB
		Plugin,              // no engine function: another plugin's own VB or IB
		SkinMesh,            // no engine function: DCLF's own buffers of a skin (SceneRenderer/EngineAccess/SkinMesh.h)
		kCount
	};
	inline constexpr std::size_t kCreators = static_cast<std::size_t>(Creator::kCount);

	/**
	* @brief Gives another plugin's buffer a copy in the geometry pool, which GeometryOf finds on it. Null while the graph has no pool.
	* a_maker: the plugin's code, for reports, 0 when unknown. Any thread.
	*/
	std::shared_ptr<org::RangeItem> MakePluginItem(ID3D11Buffer* a_buffer, const D3D11_BUFFER_DESC& a_desc, const void* a_contents, std::uintptr_t a_maker = 0);

	void InstallTriShapeReleaseHook();
}
