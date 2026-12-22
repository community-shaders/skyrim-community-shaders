// volk must precede every Vulkan header in this translation unit.
#include <rhi_interop_vulkan.h>

#include "RenderGraph/ScreenTaps.h"

#include "Globals.h"
#include "RenderGraph/BuildManager.h"
#include "RenderGraph/ComputeProgram.h"
#include "RenderGraph/Frame/Recipe.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/ProgramService.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "RenderGraph/ShaderBindings.h"
#include "State.h"

#include <OpenRenderGraph/Host/GpuPoint.h>
#include <OpenRenderGraph/Host/GraphHostClass.h>
#include <OpenRenderGraph/Host/HostAccess.h>
#include <Render/PassBuilders.h>
#include <Render/RenderGraph/RenderGraph.h>
#include <RenderPasses/Base/TypedRenderGraphPass.h>
#include <Resources/Buffers/Buffer.h>
#include <Resources/ExternalTextureResource.h>
#include <Resources/PixelBuffer.h>
#include <Resources/VersionedTexture.h>
#include <rhi_helpers.h>

#include <atomic>
#include <bit>
#include <chrono>
#include <cstring>
#include <magic_enum/magic_enum.hpp>
#include <map>
#include <mutex>
#include <set>

namespace RenderGraph::ScreenTaps
{
	struct Textures::Table
	{
		struct Entry
		{
			FrameAnchors::Texture texture;
			Shape shape;
		};
		std::map<std::string, Entry, std::less<>> entries;
	};

	namespace
	{
		// The stages' builds, then a frame that runs them. A stage the frames do not reach (under water) is given up on.
		constexpr std::chrono::milliseconds kBuildPatience{ 4000 }, kFramePatience{ 500 }, kSettled{ 1500 };
		// In guest mode a list is recorded in DXVK's stream, ahead of its submission. A few presents later it was submitted.
		constexpr std::uint32_t kPresentsToSubmit = 4;

		// SCREEN_TAP_RESOURCES's order.
		struct TapBlock
		{
			ShaderBindings::Handle source, texels;
			std::uint32_t firstWord = 0, width = kWidth, height = kHeight;
			// Floats, as the shader reads them.
			std::uint32_t left = 0, top = 0, regionWidth = std::bit_cast<std::uint32_t>(1.0f), regionHeight = std::bit_cast<std::uint32_t>(1.0f);
		};

		struct Item
		{
			std::string name;
			FrameAnchors::Texture texture;
			Shape shape;
			std::uint32_t width = kWidth, height = kHeight;  // the picture's
			std::uint32_t firstWord = 0;                     // in the tap's buffers

			std::uint32_t Words() const { return width * height * 2; }
		};

		/**
		* @brief One tap of one build: the tap pass writes texels, the copy pass copies them to host, and the render thread reads host
		* once the GPU is done. D3D12 allows no unordered access to a readback buffer, so the shader cannot write host itself.
		*/
		struct Tap
		{
			std::size_t want = 0;
			Region region;
			std::vector<Item> items;
			std::uint32_t words = 0;  // all the items'
			std::shared_ptr<org::Buffer> texels, host;
			std::shared_ptr<const ComputeProgram> program;
			std::atomic<bool> reached{ false };          // a frame asked its pass, so its build runs
			std::atomic<std::uint64_t> dispatched{ 0 };  // the frame the tap wrote texels in, plus one
			std::atomic<bool> copied{ false };           // the copy to host is recorded
		};

		struct Plan
		{
			std::vector<Want> wants;
			std::map<std::string, Textures::Table::Entry, std::less<>> textures;
			RenderGraph::Programs::Fixed<ComputeProgram> program;
			std::set<std::uint32_t> epochs;
			std::atomic<bool> armed{ false };
			std::atomic<bool> dropped{ false };  // a tap could not be built; the stages run without taps

			std::mutex mutex;
			std::vector<std::shared_ptr<Tap>> taps;  // every build's
			std::string droppedWhy;                  // under mutex

			// Render thread.
			enum class Phase : std::uint8_t
			{
				Compiling,
				Building,
				Copying,
				Submitting,
				Waiting,
				Done,
			};
			Phase phase = Phase::Compiling;
			std::chrono::steady_clock::time_point deadline;
			std::uint32_t presents = 0;
			std::size_t reached = 0;
			std::chrono::steady_clock::time_point reachedAt;
			org::GpuPoint point;
		};

		std::mutex planMutex;
		std::shared_ptr<Plan> current;

		std::shared_ptr<Plan> CurrentPlan()
		{
			const std::lock_guard lock(planMutex);
			return current;
		}

