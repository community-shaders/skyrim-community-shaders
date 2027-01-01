#pragma once

// The schedule's executor. It holds the registered passes, resolves the schedule against them once at install, runs their setups and adds
// each extension's epoch passes at the graph's build.

#include "RenderGraph/RenderGraphRuntime.h"
#include "SceneRenderer/Api/Epochs.h"
#include "SceneRenderer/Api/Passes.h"
#include "SceneRenderer/Api/Views.h"

#include <Render/RenderGraph/RenderGraphExtension.h>
#include <rhi.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

namespace SceneRenderer::Draws
{
	struct BuildState;
	struct SceneBuffers;

	/** @brief Main thread, during InstallFeatures. Fails the install on a missing or duplicate key or a bad shape. */
	void RegisterPassDef(const Api::PassDef& a_pass, std::string_view a_who);
	/** @brief Main thread, before the features install. */
	void RegisterCorePasses();
	/** @brief Main thread, once at the end of InstallFeatures. Fails the install on any inconsistency, naming the key or epoch at fault. */
	void ResolveSchedule(std::span<const Api::EpochDef> a_schedule);

	/** @brief Render thread, after every table. Runs each pass's setup in registration order. Null where a pass has none. */
	std::vector<std::shared_ptr<const void>> SetUpPassStates(rhi::Device a_device, const SceneBuffers& a_scene);
	/** @brief Render thread. 0 for none. */
	Api::FrameRows PassFrameRows();
	/**
	 * @brief Render thread, at the graph's build. The extension that calls a_register and makes a_shape's epoch passes in schedule order, and
	 * for the Main shape its hosted views' passes. It holds a_build, whose resources of the shape exist.
	 */
	std::unique_ptr<org::IRenderGraphExtension> MakeEpochExtension(std::shared_ptr<const BuildState> a_build, Api::EpochShape a_shape, Api::ViewSetId a_view,
		std::function<void(org::RenderGraph&)> a_register);
	/** @brief Render thread. The graph epochs an extension gathering a_shape is made into, with the Main epochs hosting a view. */
	std::vector<std::uint32_t> ExtensionEpochs(Api::EpochShape a_shape, Api::ViewSetId a_view = {});
	/** @brief Any thread, after InstallFeatures. Whether a_epoch has CPU pipeline passes, which its site then executes. */
	bool CpuPipelineRecords(std::uint32_t a_epoch);
}
