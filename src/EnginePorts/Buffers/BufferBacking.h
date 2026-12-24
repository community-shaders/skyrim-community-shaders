#pragma once

// Shared by the static buffers and the dynamic ring. Only built with the render graph.

#include <d3d11.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <winrt/base.h>

namespace org
{
	class Buffer;
	class RangeItem;
	class VersionedBuffer;
}

namespace RenderGraph::Engine::Buffers::detail
{
	/** @brief A ring chunk's ORG buffer, the D3D11 buffer made from it and its mapping. */
	struct Backing
	{
		// Declared first, so it is released after the guest buffer that reads it.
		std::shared_ptr<org::Buffer> buffer;
		winrt::com_ptr<ID3D11Buffer> guest;
		std::uint8_t* data = nullptr;
	};

	/** @brief A ring chunk, persistently mapped. Nullopt when the graph is inactive. Any other failure is fatal. Any thread. */
	std::optional<Backing> MakeBacking(const D3D11_BUFFER_DESC& a_desc, const char* a_name);

	/**
	* @brief The D3D11 buffer that stands for a static buffer, and holds it: a native handle, or a DXVK buffer over its range with a
	* tripwire handle or a tag. A failure is fatal. Any thread.
	*/
	winrt::com_ptr<ID3D11Buffer> GeometryView(const D3D11_BUFFER_DESC& a_desc, std::shared_ptr<org::RangeItem> a_item);

	/**
	* @brief A ring chunk's tripwire handle while the guest context is installed, else the guest buffer with the ORG buffer attached.
	* Either way the ORG buffer retires after the last reference. A failure is fatal. Any thread.
	*/
	winrt::com_ptr<ID3D11Buffer> EngineView(const D3D11_BUFFER_DESC& a_desc, const Backing& a_backing, const char* a_name);

	/** @brief The engine functions that make vertex and index buffers. Each is detoured, and its CreateBuffer calls are served on ORG. Plugin is the exception. */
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
		Plugin,              // no engine function: another plugin's own CreateBuffer of a static VB or IB
		SkinMesh,            // no engine function: DCLF's own buffers of a skin (SceneRenderer/EngineAccess/SkinMesh.h)
		kCount
	};
	inline constexpr std::size_t kCreators = static_cast<std::size_t>(Creator::kCount);

	/** @brief The engine's name for each creator, for logs. */
	const char* CreatorName(Creator a_creator);

	struct Counters
	{
		std::atomic<std::uint64_t> created{ 0 }, createdBytes{ 0 }, fallbacks{ 0 };
		std::atomic<std::uint64_t> servedBy[kCreators]{};  // ORG buffers made per creator
		std::atomic<std::uint32_t> ringChunks{ 0 };
		std::atomic<bool> ringActive{ false };
	};
	Counters& GetCounters();

	/** @brief The map (75484) and the three unmaps. */
	void InstallRingHooks();

	/** @brief Made at the first call. Fatal when it cannot be made. Any thread. */
	const std::shared_ptr<org::VersionedBuffer>& RingVersions();

	void ReleaseEndedFrames();

	/**
	* @brief The thread census (CS_ORG_BUFFER_CENSUS=1): which threads run the creators and the engine's releases, and which
	* releases drop the last reference of a shape whose buffers ORG owns. Off: every call returns at once.
	*/
	bool CensusOn();
	void InstallCensusHooks();
	/** @brief A creator's call, on its thread. */
	void CensusCreate(Creator a_creator);
	/** @brief A buffer a creator asked for: served on ORG or not. On the creator's thread. */
	void CensusBuffer(Creator a_creator, bool a_served);
	/** @brief Presenting thread. Logs the census every 600 frames when it changed. */
	void CensusFrame();
}
