// Open and Close on the main thread, leases on any worker, and the report's counters.

#include "Features/DrawcallLimitFix/Core/Engine/EngineReadWindow.h"

#include "Features/DrawcallLimitFix/Core/Gpu/FrameValues.h"
#include "Features/DrawcallLimitFix/Core/Settings/Switches.h"
#include "RenderGraph/FrameAnchors.h"
#include "Snapshot/Publication.h"

#include <array>
#include <chrono>
#include <cstring>
#include <immintrin.h>
#include <thread>

namespace DCLF
{
	void EngineReadWindow::Open()
	{
		state.fetch_or(kOpen, std::memory_order_acq_rel);
	}

	namespace
	{
		void AddMax(std::atomic<std::uint64_t>& a_sum, std::atomic<std::uint64_t>* a_max, std::uint64_t a_value)
		{
			a_sum.fetch_add(a_value, std::memory_order_relaxed);
			if (a_max)
				for (auto max = a_max->load(std::memory_order_relaxed); a_value > max && !a_max->compare_exchange_weak(max, a_value, std::memory_order_relaxed);) {}
		}

		std::uint64_t SteadyNowNs()
		{
			return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
		}
	}

	void EngineReadWindow::EndUserIntervals()
	{
		for (auto& user : users) {
			const bool refusedHere = user.refusedSince.exchange(0, std::memory_order_acq_rel) != 0;
			const bool grantedHere = user.grantedSince.exchange(0, std::memory_order_acq_rel) != 0;
			if (!refusedHere) {
				user.starvedRun = 0;
				continue;
			}
			user.intervalsRefused.fetch_add(1, std::memory_order_relaxed);
			if (grantedHere) {
				user.starvedRun = 0;
				continue;
			}
			user.intervalsStarved.fetch_add(1, std::memory_order_relaxed);
			const auto run = ++user.starvedRun;
			for (auto max = user.longestStarved.load(std::memory_order_relaxed); run > max && !user.longestStarved.compare_exchange_weak(max, run, std::memory_order_relaxed);) {}
		}
	}

	void EngineReadWindow::NoteClose(std::uint32_t a_before)
	{
		closes.fetch_add(1, std::memory_order_relaxed);
		EndUserIntervals();
		if (!(a_before & kLeases))
			return;
		closesWaited.fetch_add(1, std::memory_order_relaxed);
		const auto ns = static_cast<std::uint64_t>(DrainLeases() * 1000.0);
		waitedNs.fetch_add(ns, std::memory_order_relaxed);
		for (auto max = waitedMaxNs.load(std::memory_order_relaxed); ns > max && !waitedMaxNs.compare_exchange_weak(max, ns, std::memory_order_relaxed);) {}
	}

	bool EngineReadWindow::RunSamplingHere()
	{
		const auto start = SteadyNowNs();
		if (!FrameValues::Get().RunSampleIfUnstarted())
			return false;
		ranAtClose.fetch_add(1, std::memory_order_relaxed);
		ranAtCloseNs.fetch_add(SteadyNowNs() - start, std::memory_order_relaxed);
		return true;
	}

	void EngineReadWindow::WaitWindowSampling()
	{
		// The window's sampling job reads the poses and rows of this update. It starts on a scheduler worker some time after the game
		// half kicked it, and a routed game frame can end first. A close before it ran would refuse its items, and they would wait for
		// the next window, which can refuse them again: a skin sampled late every update was never drawn moving (rel-playeranim.md).
		auto& values = FrameValues::Get();
		const auto closeNs = SteadyNowNs();
		std::uint64_t ns = 0;
		const bool sampledBefore = values.SampledKicked();
		// Not started: the frame-critical runners may be busy with other jobs, and this thread would only wait. It runs the job itself (a
		// runner that takes it later finds it claimed). Started: it waits for the runner. Either way the close is counted as a wait.
		const bool started = sampledBefore || values.SampleStarted() || !RunSamplingHere();
		if (!sampledBefore) {
			if (!values.SampledKicked())
				values.WaitSampled();
			ns = SteadyNowNs() - closeNs;
			samplingWaits.fetch_add(1, std::memory_order_relaxed);
			AddMax(samplingWaitedNs, &samplingWaitedMaxNs, ns);
		}
		// Where the newest job was at the close, once per job.
		const auto times = values.NewestSampleTimes();
		if (!times.seq || times.seq == sampling.timedSeq)
			return;
		sampling.timedSeq = times.seq;
		if (sampledBefore) {
			sampling.sampledBefore.fetch_add(1, std::memory_order_relaxed);
		} else if (started) {
			sampling.runningAtClose.fetch_add(1, std::memory_order_relaxed);
			sampling.runningAtCloseNs.fetch_add(ns, std::memory_order_relaxed);
		} else {
			sampling.queuedAtClose.fetch_add(1, std::memory_order_relaxed);
			sampling.queuedAtCloseNs.fetch_add(ns, std::memory_order_relaxed);
		}
		if (!times.kickNs || times.startNs < times.kickNs || times.turnNs < times.startNs || times.sampledNs < times.turnNs || closeNs < times.kickNs)
			return;
		sampling.timed.fetch_add(1, std::memory_order_relaxed);
		const auto kickToStart = times.startNs - times.kickNs;
		if (kickToStart > 500000)
			sampling.kickToStartOver500.fetch_add(1, std::memory_order_relaxed);
		AddMax(sampling.kickToStartNs, &sampling.kickToStartMaxNs, kickToStart);
		AddMax(sampling.startToTurnNs, &sampling.startToTurnMaxNs, times.turnNs - times.startNs);
		AddMax(sampling.turnToSampledNs, &sampling.turnToSampledMaxNs, times.sampledNs - times.turnNs);
		AddMax(sampling.kickToCloseNs, nullptr, closeNs - times.kickNs);
	}

