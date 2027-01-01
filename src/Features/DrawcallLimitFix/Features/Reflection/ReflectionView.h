#pragma once

#include "Features/DrawcallLimitFix/Features/Reflection/Reflection.h"
#include "Features/DrawcallLimitFix/Features/Reflection/ReflectionFaces.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Api/Views.h"
#include "SceneRenderer/Render/Epochs/ViewEpoch.h"

#include <d3d11.h>
#include <winrt/base.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

namespace DCLF::Features::Reflection
{
	// Set at install.
	inline Api::ViewSetId gView;

	/** @brief Render thread. */
	struct ReflectionFrame
	{
		// Until Execute takes them.
		struct Face
		{
			bool captured = false;
			std::array<std::byte, Draws::kViewBlockBytes> perFrame{};
			std::uint32_t perFrameBytes = 0;
			std::array<float, 16> viewProj{};
			RE::NiPoint3 eye;
		};
		std::array<Face, kFaces> faces;
		winrt::com_ptr<ID3D11Texture2D> cube;
		// The last captured face's (ReflectionFaces::LodRoots). The next frame's faces draw only their LOD.
		std::uint32_t lodRoots = ReflectionFaces::kReflectAll;
		// Since the last report.
		struct ReportCounts
		{
			std::uint32_t drawn = 0, left = 0, lodLeft = 0, epochsFailed = 0;
			std::string leftWhy, lodLeftWhy;  // the last reasons a face or the faces' LOD was not drawn
		} report;
	};

	/** @brief Render thread. The report line reads and resets its counters. */
	inline ReflectionFrame& FrameState()
	{
		static ReflectionFrame frame;
		return frame;
	}
}
