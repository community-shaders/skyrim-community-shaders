#pragma once

#include "RenderGraph/Port.h"

#include <cstddef>
#include <cstdint>
#include <d3d11.h>
#include <memory>
#include <span>
#include <string_view>

/**
* @brief Light Limit Fix's local shadow cache, at EarlyPrepass: copies the slices Light Limit Fix names out of the frame's shadow
* maps, and its data for every slot. A cache of the engine map's resolution takes whole slices by a hardware copy where the device
* can copy depth into a colour texture. Otherwise a compute shader copies, keeping the minimum of the texels it joins.
*
* The cache follows the settings and the engine's shadow map through the frame revisions, one texel per slot while it is off. The
* data buffer holds every slot the setting allows, so it never changes. A failure is fatal. Render thread only.
*/
class LocalShadowsPasses : public RenderGraph::Port<LocalShadowsPasses>
{
public:
	static constexpr std::string_view kName = "LLF local shadows";

	/** @brief The published ids at t102 and t103. */
	static constexpr std::string_view kDataId = "LightLimitFix::LocalShadowData";
	static constexpr std::string_view kCacheId = "LightLimitFix::LocalShadowCache";

	/** @brief A frame's copies at most: one per slice of the engine's shadow map. */
	static constexpr std::uint32_t kMaxCopies = 8;

	struct Copy
	{
		std::uint32_t sourceSlice;
		std::uint32_t targetSlot;
	};

	/** @brief The cache the frame binds. No slots while the cache is off. */
	struct Shape
	{
		std::uint32_t slots = 0;
		std::uint32_t resolution = 0;  // the cache's, square
		DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
		std::uint32_t engineResolution = 0;  // the engine's shadow maps', a power of two times the cache's
		std::uint32_t engineSlices = 0;
		const void* texture = nullptr;  // the bound cache, compared only: a new one of the same size holds no maps
		explicit operator bool() const { return slots != 0; }
		friend bool operator==(const Shape&, const Shape&) = default;
	};

	/** @brief Once, at SetupResources. */
	void Setup();

	/** @brief The frame's cache. Empty when inactive, off, or before its client switched in. */
	Shape Adopted() const;

	/** @brief The next EarlyPrepass's copies and slot data. Without a call nothing is copied and the slot data stays. */
	void SetFrame(std::span<const Copy> a_copies, std::span<const std::byte> a_data);

	/** @brief In a later frame than the last SetFrame, before the next: whether its copies never ran, so their slots hold older maps. Given once. */
	bool TakeLostCopies();

	~LocalShadowsPasses();

private:
	friend class RenderGraph::Port<LocalShadowsPasses>;
	LocalShadowsPasses();

	struct Impl;
	std::unique_ptr<Impl> impl;
};
