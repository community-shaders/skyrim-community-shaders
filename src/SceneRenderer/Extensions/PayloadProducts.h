#pragma once

#include "SceneRenderer/Api/Payload.h"

#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace SceneRenderer
{
	struct SceneTables;
	namespace Draws
	{
		struct MainRows;
	}
}

namespace SceneRenderer::Api
{
	// What a build reads on the snapshot builder. Rewrite only what moved, and return the previous product when nothing did.
	class PayloadProductBuild
	{
	public:
		const Draws::MainRows& rows;  // as this build left them
		const SceneTables& tables;    // the publication's tables the build read
									  // Material slots that may have moved since previous was built, unique and in any order. Every slot without a previous.
		std::span<const std::uint32_t> dirtyMaterials;
		bool everyMaterial = true;
		const std::shared_ptr<const void>* previous = nullptr;  // null or empty when there is none
		std::uint32_t tablesGeneration = 0;                     // tables' generation, for a cursor into their logs
	};
}

namespace SceneRenderer::Extensions
{
	// By registration. A slot may be null.
	using PayloadProducts = std::vector<std::shared_ptr<const void>>;

	// Snapshot builder.
	void BuildPayloadProducts(const Api::PayloadProductBuild& a_build, const PayloadProducts& a_previous, PayloadProducts& a_out);
	// Render thread. Null for no payload.
	void InstallPayloadProducts(const PayloadProducts* a_installed);
}
