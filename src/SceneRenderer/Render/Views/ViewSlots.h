#pragma once

#include "SceneRenderer/Extensions/Views.h"
#include "SceneRenderer/Render/Revision/Epochs.h"

namespace SceneRenderer::Draws
{
	/** @brief A view set and its graph extension's id. */
	struct ViewSlot
	{
		ViewKind view;
		const char* extensionId;
	};

	/** @brief In set order. Any thread, after InstallFeatures. */
	inline std::span<const ViewSlot> ViewSlots()
	{
		static const auto kSlots = [] {
			std::vector<ViewSlot> slots;
			for (std::uint32_t v = 0; v < Extensions::ViewSetCount(); ++v)
				slots.push_back({ Api::ViewSetAt(v), Extensions::ViewEntryOf(Api::ViewSetAt(v)).shape.prefix.data() });
			return slots;
		}();
		return kSlots;
	}

	/** @brief a_kind must be registered. */
	inline const ViewSlot& ViewSlotOf(ViewKind a_kind) { return ViewSlots()[ViewIndex(a_kind)]; }
}
