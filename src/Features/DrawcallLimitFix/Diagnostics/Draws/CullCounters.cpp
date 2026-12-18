// The culling's own counters, always on. The colour epoch's count words are copied to the host every execution and sampled
// every 120th epoch, then compared with the CPU's side of the sun test. Set parity adds the terrain near test.

#include "CullCounters.h"
#include "CullHistory.h"
#include "DrawsState.h"
#include "DrawsView.h"
#include "Features/DrawcallLimitFix/Core/Observe/DrawEvents.h"
#include "Features/DrawcallLimitFix/Core/Extensions/ObjectContributors.h"
#include "Features/DrawcallLimitFix/Core/Gpu/FrameValues.h"
#include "Utils/Zones.h"
#include "Features/DrawcallLimitFix/Core/Scene/FrameView/FrameView.h"
#include "Features/DrawcallLimitFix/Features/Fades/FadeScene.h"
#include "Observers.h"
#include "RenderGraph/Fatal.h"
#include "Snapshot/CopyGroup.h"
#include "State.h"

#include <OpenRenderGraph/Host/HostAccess.h>
#include <Render/RenderGraph/RenderGraphExtension.h>

namespace DCLF::Diagnostics
{
	namespace
	{
		/**
		 * @brief The CPU's side of a sample, a copy group member (the collecting group's, or the next update's). It tests the bounds of the
		 * rows the GPU read. The render thread reads the results once `done` is set.
		 */
		struct CpuSide
		{
			decltype(KeptView<Draws::DrawInput>::elements) resident;  // immutable
			std::vector<Draws::DrawInput> inputs;                           // its input list, copied
			org::async::KeptElements<BindlessPlacement> rows;               // the frame's, as the GPU has them
			std::vector<Draws::GpuCascade> cascades;
			bool sunOn = false, terrain = false;
			float margin = 0.0f;
			std::array<float, 4> terrainNear{};
			std::uint32_t sunTested = 0, sunMissed = 0, sunBorderMissed = 0, sunBorderMet = 0, terrainTested = 0, terrainNearCount = 0;
			std::atomic<bool> done{ false };

			void Run()
			{
				DCLF_ZONE("CS.DCLF.CullCounters.CpuSide");
				const RE::NiPoint3 eye{ terrainNear[0], terrainNear[1], terrainNear[2] };
				const auto test = [&](const Draws::DrawInput& a_input) {
					// The sun test covers the main list's colour inputs, checked first as BuildDrawsCS does.
					const bool sun = sunOn && (a_input.view.mask & Draws::kColourViewBits) && (a_input.flags & kObjectSunTest);
					// Terrain Blending's near test over terrain group 1 depth inputs, with the latch's eye and distance.
					const bool nearTest = terrain && (a_input.view.mask & Draws::kDepthViewBits) && ObjectTerrainGroup(a_input.flags) == 1;
					if ((!sun && !nearTest) || a_input.objectIndex >= rows->size())
						return;
					const auto& bound = (*rows)[a_input.objectIndex].bound;
					if (bound[3] < 0.0f)
						return;  // its ticket hides it, so the shader drops it first
					if (sun) {
						++sunTested;
						bool met = false, surely = false, border = false;
						for (const auto& cascade : cascades) {
							double slack = 0.0;
							const auto side = Draws::SunCascadeSide(cascade, bound, bound[3] + margin, slack);
							met |= slack >= 0.0;
							surely |= side == Draws::CascadeSide::In;
							border |= side == Draws::CascadeSide::Border;
						}
						sunMissed += met ? 0 : 1;
						if (border && !surely)
							++(met ? sunBorderMet : sunBorderMissed);
					}
					if (nearTest) {
						++terrainTested;
						terrainNearCount += RE::NiPoint3{ bound[0], bound[1], bound[2] }.GetDistance(eye) - bound[3] <= terrainNear[3] ? 1 : 0;
					}
				};
				if (resident)
					for (const auto& input : *resident)
						test(input);
				for (const auto& input : inputs)
					test(input);
				rows = {};
				resident.reset();
				inputs = {};
				done.store(true, std::memory_order_release);
			}
		};

		/** @brief A colour sample, armed after its epoch and read at its slot's next colour commit. */
		struct ColourSample
		{
			std::weak_ptr<Draws::CounterReadback> on;  // a graph build makes another
			std::shared_ptr<CpuSide> cpu;
			bool terrainCpu = false;
			bool read = false;
			std::array<std::uint32_t, Draws::kCountWords> words{};
		};

		/** @brief Render thread. Never destroyed, so nothing is released at exit. */
		struct CullCounterState
		{
			// The colour commit's readback range and culling stamp, for the epoch's arm after it.
			std::uint32_t colourSlot = 0, colourStamp = 0;
			bool colourNoted = false;
			std::optional<ColourSample> sample;
			std::uint32_t epochs = 0;
			// The cull history's row for each range's last execution, read at the range's next colour commit.
			std::weak_ptr<Draws::CounterReadback> historyOn;
			std::vector<std::optional<CullHistory::CounterRow>> historyPending;
		};
		CullCounterState& State()
		{
			static auto* state = new CullCounterState();
			return *state;
		}
	}

