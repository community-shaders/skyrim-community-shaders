#pragma once

// The extension registry: what features registered at install. In this folder, a Resolve* function runs on the main thread at the end of
// InstallFeatures, before DCLF's threads exist, and unless a comment says otherwise any thread may read the result after that.

#include "SceneRenderer/Api/Epochs.h"
#include "SceneRenderer/Api/Feature.h"

#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace SceneRenderer::Extensions
{
	// Main thread, once, before DCLF's threads start. Every feature's install, then every integration's, then the resolutions. The frame
	// schedule is checked last, against Core's passes and the registered ones.
	void InstallFeatures(std::span<const Api::Feature> a_features, std::span<const Api::Feature> a_integrations, std::span<const Api::EpochDef> a_schedule);
	// Main thread, once, before DCLF's own engine hooks and observers install.
	void InstallEarlyHooks(std::span<const Api::Feature> a_features);
	// Main thread, before any DCLF hook is written. Conflicts land in HookSites::Conflicts().
	void PreflightFeatures(std::span<const Api::Feature> a_features);

	// Words all scene resources may post with the revision inputs. Grow it before registering more.
	inline constexpr std::uint32_t kSceneResourceInputWords = 12;
	// Its posted inputs sit at [firstInput, firstInput + inputWords).
	struct SceneResourcesEntry : Api::SceneResources
	{
		std::uint32_t firstInput = 0;
	};

	// Its floats are FrameGlobals::features[first, first + floats).
	struct FrameGlobalsEntry : Api::FrameGlobalsContribution
	{
		std::uint32_t first = 0;
	};

	struct FrameConstantRowEntry : Api::FrameConstantRow
	{
		std::uint32_t first = 0;  // with a capture, its floats in FrameGlobals::features
	};

	// In registration order, where an index is the extension's id.
	std::span<const Api::FrameRowSet> RegisteredRowSets();
	std::span<const Api::PayloadProduct> RegisteredProducts();
	std::span<const SceneResourcesEntry> RegisteredSceneResources();
	std::span<const Api::CommitHook> RegisteredCommitHooks();
	std::span<const Api::FrameBinding> RegisteredFrameBindings();
	// In ascending row order.
	std::span<const FrameConstantRowEntry> RegisteredFrameConstantRows();
	std::span<const Api::FrameTexture> RegisteredFrameTextures();
	std::span<const Api::FrameData> RegisteredFrameData();
	std::span<const Api::ReportLines> RegisteredReportLines();
	std::span<const Api::OwnedRootsObserver> RegisteredOwnedRootsObservers();
	std::span<const Api::EngineChannel> RegisteredEngineChannels();
	std::span<const Api::TableFamily> RegisteredTableFamilies();
	std::span<const Api::CoordinatorComponent> RegisteredCoordinatorComponents();
	std::span<const FrameGlobalsEntry> RegisteredFrameGlobals();
}
