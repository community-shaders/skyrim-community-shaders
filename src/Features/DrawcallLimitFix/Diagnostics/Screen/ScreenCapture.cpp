#include "Features/DrawcallLimitFix/Diagnostics/Screen/ScreenCapture.h"

#include "Features/DrawcallLimitFix/Diagnostics/Screen/ScreenRecording.h"
#include "Globals.h"
#include "RenderGraph/Native/Native.h"
#include "RenderGraph/Frame/Recipe.h"
#include "RenderGraph/Frame/Transients.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "Snapshot/FrameCamera.h"
#include "State.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <Render/LatchBlock.h>
#include <Render/RenderGraph/ScheduleTrace.h>

#include <algorithm>
#include <chrono>
#include <set>
#include <tuple>

namespace DCLF::Screen
{
	namespace
	{
		namespace Recipes = ::RenderGraph::Frame::Recipes;
		namespace Taps = ::RenderGraph::ScreenTaps;
		namespace Sizes = ::RenderGraph::PassSizes;

		// Enough frames for every frame slot and both of the engine's alternating targets.
		constexpr std::uint32_t kWatchedPresents = 8;
		constexpr std::size_t kMaxBlockBytes = 64 * 1024;
		// The surface set's: the lit colour, the G-buffer's normals (Deferred.h, NORMALROUGHNESS) and the ambient occlusion.
		constexpr std::array<std::string_view, 3> kSurface{ "Engine::kMAIN", "Engine::kRAWINDIRECT_DOWNSCALED", "SSGI::AO" };

		enum class Step : std::uint8_t
		{
			Sizes,
			Before,
			Used,
			Detail,
			Surface,
			Done,
		};

		// Render thread.
		std::shared_ptr<Recording> recording;
		Step step = Step::Done;
		std::chrono::steady_clock::time_point started;

		std::uint64_t FrameNow() { return globals::state ? globals::state->frameCountAtomic.load(std::memory_order_relaxed) : 0; }

		void ReadPasses(Recording& a_r)
		{
			for (const auto& stage : Recipes::StageTraces()) {
				if (stage.stage == Recipes::StageId::Ui)
					a_r.uiEpoch = stage.epoch;
				if (!stage.trace)
					continue;
				const bool ran = RenderGraphRuntime::Get().SubmittedSince(stage.epoch, a_r.firstFrame);
				std::vector<const org::ScheduleTrace::Pass*> ordered;
				for (const auto& pass : stage.trace->passes)
					ordered.push_back(&pass);
				std::ranges::stable_sort(ordered, [](const auto* a_left, const auto* a_right) { return std::tie(a_left->batch, a_left->position) < std::tie(a_right->batch, a_right->position); });
				for (const auto* pass : ordered) {
					FramePass entry{ .name = pass->name, .stage = Recipes::StageName(stage.stage), .epoch = stage.epoch, .cs = stage.owner == Recipes::Owner::Cs, .stageRan = ran };
					for (const auto& access : pass->accesses) {
						if (access.resource >= stage.trace->resources.size())
							continue;
						const auto& resource = stage.trace->resources[access.resource];
						if (!resource.hasLayout)
							continue;
						auto& list = access.write ? entry.writes : entry.reads;
						if (std::ranges::find(list, resource.name) == list.end())
							list.push_back(resource.name);
						a_r.textures[resource.name].acrossFrames |= resource.acrossFrames;
					}
					a_r.passes.push_back(std::move(entry));
				}
			}
		}

		void ReadBlocks(Recording& a_r)
		{
			const auto read = [&](bool a_all) {
				org::LatchBlock::VisitStableRuns([&](const org::LatchBlock& a_block, std::uint32_t, std::span<const std::byte> a_bytes) {
					const auto bytes = a_bytes.first(std::min(a_bytes.size(), kMaxBlockBytes));
					a_r.blocks[a_block.Name()].emplace_back(bytes.begin(), bytes.end());
				},
					a_all);
			};
			// The stages gather a frame's values in plain memory first. Without that, the GPU-visible copies are read.
			read(false);
			if (a_r.blocks.empty())
				read(true);
		}

		const Taps::Shape* Readable(const Recording& a_r, const std::string& a_name)
		{
			const auto found = a_r.textures.find(a_name);
			if (found == a_r.textures.end() || !found->second.known || !found->second.shape.unreadable.empty() || !IsScreenSized(a_r, found->second.shape))
				return nullptr;
			return &found->second.shape;
		}

		/** @brief What still holds its contents at the frame's end, all read there: only the UI stage is built again. */
		std::vector<Taps::Want> BeforeWants(const Recording& a_r)
		{
			Taps::Want want{ .epoch = a_r.uiEpoch, .pass = std::string(Taps::kEnd) };
			for (const auto& [name, texture] : a_r.textures)
				if (Readable(a_r, name) && texture.acrossFrames && !GraphResources::IsTransientName(name) && !::RenderGraph::Frame::Transients::FrameTransientOf(name))
					want.textures.push_back(name);
			if (want.textures.empty())
				return {};
			return { std::move(want) };
		}