	namespace
	{
		/** @brief Hands the range's last execution to the cull history, and holds this one's row until the range comes round again. */
		void NoteHistory(CullCounterState& a_counters, const std::shared_ptr<Draws::CounterReadback>& a_readback, const Draws::BuildDrawsLatch& a_latch)
		{
			bool rebuilt = false;
			if (a_counters.historyOn.lock() != a_readback) {
				// A graph build made another readback, so the executions still pending are lost.
				rebuilt = !a_counters.historyOn.expired() || !a_counters.historyPending.empty();
				a_counters.historyPending.clear();
				a_counters.historyOn = a_readback;
			}
			const std::uint32_t range = a_counters.colourSlot;
			if (!a_readback || range == org::RunReadback::kNoRegion)
				return;
			auto& pending = a_counters.historyPending;
			if (range >= pending.size())
				pending.resize(range + 1);
			if (auto& last = pending[range]) {
				last->read = a_readback->Read(range, 0, last->stamp, [&](const std::uint32_t* a_words) { std::copy_n(a_words, Draws::kCountWords, last->words.begin()); });
				CullHistory::NoteCounters(*last);
			}
			auto& row = pending[range].emplace();
			row.renderFrame = globals::state ? globals::state->frameCountAtomic.load(std::memory_order_relaxed) : 0;
			row.sceneStep = Scene::FrameView::Get().SceneStep();
			row.stamp = a_latch.visibilityStamp;
			row.inputs = a_latch.drawCount;
			row.rebuilt = rebuilt;
		}
	}

	void AppendCullCounterPass(const MainGraphPasses& a_passes)
	{
		const auto& resources = a_passes.resources;
		if (a_passes.point != MainGraphPasses::kAfterColour || !resources->count)
			return;
		// The colour shape's culling latch is at its slot region's start.
		auto pass = Draws::MakeCounterReadbackPass(Draws::CullCounterView::kColour, { resources->count }, [](const org::PassPrepareContext& a_preparation) {
			Draws::CounterSource out;
			if (const auto frame = Draws::CurrentFrame(a_preparation, RenderGraphRuntime::Segment::MainOpaque); frame && frame->latch) {
				out.latch = frame->latch;
				out.copies.push_back({ 0, 0 });
			}
			return out;
		});
		// Graphics queue, after the draws it counts. On the copy queue its wait would split DXVK's command list.
		a_passes.out.push_back(org::ExternalPassDesc::Copy("cs.dclf.cull-counters", std::move(pass))
				.PreferQueue(org::QueueKind::Graphics)
				.Epoch(a_passes.epoch));
	}

	void NoteCullLatch(const CullLatchWritten& a_written)
	{
		auto& state = DrawsState::Get();
		if (a_written.depthOnly) {
			std::copy(std::begin(a_written.latch.terrainNear), std::end(a_written.latch.terrainNear), state.terrainNearUpload.begin());
			return;
		}
		state.sunUpload = a_written.latch;
		// Inside the colour commit the lease has retired, so this range's last execution is done and this one is not yet submitted.
		// A sample armed in this range is read now.
		auto& counters = State();
		auto* host = RenderGraphRuntime::Get().Host();
		if (!host)
			return;
		const auto readback = Draws::CullCounterReadback(Draws::CullCounterView::kColour);
		counters.colourSlot = readback ? readback->RangeOf(org::host::CurrentRun(*host)) : org::RunReadback::kNoRegion;
		counters.colourStamp = a_written.latch.visibilityStamp;
		counters.colourNoted = true;
		NoteHistory(counters, readback, a_written.latch);
		auto& sample = counters.sample;
		if (!readback || !readback->armed.armed || readback->armed.range != counters.colourSlot || !sample || sample->read || sample->on.lock() != readback)
			return;
		auto& armed = readback->armed;
		armed.armed = false;
		sample->read = readback->Read(armed.range, armed.source, armed.stamp, [&](const std::uint32_t* a_words) { std::copy_n(a_words, Draws::kCountWords, sample->words.begin()); });
		++(sample->read ? readback->harvested : readback->missed);
		if (!sample->read)
			sample.reset();
	}

