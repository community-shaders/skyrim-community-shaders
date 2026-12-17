#include "RenderGraph/PassSizes.h"

#include "Globals.h"
#include "State.h"

#include <Render/PassNotes.h>

#include <algorithm>
#include <atomic>
#include <mutex>
#include <set>
#include <string_view>
#include <unordered_map>
#include <utility>

namespace RenderGraph::PassSizes
{
	namespace
	{
		constexpr std::size_t kCommands = 48, kPushes = 6, kPushWords = 64;

		std::atomic<bool> watching{ false };

		struct Store
		{
			std::mutex mutex;
			std::unordered_map<std::string, std::vector<Note>> passes;  // newest first
			std::set<std::string, std::less<>> ran;                     // the passes recorded at execution that ran while watched
		};

		Store& Get()
		{
			// Never destroyed: recording threads may outlive static destruction.
			static auto* store = new Store;
			return *store;
		}

		/** @brief One thread's open note. */
		class Recorder final : public rhi::notes::Sink
		{
		public:
			/** @brief Starts a note. The note's and source's storage is reused: kept recordings are noted every frame. */
			void Start(std::string_view a_pass, bool a_live, bool a_kept)
			{
				ResetSource();
				note.commands.clear();
				note.constants.clear();
				note.cut = false;
				note.pass.assign(a_pass);
				note.ran = !a_live;
				note.kept = a_kept;
				note.frame = globals::state ? globals::state->frameCountAtomic.load(std::memory_order_relaxed) : 0;
				note.render = Frame::SizeHistory::Render();
				note.display = Frame::SizeHistory::Display();
			}

			void Finish()
			{
				auto& store = Get();
				const std::lock_guard lock(store.mutex);
				auto& variants = store.passes[note.pass];
				// Mostly the pass recorded what it did last time: that variant moves to the front and takes this note's values.
				const auto same = std::ranges::find_if(variants, [&](const Note& a_old) { return a_old.commands == note.commands; });
				if (same != variants.end()) {
					std::rotate(variants.begin(), same, std::next(same));
					auto& front = variants.front();
					front.kept = note.kept;
					front.ran = note.ran;
					front.frame = note.frame;
					front.render = note.render;
					front.display = note.display;
					front.constants = note.constants;
					front.cut = note.cut;
					return;
				}
				variants.insert(variants.begin(), note);
				if (variants.size() > kVariants)
					variants.resize(kVariants);
			}

			void Pass(const rhi::PassBeginInfo& a_pass) noexcept override
			{
				Add({ .kind = Command::Kind::Area, .x = static_cast<std::int32_t>(a_pass.x), .y = static_cast<std::int32_t>(a_pass.y), .a = a_pass.width, .b = a_pass.height });
			}
			void Area(const rhi::Viewport& a_view) noexcept override
			{
				Add({ .kind = Command::Kind::Viewport,
					.x = static_cast<std::int32_t>(a_view.x),
					.y = static_cast<std::int32_t>(a_view.y),
					.a = static_cast<std::uint32_t>(std::max(a_view.width, 0.0f)),
					.b = static_cast<std::uint32_t>(std::max(a_view.height, 0.0f)) });
			}
			void Scissor(const rhi::ScissorRect& a_rect) noexcept override
			{
				Add({ .kind = Command::Kind::Scissor, .x = a_rect.x, .y = a_rect.y, .a = a_rect.width, .b = a_rect.height });
			}
			void Push(const std::uint32_t* a_words, std::uint32_t a_count) noexcept override
			{
				if (note.constants.size() >= kPushes)
					return;
				note.constants.emplace_back(a_words, a_words + std::min<std::size_t>(a_count, kPushWords));
			}
			void Dispatch(std::uint32_t a_x, std::uint32_t a_y, std::uint32_t a_z) noexcept override { Add({ .kind = Command::Kind::Dispatch, .a = a_x, .b = a_y, .c = a_z }); }
			void Copy(std::uint32_t a_width, std::uint32_t a_height) noexcept override { Add({ .kind = Command::Kind::Copy, .a = a_width, .b = a_height }); }
			void Source(std::string_view a_block, std::uint32_t a_offset, bool a_draw) noexcept override
			{
				ResetSource();
				source.kind = Command::Kind::Indirect;
				source.draw = a_draw;
				source.offset = a_offset;
				source.block.assign(a_block);
			}
			void Indirect() noexcept override
			{
				source.kind = Command::Kind::Indirect;
				Add(source);
				ResetSource();
			}

		private:
			/** @brief source back to a default command, keeping its block's storage. */
			void ResetSource()
			{
				source.kind = Command::Kind::Area;
				source.draw = false;
				source.x = source.y = 0;
				source.a = source.b = source.c = 0;
				source.offset = 0;
				source.block.clear();
			}

			void Add(const Command& a_command)
			{
				// A pass with many draws repeats its areas.
				if (std::ranges::find(note.commands, a_command) != note.commands.end())
					return;
				if (note.commands.size() >= kCommands) {
					note.cut = true;
					return;
				}
				note.commands.push_back(a_command);
			}

			Note note;
			Command source;
		};

		class Observer final : public org::PassNotes
		{
		public:
			rhi::notes::Sink* Begin(std::string_view a_pass, bool a_live, bool a_kept) noexcept override
			{
				if (!a_kept && !watching.load(std::memory_order_relaxed))
					return nullptr;
				// The capture's own taps.
				if (a_pass.starts_with("cs.capture."))
					return nullptr;
				thread_local Recorder recorder;
				recorder.Start(a_pass, a_live, a_kept);
				return &recorder;
			}
			void End(rhi::notes::Sink* a_sink) noexcept override { static_cast<Recorder*>(a_sink)->Finish(); }
			bool WantsRuns() noexcept override { return watching.load(std::memory_order_relaxed); }
			void Ran(std::string_view a_pass) noexcept override
			{
				auto& store = Get();
				const std::lock_guard lock(store.mutex);
				if (!store.ran.contains(a_pass))
					store.ran.emplace(a_pass);
			}
		};
	}

	void Install()
	{
		static auto* observer = new Observer;
		org::PassNotes::Observer().store(observer, std::memory_order_release);
	}

	void Watch(bool a_on)
	{
		if (a_on) {
			auto& store = Get();
			const std::lock_guard lock(store.mutex);
			store.ran.clear();
			for (auto& [name, variants] : store.passes)
				std::erase_if(variants, [](const Note& a_note) { return !a_note.kept; });
		}
		watching.store(a_on, std::memory_order_relaxed);
	}

	std::vector<Note> Take()
	{
		auto& store = Get();
		const std::lock_guard lock(store.mutex);
		std::vector<Note> notes;
		for (const auto& [name, variants] : store.passes)
			for (const auto& variant : variants) {
				auto& note = notes.emplace_back(variant);
				// A recording made for one frame was made while watched.
				note.ran = note.ran || !note.kept || store.ran.contains(name);
			}
		return notes;
	}
}