		std::uint64_t FrameNow() { return globals::state ? globals::state->frameCountAtomic.load(std::memory_order_relaxed) : 0; }

		struct TapBindings
		{
			std::vector<org::DeclaredViewToken> sources;
			org::DeclaredViewToken texels;
		};

		struct TapFrame
		{
			std::shared_ptr<Plan> plan;
			std::shared_ptr<Tap> tap;
		};

		/** @brief Recorded at execution, in the one frame the plan armed. Every other run skips it. */
		class TapPass final : public org::TypedRenderGraphPass<TapPass, TapFrame, TapBindings>
		{
		public:
			TapPass(std::shared_ptr<Plan> a_plan, std::shared_ptr<Tap> a_tap) :
				plan(std::move(a_plan)), tap(std::move(a_tap)) {}

			TapBindings Declare(org::PassBuilder& a_builder)
			{
				a_builder.PreferQueue(org::QueueKind::Graphics);
				TapBindings bindings;
				for (const auto& item : tap->items)
					bindings.sources.push_back(a_builder.ShaderResource(item.texture).View());
				bindings.texels = a_builder.UnorderedAccess(tap->texels).View();
				return bindings;
			}

			void Revision(std::vector<std::uint64_t>&) const {}

			TapFrame Prepare(const TapBindings&, const org::PassPrepareContext&) const { return { plan, tap }; }

			// A late recording worker may record it: Record reads the tap's program and atomics, and the frame counter.
			static constexpr bool kRecordOnWorker = true;

			static bool SkipsAtExecution(const TapBindings&, const TapFrame& a_frame, const org::PassRecordContext&)
			{
				a_frame.tap->reached.store(true, std::memory_order_relaxed);
				return !a_frame.plan->armed.load(std::memory_order_acquire) || a_frame.tap->dispatched.load(std::memory_order_relaxed) != 0;
			}

			static void Record(const TapBindings& a_bindings, const TapFrame& a_frame, org::PassRecordContext& a_recording)
			{
				const auto& tap = *a_frame.tap;
				a_recording.Retain(a_frame.tap);
				for (std::size_t i = 0; i < a_bindings.sources.size(); ++i) {
					const auto& item = tap.items[i];
					TapBlock block{};
					block.source = a_recording.Index(a_bindings.sources[i]);
					block.texels = a_recording.Index(a_bindings.texels);
					block.firstWord = item.firstWord;
					block.width = item.width;
					block.height = item.height;
					block.left = std::bit_cast<std::uint32_t>(tap.region.left);
					block.top = std::bit_cast<std::uint32_t>(tap.region.top);
					block.regionWidth = std::bit_cast<std::uint32_t>(tap.region.width);
					block.regionHeight = std::bit_cast<std::uint32_t>(tap.region.height);
					tap.program->Dispatch(a_recording, ShaderBindings::Data(block), (item.width + 7) / 8, (item.height + 7) / 8, 1);
				}
				a_frame.tap->dispatched.store(FrameNow() + 1, std::memory_order_release);
			}

		private:
			std::shared_ptr<Plan> plan;
			std::shared_ptr<Tap> tap;
		};

		struct CopyBindings
		{
			org::ResourceBindingToken texels;
		};

		/**
		* @brief Copies a tap's texels to its host buffer, once, after the tap wrote them. The skip is asked before the list is begun,
		* possibly before the tap's Record in the same run, so the copy may come a frame later. texels keeps its contents until then.
		*/
		class TapCopyPass final : public org::TypedRenderGraphPass<TapCopyPass, TapFrame, CopyBindings>
		{
		public:
			TapCopyPass(std::shared_ptr<Plan> a_plan, std::shared_ptr<Tap> a_tap) :
				plan(std::move(a_plan)), tap(std::move(a_tap)) {}

			CopyBindings Declare(org::PassBuilder& a_builder)
			{
				a_builder.PreferQueue(org::QueueKind::Graphics);
				CopyBindings bindings{};
				bindings.texels = a_builder.CopySource(tap->texels);
				a_builder.CopyDestination(tap->host);
				return bindings;
			}

			void Revision(std::vector<std::uint64_t>&) const {}

			TapFrame Prepare(const CopyBindings&, const org::PassPrepareContext&) const { return { plan, tap }; }

			// A late recording worker may record it: Record reads only the tap.
			static constexpr bool kRecordOnWorker = true;

			static bool SkipsAtExecution(const CopyBindings&, const TapFrame& a_frame, const org::PassRecordContext&)
			{
				return !a_frame.plan->armed.load(std::memory_order_acquire) || a_frame.tap->dispatched.load(std::memory_order_acquire) == 0 ||
				       a_frame.tap->copied.load(std::memory_order_relaxed);
			}

