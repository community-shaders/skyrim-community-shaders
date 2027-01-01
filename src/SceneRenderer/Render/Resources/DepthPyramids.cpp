// Core's depth pyramids.

#include "SceneRenderer/Render/Resources/DepthPyramids.h"
#include "SceneRenderer/Extensions/DepthPyramid.h"
#include "SceneRenderer/Render/Resources/Helpers.h"

#include <Resources/PixelBuffer.h>

#include <fmt/format.h>

namespace SceneRenderer::Draws
{
	std::shared_ptr<DepthPyramid> MakeDepthPyramid(std::string_view a_name, const org::services::HzbLayout& a_layout)
	{
		if (!a_layout.width || !a_layout.height || !a_layout.mips)
			return nullptr;
		auto pyramid = std::make_shared<DepthPyramid>();
		pyramid->layout = a_layout;
		pyramid->texture = org::PixelBuffer::CreateSharedUnmaterialized(org::services::HzbTextureDescription(a_layout));
		pyramid->texture->SetName(std::string(a_name));
		pyramid->counter = CreateWords(std::max(a_layout.layers, 1u), true, fmt::format("{}-counter", a_name).c_str());
		return pyramid;
	}
}