	void EngineReadWindow::Close()
	{
		if (!IsOpen())
			return;
		WaitWindowSampling();
		const std::uint32_t before = state.fetch_and(~kOpen, std::memory_order_acq_rel);
		if (!(before & kOpen))
			return;
		NoteClose(before);
	}

	void EngineReadWindow::CloseAtPresent()
	{
		if (Snapshot::InGameUpdate())
			Close();
	}

	void EngineReadWindow::Suspend()
	{
		const std::uint32_t before = state.fetch_add(kSuspendUnit, std::memory_order_acq_rel);
		suspends.fetch_add(1, std::memory_order_relaxed);
		if (!(before & kLeases))
			return;
		suspendsWaited.fetch_add(1, std::memory_order_relaxed);
		const auto us = static_cast<std::uint64_t>(DrainLeases());
		suspendWaitedUs.fetch_add(us, std::memory_order_relaxed);
		for (auto max = suspendWaitedMaxUs.load(std::memory_order_relaxed); us > max && !suspendWaitedMaxUs.compare_exchange_weak(max, us, std::memory_order_relaxed);) {}
	}

	void EngineReadWindow::Resume()
	{
		state.fetch_sub(kSuspendUnit, std::memory_order_release);
	}

	double EngineReadWindow::DrainLeases()
	{
		// Each item in flight finishes. No new lease can be taken now.
		const auto start = std::chrono::steady_clock::now();
		for (std::uint32_t spins = 0; state.load(std::memory_order_acquire) & kLeases; ++spins) {
			if (spins < 64)
				_mm_pause();
			else
				std::this_thread::yield();
		}
		return std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count();
	}

	EngineReadWindow::Lease::Lease(LeaseUser a_user)
	{
		if (renderSideJob)
			renderSideJobLeases.fetch_add(1, std::memory_order_relaxed);
		auto& user = users[static_cast<std::size_t>(a_user)];
		// Count the lease and check open-and-not-suspended in one step, so Close and Suspend cannot miss it.
		const std::uint32_t before = state.fetch_add(1, std::memory_order_acq_rel);
		if ((before & (kOpen | kSuspended)) == kOpen) {
			held = true;
			++heldHere;
			if (windowJobHere)
				windowJobLeases.fetch_add(1, std::memory_order_relaxed);
			else if (FrameAnchors::IsMainThread())
				mainThreadLeases.fetch_add(1, std::memory_order_relaxed);
			user.granted.fetch_add(1, std::memory_order_relaxed);
			if (!user.grantedSince.load(std::memory_order_relaxed))
				user.grantedSince.store(1, std::memory_order_relaxed);
			return;
		}
		state.fetch_sub(1, std::memory_order_acq_rel);
		refused.fetch_add(1, std::memory_order_relaxed);
		((before & kOpen) ? user.refusedSuspended : user.refusedClosed).fetch_add(1, std::memory_order_relaxed);
		user.refusedSince.store(1, std::memory_order_relaxed);
	}

	EngineReadWindow::Lease::~Lease()
	{
		if (held) {
			--heldHere;
			state.fetch_sub(1, std::memory_order_release);
		}
	}

	void EngineReadWindow::NoteUnleased(const char* a_site)
	{
		if (unleased.fetch_add(1, std::memory_order_relaxed) == 0)
			unleasedFirst.store(a_site, std::memory_order_relaxed);
	}

