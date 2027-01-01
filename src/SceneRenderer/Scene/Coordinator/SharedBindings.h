#pragma once

// Scene lane only, except the replies queue, which the import lane fills.

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <vector>

#include <d3d11.h>
#include <winrt/base.h>

#include <ankerl/unordered_dense.h>

#include "EnginePorts/Textures/GpuTextures.h"
#include "SceneRenderer/Scene/Model/Lookups.h"
#include "SceneRenderer/Scene/SceneWake.h"

namespace SceneRenderer
{
	/**
	 * @brief The texture bindings that records and pipelines share: projected textures, the shadow mask and shadow textures. Answers
	 * arrive as events in `replies` for the next pass. The entries live in the lookups. This holds only what is not published.
	 */
	struct SharedBindings
	{
		enum Kind : std::uint32_t
		{
			kProjected,
			kMask,
			kShadow
		};

		/** @brief As a native ProjectedUV draw bound them. */
		struct ProjectedCapture
		{
			std::array<winrt::com_ptr<ID3D11ShaderResourceView>, 4> views;
		};
		struct Cached
		{
			std::weak_ptr<const void> owner;
			std::uint32_t index = Lookups::kNone;
		};
		/** @brief An answer stands until the view's import is superseded, also that of a given up texture which loads after all. */
		struct ShadowTexture
		{
			bool pending = true;
		};

		std::shared_ptr<const ProjectedCapture> projectedSeen;  // the last seen
		std::uint32_t projectedPending = 0;                     // a bit per texture asked for
		std::shared_ptr<const DCLF::GpuTextures::FixedBindings> fixed;
		bool sharedChanged = false;                    // since the binding block was sealed
		ID3D11ShaderResourceView* maskView = nullptr;  // the frame's shadow mask at the last pass
		bool maskSettled = false;                      // its answer is in the lookups. An engine target that is given up is not asked for again
		ankerl::unordered_dense::map<ID3D11ShaderResourceView*, ShadowTexture> shadowTextures;
		std::uint32_t shadowPending = 0;
		// With a bit per Kind that waits on it.
		ankerl::unordered_dense::map<ID3D11ShaderResourceView*, std::uint32_t> inFlight;
		ankerl::unordered_dense::map<ID3D11ShaderResourceView*, Cached> cache;
		std::size_t cacheSweep = 0;
		// Given up textures included.
		ankerl::unordered_dense::map<ID3D11ShaderResourceView*, DCLF::GpuTextures::Binding> arrived;
		std::uint64_t cookie = 1;                                      // of the requests since the last reset
		DCLF::GpuTextures::Replies replies{ &WakeSceneTextureReply };  // an answer wakes the scene pump
	};
}
