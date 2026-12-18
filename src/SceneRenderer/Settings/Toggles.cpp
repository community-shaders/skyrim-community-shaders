// Toggles: the flag table with seeds and menu entries, the packed active set, and its writes through a setting.
#include "SceneRenderer/Settings/Toggles.h"

#include "SceneRenderer/Extensions/Views.h"
#include "SceneRenderer/Render/Direct/Direct.h"
#include "SceneRenderer/Scene/FrameView/FrameView.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/Frame/Variables.h"

#include <algorithm>
#include <atomic>
#include <functional>

namespace SceneRenderer
{
	namespace
	{
		using S = ToggleSet;
		constexpr std::string_view kOn = "1";

		constexpr ToggleInfo kToggles[] = {
			{ &S::plainSnowSparkle, Switch::PlainSnowSparkle, kOn, "plain snow sparkle", {}, "Sparkle on plain snow layers",
				"Glacier and ice snow layers carry a material without sparkle values, so the engine reads whatever memory follows it (in practice no "
				"sparkle). On: DCLF gives them the snow material's default sparkle. Off: no sparkle." },
		};

		// The packed word's low 32 bits: cullMode in the low two, then each flag in kToggles order.
		constexpr std::uint32_t kFirstFlagBit = 2;
		static_assert(kFirstFlagBit + std::size(kToggles) <= 32);
		// The high word holds the pipeline and cpuRecord, two bits each.
		constexpr std::uint32_t kPipelineBit = 32, kCpuRecordBit = 34;
		constexpr std::string_view kPipelineNames[] = { "auto", "gpu", "cpu" };

		// The fixed lists' names. A view set's list takes its set's name.
		constexpr std::string_view kCpuViewNames[] = { "main", "decal", "forward", "refraction", "sun", "spot", "point", "sky", "precipitation" };
		static_assert(std::size(kCpuViewNames) == static_cast<std::size_t>(Direct::ViewType::ViewSetFirst));

		/**
		 * @brief The record mode with no CS_DCLF_CPU_RECORD: indirect, which moves the driver's per-draw cost off the CPU.
		 * Its pulled pipelines find each draw through a chain of dependent loads that AMD's driver makes none of scalar.
		 * On an RX 6600 serial's colour pass was 0.5 ms of GPU time faster. CS_DCLF_CPU_RECORD=serial records direct draws again.
		 */
		Direct::RecordMode DefaultRecordMode()
		{
			return Direct::RecordMode::Indirect;
		}

		ToggleSet FromSwitches()
		{
			ToggleSet set;
			const auto& cull = SwitchValue(Switch::Cull);
			set.cullMode = cull.empty() ? DefaultCullMode() : cull == "occlusion" ? 2 : cull == "frustum" ? 1 : 0;
			if (const auto& name = SwitchValue(Switch::CpuPipeline); !name.empty()) {
				const auto pipeline = PipelineOf(name);
				if (!pipeline)
					logger::warn("[DCLF] CS_DCLF_PIPELINE={}: not a pipeline (auto, gpu, cpu); auto", name);
				set.pipeline = pipeline.value_or(Pipeline::Auto);
			}
			const auto& record = SwitchValue(Switch::CpuRecord);
			set.cpuRecord = static_cast<std::uint8_t>(record == "serial"   ? Direct::RecordMode::Serial :
													  record == "indirect" ? Direct::RecordMode::Indirect :
																			 DefaultRecordMode());
			for (const auto& toggle : kToggles) {
				const auto& value = SwitchValue(toggle.seed);
				SetToggleValue(set, toggle, value.empty() || value == toggle.onValue);
			}
			return set;
		}

		/** @brief Clamps the CPU pipeline's state to what it can be. */
		ToggleSet Normalised(ToggleSet a_set)
		{
			// Only Serial and Indirect exist. Anything else, such as the removed Parallel's 1, is Indirect.
			a_set.cpuRecord = a_set.cpuRecord == static_cast<std::uint8_t>(Direct::RecordMode::Serial) ? a_set.cpuRecord : static_cast<std::uint8_t>(Direct::RecordMode::Indirect);
			return a_set;
		}
	}

	std::uint8_t DefaultCullMode()
	{
		return 2;
	}

	Direct::Mode ModeOf(const ToggleSet& a_set)
	{
		Direct::Mode mode;
		mode.record = a_set.cpuRecord == static_cast<std::uint8_t>(Direct::RecordMode::Serial) ? Direct::RecordMode::Serial : Direct::RecordMode::Indirect;
		return mode;
	}

