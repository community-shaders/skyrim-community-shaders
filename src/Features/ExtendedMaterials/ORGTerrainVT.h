#pragma once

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
 * Each frame's bakes, from SetBakes, run in two clients:
 * - cs.emat.terrain-vt, at EarlyPrepass: the uploads (page table, LOD data, palette, constants), then each page's LOD land
 *   background, drawn into a row of scratch tiles (one texture per pool slice, tile i at x = 144 i), the row's BC3 encoding,
 *   and a copy of each encoded tile into its pool tile. The page table rows of this frame's pages go up in the same run.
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
	};

	/**
	 * @brief True when the switch asks for the graph's terrain virtual texture (CS_EMAT_TERRAIN_VT=1). Until its pages bake the
	 * loaded land, it runs without anything sampling it.
	 */
	static bool Wanted();

	/** @brief At SetupResources in graph mode, when Wanted(): makes the resources, programs and clients. */
	void Setup();

	/**
	 * @brief Copies a box of one subresource (whole when a_box is null) for the next upload: the page table's at Prepass, the LOD
	 * data and palette's at EarlyPrepass. a_rowPitch is the source's bytes per row.
	 */
	void WriteTexture(Target a_target, std::uint32_t a_mip, std::uint32_t a_slice, const D3D11_BOX* a_box, const void* a_bytes, std::uint32_t a_rowPitch);

	/** @brief The LOD terrain constants (LodTerrain::WindowCB) for the next EarlyPrepass upload. Only the newest is kept. */
	void WriteLodConstants(std::span<const std::byte> a_bytes);

	/** @brief This frame's pages, at most kMaxBakes, in tile order. Their LOD background, encoding and pool copies run this frame. */
	void SetBakes(std::span<const Bake> a_bakes);

	/** @brief Whether this frame's feedback runs: false where there is no land to page. */
	void SetFeedback(bool a_on);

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
