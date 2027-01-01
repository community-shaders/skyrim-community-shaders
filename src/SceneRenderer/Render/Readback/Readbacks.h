#pragma once

// Host sides of the event lists the depth epoch's GPU work appends to. The render thread arms and harvests, a task on DCLF's executor
// decodes, and the main thread writes to the engine at Main::Update's entry. Self-contained, since features include it.

#include "RenderGraph/Fatal.h"
#include "SceneRenderer/Extensions/RootStates.h"
#include "SceneRenderer/Render/Payload/Versioned.h"
#include "SceneRenderer/Render/Readback/ArmedRegions.h"
#include "SceneRenderer/Render/Resources/GpuLayouts.h"
#include "SceneRenderer/Scene/Model/HeldVersion.h"
#include <Render/RunReadback.h>

#include <Render/LatchBlock.h>
#include <Render/Runtime/PushStack.h>
#include <RenderPasses/Base/TypedRenderGraphPass.h>
#include <Resources/Buffers/Buffer.h>
#include <rhi.h>

#include <ankerl/unordered_dense.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace SceneRenderer
{
	struct EntryRoots;
	struct SceneTables;
}

namespace SceneRenderer::Draws
{
	struct SceneBuffers;

	/** @brief Enough regions for every published copy of the epochs that record a DCLF readback. */
	inline constexpr std::uint32_t kReadbackRanges = 16;

	/** @brief A RunReadback list with a 4-word header (the count, then the stamp) and a_itemBytes an event. */
	inline std::shared_ptr<org::RunReadback> MakeEventList(std::string_view a_name, std::uint32_t a_itemBytes, std::uint32_t a_events)
	{
		return org::RunReadback::CreateList(a_name, { .headerBytes = 16, .stampOffset = 4, .itemBytes = a_itemBytes, .regions = kReadbackRanges }, a_events,
			RenderGraph::FatalHandler("Drawcall Limit Fix"));
	}

	/** @brief Copies an event list, header and full capacity, into its readback's region for the run. */
	std::shared_ptr<org::RenderPass> MakeEventReadbackPass(std::shared_ptr<SceneBuffers> a_scene, Versioned a_events, std::shared_ptr<org::RunReadback> a_list);

	/** @brief The VisibilityEventsCS list, the decoder's state and the kAccumulated writes it prepares. */
	struct VisibilityReadback
	{
		// Its regions are the armed slots.
		std::shared_ptr<org::RunReadback> list;
		/** @brief A root slot's verdict, valid only for the listing of its generation. */
		struct RootVisibility
		{
			std::uint32_t generation = 0;
			bool known = false;  // FadeStateCS updated the listing this frame
			bool visible = false;
			std::uint32_t outFrame = 0;  // the scene frame it went out of view
		};
		/** @brief An object slot's verdict, for its occupant in the tables it was decoded with. */
		struct ObjectVisibility
		{
			bool visible = false;
			std::uint32_t outFrame = 0;
		};
		/** @brief The kAccumulated writes from one decode's newest batch, for the main thread. */
		struct Writes
		{
			struct Write
			{
				void* node = nullptr;
				const void* root = nullptr;  // where the walk over the nodes between ends
				bool set = false;
				bool geometry = false;  // otherwise a root, whose verdict is kept
			};
			std::uint32_t frame = 0;  // the scene frame of the batch the writes follow
			HeldTables<"visibility writes"> tables;
			HeldRetirement<"visibility writes (retirement)"> retirement;  // keeps every named node alive until the write
			std::vector<Write> writes;
			Writes* next = nullptr;
		};
		/** @brief What the decoder last asked to be written for a slot. */
		enum Written : std::uint8_t
		{
			kWrittenNone,
			kWrittenClear,
			kWrittenSet,
		};
		/** @brief A frame's events, and what the decoder found for the render thread. */
		struct Batch
		{
			std::uint32_t frame = 0;
			// The reset epoch its frame ran with, 0 for a CPU diff's batch. The verdicts start again at another one.
			std::uint32_t resetEpoch = 0;
			bool reset = false;                                          // a CPU diff that reported every verdict again
			HeldRetirement<"visibility batch (retirement)"> retirement;  // keeps the slots the events name theirs until decoded
			HeldTables<"visibility batch"> tables;
			std::shared_ptr<const EntryRoots> entryRoots;
			std::vector<VisibilityEvent> events;
			Batch* next = nullptr;
		};
		/** @brief What a region's last arm was for. */
		struct Armed
		{
			std::uint32_t frame = 0;
			std::uint32_t resetEpoch = 0;
			HeldRetirement<"armed visibility region (retirement)"> retirement;
			HeldTables<"armed visibility region"> tables;
			std::shared_ptr<const EntryRoots> entryRoots;
		};