			static void Record(const CopyBindings& a_bindings, const TapFrame& a_frame, org::PassRecordContext& a_recording)
			{
				const auto& tap = *a_frame.tap;
				a_recording.Retain(a_frame.tap);
				a_recording.Commands().CopyBufferRegion(tap.host->GetAPIResource().GetHandle(), 0, a_recording.Resolve(a_bindings.texels).GetHandle(), 0,
					std::uint64_t(tap.words) * sizeof(std::uint32_t));
				a_frame.tap->copied.store(true, std::memory_order_release);
			}

		private:
			std::shared_ptr<Plan> plan;
			std::shared_ptr<Tap> tap;
		};

		const org::TextureDescription* DescriptionOf(const org::Resource* a_resource)
		{
			if (const auto* made = dynamic_cast<const org::PixelBuffer*>(a_resource))
				return &made->GetDescription();
			if (const auto* image = dynamic_cast<const org::ExternalTextureResource*>(a_resource))
				return &image->GetDescription();
			return nullptr;
		}

		std::string FormatName(rhi::Format a_format) { return std::string(magic_enum::enum_name(a_format)); }

		bool IsInteger(rhi::Format a_format)
		{
			const auto name = FormatName(a_format);
			// A depth format's UInt is its stencil's.
			return !name.starts_with('D') && (name.ends_with("_UInt") || name.ends_with("_SInt"));
		}

		Shape ShapeOf(const org::Resource* a_resource)
		{
			Shape shape;
			const auto* description = DescriptionOf(a_resource);
			if (!description) {
				shape.unreadable = "not a texture the graph describes";
				return shape;
			}
			if (!description->imageDimensions.empty()) {
				shape.width = static_cast<std::uint32_t>(description->imageDimensions.front().width);
				shape.height = static_cast<std::uint32_t>(description->imageDimensions.front().height);
			}
			shape.format = FormatName(description->format);
			const auto* views = dynamic_cast<const org::GloballyIndexedResource*>(a_resource);
			const auto read = description->srvFormat != rhi::Format::Unknown ? description->srvFormat : description->format;
			if (description->isCubemap || description->isArray || description->arraySize > 1 || description->depth > 1)
				shape.unreadable = "an array, cube or volume";
			else if (description->sampleCount > 1)
				shape.unreadable = "multisampled";
			else if (!views || !views->HasSRV())
				shape.unreadable = "no shader can read it";
			else if (IsInteger(read))
				shape.unreadable = "an integer format";
			return shape;
		}
	}

	Textures::Textures() :
		table(std::make_unique<Table>())
	{
		auto* host = RenderGraphRuntime::Get().Host();
		if (!host)
			return;
		const auto add = [&](const std::string& a_name, FrameAnchors::Texture a_texture, const org::Resource* a_resource) {
			if (!a_name.empty() && a_resource && !table->entries.contains(a_name))
				table->entries.emplace(a_name, Table::Entry{ std::move(a_texture), ShapeOf(a_resource) });
		};
		for (std::size_t i = 0; i < host->GraphCount(); ++i) {
			auto* graph = host->GraphAt(i);
			if (!graph)
				continue;
			for (const auto& [id, resolver] : graph->_resolverMap)
				if (auto slot = std::dynamic_pointer_cast<org::VersionedTexture>(resolver))
					if (const auto resource = slot->CurrentResource())
						add(resource->GetName(), FrameAnchors::Texture(id.ToString(), slot), resource.get());
		}
		// Textures registered as themselves, under the name the schedules give them.
		for (const auto& stage : Frame::Recipes::StageTraces()) {
			auto* graph = host->Graph(stage.epoch);
			if (!graph || !stage.trace)
				continue;
			for (const auto& resource : stage.trace->resources)
				if (resource.hasLayout && !table->entries.contains(resource.name))
					if (const auto registered = graph->RegisteredResource(org::ResourceIdentifier(resource.name)))
						add(resource.name, FrameAnchors::Texture(registered), registered.get());
		}
	}

	Textures::~Textures() = default;

	const Shape* Textures::Find(const std::string& a_name) const
	{
		const auto found = table->entries.find(a_name);
		return found == table->entries.end() ? nullptr : &found->second.shape;
	}