	std::string_view PipelineName(Pipeline a_pipeline)
	{
		return kPipelineNames[static_cast<std::size_t>(a_pipeline)];
	}

	std::optional<Pipeline> PipelineOf(std::string_view a_name)
	{
		const auto found = std::ranges::find(kPipelineNames, a_name);
		return found != std::end(kPipelineNames) ? std::optional(static_cast<Pipeline>(found - std::begin(kPipelineNames))) : std::nullopt;
	}

	std::string_view CpuViewName(std::size_t a_view)
	{
		const auto type = static_cast<Direct::ViewType>(a_view);
		if (a_view < std::size(kCpuViewNames))
			return kCpuViewNames[a_view];
		if (Direct::IsViewSetType(type))
			return Extensions::ViewRegistered(Direct::SetOfViewType(type)) ? std::string_view(Extensions::ViewEntryOf(Direct::SetOfViewType(type)).name) : std::string_view{};
		return a_view == static_cast<std::size_t>(Direct::ViewType::Water) ? "water" : std::string_view{};
	}

	std::span<const ToggleInfo> ToggleTable()
	{
		return kToggles;
	}

	Toggles& Toggles::Get()
	{
		static Toggles toggles;
		return toggles;
	}

	Toggles::Toggles()
	{
		const auto seeded = FromSwitches();
		requested = Pack(seeded);
		requested.Bind(CS::SettingRegistry::Declare("DCLF.Toggles"));
		active.store(Pack(Normalised(seeded)), std::memory_order_relaxed);
		frame.store(active.load(std::memory_order_relaxed), std::memory_order_relaxed);
		gameFrame.store(active.load(std::memory_order_relaxed), std::memory_order_relaxed);
		// The revision that carries a new requested set makes it the active one at its adoption.
		RenderGraph::Frame::Vars::OnAdopted(requested, std::function<void(const std::uint64_t&, const std::uint64_t&)>(
														   [this](const std::uint64_t&, const std::uint64_t& a_now) { ApplyAdopted(a_now); }));
	}

	std::uint64_t Toggles::Pack(const ToggleSet& a_set)
	{
		std::uint32_t bits = a_set.cullMode & 3u;
		for (std::uint32_t i = 0; i < std::size(kToggles); ++i)
			bits |= (a_set.*kToggles[i].member ? 1u : 0u) << (kFirstFlagBit + i);
		std::uint64_t word = bits;
		word |= static_cast<std::uint64_t>(a_set.pipeline) << kPipelineBit;
		word |= static_cast<std::uint64_t>(a_set.cpuRecord & 3u) << kCpuRecordBit;
		return word;
	}

	ToggleSet Toggles::Unpack(std::uint64_t a_word)
	{
		const auto bits = static_cast<std::uint32_t>(a_word);
		ToggleSet set;
		set.cullMode = static_cast<std::uint8_t>(bits & 3u);
		for (std::uint32_t i = 0; i < std::size(kToggles); ++i)
			set.*kToggles[i].member = ((bits >> (kFirstFlagBit + i)) & 1u) != 0;
		set.pipeline = static_cast<Pipeline>((a_word >> kPipelineBit) & 3u);
		set.cpuRecord = static_cast<std::uint8_t>((a_word >> kCpuRecordBit) & 3u);
		return set;
	}

	void Toggles::Commit(const ToggleSet& a_set, std::string_view a_writer)
	{
		// The frame driver installs before DCLF in every mode, so a commit always goes through a frame revision.
		if (!RenderGraph::Frame::Driver::Installed())
			::RenderGraph::Fatal("Drawcall Limit Fix", fmt::format("{} committed toggles before the frame driver was installed", a_writer));
		const auto word = Pack(a_set);
		if (word == requested.Get())
			return;
		requested = word;
		logger::info("[DCLF] toggles: {} asked for {:#x}; they apply with the frame revision that carries them", a_writer, word);
	}

	ToggleSet Toggles::Frame() const
	{
		return Unpack((Scene::FrameView::InGameHalf() ? gameFrame : frame).load(std::memory_order_relaxed));
	}

	void Toggles::InstallFrame(const ToggleSet& a_set)
	{
		(Scene::FrameView::InGameHalf() ? gameFrame : frame).store(Pack(a_set), std::memory_order_relaxed);
	}

	void Toggles::ApplyAdopted(std::uint64_t a_word)
	{
		const auto next = Normalised(Unpack(a_word));
		const auto current = Active();
		if (next == current)
			return;
		active.store(Pack(next), std::memory_order_relaxed);
		generation.fetch_add(1, std::memory_order_relaxed);
	}
}
