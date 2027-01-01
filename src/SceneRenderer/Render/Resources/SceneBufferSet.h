#pragma once

// Features include this header directly, so it must stay self-contained.

#include "SceneRenderer/Render/Payload/Versioned.h"

#include <ORGModuleServices/GrowableBufferSet.h>
#include <Render/Runtime/IUploadService.h>

#include <cstdint>
#include <memory>
#include <string>

namespace SceneRenderer::Draws
{
	/** @brief Any thread. Coalesced, and a no-op before the builder's first work. */
	void WakeSnapshotBuilder();

	using GrowthBuild = org::services::GrowableBufferSet::Build;
	using SealedSet = org::services::GrowableBufferSet::Sealed;
	using LatchHandle = org::services::LatchHandle;

	/**
	 * @brief The scene's growable buffers. Every versioned buffer DCLF makes registers here, and the set grows to the revision producer's
	 * requirements. Make and RegisterLatch are lock-free from any thread, everything else is the producer's alone. A set that cannot meet a
	 * requirement is never sealed; the producer seals again once the growth batch settles.
	 */
	class SceneBufferSet
	{
	public:
		static SceneBufferSet& Get();

		/** @brief Any thread. */
		Versioned Make(std::shared_ptr<org::Buffer> a_first, GrowableSpec a_spec);

		/** @brief A region per run, or one region every run reads, such as a block of zeros. */
		using LatchRegions = org::services::LatchRegions;
		/** @brief What a run reads in a PerRun block where its commit wrote nothing. */
		using Unwritten = org::LatchBlock::Unwritten;
		/** @brief Any thread. Shared makes a dedicated block, PerRun a block of the runtime's frame arena. */
		LatchHandle RegisterLatch(std::string a_name, LatchRegions a_regions, org::services::GrowthPolicy a_policy = org::services::GrowthPolicy::Headroom(0),
			Unwritten a_unwritten = Unwritten::Zero)
		{
			return set.Register(std::move(a_name), a_regions, a_policy, a_unwritten);
		}

		/** @brief The uploader a growth's fills go through. */
		void SetUploads(std::weak_ptr<org::runtime::IUploadService> a_uploads) { uploads = std::move(a_uploads); }
		GrowthBuild Begin() { return set.Begin(); }
		/** @brief The set naming every requirement, or pending while a batch grows what it lacks. */
		SealedSet Seal(GrowthBuild&& a_build);
		/** @brief Requires at least a_units of a_buffer. */
		void Require(GrowthBuild& a_build, const Versioned& a_buffer, std::uint64_t a_units) { set.Require(a_build, a_buffer, a_units); }
		/** @brief Requires a version newer than a_serial, which relays it out at the same size. */
		void RequireNewer(GrowthBuild& a_build, const Versioned& a_buffer, std::uint64_t a_serial) { set.RequireNewer(a_build, a_buffer, a_serial); }
		/** @brief Requires at least a_bytes a slot, laid out as a_layoutKey (0 for plain bytes). */
		static void Require(GrowthBuild& a_build, LatchHandle a_latch, std::uint32_t a_bytes, std::uint64_t a_layoutKey) { a_build.Require(a_latch, a_bytes, a_layoutKey); }
		/** @brief The units a_buffer's newest ready version holds. */
		std::uint64_t Units(const GrowthBuild& a_build, const Versioned& a_buffer) { return set.Units(a_build, a_buffer); }
		/** @brief a_buffer's bytes once the growth a_build asks for is ready. */
		std::uint64_t BytesAfter(const GrowthBuild& a_build, const Versioned& a_buffer) { return set.BytesAfter(a_build, a_buffer); }
		/** @brief The most asked of a_buffer, at least what it holds. */
		std::uint64_t Asked(const GrowthBuild& a_build, const Versioned& a_buffer) { return set.MostAsked(a_build, a_buffer); }
		org::services::GrowableBufferSet& Set() { return set; }
		/** @brief Whether a shrink waits to be observed or named. */
		bool ShrinkPending() const { return set.ShrinkPending(); }
		/** @brief Whether buffers moved since the last seal, so the next one names their new addresses. */
		bool AddressesMoved() const { return set.AddressesMoved(); }
		/** @brief Any thread. False for a set sealed before a buffer moved, whose shapes and recordings may still hold the old addresses. */
		bool AddressesCurrent(const org::services::NamedVersions& a_sealed) const { return a_sealed.AddressEpoch() >= set.MovedEpoch(); }

	private:
		SceneBufferSet();
		org::services::GrowableBufferSet set;
		std::weak_ptr<org::runtime::IUploadService> uploads;
		std::uint32_t failuresLogged = 0;
	};

	/** @brief Buffers indexed alike. A requirement goes to every member, and the group holds the least any member holds. */
	struct UnitGroup : org::services::GrowableUnitGroup
	{
		UnitGroup& Add(const Versioned& a_buffer)
		{
			org::services::GrowableUnitGroup::Add(a_buffer);
			return *this;
		}
		void Require(GrowthBuild& a_build, std::uint64_t a_units) const { org::services::GrowableUnitGroup::Require(SceneBufferSet::Get().Set(), a_build, a_units); }
		std::uint64_t Asked(const GrowthBuild& a_build) const { return org::services::GrowableUnitGroup::Asked(SceneBufferSet::Get().Set(), a_build); }
	};
}