		/**
		* @brief Every texture after its last write in the frame, and what the deferred composite reads and lights right before it and lit
		* right after. a_only: just these textures. a_region: the part of each texture taken.
		*/
		std::vector<Taps::Want> UsedWants(const Recording& a_r, const std::set<std::string>* a_only = nullptr, Taps::Region a_region = {})
		{
			const auto wanted = [&](const std::string& a_name) { return Readable(a_r, a_name) && (!a_only || a_only->contains(a_name)); };
			std::map<std::tuple<std::uint32_t, std::string, bool>, std::set<std::string>> wants;
			std::map<std::string, std::size_t> lastWrite;
			const auto working = PassesWithWork(a_r);
			for (std::size_t i = 0; i < a_r.passes.size(); ++i) {
				const auto& pass = a_r.passes[i];
				if (pass.epoch == a_r.uiEpoch || !pass.stageRan || !working.contains(pass.name))
					continue;
				for (const auto& name : pass.writes)
					lastWrite[name] = i;
				if (pass.cs && pass.name == kComposite) {
					for (const auto* list : { &pass.reads, &pass.writes })
						for (const auto& name : *list)
							if (wanted(name))
								wants[{ pass.epoch, pass.name, true }].insert(name);
					for (const auto& name : pass.writes)
						if (wanted(name))
							wants[{ pass.epoch, pass.name, false }].insert(name);
				}
			}
			for (const auto& [name, index] : lastWrite) {
				if (!wanted(name))
					continue;
				const auto& writer = a_r.passes[index];
				if (writer.cs) {
					wants[{ writer.epoch, writer.name, false }].insert(name);
					continue;
				}
				// Drawcall Limit Fix's own graphs take no taps: the first CS pass that reads it shows it.
				for (std::size_t i = index + 1; i < a_r.passes.size(); ++i) {
					const auto& reader = a_r.passes[i];
					if (reader.cs && reader.stageRan && reader.epoch != a_r.uiEpoch && std::ranges::find(reader.reads, name) != reader.reads.end()) {
						wants[{ reader.epoch, reader.name, true }].insert(name);
						break;
					}
				}
			}
			std::vector<Taps::Want> out;
			for (auto& [key, names] : wants)
				out.push_back({ .epoch = std::get<0>(key), .pass = std::get<1>(key), .before = std::get<2>(key), .textures = { names.begin(), names.end() }, .region = a_region });
			return out;
		}

		/**
		* @brief What the deferred composite reads and writes, and what the passes that wrote those read, two writers back. A shading
		* pattern starts in one of them: the shadow mask, its screen-space shadows and depth, the ambient occlusion, the normals.
		*/
		std::set<std::string> CompositeFeeds(const Recording& a_r)
		{
			const auto working = PassesWithWork(a_r);
			const auto ran = [&](const FramePass& a_pass) { return a_pass.epoch != a_r.uiEpoch && a_pass.stageRan && working.contains(a_pass.name); };
			const auto composite = std::ranges::find_if(a_r.passes, [&](const FramePass& a_pass) { return a_pass.cs && a_pass.name == kComposite && ran(a_pass); });
			if (composite == a_r.passes.end())
				return {};
			std::set<std::string> feeds(composite->reads.begin(), composite->reads.end());
			feeds.insert(composite->writes.begin(), composite->writes.end());
			std::set<std::string> frontier(composite->reads.begin(), composite->reads.end());
			for (int level = 0; level < 2; ++level) {
				std::set<std::string> next;
				for (const auto& name : frontier)
					// The texture's last writer ahead of the composite.
					for (auto pass = std::make_reverse_iterator(composite); pass != a_r.passes.rend(); ++pass)
						if (ran(*pass) && std::ranges::find(pass->writes, name) != pass->writes.end()) {
							for (const auto& read : pass->reads)
								if (feeds.insert(read).second)
									next.insert(read);
							break;
						}
				frontier = std::move(next);
			}
			return feeds;
		}

		/** @brief A grid's worth of display pixels at the middle of the screen, as shares of a screen-sized texture. */
		Taps::Region MiddleCrop(const Recording& a_r)
		{
			const auto display = a_r.history.display;
			if (!display)
				return {};
			const float width = std::min(1.0f, float(Taps::kWidth) / float(display.width)), height = std::min(1.0f, float(Taps::kHeight) / float(display.height));
			return { .left = 0.5f - width * 0.5f, .top = 0.5f - height * 0.5f, .width = width, .height = height };
		}

		/** @brief What tells a pattern in a surface's normals from one in its light or its ambient occlusion, right before the composite. */
		std::vector<Taps::Want> SurfaceWants(const Recording& a_r)
		{
			const auto composite = std::ranges::find_if(a_r.passes, [&](const FramePass& a_pass) { return a_pass.cs && a_pass.stageRan && a_pass.name == kComposite; });
			if (composite == a_r.passes.end())
				return {};
			Taps::Want want{ .epoch = composite->epoch, .pass = composite->name, .before = true, .everyTexel = true };
			for (const auto name : kSurface)
				if (Readable(a_r, std::string(name)))
					want.textures.emplace_back(name);
			if (want.textures.empty())
				return {};
			return { std::move(want) };
		}

