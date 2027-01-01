#include "Utils/Setting.h"

#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/Variables.h"

#include <map>
#include <mutex>
#include <string>

namespace CS
{
	namespace
	{
		namespace Vars = RenderGraph::Frame::Vars;

		/** @brief A name's setting. Kept for the process: settings hold a pointer to the cell. */
		struct BoundSetting
		{
			const void* address = nullptr;  // null while no object is bound
			SettingValue raised;            // the bytes last raised, size 0 before the first bind
			AdoptedSettingCell adopted;
		};

		struct SettingTable
		{
			// The render thread takes it at a frame's adoption. Every holder keeps it for a few lookups and copies.
			std::mutex mutex;
			std::map<SettingVariableId, BoundSetting> settings;
			bool adopting = false;  // frame revisions publish the adopted values
		};

		SettingTable& Settings()
		{
			// Never destroyed: settings are bound and destroyed with the features, which are globals.
			static auto* s_table = new SettingTable;
			return *s_table;
		}

		org::services::Variable<SettingValue> SettingVariable(SettingVariableId a_id) { return { a_id }; }

		SettingValue SettingValueAt(const void* a_address, std::size_t a_size)
		{
			SettingValue value{ .size = static_cast<std::uint32_t>(a_size) };
			std::memcpy(value.bytes.data(), a_address, a_size);
			return value;
		}

		bool SettingBytesRaised(const BoundSetting& a_setting)
		{
			return !a_setting.address || std::memcmp(a_setting.address, a_setting.raised.bytes.data(), a_setting.raised.size) == 0;
		}

		/** @brief Writes the setting's bytes to its variable. a_lock is the table's. */
		void RaiseSetting(SettingTable& a_table, std::unique_lock<std::mutex> a_lock, SettingVariableId a_id, BoundSetting& a_setting)
		{
			if (!a_setting.address)
				return;
			a_setting.raised = SettingValueAt(a_setting.address, a_setting.raised.size);
			const bool changed = Vars::Store().Set(SettingVariable(a_id), a_setting.raised);
			const bool adopting = a_table.adopting;
			if (!adopting)
				a_setting.adopted.Store(a_setting.raised.bytes.data(), a_setting.raised.size);
			a_lock.unlock();
			if (changed && adopting)
				Vars::Detail::NoteWrite(a_id, "new value", "setting write");
		}
	}

	SettingVariableId SettingRegistry::Declare(std::string_view a_name)
	{
		auto name = fmt::format("Setting.{}", a_name);
		auto& table = Settings();
		const std::scoped_lock lock(table.mutex);
		auto id = Vars::Store().Find(name);
		if (id == org::services::kNoVariable)
			id = Vars::Store().Declare(std::move(name), SettingValue{}).index;
		table.settings.try_emplace(id);
		return id;
	}

	const AdoptedSettingCell* SettingRegistry::Attach(SettingVariableId a_id, const void* a_address, std::size_t a_size)
	{
		auto& table = Settings();
		const std::scoped_lock lock(table.mutex);
		auto& setting = table.settings.at(a_id);
		const bool first = !setting.raised.size;
		if (!first && setting.raised.size != a_size)
			RenderGraph::Fatal("settings", fmt::format("{} is bound with {} bytes, and was bound with {}", Vars::Store().Name(a_id), a_size, setting.raised.size));
		setting.address = a_address;
		setting.raised = SettingValueAt(a_address, a_size);
		if (first || !table.adopting) {
			Vars::Store().Set(SettingVariable(a_id), setting.raised);
			setting.adopted.Store(setting.raised.bytes.data(), a_size);
		}
		return &setting.adopted;
	}

	void SettingRegistry::Detach(SettingVariableId a_id, const void* a_address)
	{
		auto& table = Settings();
		const std::scoped_lock lock(table.mutex);
		// A newer instance may have the name already.
		if (auto& setting = table.settings.at(a_id); setting.address == a_address)
			setting.address = nullptr;
	}

	void SettingRegistry::Raise(SettingVariableId a_id)
	{
		auto& table = Settings();
		std::unique_lock lock(table.mutex);
		RaiseSetting(table, std::move(lock), a_id, table.settings.at(a_id));
	}

	void SettingRegistry::RaiseAt(const void* a_address)
	{
		auto& table = Settings();
		std::unique_lock lock(table.mutex);
		const auto at = reinterpret_cast<std::uintptr_t>(a_address);
		for (auto& [id, setting] : table.settings) {
			const auto begin = reinterpret_cast<std::uintptr_t>(setting.address);
			if (!begin || at < begin || at >= begin + setting.raised.size)
				continue;
			if (!SettingBytesRaised(setting))
				RaiseSetting(table, std::move(lock), id, setting);
			return;
		}
	}

	std::vector<SettingVariableId> SettingRegistry::Unraised()
	{
		auto& table = Settings();
		const std::scoped_lock lock(table.mutex);
		std::vector<SettingVariableId> ids;
		for (const auto& [id, setting] : table.settings)
			if (!SettingBytesRaised(setting))
				ids.push_back(id);
		return ids;
	}

	void SettingRegistry::StartAdopting()
	{
		auto& table = Settings();
		const std::scoped_lock lock(table.mutex);
		table.adopting = true;
	}

	void SettingRegistry::PublishAdopted(const org::services::VariableSnapshot& a_values, std::span<const std::uint32_t> a_changed)
	{
		auto& table = Settings();
		const std::scoped_lock lock(table.mutex);
		for (const auto index : a_changed)
			if (const auto found = table.settings.find(index); found != table.settings.end())
				if (const auto& value = a_values.Get(SettingVariable(index)); value.size)
					found->second.adopted.Store(value.bytes.data(), value.size);
	}

	const AdoptedSettingCell* SettingRegistry::AdoptedCell(SettingVariableId a_id)
	{
		auto& table = Settings();
		const std::scoped_lock lock(table.mutex);
		return &table.settings.at(a_id).adopted;
	}
}
