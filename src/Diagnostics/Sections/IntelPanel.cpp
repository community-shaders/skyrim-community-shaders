// The Intel GPU capture: a counters capture of every pass at the end of a diagnostic capture's window, written as tables
// (IntelPanel.h).

#include "IntelPanel.h"

#include "Diagnostics/Capture/Section.h"
#include "Features/RemoteControl/GpuCounters.h"
#include "I18n/I18n.h"
#include "Menu.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "Utils/FileSystem.h"
#include "Utils/Switches.h"
#include "Utils/UI.h"

#include <imgui.h>

#include <cmath>
#include <format>

#define I18N_KEY_PREFIX "menu.capture.intel."

namespace Diagnostics::Sections::Intel
{
	namespace
	{
		constexpr const char* kSwitch = "CS_INTEL_GPU_CAPTURE";
		constexpr std::uint32_t kVendorIntel = 0x8086;
		// A slow GPU re-records and measures several groups of counters, each over a few frames.
		constexpr auto kDeadline = std::chrono::seconds(90);

		bool g_session = false;   // this launch's setting
		bool g_selected = false;  // the menu's choice, for the next launch

		std::filesystem::path SettingPath() { return Util::PathHelpers::GetCommunityShaderPath() / "IntelGpuCapture.json"; }

		bool ReadSetting()
		{
			const auto path = SettingPath();
			std::error_code error;
			if (!std::filesystem::exists(path, error))
				return false;
			const auto settings = Util::FileHelpers::ReadJsonObject(path, "Intel GPU capture");
			if (!settings)
				return false;
			const auto found = settings->find("Enabled");
			return found != settings->end() && found->is_boolean() && found->get<bool>();
		}

		void SaveSetting(bool a_enabled)
		{
			json settings = json::object();
			settings["Enabled"] = a_enabled;
			if (Util::FileHelpers::WriteJsonAtomically(SettingPath(), settings, 1, "Intel GPU capture"))
				logger::info("[Intel capture] {} saved for the next launch", a_enabled ? "on" : "off");
		}

		std::string Quoted(std::string_view a_text)
		{
			std::string text = "\"";
			for (const char c : a_text)
				text += c == '"' ? std::string("\"\"") : std::string(1, c);
			return text + "\"";
		}

		std::string Number(double a_value) { return std::isnan(a_value) ? std::string{} : std::format("{:.6g}", a_value); }

		std::string PassTable(const GpuCounters::CaptureResult& a_result)
		{
			std::string text = "pass";
			for (const auto& metric : a_result.metrics)
				text += "," + Quoted(metric.name);
			text += "\n";
			for (const auto& range : a_result.summary) {
				text += Quoted(range.name);
				for (const double value : range.values)
					text += "," + Number(value);
				text += "\n";
			}
			return text;
		}

		std::string CounterTable()
		{
			std::string text = "name,category,description\n";
			for (const auto& counter : GpuCounters::Counters())
				text += Quoted(counter.name) + "," + Quoted(counter.category) + "," + Quoted(counter.description) + "\n";
			return text;
		}

		constexpr const char* kReadme =
			"Intel GPU counters, one row per render graph pass (passes.csv).\n"
			"\n"
			"Every value is the average of one run of the pass: counts, bytes and times (GpuTime, in nanoseconds) are plain averages, percentages\n"
			"and rates are weighted by GpuTime. RunsMeasured is how many runs the first counters were averaged over. An empty cell was not\n"
			"measured. The counters are read in groups, each in frames of its own, so compare counters of one pass as rates rather than to the\n"
			"last digit.\n"
			"\n"
			"XveActive and XveStall: the share of time the shader cores issued instructions, or held threads and could issue none.\n"
			"XveThreadOccupancy: the share of the thread slots in use. A low value with a slow pass means the cores lack work.\n"
			"SIMD width in use: (RasterizedPixels - HiDepthTestFails - EarlyDepthTestFails) / PsThreads is twice the average width, since the\n"
			"counter counts threads in pairs: about 16 for SIMD8, 32 for SIMD16 and 64 for SIMD32. It does not hold for passes that draw depth\n"
			"only.\n"
			"LOAD_STORE_CACHE_BYTE_READ and _WRITE: memory the shaders read and wrote other than textures, register spills included.\n"
			"\n"
			"counters.csv lists every counter this driver has. Each pipeline's SIMD width, instruction count and scratch memory (register spills)\n"
			"are in the log, on the lines with PipelineStats.\n"
			"\n"
			"isa/ holds the driver's machine code of the pipelines most objects of the scene use. tools/intel-isa.py turns it into assembly.\n";

		// Render thread: the counters capture in flight, or 0.
		std::uint64_t g_measuring = 0;

