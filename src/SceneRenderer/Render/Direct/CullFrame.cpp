// The frame's CPU state for the culls: arming it, the rows it is made from, and the CullFrame's publication with the draws that wait for it.

#include "SceneRenderer/Render/Direct/Cull.h"
#include "SceneRenderer/Render/FrameDriver.h"
#include "SceneRenderer/Render/Resources/GpuLayouts.h"
#include "SceneRenderer/Scene/FrameView/FrameView.h"
#include "SceneRenderer/Shading/LightingConstants.h"
#include "Snapshot/Holders.h"

#include <ORGModuleServices/Async/PublishedValue.h>

#include <optional>
#include <span>
#include <utility>

#include <Render/Runtime/PushStack.h>

namespace SceneRenderer::Direct
{
	namespace
	{
		CpuFrameArm arm;                               // render thread
		std::optional<std::uint64_t> lastArmedRender;  // render thread. FrameView::RenderSerial of the last armed render that reports visibility
		// MainStampBefore's last two distinct stamps. Render owner.
		std::uint32_t lastMainStamp = kNoPreviousStamp, mainStampBefore = kNoPreviousStamp;
		std::atomic<std::uint32_t> cpuStatesFrame{ ~0u };
		// One producer at a time: OnFrameValuesSampled's last rows.
		std::uint64_t sampledSeq = 0;
		std::span<const BindlessPlacement> sampledRows;

		std::atomic<StrictGatesSource> strictGatesSource{ nullptr };

		/** @brief The newest set whose live spheres are written, by serial, and the frame values they come from. */
		struct LiveSpheres
		{
			std::uint64_t set = 0, seq = 0;
		};
		org::async::PublishedValue<const LiveSpheres> liveSpheres;

		CullPromise offered;                         // render thread
		std::optional<std::uint32_t> promisedFrame;  // render thread, of the last promise taken

		org::async::PublishedValue<const CullFrame> latest;

		struct Waiter
		{
			std::uint32_t frame = 0;
			std::function<void(const std::shared_ptr<const CullFrame>&)> then;
			Waiter* next = nullptr;
		};
		org::runtime::IntrusiveStack<Waiter, &Waiter::next, org::runtime::QueueTeardown::Leak> waiters;

		bool Reached(std::uint32_t a_published, std::uint32_t a_wanted) { return static_cast<std::int32_t>(a_published - a_wanted) >= 0; }

		/** @brief Runs every waiter the newest frame satisfies, each once, and puts the rest back. */
		void RunReady()
		{
			for (;;) {
				const auto current = LatestCullFrame();
				if (!current)
					return;
				Waiter* later = nullptr;
				for (Waiter* w = waiters.TakeAll(std::memory_order_acq_rel); w;) {
					Waiter* following = w->next;
					if (Reached(current->sceneFrame, w->frame)) {
						w->then(current);
						delete w;
					} else {
						w->next = later;
						later = w;
					}
					w = following;
				}
				if (!later)
					return;
				for (Waiter* w = later; w;) {
					Waiter* following = w->next;
					waiters.Push(w);
					w = following;
				}
				// A frame may have been published while the waiters were out.
				const auto now = LatestCullFrame();
				if (!now || now->sceneFrame == current->sceneFrame)
					return;
			}
		}
	}

	void KickCpuFrameState(std::shared_ptr<const ViewBatchSet> a_set, bool a_observer)
	{
		arm = { std::move(a_set), Scene::FrameView::Get().SceneStep(), a_observer };
	}

	std::uint32_t MainStampBefore(std::uint32_t a_stamp)
	{
		a_stamp &= Draws::kFrustumStampMask;
		if (a_stamp != lastMainStamp)
			mainStampBefore = std::exchange(lastMainStamp, a_stamp);
		return mainStampBefore;
	}

	CpuFrameArm TakeCpuFrameArm()
	{
		const std::uint32_t frame = Scene::FrameView::Get().SceneStep();
		CpuFrameArm taken = std::exchange(arm, {});
		if (!taken.set || taken.sceneFrame != frame)
			return {};
		// The GPU's states stay bound in an observer's frame, and the next CPU frame restarts visibility.
		if (taken.observer)
			return taken;
		// Visibility restarts unless the last armed render was the one before.
		const std::uint64_t render = Scene::FrameView::Get().RenderSerial();
		if (!lastArmedRender || *lastArmedRender + 1 != render)
			RestartVisibilityReports(frame);
		lastArmedRender = render;
		cpuStatesFrame.store(frame, std::memory_order_release);
		return taken;
	}

	void RestartCpuVisibility()
	{
		lastArmedRender.reset();
	}

	void SetStrictGatesSource(StrictGatesSource a_source)
	{
		strictGatesSource.store(a_source, std::memory_order_release);
	}

