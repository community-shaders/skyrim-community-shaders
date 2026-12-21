#pragma once

#include "RenderGraph/GraphResources.h"
#include "RenderGraph/Port.h"

#include <cstddef>
#include <cstdint>
#include <d3d11.h>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

/**
 * @brief Extended Materials' terrain virtual texture and LOD terrain data on the render graph, in graph modes.
 *
 * TerrainVT and LodTerrain keep deciding what to show and bake on the render thread, as on D3D11; this port owns the GPU side.
 * Their texture writes arrive here through WriteTexture and WriteLodConstants and go to the GPU as staging copies.
 * The loaded land of a page comes from Drawcall Limit Fix, which draws it into a layer of LandTarget after its depth pass
 * (Integrations/ExtendedMaterials). The rest of each frame's bakes, from SetBakes, runs in two clients:
 * - cs.emat.terrain-vt, at Prepass, so after the land and before the main pass samples the pages: the uploads (page table, LOD
 *   data, palette, constants), then each page's LOD land background, drawn into a row of scratch tiles (one texture per pool
 *   slice, tile i at x = 144 i), the row's BC3 encoding with the loaded land over the background, and a copy of each encoded
 *   tile into its pool tile. The page table rows of this frame's pages go up in the same run.
 * - cs.emat.terrain-vt.feedback, at DeferredPasses: marks the pages the scene depth needs and reads them back
 *   (TakeFeedback), some frames later.
 * The pool, page table, LOD data and constants are persistent and published, so Drawcall Limit Fix's epochs read them by id.
 * Render thread. In graph mode any failure is fatal.
 */
class ORGTerrainVT : public RenderGraph::Port<ORGTerrainVT>
{
public:
	static constexpr std::string_view kName = "Extended Materials terrain virtual texture";

	static constexpr std::string_view kPageTableId = "ExtendedMaterials::TerrainVT::PageTable";
	static constexpr std::string_view kPoolId = "ExtendedMaterials::TerrainVT::Pool";
	static constexpr std::string_view kLodDataId = "ExtendedMaterials::LodTerrain::Data";
	static constexpr std::string_view kLodConstantsId = "ExtendedMaterials::LodTerrain::Constants";

	/** @brief The textures the CPU side writes. */
	enum class Target : std::uint8_t
	{
		PageTable,
		LodData,
		LodPalette,
	};

	/** @brief A page to bake this frame: its world rectangle with the border, and the pool tile it goes to. */
	struct Bake
	{
		float minX = 0.0f, minY = 0.0f, side = 0.0f;
		std::uint32_t tileX = 0, tileY = 0;
		std::uint32_t scratch = 0;  // its scratch tile and LandTarget layer, below kMaxBakes
		bool land = false;          // LandTarget's layer holds its loaded land this frame
	};

	/** @brief Whether the terrain virtual texture runs, in every mode: only with CS_EMAT_TERRAIN_VT=1, since the graph's bake can block the render thread on new land. */
	static bool Wanted();

	/** @brief At SetupResources in graph mode, when Wanted(): makes the resources, programs and clients. */
	void Setup();

	/**
	 * @brief The array Drawcall Limit Fix draws a frame's loaded land into: kTileTexels square, a layer per scratch tile, in
	 * kLandFormat, each texel a pool slice per channel as RGBA8. Null before Setup.
	 */
	const GraphResources::Texture2D* LandTarget() const;
	static constexpr DXGI_FORMAT kLandFormat = DXGI_FORMAT_R32G32B32A32_UINT;

	/**
	 * @brief Copies a box of one subresource (whole when a_box is null) for the next upload, at the Prepass anchor. a_rowPitch is the source's bytes per row.
	 */
	void WriteTexture(Target a_target, std::uint32_t a_mip, std::uint32_t a_slice, const D3D11_BOX* a_box, const void* a_bytes, std::uint32_t a_rowPitch);

	/** @brief The LOD terrain constants (LodTerrain::WindowCB) for the next upload, at the Prepass anchor. Only the newest is kept. */
	void WriteLodConstants(std::span<const std::byte> a_bytes);

	/** @brief This frame's pages, at most kMaxBakes, each with a scratch tile of its own. They bake at this frame's Prepass anchor. */
	void SetBakes(std::span<const Bake> a_bakes);

	/** @brief Whether this frame's feedback runs: false where there is no land to page. */
	void SetFeedback(bool a_on);

	/** @brief A commit whose land programs sample the pages binds the pool. The health line fails without any. */
	void NoteRead();

	/** @brief Drops the feedback of every run committed so far: after a worldspace change it names the previous world's pages. */
	void DropFeedback();

	/** @brief The newest feedback read back since the last call, as TerrainVT's request words; empty when none arrived. */
	std::vector<std::uint32_t> TakeFeedback();

	static constexpr std::uint32_t kMaxBakes = 24;

	~ORGTerrainVT();

	struct Impl;

private:
	friend class RenderGraph::Port<ORGTerrainVT>;
	ORGTerrainVT();

	std::shared_ptr<Impl> impl;
};