	std::string Start(std::vector<Want> a_wants, const Textures& a_textures)
	{
		if (!RenderGraph::Programs::Available())
			return "the render graph is not running";
		auto plan = std::make_shared<Plan>();
		plan->wants = std::move(a_wants);
		for (const auto& want : plan->wants) {
			plan->epochs.insert(want.epoch);
			for (const auto& name : want.textures)
				if (const auto found = a_textures.table->entries.find(name); found != a_textures.table->entries.end() && found->second.shape.unreadable.empty())
					plan->textures.insert(*found);
		}
		if (plan->textures.empty())
			return "no texture a tap can read";
		static const auto program = RenderGraph::Programs::Queue("Capture",
			ComputeProgram::Desc{ .source = "Capture/ScreenTap.cs.hlsl", .constantWords = ShaderBindings::Words<TapBlock>() });
		plan->program = program;
		plan->deadline = std::chrono::steady_clock::now() + kBuildPatience;
		const std::lock_guard lock(planMutex);
		current = std::move(plan);
		return {};
	}

	bool Poll()
	{
		const auto plan = CurrentPlan();
		if (!plan)
			return true;
		using Phase = Plan::Phase;
		if (plan->dropped.load(std::memory_order_acquire)) {
			plan->armed.store(false, std::memory_order_release);
			plan->phase = Phase::Done;
			return true;
		}
		const auto now = std::chrono::steady_clock::now();
		const auto taps = [&] {
			const std::lock_guard lock(plan->mutex);
			return plan->taps;
		};
		switch (plan->phase) {
		case Phase::Compiling:
			if (plan->program.Ready()) {
				RenderGraph::Builds::Ask({ .epochs = { plan->epochs.begin(), plan->epochs.end() } }, "a diagnostic capture takes pictures of its screen buffers");
				plan->deadline = now + kBuildPatience;
				plan->phase = Phase::Building;
			} else if (now > plan->deadline)
				plan->phase = Phase::Done;
			return plan->phase == Phase::Done;
		case Phase::Building:
			{
				std::set<std::size_t> reached;
				for (const auto& tap : taps())
					if (tap->reached.load(std::memory_order_relaxed))
						reached.insert(tap->want);
				if (reached.size() > plan->reached) {
					plan->reached = reached.size();
					plan->reachedAt = now;
				}
				// Some passes may not run now. The builds attach within a few frames of each other.
				const bool settled = plan->reached && now - plan->reachedAt > kSettled;
				if (reached.size() < plan->wants.size() && !settled && now <= plan->deadline)
					return false;
				if (reached.empty()) {
					plan->phase = Phase::Done;
					return true;
				}
				// Between two frames on this thread, so one frame holds every stage's copies.
				plan->armed.store(true, std::memory_order_release);
				plan->deadline = now + kFramePatience;
				plan->phase = Phase::Copying;
				return false;
			}
		case Phase::Copying:
			{
				const auto all = taps();
				const bool done = std::ranges::all_of(all, [](const auto& a_tap) { return !a_tap->reached.load() || a_tap->copied.load(std::memory_order_acquire); });
				if (!done && now <= plan->deadline)
					return false;
				plan->armed.store(false, std::memory_order_release);
				plan->presents = 0;
				plan->phase = Phase::Submitting;
				return false;
			}
		case Phase::Submitting:
			if (++plan->presents < kPresentsToSubmit)
				return false;
			if (auto* host = RenderGraphRuntime::Get().Host())
				plan->point = org::host::SubmittedPoint(*host);
			plan->phase = Phase::Waiting;
			return false;
		case Phase::Waiting:
			if (!plan->point.Reached())
				return false;
			plan->phase = Phase::Done;
			return true;
		case Phase::Done:
			break;
		}
		return true;
	}

