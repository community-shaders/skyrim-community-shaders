#pragma once

#include "Features/DrawcallLimitFix/Features/Fades/FadeLayout.h"
#include "Features/DrawcallLimitFix/Features/Fades/FadeRecords.h"
#include "Features/DrawcallLimitFix/Features/Portals/PortalBatch.h"
#include "SceneRenderer/Api/Feature.h"
#include "SceneRenderer/Render/Payload/Versioned.h"
#include "SceneRenderer/Render/Readback/Readbacks.h"
#include "SceneRenderer/Scene/Model/HeldVersion.h"
#include "SceneRenderer/Scene/Model/Records.h"

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "RenderGraph/ComputeProgram.h"
#include <ORGModuleServices/Async/PublishedValue.h>
#include <ORGModuleServices/GrowableBufferTypes.h>
#include <Render/Runtime/PushStack.h>
#include <Resources/Buffers/Buffer.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <vector>

namespace SceneRenderer
{
	struct SceneTables;
	namespace Draws
	{
		struct SceneBuffers;
	}
}

namespace DCLF::Features::Fades
{
	/** @brief Carries the fade events of the GPU or the CPU stage to the main thread, which writes them onto the nodes. */
	struct FadeWriteBack
	{
		// Its regions are the armed slots.
		std::shared_ptr<org::RunReadback> list;
		/** @brief The root list that the events' slots are looked up in, and what keeps its nodes alive. */
		struct Source
		{
			HeldTables<"fade events"> tables;
			std::uint64_t publication = 0;
			HeldRetirement<"fade events (retirement)"> retirement;
		};
		struct Batch
		{
			std::vector<FadeEvent> events;
			std::uint32_t frame = 0;  // the scene frame whose fade step made these events
			Source source;
			Batch* next = nullptr;
		};
		// Render thread. By region, the scene frame its run stepped.
		Draws::ArmedRegions<std::uint32_t> armed;
		org::runtime::IntrusiveStack<Batch, &Batch::next> batches;
		// Per root slot, the scene frame of the last applied event, so a late older list can't overwrite it. Only the write-back lane writes
		// it, and publishes a larger one when the roots outgrow it.
		using AppliedFrames = std::vector<std::atomic<std::uint32_t>>;
		org::async::PublishedValue<AppliedFrames> appliedFrame;
		/** @brief What the lane found to write, in event order. The retirement handle keeps the nodes alive until WriteFadeStores runs. */
		struct Stores
		{
			struct Store
			{
				void* node = nullptr;
				std::uint32_t generation = 0;
				std::uint32_t flags = 0;  // fade bits only (kFadeFlagMask)
				float fade = 0.0f;
				float amountFade = 1.0f;
				// A leaf or tree root's LOD state too. Plain fade roots keep their own.
				bool lod = false;
				std::uint32_t levels = 0;
				float blend = 0.0f;
			};
			std::uint64_t publication = 0;                          // oldest publication among the stores' tables
			HeldRetirement<"fade stores (retirement)"> retirement;  // the oldest publication's retirement node, which also holds every newer one
			std::vector<Store> stores;
		};
		std::atomic<Stores*> ready{ nullptr };

		/** @brief Render thread, once a region's run is done. */
		void Harvest(std::uint32_t a_frame, const org::RunReadback::ListRead& a_read);
		/** @brief Any thread. Takes a frame's events and wakes the write-back lane. */
		void Post(std::uint32_t a_frame, std::vector<FadeEvent> a_events, Source a_source);
		~FadeWriteBack() { delete ready.exchange(nullptr); }
		static std::uint64_t BytesFor(std::uint32_t a_events) { return (kFadeEventHeaderWords + std::uint64_t(a_events) * kFadeEventWords) * sizeof(std::uint32_t); }
	};

