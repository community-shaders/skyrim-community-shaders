#pragma once

// Feature settings that are frame variables.
// No ORG includes here. Feature headers include this file.

#include "Utils/AdoptedSettingCell.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <format>
#include <span>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include <nlohmann/json_fwd.hpp>

namespace org::services
{
	class VariableSnapshot;
}

namespace CS
{
	/// A setting's frame variable: its index in RenderGraph::Frame::Vars::Store().
	using SettingVariableId = std::uint32_t;
	/// The id of a setting that is not bound.
	inline constexpr SettingVariableId kNoSetting = UINT32_MAX;

	/** @brief What a setting's variable holds: the value's bytes. */
	struct SettingValue
	{
		std::array<std::byte, kAdoptedSettingCapacity> bytes{};
		std::uint32_t size = 0;  // 0 before the first bind
		friend bool operator==(const SettingValue&, const SettingValue&) = default;

		/** @brief T{} when a value of another size is held. */
		template <class T>
		T As() const
		{
			T out{};
			if (size == sizeof(T))
				std::memcpy(&out, bytes.data(), sizeof(T));
			return out;
		}
	};

	/**
	 * @brief The bound settings. A write goes to the setting's frame variable, and the frame revision that carries it publishes the adopted
	 * value. Until revisions run, a write is adopted at once. Any thread, under one lock. Code that runs in a frame reads a setting with
	 * Setting::Adopted or AdoptedSetting, which take none.
	 */
	class SettingRegistry
	{
	public:
		/** @brief The variable "Setting.<a_name>", declared on first use. The same name always gives the same id. */
		static SettingVariableId Declare(std::string_view a_name);

		/**
		 * @brief Records that a_id's value lives at a_address, which replaces an earlier address. Its bytes count as raised. While revisions
		 * run, an id bound again keeps its variable and adopted value: a new instance's defaults were never asked for. Fatal at another size
		 * than before. Setting::Bind calls it. Returns the id's adopted cell, which never moves.
		 */
		static const AdoptedSettingCell* Attach(SettingVariableId a_id, const void* a_address, std::size_t a_size);

		/** @brief Forgets a_id's address when it is still a_address. A bound setting's destructor calls it. */
		static void Detach(SettingVariableId a_id, const void* a_address);

		/** @brief Writes a_id's current bytes to its variable. Setting::Set calls it on a change. */
		static void Raise(SettingVariableId a_id);

		/**
		 * @brief Raises the setting whose value holds a_address, if its bytes differ from the ones last raised. For code that wrote through a
		 * raw address, such as the scene widget interceptor.
		 */
		static void RaiseAt(const void* a_address);

		/** @brief The bound ids whose bytes differ from the ones last raised. For the missed-writer check. */
		static std::vector<SettingVariableId> Unraised();

		/** @brief From here on only PublishAdopted changes an adopted value. A setting's first bind still gives it its first one. */
		static void StartAdopting();

		/** @brief At the adoption point: stores the adopted value of every setting among a_changed, the variables a_values changed. */
		static void PublishAdopted(const org::services::VariableSnapshot& a_values, std::span<const std::uint32_t> a_changed);

		/** @brief a_id's adopted cell, which never moves. It holds zeros before the first bind. */
		static const AdoptedSettingCell* AdoptedCell(SettingVariableId a_id);
	};

	/** @brief A setting's adopted value, found by name, so the setting's object may be replaced meanwhile. */
	template <class T>
	class AdoptedSetting
	{
		static_assert(std::is_trivially_copyable_v<T> && sizeof(T) <= kAdoptedSettingCapacity, "a frame variable carries settings of 32 bytes or fewer");

	public:
		explicit AdoptedSetting(std::string_view a_name) :
			cell(SettingRegistry::AdoptedCell(SettingRegistry::Declare(a_name))) {}

		/** @brief Any thread, without a lock. */
		T Get() const
		{
			T out{};
			cell->Load(&out, sizeof(T));
			return out;
		}

	private:
		const AdoptedSettingCell* cell;
	};

	/** @brief A writable element of an array setting. A write sets the whole value, so it raises the event. */
	template <class S, class E>
	class SettingElement
	{
	public:
		SettingElement(S& a_setting, std::size_t a_index) noexcept :
			setting(a_setting), index(a_index) {}

		operator const E&() const noexcept { return setting.Get()[index]; }
		const E& Get() const noexcept { return setting.Get()[index]; }

		SettingElement& operator=(const E& a_value)
		{
			auto value = setting.Get();
			value[index] = a_value;
			setting.Set(value);
			return *this;
		}
		SettingElement& operator=(const SettingElement& a_other) { return *this = a_other.Get(); }

	private:
		S& setting;
		std::size_t index;
	};

