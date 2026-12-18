// The engine side's calls to the registered owned-roots observers.

#include "Features/DrawcallLimitFix/Core/Extensions/EngineEvents.h"
#include "Features/DrawcallLimitFix/Core/Extensions/Registry.h"
#include "Features/DrawcallLimitFix/Core/Render/IndirectDraws.h"
#include "Features/DrawcallLimitFix/Core/Engine/Capture/SceneCapture.h"

namespace DCLF::Extensions
{
	namespace
	{
		// Written once on the main thread by EntryOwnership::Install, before InstallFeatures reads it.
		bool entryOwnershipInstalled = false;
		// Written once on the main thread by the hidden-node source's install, before InstallFeatures reads it.
		std::uint32_t hiddenSourceSites = 0;
		// Per need slot, its channel's index, or ~0u when unbound. Written only at the end of InstallFeatures.
		std::array<std::uint32_t, kEngineChannelNeedSlots> boundChannelNeeds = [] {
			std::array<std::uint32_t, kEngineChannelNeedSlots> bound;
			bound.fill(~0u);
			return bound;
		}();
	}

	static_assert(Api::kNodeFieldFadeAmount == SceneCapture::NodeRecord::kFadeAmount, "the Api's node fields are the capture's");

	void BindEngineChannelNeeds(std::span<const std::string> a_needs)
	{
		const auto channels = RegisteredEngineChannels();
		for (std::size_t n = 0; n < a_needs.size() && n < kEngineChannelNeedSlots; ++n)
			for (std::uint32_t c = 0; c < channels.size(); ++c)
				if (channels[c].name == a_needs[n])
					boundChannelNeeds[n] = c;
	}

	void PushChannelKey(Api::EngineChannelId a_channel, const void* a_key)
	{
		std::uint32_t index = a_channel.index;
		if (index != ~0u && (index & kEngineChannelNeedBit)) {
			const std::uint32_t need = index & ~kEngineChannelNeedBit;
			index = need < kEngineChannelNeedSlots ? boundChannelNeeds[need] : ~0u;
		}
		const auto channels = RegisteredEngineChannels();
		if (index < channels.size() && channels[index].push)
			channels[index].push(a_key);
	}

	void NoteEntryOwnershipInstalled() { entryOwnershipInstalled = true; }
	bool EntryOwnershipInstalled() { return entryOwnershipInstalled; }
	void NoteHiddenSourceSites(std::uint32_t a_sites) { hiddenSourceSites = a_sites; }
	std::uint32_t HiddenSourceSites() { return hiddenSourceSites; }

	void OwnedRootsChanged(const Api::OwnedRootsChange& a_change)
	{
		for (const auto& observer : RegisteredOwnedRootsObservers())
			if (observer.changed)
				observer.changed(a_change);
	}

	void OwnedRootsUpdateEntry()
	{
		for (const auto& observer : RegisteredOwnedRootsObservers())
			if (observer.updateEntry)
				observer.updateEntry();
	}

	void OwnedRootsAfterWrites()
	{
		for (const auto& observer : RegisteredOwnedRootsObservers())
			if (observer.afterWrites)
				observer.afterWrites();
	}

	bool OwnedRootVerdict(const void* a_root) { return IndirectDraws::Get().AccumulatedVerdict(a_root); }
	bool ListedVerdictOf(const void* a_root, bool& a_visible) { return IndirectDraws::Get().AccumulatedVerdictOf(a_root, a_visible); }
}