	std::vector<Picture> Take(std::vector<std::string>& a_left)
	{
		std::shared_ptr<Plan> plan;
		{
			const std::lock_guard lock(planMutex);
			plan = std::exchange(current, nullptr);
		}
		std::vector<Picture> pictures;
		if (!plan)
			return pictures;
		plan->armed.store(false, std::memory_order_release);
		// The builds without the taps free their buffers.
		if (plan->phase != Plan::Phase::Compiling)
			RenderGraph::Builds::Ask({ .epochs = { plan->epochs.begin(), plan->epochs.end() } }, "a diagnostic capture took its pictures");
		std::set<std::pair<std::size_t, std::string>> have;
		const bool dropped = plan->dropped.load(std::memory_order_acquire);
		if (plan->phase == Plan::Phase::Done && !dropped) {
			const std::lock_guard lock(plan->mutex);
			for (const auto& tap : plan->taps) {
				const auto recorded = tap->dispatched.load(std::memory_order_acquire);
				if (!recorded || !tap->copied.load(std::memory_order_acquire))
					continue;
				void* mapped = nullptr;
				tap->host->GetAPIResource().Map(&mapped);
				if (!mapped)
					continue;
				for (std::size_t i = 0; i < tap->items.size(); ++i) {
					const auto& want = plan->wants[tap->want];
					const auto& item = tap->items[i];
					if (!have.emplace(tap->want, item.name).second)
						continue;
					const auto* words = static_cast<const std::uint32_t*>(mapped) + item.firstWord;
					Picture picture{ item.name, want.pass, want.epoch, want.before, item.shape, recorded - 1, {}, tap->region, item.width, item.height };
					picture.texels.resize(std::size_t{ item.Words() } * 2);
					std::memcpy(picture.texels.data(), words, std::size_t{ item.Words() } * 4);
					pictures.push_back(std::move(picture));
				}
				tap->host->GetAPIResource().Unmap(0, 0);
			}
		}
		std::string droppedWhy;
		if (dropped) {
			const std::lock_guard lock(plan->mutex);
			droppedWhy = fmt::format("the taps could not be built: {}", plan->droppedWhy);
		}
		for (std::size_t i = 0; i < plan->wants.size(); ++i)
			for (const auto& name : plan->wants[i].textures)
				if (plan->textures.contains(name) && !have.contains({ i, name }))
					a_left.push_back(fmt::format("{} {} {}: {}", name, plan->wants[i].before ? "before" : "after", plan->wants[i].pass,
						dropped ? droppedWhy : std::string("the frames did not run that pass in time")));
		return pictures;
	}

	bool Drop(std::string_view a_why)
	{
		const auto plan = CurrentPlan();
		if (!plan || plan->dropped.load(std::memory_order_acquire))
			return false;
		{
			const std::lock_guard lock(plan->mutex);
			plan->droppedWhy = a_why;
		}
		plan->dropped.store(true, std::memory_order_release);
		logger::warn("[DCLF] capture: the screen taps are dropped, the capture goes on without them: {}", a_why);
		return true;
	}

	TapPasses TapAt(org::RenderGraph& a_graph, std::uint32_t a_epoch, std::string_view a_pass, bool a_before)
	{
		const auto plan = CurrentPlan();
		if (!plan || plan->dropped.load(std::memory_order_acquire) || !plan->epochs.contains(a_epoch) || !plan->program.Ready())
			return {};
		const auto want = std::ranges::find_if(plan->wants, [&](const Want& a_want) { return a_want.epoch == a_epoch && a_want.before == a_before && a_want.pass == a_pass; });
		if (want == plan->wants.end())
			return {};
		auto tap = std::make_shared<Tap>();
		tap->want = static_cast<std::size_t>(want - plan->wants.begin());
		tap->region = want->everyTexel ? Region{} : want->region;
		for (const auto& name : want->textures) {
			const auto found = plan->textures.find(name);
			if (found == plan->textures.end())
				continue;
			const auto& texture = found->second.texture;
			// A stage that does not use the texture itself has not registered it.
			const org::ResourceIdentifier id(texture.Slot() ? texture.Id() : name);
			if (texture.Slot()) {
				if (!a_graph._resolverMap.contains(id))
					a_graph.RegisterResolver(id, texture.Slot());
			} else if (!a_graph.RegisteredResource(id))
				a_graph.RegisterResource(id, texture.Plain());
			Item item{ name, texture, found->second.shape };
			if (want->everyTexel) {
				item.width = item.shape.width;
				item.height = item.shape.height;
			}
			item.firstWord = tap->words;
			tap->words += item.Words();
			tap->items.push_back(std::move(item));
		}
		if (tap->items.empty())
			return {};
		tap->program = plan->program.Get();
		const auto words = tap->words;
		try {
			tap->texels = org::Buffer::CreateUnmaterializedStructuredBuffer(rhi::ContentLifetime::Persistent, words, sizeof(std::uint32_t), true);
			tap->texels->SetName(fmt::format("cs.capture.taps.{}.{}", a_epoch, tap->want));
			tap->texels->Materialize();
			tap->host = org::Buffer::CreateShared(rhi::ContentLifetime::Persistent, rhi::HeapType::Readback, std::uint64_t(words) * sizeof(std::uint32_t));
			tap->host->SetName(fmt::format("cs.capture.taps.{}.{}.host", a_epoch, tap->want));
		} catch (const std::exception& e) {
			// A diagnostic is not worth the stage's build: the build goes on without the tap.
			Drop(e.what());
			return {};
		}
		{
			const std::lock_guard lock(plan->mutex);
			plan->taps.push_back(tap);
		}
		return { std::make_shared<TapPass>(plan, tap), std::make_shared<TapCopyPass>(plan, tap) };
	}
}