	EngineReadWindow::Counters EngineReadWindow::Take()
	{
		Counters c;
		c.unleased = unleased.exchange(0, std::memory_order_relaxed);
		c.unleasedFirst = unleasedFirst.exchange(nullptr, std::memory_order_relaxed);
		c.suspends = suspends.exchange(0, std::memory_order_relaxed);
		c.suspendsWaited = suspendsWaited.exchange(0, std::memory_order_relaxed);
		c.suspendWaitedUs = static_cast<double>(suspendWaitedUs.exchange(0, std::memory_order_relaxed));
		c.suspendWaitedMaxUs = static_cast<double>(suspendWaitedMaxUs.exchange(0, std::memory_order_relaxed));
		c.mainThreadLeases = mainThreadLeases.exchange(0, std::memory_order_relaxed);
		c.renderSideJobLeases = renderSideJobLeases.exchange(0, std::memory_order_relaxed);
		c.windowJobLeases = windowJobLeases.exchange(0, std::memory_order_relaxed);
		c.ranAtClose = ranAtClose.exchange(0, std::memory_order_relaxed);
		c.ranAtCloseUs = static_cast<double>(ranAtCloseNs.exchange(0, std::memory_order_relaxed)) / 1000.0;
		c.closes = closes.exchange(0, std::memory_order_relaxed);
		c.closesWaited = closesWaited.exchange(0, std::memory_order_relaxed);
		c.waitedUs = static_cast<double>(waitedNs.exchange(0, std::memory_order_relaxed)) / 1000.0;
		c.waitedMaxUs = static_cast<double>(waitedMaxNs.exchange(0, std::memory_order_relaxed)) / 1000.0;
		c.samplingWaits = samplingWaits.exchange(0, std::memory_order_relaxed);
		c.samplingWaitedUs = static_cast<double>(samplingWaitedNs.exchange(0, std::memory_order_relaxed)) / 1000.0;
		c.samplingWaitedMaxUs = static_cast<double>(samplingWaitedMaxNs.exchange(0, std::memory_order_relaxed)) / 1000.0;
		for (std::size_t u = 0; u < kLeaseUsers; ++u) {
			auto& from = users[u];
			auto& to = c.users[u];
			to.granted = from.granted.exchange(0, std::memory_order_relaxed);
			to.refusedClosed = from.refusedClosed.exchange(0, std::memory_order_relaxed);
			to.refusedSuspended = from.refusedSuspended.exchange(0, std::memory_order_relaxed);
			to.intervalsRefused = from.intervalsRefused.exchange(0, std::memory_order_relaxed);
			to.intervalsStarved = from.intervalsStarved.exchange(0, std::memory_order_relaxed);
			to.longestStarved = from.longestStarved.exchange(0, std::memory_order_relaxed);
		}
		const auto us = [](std::atomic<std::uint64_t>& a_ns) { return static_cast<double>(a_ns.exchange(0, std::memory_order_relaxed)) / 1000.0; };
		c.sampledBefore.closes = sampling.sampledBefore.exchange(0, std::memory_order_relaxed);
		c.sampledBefore.waitedUs = us(sampling.sampledBeforeNs);
		c.runningAtClose.closes = sampling.runningAtClose.exchange(0, std::memory_order_relaxed);
		c.runningAtClose.waitedUs = us(sampling.runningAtCloseNs);
		c.queuedAtClose.closes = sampling.queuedAtClose.exchange(0, std::memory_order_relaxed);
		c.queuedAtClose.waitedUs = us(sampling.queuedAtCloseNs);
		c.sampleTimed = sampling.timed.exchange(0, std::memory_order_relaxed);
		c.kickToStartOver500Us = sampling.kickToStartOver500.exchange(0, std::memory_order_relaxed);
		c.kickToStartUs = us(sampling.kickToStartNs);
		c.startToTurnUs = us(sampling.startToTurnNs);
		c.turnToSampledUs = us(sampling.turnToSampledNs);
		c.kickToCloseUs = us(sampling.kickToCloseNs);
		c.kickToStartMaxUs = us(sampling.kickToStartMaxNs);
		c.startToTurnMaxUs = us(sampling.startToTurnMaxNs);
		c.turnToSampledMaxUs = us(sampling.turnToSampledMaxNs);
		c.any = c.closes || c.unleased || c.suspends || c.mainThreadLeases || c.renderSideJobLeases;
		if (c.any)
			c.refused = refused.exchange(0, std::memory_order_relaxed);
		return c;
	}
}
