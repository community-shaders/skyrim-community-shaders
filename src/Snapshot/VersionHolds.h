#pragma once

// Who keeps an old scene version alive: a holder is a Held with the name of its site, and each version counts its holders per site.

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <type_traits>
#include <utility>

namespace Snapshot::VersionHolds
{
	inline constexpr std::size_t kSites = 48;
	// A leak keeps its record. With none free, a version is not followed.
	inline constexpr std::size_t kRecords = 256;
	// The frames in flight keep far fewer versions than this after they were replaced.
	inline constexpr std::uint64_t kLeftBehind = 64;

	struct Record
	{
		std::atomic<std::uint64_t> version{ 0 };  // 0 for an unused record
		std::atomic<std::uint64_t> ordinal{ 0 };
		std::atomic<std::int64_t> madeMs{ 0 };
		// Of all sites. A sum over them could miss a hold that moves from one site to another meanwhile.
		std::atomic<std::uint32_t> live{ 0 };
		std::array<std::atomic<std::uint32_t>, kSites> held{};

		std::uint32_t Total() const { return live.load(std::memory_order_acquire); }

		/** @brief live covers the site's count at all times, so at 0 every site's is 0 too. */
		void Add(std::size_t a_site)
		{
			live.fetch_add(1, std::memory_order_acq_rel);
			held[a_site].fetch_add(1, std::memory_order_acq_rel);
		}
		void Remove(std::size_t a_site)
		{
			held[a_site].fetch_sub(1, std::memory_order_acq_rel);
			live.fetch_sub(1, std::memory_order_acq_rel);
		}
	};

	/** @brief The scene's (Get), or a test's own. */
	class Table
	{
	public:
		/** @brief The one thread that publishes versions. Null when no record is free or for version 0. */
		Record* Begin(std::uint64_t a_version)
		{
			const auto ordinal = newest.fetch_add(1, std::memory_order_acq_rel) + 1;
			if (!a_version)
				return nullptr;
			for (std::size_t i = 0; i < kRecords; ++i) {
				auto& record = records[next++ % kRecords];
				if (record.Total())
					continue;
				record.version.store(a_version, std::memory_order_relaxed);
				record.madeMs.store(NowMs(), std::memory_order_relaxed);
				record.ordinal.store(ordinal, std::memory_order_release);
				return &record;
			}
			return nullptr;
		}

		/** @brief Any thread. */
		std::pair<std::size_t, const Record*> LeftBehind() const
		{
			std::size_t count = 0;
			const Record* oldest = nullptr;
			const auto now = newest.load(std::memory_order_acquire);
			for (const auto& record : records) {
				const auto ordinal = record.ordinal.load(std::memory_order_acquire);
				if (!ordinal || now - ordinal < kLeftBehind || !record.Total())
					continue;
				++count;
				if (!oldest || ordinal < oldest->ordinal.load(std::memory_order_relaxed))
					oldest = &record;
			}
			return { count, oldest };
		}

		static std::int64_t NowMs()
		{
			return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
		}

	private:
		std::array<Record, kRecords> records{};
		std::atomic<std::uint64_t> newest{ 0 };
		std::size_t next = 0;  // the owner thread's
	};

	/** @brief Never destroyed, since holders may outlive static destruction. */
	inline Table& Get()
	{
		static auto& table = *new Table();
		return table;
	}

	namespace Detail
	{
		inline constinit std::array<std::atomic<const char*>, kSites> names{};
		inline constinit std::atomic<std::size_t> used{ 0 };
	}

	/** @brief Start-up. Sites past the table share the last one. */
	inline std::size_t AddSite(const char* a_name)
	{
		const auto index = Detail::used.fetch_add(1, std::memory_order_relaxed);
		if (index >= kSites - 1) {
			Detail::names[kSites - 1].store("a site past the table", std::memory_order_release);
			return kSites - 1;
		}
		Detail::names[index].store(a_name, std::memory_order_release);
		return index;
	}

