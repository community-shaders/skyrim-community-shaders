#pragma once

// Each is announced with Diagnostics::Notify on the thread its comment names. An event that hands something back carries a reference the
// main path pre-fills with its own answer.

#include "SceneRenderer/Render/Internal.h"
#include "SceneRenderer/Render/Readback/CountReadback.h"
#include "Snapshot/ShadowCameras.h"

namespace DCLF::Diagnostics
{
	// The main epochs, on the render thread.

	/** @brief afterDepth: a colour epoch whose frame's Z-prepass drew the same payload. */
	struct MainEpochDone
	{
		const std::shared_ptr<Draws::Resources>& resources;
		const Draws::MainPayload& payload;
		bool afterDepth;
		bool depthOnly;
	};

	/** @brief The colour commit's culling latch. */
	struct CullLatchWritten
	{
		const Draws::BuildDrawsLatch& latch;
		// The last colour run whose counts this commit read, and the counts, or null when it read none.
		Draws::CountReadback::Run counted;
		const Draws::CountReadback::Words* counts = nullptr;
	};

	/** @brief The colour epoch's graph passes are being listed, after the colour draws. An observer may append its own. */
	struct MainGraphPasses
	{
		const std::shared_ptr<Draws::Resources>& resources;
		std::uint32_t epoch;  // RenderGraphRuntime::EpochOf
		std::vector<org::ExternalPassDesc>& out;
	};

	/** @brief The buffer versions the next revision names for the main resources. Snapshot builder, before that revision is recorded. */
	struct MainVersionsSealed
	{
		const Draws::Resources& resources;
		const Draws::NamedVersions& sealed;
	};

	// Stores the builds keep, on the builder's thread or the render thread while the builder is idle.

	/** @brief A version of the extras rows was written: what `rows` journalled since `from`, over the version `previous` (0 for none). Rows in blocks no live object owns in `tables` are never read. */
	struct ExtrasSent
	{
		std::uint64_t version, previous, from;
		const Draws::ExtrasOut& rows;
		const SceneTables* tables = nullptr;
	};

	/** @brief A kept store was brought up to `tables`, before its view is taken. */
	template <class Store>
	struct StoreUpdated
	{
		const Store& store;
		const SceneTables& tables;
		std::uint32_t frame;
	};
}