	void ReadCullCounters(const MainEpochDone& a_epoch)
	{
		if (a_epoch.depthOnly)
			return;
		auto& a_stats = a_epoch.stats;
		const MainPayload& a_payload = a_epoch.payload;
		const auto& impl = DrawsView::Get();
		auto& counters = State();
		const bool noted = std::exchange(counters.colourNoted, false);
		const auto readback = Draws::CullCounterReadback(Draws::CullCounterView::kColour);
		if (auto& sample = counters.sample) {
			if (!sample->read) {
				// Waits for its slot's next colour commit. Dropped when a graph build replaced its readback.
				if (!readback || sample->on.lock() != readback || !readback->armed.armed)
					sample.reset();
				return;
			}
			if (!sample->cpu->done.load(std::memory_order_acquire))
				return;
			{
				const auto& words = sample->words;
				const auto& cpu = *sample->cpu;
				a_stats.cullDrawn = words[0];
				a_stats.cullRejected = words[1];
				a_stats.cullTested = words[2];
				a_stats.cullOccluded = words[6];
				a_stats.hzbNear = words[7];
				a_stats.hzbFar = words[8];
				a_stats.hzbSampled = words[9];
				if (words[10]) {
					a_stats.hzbSample.valid = true;
					std::memcpy(&a_stats.hzbSample.farthest, &words[11], sizeof(float));
					std::memcpy(&a_stats.hzbSample.nearestZ, &words[12], sizeof(float));
					a_stats.hzbSample.uvMin[0] = (words[13] & 0xFFFF) / 65535.0f;
					a_stats.hzbSample.uvMin[1] = (words[13] >> 16) / 65535.0f;
					a_stats.hzbSample.uvMax[0] = (words[14] & 0xFFFF) / 65535.0f;
					a_stats.hzbSample.uvMax[1] = (words[14] >> 16) / 65535.0f;
					a_stats.hzbSample.mip = words[15];
				} else {
					a_stats.hzbSample.valid = false;
				}
				a_stats.cullDrawnPhaseTwo = words[17];
				a_stats.cullRescuedByPhaseTwo = words[18];
				a_stats.cullRetests = words[kCountRetestsWord];
				a_stats.decalsCulled = words[kCountDecalsCulledWord];
				a_stats.decalsTested = words[kCountDecalsTestedWord];
				a_stats.sunTested = words[kCountSunTestedWord];
				a_stats.sunMissed = words[kCountSunMissedWord];
				a_stats.fadeTested = words[kCountFadeTestedWord];
				a_stats.fadeHidden = words[kCountFadeHiddenWord];
				if (impl.scene) {
					if (const auto* fades = Features::Fades::SceneOf(*impl.scene))
						a_stats.fadeRoots = fades->fadeRootCount;
				}
				a_stats.sunCpuTested = cpu.sunTested;
				a_stats.sunCpuMissed = cpu.sunMissed;
				a_stats.sunBorderMissed = cpu.sunBorderMissed;
				a_stats.sunBorderMet = cpu.sunBorderMet;
				a_stats.terrainNearTested = words[kCountTerrainNearTestedWord];
				a_stats.terrainNear = words[kCountTerrainNearWord];
				a_stats.terrainCpu = sample->terrainCpu;
				a_stats.terrainCpuTested = cpu.terrainTested;
				a_stats.terrainCpuNear = cpu.terrainNearCount;
				a_stats.forwardDrawn = words[kCountForwardWord];
				a_stats.forwardTested = words[kCountForwardTestedWord];
				a_stats.forwardInView = words[kCountForwardInViewWord];
				a_stats.forwardOccluded = words[kCountForwardOccludedWord];
				a_stats.refractionDrawn = words[kCountRefractionWord];
				a_stats.refractionTested = words[kCountRefractionTestedWord];
				a_stats.refractionInView = words[kCountRefractionInViewWord];
				a_stats.refractionOccluded = words[kCountRefractionOccludedWord];
				a_stats.classUnplanned = words[kCountClassUnplannedWord];
				a_stats.classOverflow = words[kCountClassOverflowWord];
				a_stats.deferredTested = words[kCountDeferredTestedWord];
				a_stats.deferredInView = words[kCountDeferredInViewWord];
				a_stats.deferredOccluded = words[kCountDeferredOccludedWord];
				a_stats.deferredDropped = words[kCountDeferredDroppedWord];
			}
			sample.reset();
			return;
		}
		if ((counters.epochs++ % 120) != 0 || !readback || !noted || counters.colourSlot == org::RunReadback::kNoRegion)
			return;
		const auto rows = FrameValues::Get().SharedRowsIfDone();
		if (!rows)
			return;
		// Armed on this execution's range and stamp.
		readback->armed = { true, counters.colourSlot, 0, counters.colourStamp, 0, 0, {} };
		auto& sample = counters.sample.emplace();
		sample.on = readback;
		const auto& terrainNearUpload = DrawsState::Get().terrainNearUpload;
		sample.terrainCpu = Diagnostics::Observe().parity && terrainNearUpload[3] > 0.0f;
		// The CPU side, off the render thread, in the collecting copy group or the next one.
		auto cpu = std::make_shared<CpuSide>();
		cpu->resident = a_payload.resident.elements;
		cpu->inputs = a_payload.body->inputList;
		cpu->rows = rows;
		cpu->cascades = impl.sunCascades;
		cpu->margin = DrawsState::Get().sunUpload.cullEye[3];
		cpu->sunOn = (DrawsState::Get().sunUpload.sunState & kSunTestOn) != 0;
		cpu->terrain = sample.terrainCpu;
		cpu->terrainNear = terrainNearUpload;
		sample.cpu = cpu;
		Snapshot::CopyGroup::Submit("DCLF cull counters", [cpu = std::move(cpu)] { cpu->Run(); });
	}
}
