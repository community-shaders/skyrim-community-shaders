#pragma once

#include <d3d11.h>

#include <cstdint>
#include <optional>
#include <span>

#include "RenderGraph/FrameAnchors.h"

namespace RenderGraph::Frame::MemoryDemand
{
	enum class Use : std::uint8_t;
}

/**
 * @brief The engine's side of the engine target set (EngineTargetSet.h): the create detours and native resizes.
 *
 * The engine makes its set once, before the graph exists. After Engine::Setup declared it (DeclareSet), the engine making a colour, depth or cube
 * target again is fatal, since its own resize never runs and Resize does its work.
 */
namespace RenderGraph::Engine::Targets
{
	void Install();

	/** @brief After BSShaderRenderTargets::Create, before DeclareSet: raises Vars::DisplaySize() and the shape variables features read. */
	void OnEngineSet();

	/** @brief Whether DeclareSet is running the engine's set to check native resize sizes, which the create detours only note. Main thread. */
	bool Probing();

	/**
	 * @brief The set's part of the engine's resize: raises every target's size at that screen, so the next revision makes the new versions. False at
	 * the size the set already has. Render owner. Fatal on any failure.
	 */
	bool Resize(std::uint32_t a_width, std::uint32_t a_height);

	/** @brief Fatal when a colour target's field no longer holds the set's handle. Render thread. */
	void CheckFields(std::string_view a_where);

	/** @brief A target that is one texel until something wants its memory (MemoryDemand). desc is its full shape. */
	struct DemandTarget
	{
		Frame::MemoryDemand::Use use;
		D3D11_TEXTURE2D_DESC desc;
	};

	/** @brief Nothing for any other texture. Any thread. */
	std::optional<DemandTarget> DemandTargetOf(const ID3D11Resource* a_texture);

	/** @brief How a CS feature changes an engine target's shape. */
	struct Plan
	{
		const char* owner = "?";                   // for the log
		DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;  // UNKNOWN keeps the engine's
		UINT bindFlags = 0;                        // 0 keeps the engine's
		bool mainSize = false;                     // kMAIN's size instead of the engine's own
		bool dropCopy = false;                     // otherwise the copy keeps the engine's format, as HDR leaves it
	};

	/** @brief Before Engine::Setup, else fatal. A later call for the same target replaces the plan. */
	void PlanTarget(std::uint32_t a_target, const Plan& a_plan);

	/** @brief Whether compute passes will store to targets of these formats. */
	using StorageCheck = bool (*)(std::span<const DXGI_FORMAT> a_formats);
	/** @brief Before Engine::Setup. DeclareSet asks a_check and makes all of a_targets with unordered access when it says yes. */
	void PlanStorage(std::span<const std::uint32_t> a_targets, StorageCheck a_check);
}