	/**
	 * @brief A feature setting whose writes go to its frame variable. Its address is its value's. A copy is unbound; assigning keeps
	 * the binding.
	 */
	template <class T>
	class Setting
	{
		// The registry compares raw bytes to see whether a raw write changed the value.
		static_assert(std::is_trivially_copyable_v<T>, "CS::Setting holds trivially copyable values only");

	public:
		constexpr Setting(T a_initial = {}) :
			value(a_initial)
		{
			if constexpr (std::is_standard_layout_v<T>)
				static_assert(std::is_standard_layout_v<Setting>, "the value must stay at the setting's address");
		}

		Setting(const Setting& a_other) :
			value(a_other.value)
		{}

		~Setting()
		{
			if (id != kNoSetting)
				SettingRegistry::Detach(id, &value);
		}

		Setting& operator=(const Setting& a_other)
		{
			Set(a_other.value);
			return *this;
		}

		Setting& operator=(const T& a_value)
		{
			Set(a_value);
			return *this;
		}

		operator const T&() const noexcept { return value; }

		const T& Get() const noexcept { return value; }

		template <class U = T>
		auto operator[](std::size_t a_index) const noexcept -> decltype(std::declval<const U&>()[a_index])
		{
			return value[a_index];
		}

		template <class U = T>
		auto operator[](std::size_t a_index) noexcept
			-> SettingElement<Setting, std::remove_cvref_t<decltype(std::declval<const U&>()[a_index])>>
		{
			return { *this, a_index };
		}

		template <class U = T>
		constexpr auto size() const noexcept -> decltype(std::declval<const U&>().size())
		{
			return value.size();
		}

		void Set(const T& a_value)
		{
			if (value == a_value)
				return;
			value = a_value;
			if (id != kNoSetting)
				SettingRegistry::Raise(id);
		}

		/** @brief Any thread, without a lock. The value of the frame revision adopted last. Unbound, the value itself. */
		T Adopted() const
		{
			if (!cell)
				return value;
			T out{};
			cell->Load(&out, sizeof(T));
			return out;
		}

		/** @brief The value's address, for code that must have one. Its writes raise nothing until RaiseAt sees them. */
		T* Raw() noexcept { return &value; }
		const T* Raw() const noexcept { return &value; }

		/** @brief Binds this setting to a_id. Done where its owner is made, which may be before anything else runs. */
		void Bind(SettingVariableId a_id)
		{
			static_assert(sizeof(T) <= kAdoptedSettingCapacity, "a frame variable carries settings of 32 bytes or fewer");
			if (id != kNoSetting)
				SettingRegistry::Detach(id, &value);
			id = a_id;
			cell = SettingRegistry::Attach(id, &value, sizeof(T));
		}

		/** @brief kNoSetting while unbound. */
		SettingVariableId Id() const noexcept { return id; }

	private:
		T value;
		SettingVariableId id = kNoSetting;
		const AdoptedSettingCell* cell = nullptr;  // the registry's, while bound
	};

	/** @brief Binds a_setting to the variable "a_feature.a_member". */
	template <class T>
	void BindSetting(Setting<T>& a_setting, std::string_view a_feature, std::string_view a_member)
	{
		a_setting.Bind(SettingRegistry::Declare(std::format("{}.{}", a_feature, a_member)));
	}
}

/**
 * @brief Binds the listed members of a settings struct, each to the frame variable "Feature.Member":
 * CS_BIND_SETTINGS("MyFeature", settings, Enabled, Quality). List the settings that shape a frame. Built with nlohmann's list macros, so
 * the file must include nlohmann/json.hpp, and a call takes at most 63 members.
 */
#define CS_BIND_SETTINGS(a_feature, a_settings, ...)                            \
	do {                                                                        \
		constexpr std::string_view csBoundFeature = a_feature;                  \
		auto& csBoundSettings = a_settings;                                     \
		NLOHMANN_JSON_EXPAND(NLOHMANN_JSON_PASTE(CS_BIND_SETTING, __VA_ARGS__)) \
	} while (false)
#define CS_BIND_SETTING(a_member) CS::BindSetting(csBoundSettings.a_member, csBoundFeature, #a_member);

// The JSON holds the plain value, so saved settings keep their form.
namespace nlohmann
{
	template <class T>
	struct adl_serializer<CS::Setting<T>>
	{
		template <class BasicJson>
		static void to_json(BasicJson& a_json, const CS::Setting<T>& a_setting)
		{
			a_json = a_setting.Get();
		}

		template <class BasicJson>
		static void from_json(const BasicJson& a_json, CS::Setting<T>& a_setting)
		{
			a_setting = a_json.template get<T>();
		}
	};
}
