#pragma once

// Core's side of Api/ShadingFields.h: the fields' entries and published entry classes, and what a field's capture gets.
// Core zeroes a slot's fields when it leaves the class. FrameValues is the only writer of the values, and shading samples leave them alone.

#include "SceneRenderer/Api/ShadingFields.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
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
	/** @brief What a field's capture gets at the frame's start: the newest publication's geometry per slot, and Put for values. */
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

		/** @brief Sets a_slot's value. Applied after the frame's shading sample. */
		void Put(std::uint32_t a_slot, std::span<const float> a_value, std::shared_ptr<const void> a_resources = {}) const
		{
			ShadingFieldValue value{ .slot = a_slot, .field = field, .resources = std::move(a_resources) };
			std::copy_n(a_value.begin(), std::min(a_value.size(), value.value.size()), value.value.begin());
			values.push_back(std::move(value));
		}
	};

	/**
	 * @brief The free rows of a row set that a shading field's values name (ShadingFieldContribution::rowsOf). One thread, the captures'.
	 *
	 * A render draws its own ticket's shading rows, but the row set its upload sends can already hold a later ticket's rows. So a released
	 * row gets new contents only once every upload draws values that no longer name it.
	 */
	class FreeRows
	{
	public:
		/** @brief At a capture's start. This capture's values and later ones do not name the rows released before it. */
		void Begin(const ShadingFieldCapture& a_capture)
		{
			for (const auto row : released)
				waiting.emplace_back(a_capture.sample, row);
			released.clear();
			for (; !waiting.empty() && waiting.front().first <= a_capture.settledSample; waiting.pop_front())
				ready.push_back(waiting.front().second);
		}
		/** @brief No value put from now on names a_row. */
		void Release(std::uint32_t a_row) { released.push_back(a_row); }
		/** @brief A row to reuse, or nullopt when the row set must grow. */
		std::optional<std::uint32_t> Take()
		{
			if (ready.empty())
				return std::nullopt;
			const auto row = ready.back();
			ready.pop_back();
			return row;
		}
		std::size_t Size() const { return released.size() + waiting.size() + ready.size(); }

	private:
		std::vector<std::uint32_t> released, ready;
		std::deque<std::pair<std::uint64_t, std::uint32_t>> waiting;  // by the first sampling job whose values do not name the row
	};
}

namespace SceneRenderer::Extensions
{
	/** @brief Number of entry classes the tables can keep members of. */
	inline constexpr std::size_t kPublishedEntryClasses = static_cast<std::size_t>(Api::EntryClass::Count);
	inline constexpr std::size_t kShadingRowFields = static_cast<std::size_t>(Api::ShadingRowField::Count);

	/** @brief A field's entry, with its name owned. */
	struct ShadingFieldEntry
	{
		std::string name;
		Api::ShadingFieldContribution contribution;
	};

	/** @brief Main thread, at the end of InstallFeatures. Resolves the fields and the published entry classes. */
	void ResolveShadingFields(std::span<const Api::ShadingFieldContribution> a_registered);
	/** @brief Any thread, after InstallFeatures. */
	std::span<const ShadingFieldEntry> ShadingFields();
	/** @brief Any thread, after InstallFeatures. The entry classes registered as published. */
	std::span<const Api::EntryClass> PublishedEntryClasses();
	/** @brief Render thread. Forwards one publication's membership changes to every field of a_class, and notes slots that left. */
	void ForwardClassMembers(Api::EntryClass a_class, std::span<const Api::ClassMemberChange> a_changes);
	/** @brief Render thread, at the frame's start. Every field's capture, each after zeroes for slots that left its class. */
	std::vector<Api::ShadingFieldValue> CaptureShadingFields(Scene::FrameView& a_view);
}