	std::shared_ptr<const StrictGates> FrameStrictGates(const Draws::SceneBuffers& a_scene, std::uint32_t a_frame)
	{
		const auto source = strictGatesSource.load(std::memory_order_acquire);
		if (!source)
			return nullptr;
		auto gates = std::make_shared<const StrictGates>(source(a_scene, a_frame));
		return gates->rejects ? gates : nullptr;
	}

	bool CpuRootStatesFor(std::uint32_t a_sceneFrame)
	{
		return cpuStatesFrame.load(std::memory_order_acquire) == a_sceneFrame;
	}

	void OnFrameValuesSampled(std::uint64_t a_seq, std::span<const BindlessPlacement> a_rows)
	{
		sampledSeq = a_seq;
		sampledRows = a_rows;
	}

	void NoteLiveSpheres(const ViewBatchSet& a_set, std::uint64_t a_seq)
	{
		liveSpheres.Publish(std::make_shared<const LiveSpheres>(LiveSpheres{ a_set.serial, a_seq }));
	}

	std::uint64_t LiveSpheresSeq(const ViewBatchSet& a_set)
	{
		const auto live = liveSpheres.Load();
		return live && live->set == a_set.serial ? live->seq : 0u;
	}

	std::span<const BindlessPlacement> SampledRows(std::uint64_t a_seq)
	{
		return sampledSeq == a_seq ? sampledRows : std::span<const BindlessPlacement>{};
	}

	void PublishCullFrame(std::shared_ptr<CullFrame> a_frame)
	{
		// The main camera's lists still to cull, plus one dropped after the waiters run. Two sites cull the water list, but only the mask's stamps.
		std::uint32_t batches = 1;
		if (a_frame->set)
			for (const ViewType type : { ViewType::Main, ViewType::Decal, ViewType::Forward, ViewType::Refraction, ViewType::Water })
				batches += static_cast<std::uint32_t>(a_frame->set->List(type).size());
		a_frame->pendingStamps.store(batches, std::memory_order_relaxed);
		latest.Publish(a_frame);
		RunReady();
		if (a_frame->pendingStamps.fetch_sub(1, std::memory_order_acq_rel) == 1 && a_frame->reportsVisibility)
			DiffVisibility(*a_frame);
	}

	void OfferCullFrame(std::uint32_t a_sceneFrame, std::shared_ptr<const ViewBatchSet> a_set)
	{
		offered = { a_sceneFrame, std::move(a_set) };
	}

	CullPromise TakeCullPromise()
	{
		if (offered.set)
			promisedFrame = offered.sceneFrame;
		return std::exchange(offered, {});
	}

	bool CullFramePromised(std::uint32_t a_sceneFrame)
	{
		return promisedFrame == a_sceneFrame;
	}

	void SettleCullFrame(const CullPromise& a_promise)
	{
		if (!a_promise.set)
			return;
		const auto newest = LatestCullFrame();
		if (newest && newest->sceneFrame == a_promise.sceneFrame && newest->set == a_promise.set)
			return;
		auto plain = PlainCullFrame(a_promise.set);
		plain->sceneFrame = a_promise.sceneFrame;
		plain->stamp = a_promise.sceneFrame & Draws::kFrustumStampMask;
		if (newest)
			plain->previousStamp = newest->stamp;
		PublishCullFrame(std::move(plain));
	}

	std::shared_ptr<CullFrame> PlainCullFrame(std::shared_ptr<const ViewBatchSet> a_set)
	{
		auto plain = std::make_shared<CullFrame>();
		plain->frameValuesSeq = LiveSpheresSeq(*a_set);
		plain->spheresUnknown = plain->frameValuesSeq == 0;
		plain->set = std::move(a_set);
		plain->reportsVisibility = false;
		return plain;
	}

	void DropCullFrame()
	{
		latest.Publish(nullptr);
	}

	void AfterCullFrame(std::uint32_t a_sceneFrame, std::function<void(const std::shared_ptr<const CullFrame>&)> a_then)
	{
		waiters.Push(new Waiter{ a_sceneFrame, std::move(a_then) });
		RunReady();
	}

	std::shared_ptr<const CullFrame> LatestCullFrame()
	{
		return latest.Load();
	}

	namespace
	{
		[[maybe_unused]] const bool g_cullFrameHolders = Snapshot::Holders::Register({ .name = "DCLF.Direct.LatestCullFrame", .bound = Snapshot::Holders::Bound::World, .side = Snapshot::Holders::Side::Render, .count = [] { return Snapshot::Holders::Count{ .items = LatestCullFrame() ? 1u : 0u }; }, .holds = "the newest cull frame: its draws and tables", .end = &SceneRenderer::FrameDriver::EndCullFrame, .endSide = Snapshot::Holders::Side::Render, .order = Snapshot::Holders::EndOrder::CullFrame });
	}
}