	struct FadeScene
	{
		Draws::Versioned fadeRoots, fadeStates;
		std::shared_ptr<org::Buffer> fadeFrameBuffer;
		Draws::Versioned fadeRootPrograms;
		Draws::Versioned fadeAnimated;  // per root slot, the scene frame whose animation batch last updated it
		org::services::FilledVersion fadeAnimatedFilled;
		// What was sent. Only runs that differ are uploaded.
		std::vector<std::uint32_t> fadeAnimatedMirror;
		// The programs the version holds (JudgedRootPrograms).
		std::shared_ptr<const std::vector<std::uint32_t>> fadeRootProgramsSent;
		org::services::FilledVersion fadeRootProgramsFilled;
		// By render parity (FrameView::RenderSerial), zero-filled. A version FadeStateCS has not written yet is read through the one it last
		// wrote for the parity (FadeStatesReadCarry), so a growth does not drop roots to their seed.
		std::array<Draws::Versioned, 2> fadeStatesOut;
		/** @brief The states render a_render's builds read, which the render before wrote. */
		const Draws::Versioned& FadeStatesRead(std::uint64_t a_render) const { return fadeStatesOut[(a_render + 1) & 1]; }
		// Render thread. By parity, the version FadeStateCS last wrote, held until it writes the parity again.
		std::array<org::services::NamedEntry, 2> fadeStatesWritten;
		std::uint32_t fadeStatesLastSlot = 0;  // the parity it wrote last
		std::uint64_t fadeStatesStepped = 0;   // the serial of the step-state version it last stepped roots in
		// Render thread. FadeFrame::carryIndex's version, held for the render that reads it.
		org::services::NamedEntry fadeStatesCarry;
		std::uint64_t fadeStatesCarryRender = ~0ull;
		/**
		 * @brief Render thread. The SRV to read a_render's states from when a_adopted names a version FadeStateCS has not written, as after a
		 * growth. Otherwise 0.
		 */
		std::uint32_t FadeStatesReadCarry(const Draws::NamedVersions& a_adopted, std::uint64_t a_render) const
		{
			const auto& written = fadeStatesWritten[(a_render + 1) & 1];
			return written.version && a_adopted.Of(FadeStatesRead(a_render)).serial != written.serial ? written.srvIndex : 0u;
		}
		org::services::FilledContents<> fadeRootsFilled;
		/** @brief ~0 if the named version holds none. */
		std::uint64_t FadeRootsContentEpoch(const Draws::NamedVersions& a_sealed) const { return fadeRootsFilled.Since(a_sealed.Of(fadeRoots)).value_or(~0ull); }
		std::uint32_t fadeRootCount = 0;
		std::uint32_t fadeFrameNumber = 0;  // the scene frame of fadeFrame
		FadeFrame fadeFrame{};
		std::shared_ptr<const ComputeProgram> fadeState;
		std::shared_ptr<const ComputeProgram> portalQueries;
		std::shared_ptr<Portals::Batch> portalBatch;
		// Every depth commit zeroes the event count. fadeReported is zero-filled, and no listing has generation 0.
		Draws::Versioned fadeEvents, fadeReported;
		std::shared_ptr<FadeWriteBack> fadeWriteBack;
	};

	/** @brief The write-back that the lane serves from now on. */
	void AdoptWriteBack(const std::shared_ptr<FadeWriteBack>& a_writeBack);

	/** @brief Null if a_scene has none. */
	FadeScene* SceneOf(const Draws::SceneBuffers& a_scene);
	std::shared_ptr<FadeScene> SharedSceneOf(const Draws::SceneBuffers& a_scene);

	/**
	 * @brief Render thread. Descriptor of the frame's fade seeds, two rows per root slot, or 0 before the first frame. A seed is the root's node
	 * as it was at the start of the frame.
	 */
	std::uint32_t SeedsIndex();
	/** @brief Producer thread only: the rows it just made. */
	const std::vector<FadeRootStatic>& ProducerSeeds();
	/** @brief Render thread. Descriptor of the frame's root bounds, one row per root slot, or 0 before the first frame. */
	std::uint32_t RootBoundsIndex();
	const std::vector<FadeRootBound>& ProducerRootBounds();

	/**
	 * @brief Render thread, at the start of the frame. Posts the events read back to the lane that prepares WriteFadeStores. Tree LOD hiding, the occlusion
	 * cull and other engine readers need the nodes' fades to be current.
	 */
	void KickFadeWriteBack();
	/** @brief Main thread, at Main::Update's entry, before the culls and animation jobs. Writes the lane's stores onto the nodes. */
	void WriteFadeStores();

	// RegisterRender's parts, in the order FadeRender.cpp calls them.
	void RegisterRootBounds(Api::InstallContext& a_context);
	void RegisterSeeds(Api::InstallContext& a_context);
	void RegisterPixelRows(Api::InstallContext& a_context);
	void RegisterResources(Api::InstallContext& a_context);
	void RegisterCommit(Api::InstallContext& a_context);
	void RegisterPasses(Api::InstallContext& a_context);
	void RegisterCpuStage(Api::InstallContext& a_context);
	/** @brief Render thread. Each root's portal program, by root slot. Empty when no main cull input judges roots. */
	std::shared_ptr<const std::vector<std::uint32_t>> JudgedRootPrograms(const SceneTables& a_tables);
	/** @brief Render thread. Descriptor of the CPU stage's states for this frame, or 0. */
	std::uint32_t CpuStatesIndex();
}
