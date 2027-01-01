#pragma once

#include "SceneRenderer/Api/ShadingFields.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace RE
{
	class BSGeometry;
}

namespace SceneRenderer::Scene
{
	class FrameView;
}

namespace SceneRenderer::Api
{
	// What a field's capture gets at the frame's start.
	class ShadingFieldCapture
	{
	public:
		ShadingRowField field = ShadingRowField::Count;
		std::span<RE::BSGeometry* const> objectGeometry;  // empty without a publication
		std::vector<ShadingFieldValue>& values;
		std::span<const std::uint32_t> changedObjects;  // slots whose shading was published since the last frame
		std::span<const std::uint32_t> freedObjects;    // slots whose object left since the last frame and that hold none now
		std::uint64_t sample = 0;                       // the sampling job that takes this capture's values
		std::uint64_t settledSample = 0;                // every upload from now on draws this sampling job's values or later ones
		std::uint32_t rowRoom = 0;                      // the rows of the field's rowsOf that the adopted scene was made for (NamedRows)

		// Applied after the frame's shading sample.
		void Put(std::uint32_t a_slot, std::span<const float> a_value, std::shared_ptr<const void> a_resources = {}) const
		{
			ShadingFieldValue value{ .slot = a_slot, .field = field, .resources = std::move(a_resources) };
			std::copy_n(a_value.begin(), std::min(a_value.size(), value.value.size()), value.value.begin());
			values.push_back(std::move(value));
		}
	};

}

namespace SceneRenderer::Extensions
{
	inline constexpr std::size_t kPublishedEntryClasses = static_cast<std::size_t>(Api::EntryClass::Count);
	inline constexpr std::size_t kShadingRowFields = static_cast<std::size_t>(Api::ShadingRowField::Count);

	std::span<const Api::ShadingFieldContribution> ShadingFields();
	// The entry classes whose members are listed each frame, for the shading fields that name one.
	inline constexpr std::array kListedEntryClasses{ Api::EntryClass::ActorOwned };
	// Render thread. Forwards one publication's membership changes to every field of a_class, and notes slots that left.
	void ForwardClassMembers(Api::EntryClass a_class, std::span<const Api::ClassMemberChange> a_changes);
	// Render thread, at the frame's start. A slot that left its class is zeroed before the capture. FrameValues alone writes the values.
	std::vector<Api::ShadingFieldValue> CaptureShadingFields(Scene::FrameView& a_view);
}
