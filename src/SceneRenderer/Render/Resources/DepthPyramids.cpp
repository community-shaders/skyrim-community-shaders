// Core's depth pyramid store.

// Helpers.h first, because volk must precede every Vulkan header.
#include "SceneRenderer/Render/Resources/Helpers.h"
#include "SceneRenderer/Render/Resources/DepthPyramids.h"
#include "SceneRenderer/Extensions/DepthPyramid.h"

#include <Resources/PixelBuffer.h>

#include <fmt/format.h>

namespace SceneRenderer::Draws
{
	DepthPyramidStore& DepthPyramidStore::Get()
	{
		static DepthPyramidStore store;
		return store;
	}

	bool DepthPyramidStore::Enabled()
	{
		return Extensions::DepthPyramidOf() != nullptr;
	}

	std::shared_ptr<DepthPyramid> DepthPyramidStore::Make(std::size_t a_entry, std::string_view a_name, const org::services::HzbLayout& a_layout)
	{
		if (a_entry >= kEntries || !Enabled() || !a_layout.width || !a_layout.height || !a_layout.mips)
			return nullptr;
		auto pyramid = std::make_shared<DepthPyramid>();
		pyramid->layout = a_layout;
		pyramid->texture = org::PixelBuffer::CreateSharedUnmaterialized(org::services::HzbTextureDescription(a_layout));
		pyramid->texture->SetName(std::string(a_name));
		pyramid->counter = CreateWords(std::max(a_layout.layers, 1u), true, fmt::format("{}-counter", a_name).c_str());
		pyramid->history.resize(std::max(a_layout.layers, 1u));
		std::scoped_lock guard(lock);
		entries[a_entry] = pyramid;
		return pyramid;
	}

	std::shared_ptr<DepthPyramid> DepthPyramidStore::Of(std::size_t a_entry) const
	{
		std::scoped_lock guard(lock);
		return a_entry < kEntries ? entries[a_entry] : nullptr;
	}
}
