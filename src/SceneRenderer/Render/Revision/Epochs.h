#pragma once

// Self-contained because features include it.

#include "SceneRenderer/Api/Epochs.h"
#include "SceneRenderer/Api/ObjectContributors.h"
#include "SceneRenderer/Api/Views.h"

#include "RenderGraph/RenderGraphRuntime.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace SceneRenderer::Draws
{
	// An epoch is its row index in the schedule, resolved once at the end of InstallFeatures.
	constexpr std::uint32_t kMaxEpochs = 12;
	constexpr std::uint32_t kNoEpoch = ~0u;

	/** @brief A view set, such as the reflection faces or first person, drawn by epochs of its own. */
	using ViewKind = Api::ViewSetId;
	constexpr std::size_t kViews = Api::kMaxViewSets;
	constexpr std::size_t ViewIndex(ViewKind a_kind) { return a_kind.index; }

	constexpr std::size_t kDepthShape = static_cast<std::size_t>(Api::MainShape::Depth), kColourShape = static_cast<std::size_t>(Api::MainShape::Colour);
	// One shape holds both the shadow views and the occlusion maps.
	constexpr std::uint32_t kShadowShape = 0, kShadowShapes = 1;

	/** @brief Whether an epoch draws in a frame and if not, why. Decided once at the frame's Begin, from what it adopted. */
	enum class EpochVerdict : std::uint8_t
	{
		NotDrawing,  // DCLF has not drawn yet, or an adoption stopped it
		Drawn,
		LoadScreen,
		NoShape,  // nothing of the epoch is in the scene
		HostNotDrawn,
		Defect,  // DCLF must draw it and cannot (TapError::Uncovered)
	};

	constexpr const char* EpochVerdictName(EpochVerdict a_verdict)
	{
		constexpr std::array kNames{ "not drawing", "drawn", "not drawn (load screen)", "not drawn (no shape)", "not drawn (host not drawn)", "UNCOVERED" };
		static_assert(kNames.size() == static_cast<std::size_t>(EpochVerdict::Defect) + 1);
		return kNames[static_cast<std::size_t>(a_verdict)];
	}

	enum class ShapeKind : std::uint8_t
	{
		Main,
		Shadow,
		View,
	};
	/** @brief sharesWith is always an earlier epoch. A hosted epoch has no recordings: its host records its passes and lists it in hostsMask. */
	struct EpochTraits
	{
		RenderGraphRuntime::Segment segment{};
		std::string_view name;
		ShapeKind shape = ShapeKind::Main;
		std::uint32_t index = 0;
		std::uint32_t sharesWith = kNoEpoch;
		bool claims = false;
		std::uint32_t hostedBy = kNoEpoch;
		std::uint32_t hostsMask = 0;
	};
	static_assert(kMaxEpochs <= 32, "EpochTraits::hostsMask (and a host commit's drawn bits) hold an epoch a bit");
	// Any thread, after InstallFeatures (EpochCount is zero before it).
	std::uint32_t EpochCount();
	const EpochTraits& EpochTraitsOf(std::uint32_t a_epoch);
	/** @brief The epoch that records a shape itself rather than sharing it. */
	std::uint32_t EpochOfShape(ShapeKind a_shape, std::uint32_t a_index);
	/** @brief kNoEpoch if unknown. This is a search, so look it up once. */
	std::uint32_t EpochById(std::string_view a_id);
	/** @brief A view's epochs: the one recording its shape, then the one sharing it, or kNoEpoch. */
	struct ViewEpochs
	{
		std::array<std::uint32_t, 2> epochs{ kNoEpoch, kNoEpoch };
		std::array<RenderGraphRuntime::Segment, 2> segments{};
	};
	/** @brief Any thread, after InstallFeatures. */
	const ViewEpochs& ViewEpochsOf(ViewKind a_kind);
}
