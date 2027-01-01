#pragma once

#include <chrono>
#include <cstdint>
#include <d3d11.h>
#include <memory>
#include <string>
#include <vector>
#include <winrt/base.h>

#include "RenderGraph/TextureShape.h"

namespace org
{
	class Resource;
}

/**
* @brief The engine's textures as ORG textures, from the DDS loader's CreateD3DResources (SE 75724, AE 77538), which runs on loader threads
* with no lock, and Renderer::CreateTexture2D (SE 75511, AE 77303). The engine gets a native handle over an ORG texture whose contents go
* through the graphs' upload service, so they are ready before first use from any thread, with no wait.
*
* Releases come from any thread. The D3D11 texture and view hold the record until they are destroyed, then it goes to
* ReleaseAfterGpu, so the image outlives every use of it issued before the release.
*/
namespace RenderGraph::Engine::Textures
{
	/** @brief Whether the render graph can wrap images with their contents. Any thread. */
	bool Active();

	/** @brief Main thread, at plugin load. */
	void InstallHooks();

	/** @brief Immutable once made. */
	struct Texture
	{
		virtual ~Texture() = default;

		/** @brief "Engine::<file>" for a file texture, "Engine::Texture2D <w>x<h>" for the others. */
		std::string name;
		/** @brief The image may move (CreateInfo::writtenOnce). */
		std::shared_ptr<org::Resource> graph;
		/** @brief A 3D texture keeps its depth in ArraySize. */
		D3D11_RESOURCE_DIMENSION dimension = D3D11_RESOURCE_DIMENSION_UNKNOWN;
		D3D11_TEXTURE2D_DESC desc{};
		/** @brief The view it was made with. */
		D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
		/** @brief The swizzle the D3D11 view applies, for views made beside them. */
		std::int32_t components[4]{};
		/** @brief Every mip and slice in its format, 0 when DirectXTex cannot size the format. */
		std::uint64_t bytes = 0;
		std::chrono::steady_clock::time_point created{};
	};

	/** @brief A 2D (cubes included) or 3D texture, DEFAULT usage, with SRV and UAV bind flags and only the cube misc flag. */
	struct CreateInfo : RenderGraph::TextureShape
	{
		CreateInfo() { bindFlags = D3D11_BIND_SHADER_RESOURCE; }

		/** @brief One entry per subresource, mip-major within each slice. Null for zeroed contents. */
		const D3D11_SUBRESOURCE_DATA* initialData = nullptr;
		D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
		std::string name;
		/** @brief A file's texture: the engine only reads it after this. ORG may then move it, so whoever keeps its image or index follows. */
		bool writtenOnce = false;
		/** @brief Contents in a format that can't be read as it is are converted (ReadableFormatOf) on the calling thread, a worker's or a loader's. */
		bool convert = false;
	};

	/** @brief Each field carries one reference for the engine. */
	struct Created
	{
		winrt::com_ptr<ID3D11Resource> texture;
		winrt::com_ptr<ID3D11ShaderResourceView> view;
		/** @brief Create failed for lack of memory, so the same call may work later. */
		bool noMemory = false;
	};

	/** @brief Any thread, never waits. False (logged once per reason) when it cannot; the caller then makes the texture as the engine would. */
	bool Create(const CreateInfo& a_info, Created& a_out);

	/** @brief Also finds views made later on the texture. Any thread; a_view must be alive. */
	std::shared_ptr<const Texture> Find(const ID3D11ShaderResourceView* a_view);

	/** @brief By the texture. Any thread. */
	std::shared_ptr<const Texture> Find(const ID3D11Resource& a_texture);

	struct Stats
	{
		std::uint64_t created = 0;
		std::uint64_t live = 0;  // released ones wait for the GPU
		std::uint64_t handles = 0;
		std::uint64_t left = 0;    // not one this takes
		std::uint64_t failed = 0;  // fell back to the engine
	};
	Stats GetStats();

	/** @brief For the VRAM dump. */
	struct LiveTexture
	{
		std::string name;
		std::uint64_t resourceId = 0;  // the VRAM ledger's uid for its ORG rows
		std::uint64_t bytes = 0;
		double ageSeconds = 0.0;
		D3D11_RESOURCE_DIMENSION dimension = D3D11_RESOURCE_DIMENSION_UNKNOWN;
		D3D11_TEXTURE2D_DESC desc{};
		/** @brief The D3D11 texture's and view's tags, the handles, and any caller of Find that kept it. */
		long recordReferences = 0;
		/** @brief The record, the tags, the handles, and anything the graph or a feature still binds. */
		long graphReferences = 0;
	};

	/** @brief One the engine let go of and something else still holds has more references than usual. Any thread; may release a texture here. */
	std::vector<LiveTexture> Live();
}