		/** @brief intel/: every pass's counters, measured once the window ended. */
		class Section final : public Capture::Contributor
		{
		public:
			std::string Unavailable() const override
			{
				if (!g_session)
					return "skipped: the Intel GPU capture setting is off";
				if (GpuCounters::Probe())
					return {};
				return "skipped: " + GpuCounters::GetDeviceInfo().error;
			}

			void Begin(Capture::Context& a_context) override
			{
				result.reset();
				g_measuring = 0;
				std::string error;
				if (!GpuCounters::RequestCapture({}, g_measuring, error)) {
					g_measuring = 0;
					a_context.Note("intel", "failed: " + error);
				}
			}

			bool Poll(Capture::Context& a_context) override
			{
				if (!g_measuring)
					return true;
				if (const auto latest = GpuCounters::LatestResult(); latest && latest->id == g_measuring) {
					result = latest;
					g_measuring = 0;
					return true;
				}
				if (!a_context.LastPoll())
					return false;
				a_context.Note("intel", std::format("failed: the counters were not measured within {} s", kDeadline.count()));
				Cancel();
				return true;
			}

			void Cancel() override
			{
				if (std::exchange(g_measuring, 0))
					GpuCounters::CancelCapture();
			}

			bool Armed() const override { return g_measuring != 0; }

			void Write(Capture::Writer& a_writer) override
			{
				if (!result)
					return;
				// Written for a failed capture too: it shows which of the counters asked for the driver has, and under which name.
				a_writer.Text("intel/counters.csv", CounterTable());
				if (!result->success) {
					a_writer.Note("intel", "failed: " + result->error);
					return;
				}
				a_writer.Text("intel/passes.csv", PassTable(*result));
				a_writer.Text("intel/README.txt", kReadme);
				nlohmann::json missing = nlohmann::json::array();
				for (const auto& metric : result->unsupportedMetrics)
					missing.push_back(metric.name);
				a_writer.Manifest("intel", { { "gpu", result->chipName }, { "counterGroups", result->passesPerSample }, { "countersNotOnThisGpu", missing },
											   { "passesOnOtherQueues", result->otherQueueRanges } });
			}

		private:
			std::shared_ptr<const GpuCounters::CaptureResult> result;
		};
	}

	void Launch()
	{
		const bool fromSwitch = ::Switches::IsSet(kSwitch);
		g_session = fromSwitch ? ::Switches::On(kSwitch) : ReadSetting();
		g_selected = g_session;
		if (!g_session)
			return;
		logger::info("[Intel capture] on (set by {})", fromSwitch ? kSwitch : "the menu");
		::Switches::Set(kSwitch, "1");
		// Each pipeline's SIMD width and scratch memory in the log. Set before the device is made, which enables the driver's support.
		if (!::Switches::IsSet("DXVK_PIPELINE_STATS"))
			::Switches::Set("DXVK_PIPELINE_STATS", "1");
	}

	bool Active() { return g_session; }
	bool Measuring() { return g_measuring != 0; }

	void Register()
	{
		Capture::Register({ .name = "intel", .stage = Capture::Stage::Finish, .perturbs = Capture::Perturbs::Yes, .deadline = kDeadline }, std::make_unique<Section>());
	}

	void DrawControls()
	{
		// Players on another GPU never see it, unless it is already on, so it can be turned off. Release builds have no counters.
		if (!GpuCounters::GetDeviceInfo().built || (RenderGraphRuntime::VendorId() != kVendorIntel && !g_selected && !g_session))
			return;
		if (ImGui::Checkbox(T(TKEY("label"), "Intel GPU capture"), &g_selected))
			SaveSetting(g_selected);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T(TKEY("tooltip"),
				"Adds the Intel graphics driver's hardware counters for every pass of a frame to the diagnostic capture: how busy the shader "
				"cores were, what they waited for, and memory traffic. For Intel graphics cards in the native Vulkan mode only. Applies at the "
				"next launch.\n"
				"The first launch with it on compiles every shader pipeline again, which can take several minutes. The game may stutter for some "
				"seconds after the capture's recording ends, while the counters are measured. Stay in the game until the capture is written."));
		const auto& theme = Menu::GetSingleton()->GetTheme();
		if (g_selected != g_session)
			ImGui::TextColored(theme.StatusPalette.RestartNeeded, "%s", T(TKEY("next_launch"), "The Intel GPU capture changes at the next launch."));
		if (!g_session)
			return;
		const bool ready = GpuCounters::Probe();
		ImGui::PushTextWrapPos(0.0f);
		if (ready)
			ImGui::TextColored(theme.StatusPalette.InfoColor, "%s", T(TKEY("status_ready"), "Intel counters: ready."));
		else
			ImGui::TextColored(theme.StatusPalette.Warning, "%s",
				I18n::GetSingleton()->Format(TKEY("status_unavailable"), { { "reason", GpuCounters::GetDeviceInfo().error } }, "Intel counters: not available ({reason}).").c_str());
		ImGui::PopTextWrapPos();
	}
}

#undef I18N_KEY_PREFIX
