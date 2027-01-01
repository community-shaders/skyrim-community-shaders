#pragma once

#include "Features/GrassCollision.h"
#include "RenderGraph/Port.h"

#include <cstdint>
#include <memory>
#include <string_view>

/**
 * @brief Grass Collision's update at EarlyPrepass, before every main-view grass draw. Off clears the texture once. Render thread.
 */
class GrassCollisionPasses : public RenderGraph::Port<GrassCollisionPasses>
{
public:
	static constexpr std::string_view kName = "Grass Collision";

	void Setup(std::uint32_t a_maxBoxes, std::uint32_t a_maxShapes);

	~GrassCollisionPasses();

private:
	friend class RenderGraph::Port<GrassCollisionPasses>;
	GrassCollisionPasses();

	struct Impl;
	std::unique_ptr<Impl> impl;
};