		// Render thread. Each region's arm.
		ArmedRegions<Armed> armed;
		// Batches to decode, the GPU's and the CPU culls'. Any thread pushes and wakes the decode lane (PostVisibility), which takes all.
		org::runtime::IntrusiveStack<Batch, &Batch::next> inbox;
		// Raising it starts both sides again: the pass takes older reported words as never reported, and the decoder drops its verdicts at
		// the first batch of a new epoch. The depth commit writes it into the list's header.
		std::uint32_t resetEpoch = 1;
		// A CPU frame's batch was posted since the last GPU arm, so the GPU's reported words are not what the decoder knows. Any thread sets it,
		// before the push. The GPU arm clears it.
		std::atomic<bool> cpuReported{ false };
		// The render step at the last world's end. The lane drops batches up to it, whose slots belong to the old world.
		std::atomic<std::uint32_t> endedFrame{ 0 };
		// The decode lane's state from here.
		std::vector<RootVisibility> roots;
		std::vector<ObjectVisibility> objects;
		std::vector<std::uint32_t> rootApplied, objectApplied;  // scene frame of the event last taken
		// The last two decoded frames are the conservative rule's window.
		std::uint32_t decodedFrame = 0, previousDecodedFrame = 0, cutAnswered = 0;
		std::vector<std::uint32_t> rootWrittenGeneration;
		std::vector<std::uint8_t> rootWritten, objectWritten;
		std::vector<const void*> objectWrittenGeometry;
		// PrepareWrites' incremental state.
		std::shared_ptr<void> decodeState;
		// Any thread. A full write is wanted at first and after writes were dropped. Until a batch of cutFrame, the last camera cut, or later
		// is decoded, owned roots stay visible.
		std::atomic<bool> refreshWanted{ true };
		std::atomic<std::uint32_t> cutFrame{ 0 };
		// Prepared writes. The lane pushes and Main::Update's entry takes all.
		org::runtime::IntrusiveStack<Writes, &Writes::next> writes;
		// Main thread. The tables at the last write pass, and the cut it wrote.
		HeldTables<"the last visibility write pass"> writtenTables;
		Api::RootListView writtenRoots;  // valid while writtenTables is held
		std::shared_ptr<const EntryRoots> writtenEntryRoots;
		std::uint32_t cutWritten = 0;
		std::uint32_t verdictPrunes = 0;     // passes since rootVerdicts was last pruned
		std::vector<RE::NiAVObject*> chain;  // scratch for a geometry's nodes up to its root
		// Main thread. Each listed root's verdict as last written, until the newest tables no longer list it.
		ankerl::unordered_dense::map<const void*, bool> rootVerdicts;
	};

	/** @brief The readback CPU culls post to from now on. */
	void AdoptVisibilityReadback(const std::shared_ptr<VisibilityReadback>& a_readback);
	/** @brief Any thread. Takes a frame's CPU-made events and wakes the decode lane. */
	void PostCpuVisibility(VisibilityReadback::Batch* a_batch);
}
