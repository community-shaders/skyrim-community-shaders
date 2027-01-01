#pragma once

#include <memory>
#include <string_view>

namespace SceneRenderer::Api
{
	class PayloadProductBuild;

	/**
	 * @brief An immutable value a feature builds with every main payload and that is installed with it.
	 *
	 * - build: snapshot builder, at the end of each main build. It may hold engine pointers only while the payload's publication holds
	 *   them. If nothing moved, return the previous result.
	 * - install: render thread, when the frame adopts a new payload. The product stays valid until the next install.
	 */
	struct PayloadProduct
	{
		std::string_view name;
		std::shared_ptr<const void> (*build)(const PayloadProductBuild& a_build) = nullptr;
		void (*install)(std::shared_ptr<const void> a_product) = nullptr;
	};
}
