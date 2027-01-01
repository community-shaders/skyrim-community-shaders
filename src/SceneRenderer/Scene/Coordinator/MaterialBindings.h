#pragma once

// Scene lane only, except the replies queue, which the import lane fills.

#include <cstdint>
#include <memory>
#include <vector>

#include <ankerl/unordered_dense.h>

#include "EnginePorts/Textures/GpuTextures.h"
#include "SceneRenderer/Runtime/KeptState.h"
#include "SceneRenderer/Scene/Model/Lookups.h"
#include "SceneRenderer/Scene/SceneWake.h"

struct ID3D11ShaderResourceView;

namespace SceneRenderer
{
	/**
	 * @brief The material slots' texture bindings. A new or changed record requests bindings for its views, and answers arrive as events in
	 * `replies` for the next pass. `cache` holds the owners weakly, so an import nobody holds goes. The entries live in the lookups. This
	 * holds only what is not published.
	 */
	struct MaterialBindings
	{
		struct Cached
		{
			std::weak_ptr<const void> owner;
			std::uint32_t index = Lookups::kNone;
		};

		// A slot whose new views are still requested keeps its previous binding (HeldSlotStep).
		std::vector<std::uint8_t> held;
		// A held slot's answers so far, so the cache does not let them go before it switches.
		ankerl::unordered_dense::map<std::uint32_t, std::vector<std::shared_ptr<const void>>> heldAnswers;
		std::vector<std::uint32_t> changed;
		std::vector<std::uint8_t> changedMark;
		ankerl::unordered_dense::map<ID3D11ShaderResourceView*, std::vector<std::uint32_t>> inFlight;
		ankerl::unordered_dense::set<std::pair<ID3D11ShaderResourceView*, std::uint32_t>> waiting;
		// A material's passes name the same textures, so its slots can share one block. Swept as it grows.
		ankerl::unordered_dense::map<const void*, std::weak_ptr<const Lookups::MaterialOwners>> sealed;
		std::size_t sealedSweep = 0;
		ankerl::unordered_dense::map<ID3D11ShaderResourceView*, Cached> cache;
		std::size_t cacheSweep = 0;
		// Given up textures included.
		ankerl::unordered_dense::map<ID3D11ShaderResourceView*, DCLF::GpuTextures::Binding> arrived;
		// The used slots at the last pass. A slot set since then is resolved.
		std::vector<std::uint64_t> usedSeen;
		LogCursor cursor;
		std::uint64_t relocationCursor = 0;                            // into GpuTextures::RelocatedViews
		std::uint64_t cookie = 1;                                      // of the requests since the last reset
		DCLF::GpuTextures::Replies replies{ &WakeSceneTextureReply };  // an answer wakes the scene pump
		/** @brief Waits for a height map's bounds, and is drawn meanwhile. */
		struct HeightWaiter
		{
			std::shared_ptr<const DCLF::HeightBounds::Pyramid> pyramid;
			ankerl::unordered_dense::set<std::uint32_t> slots;
		};
		ankerl::unordered_dense::map<const DCLF::HeightBounds::Pyramid*, HeightWaiter> heightWaiters;
		DCLF::HeightBounds::Replies heightReplies{ &WakeSceneTextureReply };
		std::uint32_t heightSerial = 0;  // HeightBounds::WantedSerial of the last pass

		void MarkChanged(std::uint32_t a_slot)
		{
			if (!std::exchange(GrownTo(changedMark, a_slot), std::uint8_t{ 1 }))
				changed.push_back(a_slot);
		}
	};
}
