#include "SceneRenderer/Extensions/ShadingFields.h"
#include "SceneRenderer/Extensions/FrameRowSets.h"
#include "SceneRenderer/Extensions/ObjectContributors.h"
#include "SceneRenderer/Gpu/FrameValues.h"
#include "SceneRenderer/Runtime/KeptState.h"
#include "SceneRenderer/Scene/FrameView/FrameView.h"
#include "SceneRenderer/Scene/Model/Tables.h"
#include "Utils/Zones.h"

#include <array>
#include <cstdint>
#include <vector>

namespace SceneRenderer::Extensions
{
	namespace
	{
		// Render thread only. Per published class, its member slots, and the slots that left since the last capture, to be zeroed first.
		struct Members
		{
			std::vector<std::uint8_t> member;
			std::vector<std::uint32_t> left;
		};
		std::array<Members, kPublishedEntryClasses> members;
	}

	void ForwardClassMembers(Api::EntryClass a_class, std::span<const Api::ClassMemberChange> a_changes)
	{
		auto& mine = members[static_cast<std::size_t>(a_class)];
		for (const auto& change : a_changes) {
			if (change.clear) {
				for (std::uint32_t slot = 0; slot < mine.member.size(); ++slot)
					if (mine.member[slot])
						mine.left.push_back(slot);
				mine.member.clear();
				continue;
			}
			if (mine.member.size() <= change.slot)
				mine.member.resize(std::size_t(change.slot) + 1, 0);
			const bool now = change.owner != nullptr;
			if (mine.member[change.slot] && !now)
				mine.left.push_back(change.slot);
			mine.member[change.slot] = now;
		}
		const Api::ShadingFieldMembership membership{ a_changes };
		for (const auto& entry : ShadingFields())
			if (entry.members == a_class && entry.membership)
				entry.membership(membership);
	}

	namespace
	{
		// The slots freed since the last call, from the change log. After a log that cannot be continued, every empty slot.
		std::vector<std::uint32_t> FreedObjects(const SceneTables& a_tables)
		{
			static LogCursor cursor;  // render thread only
			std::vector<std::uint32_t> freed;
			if (!cursor.Continues(a_tables.changeLog, 0u)) {
				cursor.Restart(0u);
				for (std::uint32_t slot = 0; slot < a_tables.objectGeometry.size(); ++slot)
					if (!a_tables.objectGeometry[slot])
						freed.push_back(slot);
			} else {
				for (const auto& change : cursor.Unread(a_tables.changeLog))
					if ((change.causes & kChangeGeometry) && change.slot < a_tables.objectGeometry.size() && !a_tables.objectGeometry[change.slot])
						freed.push_back(change.slot);
			}
			cursor.Advance(a_tables.changeLog);
			return freed;
		}
	}

	std::vector<Api::ShadingFieldValue> CaptureShadingFields(Scene::FrameView& a_view)
	{
		std::vector<Api::ShadingFieldValue> values;
		// The geometries of the newest publication, which holds them, never the coordinator's tables.
		const auto* tables = a_view.NewestTables();
		const auto geometry = tables ? std::span<RE::BSGeometry* const>(tables->objectGeometry) : std::span<RE::BSGeometry* const>{};
		const auto freedObjects = tables ? FreedObjects(*tables) : std::vector<std::uint32_t>{};
		std::vector<std::uint32_t> changedObjects;
		changedObjects.reserve(a_view.ShadingChanges().size());
		for (const auto& item : a_view.ShadingChanges())
			changedObjects.push_back(item.slot);
		const std::uint64_t sample = FrameValues::Get().NextSample(), settled = FrameValues::Get().SettledSample();
		for (const auto& entry : ShadingFields()) {
			DCLF_ZONE("CS.DCLF.ShadingField");
			ZoneText(entry.name.data(), entry.name.size());
			Api::ShadingFieldCapture capture{ entry.field, geometry, values, changedObjects, freedObjects, sample, settled,
				entry.rowsOf ? FrameRowSetRoom(entry.rowsOf) : 0u };
			// Zero first, so a slot that left and rejoined takes its new owner's value from the capture.
			if (entry.members != Api::EntryClass::None)
				for (const auto slot : members[static_cast<std::size_t>(entry.members)].left)
					capture.Put(slot, {});
			entry.capture(capture);
		}
		for (auto& mine : members)
			mine.left.clear();
		return values;
	}
}
