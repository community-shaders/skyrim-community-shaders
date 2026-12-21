#pragma once
#include "../Paint/Layers.h"

namespace SkinPaint::Masks
{
	using SRV = ID3D11ShaderResourceView;
	struct Layer
	{
		winrt::com_ptr<SRV> tex;
		Material value;
		float opacity;
		bool operator==(const Layer& other) const = default;
	};
	using Stack = std::vector<Layer>;

	/// All compositor state belongs to the render thread.
	void Release();
	void Reload();
	/// Publish completed compiles on the render thread.
	bool PublishShader();
	SRV* Compose(const Stack& layers);
}
