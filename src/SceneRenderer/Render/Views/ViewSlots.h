#pragma once

// Core's slot per registered view set: the shapes key group its inputs mix into, and its graph extension's id. Every per-view
// loop runs over these in set order. Adding a set takes its registration (InstallContext::RegisterView) and its epochs in the
// schedule, which name it by its shape's name.
// Included by Internal.h after Impl.h, because it names the producer's key groups.

namespace SceneRenderer::Draws
{
	/** @brief A view set's slot: the shapes key group its inputs mix into, and its graph extension's id (the set's prefix). */
	struct ViewSlot
	{
		ViewKind view;
		std::size_t keyGroup;
		const char* extensionId;
	};

	/** @brief The registered sets' slots, in set order. Any thread, after InstallFeatures. */
	inline std::span<const ViewSlot> ViewSlots()
	{
		static const auto kSlots = [] {
			std::vector<ViewSlot> slots;
			for (std::uint32_t v = 0; v < Extensions::ViewSetCount(); ++v)
				slots.push_back({ Api::ViewSetAt(v), ImplProducer::kKeyViewFirst + v, Extensions::ViewEntryOf(Api::ViewSetAt(v)).prefix.c_str() });
			return slots;
		}();
		return kSlots;
	}

	/** @brief a_kind's slot. a_kind must be registered. */
	inline const ViewSlot& ViewSlotOf(ViewKind a_kind) { return ViewSlots()[ViewIndex(a_kind)]; }

	/** @brief A shapes key group's name for reports. */
	inline std::string_view KeyGroupName(std::size_t a_group)
	{
		if (a_group >= ImplProducer::kKeyViewFirst && a_group < ImplProducer::kKeyGroups)
			return Extensions::ViewEntryOf(Api::ViewSetAt(a_group - ImplProducer::kKeyViewFirst)).name;
		return a_group < ImplProducer::kKeyViewFirst ? ImplProducer::kKeyGroupNames[a_group] : "?";
	}
}
