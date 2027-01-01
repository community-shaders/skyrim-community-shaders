#include "RenderGraph/Frame/Variables.h"

#include "Diagnostics/History/History.h"
#include "Render/Runtime/LateRecordingThread.h"
#include "RenderGraph/Frame/SizeHistory.h"
#include "RenderGraph/Frame/VariablesLane.h"
#include "Utils/Setting.h"

#include <map>
#include <mutex>

namespace RenderGraph::Frame::Vars
{
	namespace
	{
		using org::services::VariableSet;
		using org::services::VariableSnapshot;

		constexpr std::uint64_t kVariableLoggedFirst = 64;
		constexpr std::uint64_t kVariableLogEvery = 100;

		/** @brief The first is null at the first adoption. */
		using RowListener = std::function<void(const VariableSnapshot* a_before, const VariableSnapshot& a_now)>;

		struct FrameVariables
		{
			std::mutex eventsMutex;
			std::map<std::string_view, std::uint64_t> events;

			std::mutex listenersMutex;
			std::array<std::vector<RowListener>, kTableSize> listeners;

			std::shared_ptr<const VariableSnapshot> adopted;  // render thread
		};

		FrameVariables& FrameVariableState()
		{
			// Never destroyed: writers may run during process teardown.
			static auto* variables = new FrameVariables;
			return *variables;
		}

		template <std::size_t I>
		void DeclareRow(VariableSet& a_set)
		{
			using T = Detail::RowType<I>;
			constexpr auto& row = std::get<I>(kTable);
			if constexpr (row.derived) {
				// From the snapshot being taken, so a revision carries every row from the same settings.
				std::vector<std::uint32_t> dependencies{ DisplaySize().index, UpscalerOptionsVar().index };
				if constexpr (I == EngineTargetShapes().index)
					dependencies.push_back(EngineTargetRecordedShapes().index);
				a_set.Derive<T>(std::string(row.name), std::move(dependencies), [](const VariableSnapshot& a_values) { return Detail::Derive(Var<T>{ I }, a_values); });
			} else {
				a_set.Declare(std::string(row.name), T{}, { .sizes = row.sizes });
			}
		}

	}

	org::services::VariableSet& Store()
	{
		// Never destroyed, as FrameVariableState. The rows come first, so a row's index is its place in kTable.
		static auto* s_set = [] {
			auto* set = new VariableSet;
			[&]<std::size_t... I>(std::index_sequence<I...>) { (DeclareRow<I>(*set), ...); }(std::make_index_sequence<kTableSize>{});
			return set;
		}();
		return *s_set;
	}

	void Detail::NoteWrite(std::uint32_t a_index, std::string_view a_change, std::string_view a_writer)
	{
		const auto name = Store().Name(a_index);
		if (a_index == DisplaySize().index) {
			const auto size = Store().Get(DisplaySize());
			SizeHistory::NoteDisplay({ size.width, size.height });
		}
		// What changes the size of the picture, for the diagnostic capture.
		static constexpr std::array<std::string_view, 5> kPicture{ "DisplaySize", "RenderSize", "UpscaleMethod", "UpscalerOptions", "PresentationConfig" };
		if (std::ranges::contains(kPicture, name))
			Diagnostics::History::Note(Diagnostics::History::Kind::Size, name, fmt::format("{} ({})", a_change, a_writer));
		auto& variables = FrameVariableState();
		std::uint64_t session = 0;
		{
			const std::lock_guard lock(variables.eventsMutex);
			session = ++variables.events[name];
		}
		if (session <= kVariableLoggedFirst || session % kVariableLogEvery == 0)
			logger::info("[ORG] variable {}: {} ({}){}", name, a_change, a_writer, session > kVariableLoggedFirst ? fmt::format(" [event {}]", session) : "");
	}

	const VariableSnapshot* Detail::AdoptedValues()
	{
		return FrameVariableState().adopted.get();
	}

	void Detail::AddListener(std::uint32_t a_row, std::function<void(const VariableSnapshot*, const VariableSnapshot&)> a_listener)
	{
		auto& variables = FrameVariableState();
		const std::lock_guard lock(variables.listenersMutex);
		variables.listeners.at(a_row).push_back(std::move(a_listener));
	}

	namespace Lane
	{
		std::shared_ptr<const VariableSnapshot> Take()
		{
			auto values = Store().Take();
			// The render size is derived here, so this is its write.
			static Extent2D s_render{};
			if (const auto render = values->Get(RenderSize()); render != s_render) {
				const auto change = std::format("{} -> {}", std::exchange(s_render, render), render);
				SizeHistory::NoteRender({ render.width, render.height });
				Detail::NoteWrite(RenderSize().index, change, "derived from UpscalerOptions");
			}
			return values;
		}

		const std::shared_ptr<const VariableSnapshot>& Adopted()
		{
			// A pass recorded on a late recording worker reads its run's snapshot instead.
			if (org::runtime::OnLateRecordingWorker()) [[unlikely]]
				org::runtime::NoteOnLateRecordingWorker("Vars::Lane::Adopted()");
			return FrameVariableState().adopted;
		}

		void Adopt(std::shared_ptr<const VariableSnapshot> a_snapshot)
		{
			auto& variables = FrameVariableState();
			const auto before = std::exchange(variables.adopted, std::move(a_snapshot));
			const auto now = variables.adopted;
			if (!now || before == now)
				return;
			const auto changed = now->ChangedSince(before ? *before : VariableSnapshot{});
			CS::SettingRegistry::PublishAdopted(*now, changed);
			for (const auto index : changed) {
				if (index >= kTableSize)
					break;  // the rows come first, and only they have listeners
				// Copied, so a listener may add listeners.
				std::vector<RowListener> listeners;
				{
					const std::lock_guard lock(variables.listenersMutex);
					listeners = variables.listeners[index];
				}
				for (const auto& listener : listeners)
					listener(before.get(), *now);
			}
		}

		std::vector<org::services::VariableIndex> ChangedVariables(const VariableSnapshot& a_newer, const VariableSnapshot* a_older)
		{
			if (a_older)
				return a_newer.ChangedSince(*a_older);
			std::vector<org::services::VariableIndex> changed;
			for (org::services::VariableIndex i = 0; i < a_newer.Size(); ++i)
				if (a_newer.Serial(i) > 1)  // the first serial is 1
					changed.push_back(i);
			return changed;
		}

		std::string ChangedNames(const VariableSnapshot& a_newer, const VariableSnapshot* a_older)
		{
			if (!a_older)
				return "the first values";
			std::string names;
			for (const auto index : a_newer.ChangedSince(*a_older))
				names += fmt::format("{}{}", names.empty() ? "" : ", ", a_newer.Name(index));
			return names;
		}
	}
}
