#pragma once

#include "SceneRenderer/Api/EngineEvents.h"

#include <array>
#include <cstdint>
#include <span>
#include <vector>

namespace RE
{
	class BSGeometry;
	class NiAVObject;
}

namespace SceneRenderer::Api
{
	// Where an engine channel's drain puts its keys: the pass's batch, a load screen's named keys, or nowhere.
	class KeySink
	{
	public:
		explicit KeySink(std::vector<const void*>* a_out) :
			out(a_out) {}

		void operator()(const void* a_key) const
		{
			if (out)
				out->push_back(a_key);
		}

	private:
		std::vector<const void*>* out;
	};
}

namespace SceneRenderer::Extensions
{
	// Grow it before registering more.
	inline constexpr std::uint32_t kEngineChannelSlots = 6;

	// Pushes from the features' engine hooks. Any thread, after InstallFeatures, after the store they report and in order with the
	// thread's earlier pushes.
	// a_pinned stay pinned until the batch is released. Ignored for token 0 or once the tracker has stopped.
	void PushStacked(Api::EngineChannelId a_channel, std::uint64_t a_token, std::span<RE::NiAVObject* const> a_pinned, std::span<RE::NiAVObject* const> a_named);
	// Wakes a scene pass, for what a component takes itself.
	void WakeComponents();
	// A store to a_object's kHidden bit.
	void PushReservedHidden(const RE::NiAVObject* a_object);
	// A store to a ranged geometry's segments.
	void PushRangesUpdate(const RE::BSGeometry* a_geometry);
	// A palette geometry outgrew its block (GeometryTypeContribution::paletteUnits). Its record is captured again and its block regrown.
	void PushPaletteUnitsUpdate(const RE::BSGeometry* a_geometry);
	// Any thread, in a feature's own writer's hook after the write. A null key is dropped.
	void PushReservedMove(const void* a_key, Api::MoveReach a_reach);

	// Main thread, before InstallFeatures. The update entry's writes need the main walk's and the root states' hooks. Without them it is not
	// installed, and no owned-roots observer is taken.
	void InstallUpdateEntry();
	bool UpdateEntryInstalled();
	// Main thread at Main::Update's entry, where no animation job reads the flags. Writes the owned roots' kAccumulated, then calls the
	// owned-roots observers.
	void AtUpdateEntry();
	// DCLF's main-camera verdicts as written at Main::Update's entry. Main thread, after that point. Reads no engine memory.
	// Visible if none is written yet.
	bool OwnedRootVerdict(const void* a_root);
	// For any root DCLF lists. Returns false when it has no verdict.
	bool ListedVerdictOf(const void* a_root, bool& a_visible);

	// Holds this thread's switch index events until the outermost hold ends, then pushes one per switch with its final index. An engine
	// pass that stores a switch twice (BSTreeManager's list loop: the full model, then the LOD child past the near cap) would otherwise
	// let a scene pass publish the first store, and the tree would draw its other level for a frame.
	class SwitchEventHold
	{
	public:
		SwitchEventHold();
		~SwitchEventHold();
		SwitchEventHold(const SwitchEventHold&) = delete;
		SwitchEventHold& operator=(const SwitchEventHold&) = delete;
	};
}