		/** @brief Keeps the frame's camera. */
		void NoteCamera(Recording& a_r)
		{
			const auto& camera = Snapshot::FrameCamera::Main();
			const auto& eye = camera.GetCameraPosAdjust();
			const auto now = std::chrono::steady_clock::now().time_since_epoch();
			const auto rows = [](const DirectX::SimpleMath::Matrix& a_matrix) {
				std::array<float, 16> out;
				std::memcpy(out.data(), &a_matrix, sizeof(out));
				return out;
			};
			a_r.cameras.push_back({ .frame = FrameNow(),
				.ns = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(now).count()),
				.eye = { eye.x, eye.y, eye.z },
				.view = rows(camera.GetCameraView()),
				.viewProjection = rows(camera.GetCameraViewProj()) });
		}

		/** @brief Starts a set of pictures. False, with the reason kept, when it cannot. */
		bool StartPictures(Recording& a_r, std::vector<Taps::Want> a_wants, const char* a_set)
		{
			if (a_wants.empty()) {
				a_r.left.push_back(fmt::format("{}: no screen texture to read", a_set));
				return false;
			}
			const Taps::Textures textures;
			if (auto refused = Taps::Start(std::move(a_wants), textures); !refused.empty()) {
				a_r.left.push_back(fmt::format("{}: {}", a_set, refused));
				return false;
			}
			return true;
		}

		void Finish(Recording& a_r)
		{
			a_r.milliseconds = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
			step = Step::Done;
			logger::info("[DCLF] capture: the screen buffers took {:.0f} ms over {} presents: {} passes, {} textures, {} + {} + {} + {} pictures", a_r.milliseconds, a_r.presents,
				a_r.passes.size(), a_r.textures.size(), a_r.before.size(), a_r.used.size(), a_r.detail.size(), a_r.surface.size());
		}
	}

	std::string Begin()
	{
		Cancel();
		if (!RenderGraphRuntime::Get().IsActive())
			return "the render graph is not running, so no pass tells its sizes";
		recording = std::make_shared<Recording>();
		recording->mode = ::RenderGraph::Engine::Native::Active() ? "native" : "guest";
		recording->firstFrame = FrameNow();
		started = std::chrono::steady_clock::now();
		step = Step::Sizes;
		Sizes::Watch(true);
		return {};
	}

	bool Poll()
	{
		if (!recording || step == Step::Done)
			return true;
		auto& r = *recording;
		++r.presents;
		switch (step) {
		case Step::Sizes:
			if (r.presents < kWatchedPresents)
				return false;
			{
				r.sizesFrame = FrameNow();
				r.history = ::RenderGraph::Frame::SizeHistory::Take();
				r.notes = Sizes::Take();
				Sizes::Watch(false);
				ReadBlocks(r);
				ReadPasses(r);
				const Taps::Textures textures;
				for (auto& [name, texture] : r.textures)
					if (const auto* shape = textures.Find(name)) {
						texture.shape = *shape;
						texture.known = true;
					}
			}
			step = Step::Before;
			if (StartPictures(r, BeforeWants(r), "before"))
				return false;
			[[fallthrough]];
		case Step::Before:
			if (!Taps::Poll())
				return false;
			r.before = Taps::Take(r.left);
			step = Step::Used;
			if (StartPictures(r, UsedWants(r), "used"))
				return false;
			[[fallthrough]];
		case Step::Used:
			if (!Taps::Poll())
				return false;
			r.used = Taps::Take(r.left);
			step = Step::Detail;
			{
				const auto feeds = CompositeFeeds(r);
				if (feeds.empty())
					r.left.push_back("detail: the deferred composite did not run");
				else if (StartPictures(r, UsedWants(r, &feeds, MiddleCrop(r)), "detail"))
					return false;
			}
			[[fallthrough]];
		case Step::Detail:
			// Nothing to take when the set did not start.
			if (!Taps::Poll())
				return false;
			r.detail = Taps::Take(r.left);
			step = Step::Surface;
			if (StartPictures(r, SurfaceWants(r), "surface"))
				return false;
			[[fallthrough]];
		case Step::Surface:
			NoteCamera(r);
			if (!Taps::Poll())
				return false;
			r.surface = Taps::Take(r.left);
			Finish(r);
			break;
		case Step::Done:
			break;
		}
		return true;
	}

	std::shared_ptr<Recording> Take()
	{
		Sizes::Watch(false);
		step = Step::Done;
		return std::exchange(recording, nullptr);
	}

	bool Active() { return recording != nullptr; }

	void Cancel()
	{
		if (!recording)
			return;
		std::vector<std::string> left;
		(void)Taps::Take(left);
		(void)Take();
	}
}