	/** @brief Any thread: "scene publication x2, visibility readback region x1", or "no named holder". */
	inline std::string Describe(const Record& a_record)
	{
		std::string text;
		for (std::size_t i = 0; i < kSites; ++i) {
			const auto count = a_record.held[i].load(std::memory_order_acquire);
			const auto* name = Detail::names[i].load(std::memory_order_acquire);
			if (!count || !name)
				continue;
			text += (text.empty() ? "" : ", ") + std::string(name) + " x" + std::to_string(count);
		}
		return text.empty() ? "no named holder" : text;
	}

	/** @brief Any thread: the oldest version left behind, its age and its holders, or empty. */
	inline std::string DescribeOldest(const Table& a_table = Get())
	{
		const auto [count, oldest] = a_table.LeftBehind();
		if (!oldest)
			return {};
		return "version " + std::to_string(oldest->version.load(std::memory_order_relaxed)) + ", made " +
		       std::to_string((std::max<std::int64_t>)(Table::NowMs() - oldest->madeMs.load(std::memory_order_relaxed), 0) / 1000) + " s ago, held by: " + Describe(*oldest);
	}

	template <std::size_t N>
	struct SiteName
	{
		char text[N]{};
		consteval SiteName(const char (&a_text)[N]) { std::copy_n(a_text, N, text); }
	};

	/**
	 * @brief A shared_ptr<const T> that counts itself in its version's record. HoldsOf(const T&), found beside T, gives the record, or null. Copies of the
	 * inner pointer are not counted.
	 */
	template <class T, SiteName Site>
	class Held
	{
	public:
		using Pointer = std::shared_ptr<const T>;

		Held() = default;
		Held(std::nullptr_t) {}
		template <class U>
			requires std::is_convertible_v<std::shared_ptr<U>, Pointer> && (!std::is_void_v<T>)
		Held(std::shared_ptr<U> a_pointer) :
			pointer(std::move(a_pointer)), record(pointer ? HoldsOf(*pointer) : nullptr)
		{
			Count(true);
		}
		/** @brief Another site's hold. As Held<void, ...> it may be of any type, which keeps the version's record. */
		template <class U, SiteName Other>
			requires std::is_convertible_v<std::shared_ptr<const U>, Pointer>
		Held(const Held<U, Other>& a_other) :
			pointer(a_other.pointer), record(a_other.record)
		{
			Count(true);
		}
		Held(const Held& a_other) :
			pointer(a_other.pointer), record(a_other.record)
		{
			Count(true);
		}
		Held(Held&& a_other) noexcept :
			pointer(std::move(a_other.pointer)), record(std::exchange(a_other.record, nullptr))
		{}
		Held& operator=(Held a_other) noexcept
		{
			std::swap(pointer, a_other.pointer);
			std::swap(record, a_other.record);
			return *this;
		}
		~Held() { Count(false); }

		void reset() { *this = Held(); }
		Pointer Take()
		{
			Count(false);
			record = nullptr;
			return std::move(pointer);
		}
		const Pointer& Shared() const { return pointer; }
		operator const Pointer&() const { return pointer; }
		template <class U>
			requires(!std::is_same_v<std::shared_ptr<U>, Pointer> && std::is_convertible_v<Pointer, std::shared_ptr<U>>)
		operator std::shared_ptr<U>() const
		{
			return pointer;
		}
		const T* get() const { return pointer.get(); }
		std::add_lvalue_reference_t<const T> operator*() const { return *pointer; }
		const T* operator->() const { return pointer.get(); }
		explicit operator bool() const { return pointer != nullptr; }
		friend bool operator==(const Held& a_held, std::nullptr_t) { return !a_held.pointer; }
		template <class U>
		friend bool operator==(const Held& a_held, const std::shared_ptr<U>& a_other)
		{
			return a_held.pointer == a_other;
		}
		template <class U, SiteName Other>
		bool operator==(const Held<U, Other>& a_other) const
		{
			return pointer == a_other.Shared();
		}

	private:
		template <class, SiteName>
		friend class Held;

		void Count(bool a_add)
		{
			if (!record)
				return;
			static const std::size_t site = AddSite(Site.text);
			if (a_add)
				record->Add(site);
			else
				record->Remove(site);
		}

		Pointer pointer;
		Record* record = nullptr;
	};
}
