// The capture's worker side. Files the render thread left, the logs, the manifest, and the zip made with Windows' tar.exe.

#include "CaptureInternal.h"
#include "RadeonPanel.h"

#include "SceneRenderer/Gpu/Pipelines/PipelineCensus.h"
#include "Features/DrawcallLimitFix/Features/Portals/Diagnostics/PortalCapture.h"
#include "Utils/Clipboard.h"
#include "Utils/FileSystem.h"
#include "Utils/Switches.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <Psapi.h>

#include <algorithm>
#include <fstream>
#include <iterator>
#include <map>
#include <unordered_map>

namespace DCLF::Capture
{
	namespace
	{
		constexpr std::uintmax_t kLogHead = 1ull << 20;   // the start of a long log, the session's setup lines
		constexpr std::uintmax_t kLogTail = 32ull << 20;  // and its end, the lines leading up to the capture

		std::string Lower(std::string a_text)
		{
			std::ranges::transform(a_text, a_text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
			return a_text;
		}

		void ReplaceAll(std::string& a_text, const std::string& a_lowerNeedle, std::string_view a_with)
		{
			if (a_lowerNeedle.empty())
				return;
			auto lower = Lower(a_text);
			for (std::size_t at = lower.find(a_lowerNeedle); at != std::string::npos; at = lower.find(a_lowerNeedle, at + a_with.size())) {
				a_text.replace(at, a_lowerNeedle.size(), a_with);
				lower.replace(at, a_lowerNeedle.size(), a_with);
			}
		}

		bool Write(Session& a_session, const std::filesystem::path& a_path, std::string_view a_text, std::string_view a_section)
		{
			std::ofstream out(a_path, std::ios::binary);
			out.write(a_text.data(), static_cast<std::streamsize>(a_text.size()));
			const bool ok = static_cast<bool>(out);
			a_session.Note(std::string(a_section), ok ? "ok" : "failed: could not write the file");
			return ok;
		}

		/** @brief The text of a_path, only its head and tail past a_head + a_tail bytes. Empty when it cannot be read. */
		std::optional<std::string> ReadClipped(const std::filesystem::path& a_path, std::uintmax_t a_head, std::uintmax_t a_tail)
		{
			std::error_code error;
			const auto size = std::filesystem::file_size(a_path, error);
			if (error)
				return std::nullopt;
			std::ifstream in(a_path, std::ios::binary);
			if (!in)
				return std::nullopt;
			const auto read = [&](std::uintmax_t a_from, std::uintmax_t a_count) {
				std::string text(static_cast<std::size_t>(a_count), '\0');
				in.seekg(static_cast<std::streamoff>(a_from));
				in.read(text.data(), static_cast<std::streamsize>(a_count));
				text.resize(static_cast<std::size_t>(in.gcount()));
				in.clear();
				return text;
			};
			if (size <= a_head + a_tail)
				return read(0, size);
			return read(0, a_head) + fmt::format("\n\n[... {} bytes left out by the DCLF capture ...]\n\n", size - a_head - a_tail) + read(size - a_tail, a_tail);
		}

		/** @brief Copies a text log into logs/, clipped and redacted, or a binary file as it is. */
		void CopyLog(Session& a_session, const std::filesystem::path& a_from, bool a_text)
		{
			const auto name = a_from.filename().string();
			const auto section = "logs/" + name;
			if (!std::filesystem::exists(a_from))
				return;
			if (!a_text) {
				std::error_code error;
				std::filesystem::copy_file(a_from, a_session.dir / "logs" / a_from.filename(), std::filesystem::copy_options::overwrite_existing, error);
				a_session.Note(section, error ? "failed: " + error.message() : "ok");
				return;
			}
			if (auto text = ReadClipped(a_from, kLogHead, kLogTail))
				Write(a_session, a_session.dir / "logs" / a_from.filename(), Redact(std::move(*text)), section);
			else
				a_session.Note(section, "failed: could not read it");
		}

		std::string FileVersion(const std::wstring& a_path)
		{
			DWORD handle = 0;
			const auto size = GetFileVersionInfoSizeW(a_path.c_str(), &handle);
			if (!size)
				return {};
			std::vector<std::byte> data(size);
			VS_FIXEDFILEINFO* info = nullptr;
			UINT length = 0;
			if (!GetFileVersionInfoW(a_path.c_str(), 0, size, data.data()) || !VerQueryValueW(data.data(), L"\\", reinterpret_cast<void**>(&info), &length) || !info)
				return {};
			return fmt::format("{}.{}.{}.{}", HIWORD(info->dwFileVersionMS), LOWORD(info->dwFileVersionMS), HIWORD(info->dwFileVersionLS), LOWORD(info->dwFileVersionLS));
		}

		/** @brief The loaded DLLs, with game-folder paths shown relative. */
		std::string Modules()
		{
			std::vector<HMODULE> modules(1024);
			DWORD needed = 0;
			const auto process = GetCurrentProcess();
			if (!EnumProcessModules(process, modules.data(), static_cast<DWORD>(modules.size() * sizeof(HMODULE)), &needed))
				return "EnumProcessModules failed\n";
			modules.resize(std::min<std::size_t>(modules.size(), needed / sizeof(HMODULE)));
			wchar_t exe[MAX_PATH]{};
			GetModuleFileNameW(nullptr, exe, MAX_PATH);
			const auto gameDir = Lower(Util::PathHelpers::ToUtf8(std::filesystem::path(exe).parent_path())) + "\\";
			std::vector<std::string> lines;
			for (auto module : modules) {
				wchar_t path[MAX_PATH]{};
				if (!GetModuleFileNameW(module, path, MAX_PATH))
					continue;
				auto text = Util::PathHelpers::ToUtf8(path);
				if (Lower(text).rfind(gameDir, 0) == 0)
					text = text.substr(gameDir.size());
				lines.push_back(fmt::format("{}  {}", text, FileVersion(path)));
			}
			std::ranges::sort(lines);
			std::string out;
			for (const auto& line : lines)
				out += line + '\n';
			return out;
		}

		using CaptureSegment = RenderGraphRuntime::Segment;
		using CapturePassKind = RenderGraphRuntime::CapturedPass::Kind;

		// DCLF's epochs, with the names frames.csv's columns use.
		constexpr std::pair<CaptureSegment, const char*> kCaptureDclfSegments[] = { { CaptureSegment::ZPrepass, "z_prepass" },
			{ CaptureSegment::MainOpaque, "main_opaque" }, { CaptureSegment::ShadowView, "shadow_view" }, { CaptureSegment::SkyOcclusion, "sky_occlusion" },
			{ CaptureSegment::Reflection, "reflection" }, { CaptureSegment::Forward, "forward" }, { CaptureSegment::FirstPersonDepth, "first_person_depth" },
			{ CaptureSegment::FirstPerson, "first_person" }, { CaptureSegment::WaterMask, "water_mask" }, { CaptureSegment::WaterSurface, "water_surface" },
			{ CaptureSegment::TerrainBake, "terrain_bake" } };
		constexpr std::size_t kCaptureDclfSegmentCount = std::size(kCaptureDclfSegments);
		// frames.csv's main opaque pass and sub-range columns: the largest by time over the window.
		constexpr std::size_t kCaptureTopPasses = 8;
		constexpr std::size_t kCaptureTopSubRanges = 8;

		const char* CaptureKindName(CapturePassKind a_kind)
		{
			switch (a_kind) {
			case CapturePassKind::Pass:
				return "pass";
			case CapturePassKind::Sub:
				return "sub";
			case CapturePassKind::Barrier:
				return "barrier";
			default:
				return "other-queue";
			}
		}

		/** @brief a_name as a CSV column name: lower case, letters and digits, the rest '_'. */
		std::string CaptureColumnName(std::string_view a_name)
		{
			std::string out;
			for (const char c : a_name)
				out.push_back(std::isalnum(static_cast<unsigned char>(c)) ? static_cast<char>(std::tolower(static_cast<unsigned char>(c))) : '_');
			return out;
		}

		std::string CaptureCsvText(std::string a_text)
		{
			std::ranges::replace(a_text, ',', ';');
			return a_text;
		}

		/** @brief Each render frame's GPU times, joined to frames.csv's rows by render frame. */
		struct CaptureFrameGpu
		{
			std::array<double, kCaptureDclfSegmentCount> spans{};
			double allSpans = 0.0;        // every epoch's span, the CS stages' too
			double mainOpaqueBusy = 0.0;  // the main opaque passes' exclusive times
			std::array<double, kCaptureTopPasses> topPasses{};
			std::array<double, kCaptureTopSubRanges> subRanges{};
		};

		struct CaptureGpuTables
		{
			std::vector<std::string> topPasses, subRanges;
			std::unordered_map<std::uint64_t, CaptureFrameGpu> byFrame;
		};

		/** @brief The names that take a_count columns: the largest a_totals, largest first. */
		std::vector<std::string> CaptureLargest(const std::unordered_map<std::string, double>& a_totals, std::size_t a_count)
		{
			std::vector<std::pair<std::string, double>> sorted(a_totals.begin(), a_totals.end());
			std::ranges::sort(sorted, [](const auto& a, const auto& b) { return a.second > b.second; });
			std::vector<std::string> names;
			for (std::size_t i = 0; i < sorted.size() && i < a_count; ++i)
				names.push_back(sorted[i].first);
			return names;
		}

		/** @brief The D3D11 sections' names, the largest by time over the window first. */
		std::vector<std::string> D3D11Sections(const Session& a_session)
		{
			std::unordered_map<std::string, double> totals;
			for (const auto& frame : a_session.d3d11Frames)
				for (const auto& section : frame.sections)
					totals[section.name] += section.ms;
			return CaptureLargest(totals, totals.size());
		}

		CaptureGpuTables BuildGpuTables(const Session& a_session)
		{
			CaptureGpuTables tables;
			std::unordered_map<std::string, double> passTotals, subTotals;
			for (const auto& epoch : a_session.epochs)
				if (epoch.segment == CaptureSegment::MainOpaque)
					for (const auto& pass : epoch.passes) {
						if (pass.kind == CapturePassKind::Pass)
							passTotals[pass.name] += pass.exclusiveMs;
						else if (pass.kind == CapturePassKind::Sub)
							subTotals[pass.name] += pass.inclusiveMs;
					}
			tables.topPasses = CaptureLargest(passTotals, kCaptureTopPasses);
			tables.subRanges = CaptureLargest(subTotals, kCaptureTopSubRanges);
			for (const auto& epoch : a_session.epochs) {
				auto& frame = tables.byFrame[epoch.renderFrame];
				frame.allSpans += epoch.spanMs;
				for (std::size_t i = 0; i < kCaptureDclfSegmentCount; ++i)
					if (kCaptureDclfSegments[i].first == epoch.segment)
						frame.spans[i] += epoch.spanMs;
				if (epoch.segment != CaptureSegment::MainOpaque)
					continue;
				for (const auto& pass : epoch.passes) {
					if (pass.kind == CapturePassKind::Pass) {
						frame.mainOpaqueBusy += pass.exclusiveMs;
						for (std::size_t i = 0; i < tables.topPasses.size(); ++i)
							if (tables.topPasses[i] == pass.name)
								frame.topPasses[i] += pass.exclusiveMs;
					} else if (pass.kind == CapturePassKind::Sub) {
						for (std::size_t i = 0; i < tables.subRanges.size(); ++i)
							if (tables.subRanges[i] == pass.name)
								frame.subRanges[i] += pass.inclusiveMs;
					}
				}
			}
			return tables;
		}

		/**
		 * @brief One row per Present. The memory columns are read every 10th Present and carried between. The GPU columns are the
		 * epochs submitted under the row's render frame, empty where none was timed (plain D3D11, or before the GPU caught up).
		 * Plain D3D11's frame and section times are the last columns, only in its captures.
		 */
		std::string FramesCsv(const Session& a_session, const CaptureGpuTables& a_gpu)
		{
			std::string out =
				"frame,present_ms,dclf_render_thread_us,scene_lag_frames,epochs_not_ready,queued_coordinator,queued_preparation,"
				"queued_scene,queued_streaming,loading,running,cpu_pipeline,interior,vram_mb,budget_mb,non_local_mb,private_mb,working_set_mb,"
				"render_wait_ms,main_thread_cpu_ms,render_thread_cpu_ms,submit_thread_cpu_ms,gpu_clock_mhz,gpu_memory_clock_mhz,gpu_power_percent,"
				"gpu_temperature_c,render_frame,gpu_all_epochs_ms";
			for (const auto& [segment, name] : kCaptureDclfSegments)
				out += fmt::format(",gpu_{}_ms", name);
			out += ",gpu_main_opaque_busy_ms";
			for (const auto& name : a_gpu.topPasses)
				out += ",gpu_mo_" + CaptureColumnName(name) + "_ms";
			for (const auto& name : a_gpu.subRanges)
				out += ",gpu_mo_sub_" + CaptureColumnName(name) + "_ms";
			const auto sections = D3D11Sections(a_session);
			std::unordered_map<std::uint64_t, const GpuFrameTimer::Frame*> d3d11Frames;
			if (a_session.d3d11Timing) {
				out += ",gpu_d3d11_frame_ms";
				for (const auto& name : sections)
					out += ",gpu_d3d11_" + CaptureColumnName(name) + "_ms";
				for (const auto& frame : a_session.d3d11Frames)
					d3d11Frames[frame.renderFrame] = &frame;
			}
			out += '\n';
			auto inserter = std::back_inserter(out);
			for (const auto& f : a_session.frames) {
				fmt::format_to(inserter, "{},{:.3f},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{}", f.frame, f.presentMs, f.dclfUs, f.sceneLag, f.notReady,
					f.queued[0], f.queued[1], f.queued[2], f.queued[3], f.loading ? 1 : 0, f.running ? 1 : 0, f.cpuPipeline ? 1 : 0, f.interior ? 1 : 0, f.vramMB,
					f.budgetMB, f.nonLocalMB, f.privateMB, f.workingSetMB);
				fmt::format_to(inserter, ",{:.3f},{:.3f},{:.3f},{:.3f}", f.renderWaitMs, f.threadCpuMs[0], f.threadCpuMs[1], f.threadCpuMs[2]);
				// The driver's figures are empty where it does not report them.
				for (const auto value : { f.clocks.engineMHz, f.clocks.memoryMHz })
					out += value ? fmt::format(",{}", value) : std::string(",");
				for (const auto value : { f.clocks.powerPercent, f.clocks.temperatureC })
					out += value > 0.0f ? fmt::format(",{:.1f}", value) : std::string(",");
				fmt::format_to(inserter, ",{}", f.renderFrame);
				const auto gpu = a_gpu.byFrame.find(f.renderFrame);
				if (gpu == a_gpu.byFrame.end()) {
					out.append(2 + kCaptureDclfSegmentCount + a_gpu.topPasses.size() + a_gpu.subRanges.size(), ',');
				} else {
					const auto& g = gpu->second;
					fmt::format_to(inserter, ",{:.4f}", g.allSpans);
					for (const double span : g.spans)
						fmt::format_to(inserter, ",{:.4f}", span);
					fmt::format_to(inserter, ",{:.4f}", g.mainOpaqueBusy);
					for (std::size_t i = 0; i < a_gpu.topPasses.size(); ++i)
						fmt::format_to(inserter, ",{:.4f}", g.topPasses[i]);
					for (std::size_t i = 0; i < a_gpu.subRanges.size(); ++i)
						fmt::format_to(inserter, ",{:.4f}", g.subRanges[i]);
				}
				if (a_session.d3d11Timing) {
					const auto found = d3d11Frames.find(f.renderFrame);
					if (found == d3d11Frames.end())
						out.append(1 + sections.size(), ',');
					else {
						fmt::format_to(inserter, ",{:.4f}", found->second->ms);
						for (const auto& name : sections) {
							double ms = 0.0;
							for (const auto& section : found->second->sections)
								if (name == section.name)
									ms = section.ms;
							fmt::format_to(inserter, ",{:.4f}", ms);
						}
					}
				}
				out += '\n';
			}
			return out;
		}

		/** @brief Every timed range of every epoch in the window, one row each. Ranges under a microsecond (passes with nothing to do) are left out. */
		std::string GpuPassesCsv(const Session& a_session)
		{
			std::string out = "render_frame,segment,epoch,kind,pass,inclusive_ms,exclusive_ms,begin_ms\n";
			auto inserter = std::back_inserter(out);
			// An epoch's ordinal among its frame's epochs of the same segment (shadow views run several a frame).
			std::map<std::pair<std::uint64_t, CaptureSegment>, std::uint32_t> ordinals;
			for (const auto& epoch : a_session.epochs) {
				const auto ordinal = ordinals[{ epoch.renderFrame, epoch.segment }]++;
				const auto segment = CaptureCsvText(RenderGraphRuntime::SegmentName(epoch.segment));
				fmt::format_to(inserter, "{},{},{},span,,{:.4f},{:.4f},\n", epoch.renderFrame, segment, ordinal, epoch.spanMs, epoch.spanMs);
				for (const auto& pass : epoch.passes)
					if (pass.inclusiveMs >= 0.001)
						fmt::format_to(inserter, "{},{},{},{},{},{:.4f},{:.4f},{:.4f}\n", epoch.renderFrame, segment, ordinal, CaptureKindName(pass.kind),
							CaptureCsvText(pass.name), pass.inclusiveMs, pass.kind == CapturePassKind::Pass ? pass.exclusiveMs : pass.inclusiveMs, pass.beginMs);
			}
			return out;
		}

		/** @brief gpu-passes.csv from D3D11 timestamps: each frame's span, its sections' spans, and the CS passes in them. */
		std::string D3D11PassesCsv(const Session& a_session)
		{
			std::string out = "render_frame,segment,epoch,kind,pass,inclusive_ms,exclusive_ms\n";
			auto inserter = std::back_inserter(out);
			for (const auto& frame : a_session.d3d11Frames) {
				fmt::format_to(inserter, "{},Frame,0,span,,{:.4f},{:.4f}\n", frame.renderFrame, frame.ms, frame.ms);
				for (const auto& section : frame.sections)
					fmt::format_to(inserter, "{},{},0,span,,{:.4f},{:.4f}\n", frame.renderFrame, CaptureCsvText(section.name), section.ms, section.ms);
				for (const auto& range : frame.ranges)
					if (range.inclusiveMs >= 0.001)
						fmt::format_to(inserter, "{},{},0,pass,{},{:.4f},{:.4f}\n", frame.renderFrame, CaptureCsvText(range.section), CaptureCsvText(range.name),
							range.inclusiveMs, range.exclusiveMs);
			}
			return out;
		}

		/** @brief The p-th percentile of a_values (sorted here). */
		double CapturePercentile(std::vector<double>& a_values, std::size_t a_percent)
		{
			if (a_values.empty())
				return 0.0;
			std::ranges::sort(a_values);
			return a_values[(std::min)(a_values.size() - 1, a_values.size() * a_percent / 100)];
		}

		/** @brief Where the window's frame time went, the same for every graphics API: whether the render thread waited, and the GPU's clocks. */
		std::string FrameTimeSummary(const Session& a_session)
		{
			std::vector<double> presents;
			double present = 0.0, wait = 0.0, clock = 0.0, memoryClock = 0.0, power = 0.0, temperature = 0.0;
			std::array<double, 3> cpu{};
			std::size_t clocked = 0;
			for (const auto& f : a_session.frames) {
				presents.push_back(f.presentMs);
				present += f.presentMs;
				wait += f.renderWaitMs;
				for (std::size_t i = 0; i < cpu.size(); ++i)
					cpu[i] += f.threadCpuMs[i];
				if (!f.clocks.engineMHz)
					continue;
				++clocked;
				clock += f.clocks.engineMHz;
				memoryClock += f.clocks.memoryMHz;
				power += f.clocks.powerPercent;
				temperature += f.clocks.temperatureC;
			}
			if (presents.empty())
				return "No frame was presented in the window.\n\n";
			const double n = double(presents.size());
			std::string out = fmt::format(
				"Frame time over {} frames: mean {:.3f} ms ({:.1f} fps), p50 {:.3f}, p95 {:.3f} ms.\n"
				"The render thread waited {:.3f} ms per frame for the GPU or the display; near zero means the CPU set the frame rate.\n"
				"CPU time per frame: main thread {:.3f} ms, render thread {:.3f} ms, submission thread {:.3f} ms (zero without one; in D3D11 the main\n"
				"thread can be the render thread, and both then show the same time).\n",
				presents.size(), present / n, present > 0.0 ? 1000.0 * n / present : 0.0, CapturePercentile(presents, 50), CapturePercentile(presents, 95), wait / n,
				cpu[0] / n, cpu[1] / n, cpu[2] / n);
			out += clocked ? fmt::format("GPU: {:.0f} MHz, memory {:.0f} MHz, power {}, {:.0f} C.\n\n", clock / double(clocked), memoryClock / double(clocked),
								 power > 0.0 ? fmt::format("{:.1f}% of its limit", power / double(clocked)) : std::string("not reported"), temperature / double(clocked)) :
			                 std::string("GPU: the driver reports no clocks.\n\n");
			return out;
		}

		/** @brief gpu-summary.txt from D3D11 timestamps: per section and CS pass, the mean over the timed frames. */
		std::string D3D11Summary(const Session& a_session)
		{
			const auto& frames = a_session.d3d11Frames;
			std::string out = fmt::format(
				"DCLF capture GPU summary: render frames {} to {}, {} timed with D3D11 timestamps, {} missed since the request.\n"
				"Times are ms per timed frame. The frame runs from after one Present to before the next. Sections split it without gaps. Passes are\n"
				"Community Shaders' own work inside a section, exclusive of passes inside them; the rest of a section is the engine's.\n"
				"A GPU waiting for the CPU inside a section counts as that section's time, so compare these only where the render thread waited.\n",
				a_session.startRenderFrame, a_session.endRenderFrame, frames.size(), a_session.d3d11Missed);
			if (frames.empty())
				return out + "\nNo timed frame completed in the window.\n";
			const double perFrame = 1.0 / double(frames.size());
			std::vector<double> totals;
			double total = 0.0;
			std::unordered_map<std::string, double> sectionMs;
			std::map<std::string, std::map<std::string, std::pair<double, double>>> passes;  // by section, then name: exclusive, inclusive
			for (const auto& frame : frames) {
				totals.push_back(frame.ms);
				total += frame.ms;
				for (const auto& section : frame.sections)
					sectionMs[section.name] += section.ms;
				for (const auto& range : frame.ranges) {
					auto& pass = passes[range.section][range.name];
					pass.first += range.exclusiveMs;
					pass.second += range.inclusiveMs;
				}
			}
			out += fmt::format("\nFrame: {:.3f} ms; p50 {:.3f}, p95 {:.3f} ms\n", total * perFrame, CapturePercentile(totals, 50), CapturePercentile(totals, 95));
			for (const auto& name : D3D11Sections(a_session)) {
				out += fmt::format("\n{}: {:.3f} ms\n", name, sectionMs[name] * perFrame);
				std::vector<std::pair<std::string, std::pair<double, double>>> sorted(passes[name].begin(), passes[name].end());
				std::ranges::sort(sorted, [](const auto& a, const auto& b) { return a.second.first > b.second.first; });
				for (const auto& [pass, ms] : sorted)
					if (ms.first * perFrame >= 0.001)
						out += fmt::format("  pass        {:8.3f} excl {:8.3f} incl  {}\n", ms.first * perFrame, ms.second * perFrame, pass);
			}
			return out;
		}

		/** @brief The window's GPU time per epoch kind and per pass: per frame means over the window's render frames. */
		std::string GpuSummary(const Session& a_session)
		{
			const std::uint64_t frames = a_session.endRenderFrame >= a_session.startRenderFrame ? a_session.endRenderFrame - a_session.startRenderFrame + 1 : 1;
			std::string out = fmt::format(
				"DCLF capture GPU summary: render frames {} to {} ({} frames), {} timed epochs{}.\n"
				"Times are ms from the render graph's timestamps. Per frame: the total over the window divided by its {} frames. A span runs from an\n"
				"epoch's first pass's begin to its last pass's end on the graphics queue; exclusive time starts at the previous pass's end, so\n"
				"overlapping passes are not counted twice. Sub-ranges are parts of a pass (inside its time); barriers are batches around passes.\n"
				"The timestamps cost GPU time themselves, most of it between passes: each command list resets and copies its own, and on cards other\n"
				"than AMD's each range waits for its work. Compare modes by frame times from outside the capture.\n",
				a_session.startRenderFrame, a_session.endRenderFrame, frames, a_session.epochs.size(),
				a_session.epochsDropped ? fmt::format(" ({} more dropped past the capture's capacity)", a_session.epochsDropped) : std::string(), frames);
			struct PassTotal
			{
				double inclusive = 0.0, exclusive = 0.0;
				std::uint64_t count = 0;
			};
			struct SegmentTotal
			{
				std::uint64_t epochs = 0;
				double span = 0.0;
				std::unordered_map<std::uint64_t, double> frameSpans;
				std::map<std::pair<CapturePassKind, std::string>, PassTotal> passes;
			};
			std::map<CaptureSegment, SegmentTotal> segments;
			for (const auto& epoch : a_session.epochs) {
				auto& segment = segments[epoch.segment];
				++segment.epochs;
				segment.span += epoch.spanMs;
				segment.frameSpans[epoch.renderFrame] += epoch.spanMs;
				for (const auto& pass : epoch.passes) {
					auto& total = segment.passes[{ pass.kind, pass.name }];
					total.inclusive += pass.inclusiveMs;
					total.exclusive += pass.kind == CapturePassKind::Pass ? pass.exclusiveMs : pass.inclusiveMs;
					++total.count;
				}
			}
			std::vector<std::pair<CaptureSegment, const SegmentTotal*>> order;
			for (const auto& [segment, total] : segments)
				order.emplace_back(segment, &total);
			std::ranges::sort(order, [](const auto& a, const auto& b) { return a.second->span > b.second->span; });
			const double perFrame = 1.0 / double(frames);
			for (const auto& [segment, total] : order) {
				std::vector<double> spans;
				spans.reserve(total->frameSpans.size());
				for (const auto& [frame, span] : total->frameSpans)
					spans.push_back(span);
				const double longest = spans.empty() ? 0.0 : *std::ranges::max_element(spans);
				out += fmt::format("\n{}: {:.3f} ms span per frame, {:.2f} epochs per frame; in the {} frames it ran: p50 {:.3f}, p95 {:.3f}, max {:.3f} ms\n",
					RenderGraphRuntime::SegmentName(segment), total->span * perFrame, double(total->epochs) * perFrame, spans.size(), CapturePercentile(spans, 50),
					CapturePercentile(spans, 95), longest);
				std::vector<std::pair<std::pair<CapturePassKind, std::string>, PassTotal>> passes(total->passes.begin(), total->passes.end());
				std::ranges::sort(passes, [](const auto& a, const auto& b) { return a.second.exclusive > b.second.exclusive; });
				double busy = 0.0;
				for (const auto& [key, pass] : passes)
					if (key.first == CapturePassKind::Pass)
						busy += pass.exclusive;
				out += fmt::format("  in passes (exclusive): {:.3f} ms per frame\n", busy * perFrame);
				for (const auto& [key, pass] : passes) {
					if (pass.exclusive * perFrame < 0.001)
						continue;
					out += fmt::format("  {:<11} {:8.3f} excl {:8.3f} incl  {}\n", CaptureKindName(key.first), pass.exclusive * perFrame, pass.inclusive * perFrame, key.second);
				}
			}
			if (segments.empty())
				out += "\nNo timed epoch completed in the window.\n";
			return out;
		}

		/** @brief The main passes' pipeline statistics: per pass kind, the mean of each run's last results over the window's samples. */
		std::string PassStatsCsv(const Session& a_session)
		{
			std::string out = "pass,samples,runs,ranges_not_run,recordings";
			for (const auto* field : PassStatsCapture::kFieldNames)
				out += fmt::format(",{}_per_run", field);
			out += '\n';
			const auto& sum = a_session.passStatsSum;
			for (std::size_t kind = 0; kind < PassStatsCapture::kKindNames.size(); ++kind) {
				out += fmt::format("{},{},{},{},{}", PassStatsCapture::kKindNames[kind], a_session.passStatsSamples, sum.runs[kind], sum.notRun[kind], sum.recorded[kind]);
				for (std::size_t field = 0; field < PassStatsCapture::kFieldNames.size(); ++field)
					out += sum.runs[kind] ? fmt::format(",{:.0f}", double(sum.sums[kind][field]) / double(sum.runs[kind])) : std::string(",");
				out += '\n';
			}
			return out;
		}

		/**
		 * @brief Zips a_dir with Windows' tar.exe, from Windows 10 1803. Returns empty on success, or why not.
		 * The folder is archived by its name from its parent, so every entry is under "<capture name>/". Archived as "." from inside
		 * it, every entry started with "./", and Windows' Explorer cannot open a zip whose root folder is named ".".
		 */
		std::string Zip(const std::filesystem::path& a_dir, const std::filesystem::path& a_zip)
		{
			wchar_t system[MAX_PATH]{};
			GetSystemDirectoryW(system, MAX_PATH);
			const auto tar = std::filesystem::path(system) / L"tar.exe";
			if (!std::filesystem::exists(tar))
				return "tar.exe is not on this system";
			auto dir = a_dir.lexically_normal();
			if (!dir.has_filename())
				dir = dir.parent_path();
			std::wstring command = L"\"" + tar.wstring() + L"\" -a -c -f \"" + a_zip.wstring() + L"\" -C \"" + dir.parent_path().wstring() + L"\" \"" +
			                       dir.filename().wstring() + L"\"";
			STARTUPINFOW startup{ sizeof(startup) };
			PROCESS_INFORMATION process{};
			if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process))
				return fmt::format("tar.exe did not start (error {})", GetLastError());
			const auto waited = WaitForSingleObject(process.hProcess, 120'000);
			DWORD exitCode = 1;
			GetExitCodeProcess(process.hProcess, &exitCode);
			CloseHandle(process.hThread);
			CloseHandle(process.hProcess);
			if (waited != WAIT_OBJECT_0)
				return "tar.exe took longer than two minutes";
			return exitCode == 0 ? std::string{} : fmt::format("tar.exe failed (exit code {})", exitCode);
		}

		std::string Manifest(Session& a_session, std::string_view a_zipError)
		{
			json j;
			j["format"] = 1;
			j["capture"] = a_session.id;
			j["seconds"] = a_session.seconds;
			j["fromMenu"] = a_session.fromMenu;
			j["startFrame"] = a_session.startFrame;
			j["endFrame"] = a_session.endFrame;
			j["renderFrames"] = { a_session.startRenderFrame, a_session.endRenderFrame };
			j["gpuEpochs"] = a_session.epochs.size();
			j["gpuEpochsDropped"] = a_session.epochsDropped;
			j["gpuD3D11Frames"] = a_session.d3d11Frames.size();
			j["passStatsSamples"] = a_session.passStatsSamples;
			j["started"] = std::format("{:%Y-%m-%d %H:%M:%S} UTC", std::chrono::floor<std::chrono::seconds>(a_session.startWall));
			j["windowSeconds"] = std::chrono::duration<double>(a_session.end - a_session.start).count();
			j["frames"] = a_session.frames.size();
			j["framesDropped"] = a_session.framesDropped;
			json sections = json::object();
			{
				std::lock_guard lock(a_session.notesMutex);
				for (const auto& [name, state] : a_session.sections)
					sections[name] = state;
			}
			j["sections"] = std::move(sections);
			if (!a_zipError.empty())
				j["zip"] = a_zipError;
			return j.dump(1);
		}
	}

	std::string Redact(std::string a_text)
	{
		static const std::string profile = [] {
			wchar_t value[MAX_PATH]{};
			const auto length = GetEnvironmentVariableW(L"USERPROFILE", value, MAX_PATH);
			return length && length < MAX_PATH ? Lower(Util::PathHelpers::ToUtf8(std::filesystem::path(value))) : std::string{};
		}();
		if (profile.empty())
			return a_text;
		ReplaceAll(a_text, profile, "%USERPROFILE%");
		auto forward = profile;
		std::ranges::replace(forward, '\\', '/');
		ReplaceAll(a_text, forward, "%USERPROFILE%");
		return a_text;
	}

	std::filesystem::path Package(Session& a_session, std::string& a_error)
	{
		auto& s = a_session;
		const auto gpu = BuildGpuTables(s);
		Write(s, s.dir / "frames.csv", FramesCsv(s, gpu), "frames.csv");
		if (s.gpuTiming) {
			Write(s, s.dir / "gpu-passes.csv", GpuPassesCsv(s), "gpu-passes.csv");
			Write(s, s.dir / "gpu-summary.txt", FrameTimeSummary(s) + GpuSummary(s), "gpu-summary.txt");
		} else if (s.d3d11Timing) {
			Write(s, s.dir / "gpu-passes.csv", D3D11PassesCsv(s), "gpu-passes.csv");
			Write(s, s.dir / "gpu-summary.txt", FrameTimeSummary(s) + D3D11Summary(s), "gpu-summary.txt");
		} else {
			s.Note("gpu-passes.csv", "skipped: no GPU timings this session");
			Write(s, s.dir / "gpu-summary.txt", FrameTimeSummary(s) + "No GPU timings this session.\n", "gpu-summary.txt");
		}
		if (s.passStats) {
			if (s.passStatsSum.available) {
				Write(s, s.dir / "pass-stats.csv", PassStatsCsv(s), "pass-stats.csv");
				s.Note("pass-stats.csv ranges", fmt::format("{} run ranges used, {} runs refused one", s.passStatsSum.rangesUsed, s.passStatsSum.rangesRefused));
			} else
				s.Note("pass-stats.csv", "skipped: no pipeline statistics query pool on this device");
		}
		// Every pipeline and stage DCLF made this session: pipelines.csv names the shaders a GPU profile shows, with the check of each
		// fragment stage against its depth state; stages.csv has the defines that compile each stage again.
		Write(s, s.dir / "pipelines.csv", PipelineCensus::Census().PipelinesCsv(), "pipelines.csv");
		Write(s, s.dir / "stages.csv", PipelineCensus::Census().StagesCsv(), "stages.csv");
		s.Note("pipelines.csv findings", fmt::format("{} pipelines with a depth test defect (logged as warnings), {} without early tests that could have them",
											 PipelineCensus::Census().Findings(), PipelineCensus::Census().Advisories()));
		s.Note("driver pipeline statistics", ::Switches::IsSet("DXVK_PIPELINE_STATS") ?
		                                         "on: PipelineStats lines in logs/CommunityShaders.log, named as in pipelines.csv" :
		                                         "off: set DXVK_PIPELINE_STATS=1 (or take an AMD profile capture) to log them");
		Write(s, s.dir / "environment.json", Redact(s.environment), "environment.json");
		Write(s, s.dir / "features.json", s.features, "features.json");
		Write(s, s.dir / "settings.json", Redact(s.settings), "settings.json");
		Write(s, s.dir / "modules.txt", Modules(), "modules.txt");
		std::uint32_t cell = 0;
		if (s.mainThread.valid() && s.mainThread.wait_for(std::chrono::seconds(5)) == std::future_status::ready) {
			try {
				const auto info = s.mainThread.get();
				cell = info.cell;
				Write(s, s.dir / "loadorder.txt", info.loadOrder, "loadorder.txt");
				Write(s, s.dir / "location.json", info.location, "location.json");
			} catch (const std::exception& e) {
				s.Note("loadorder.txt", fmt::format("failed: {}", e.what()));
			}
		} else
			s.Note("loadorder.txt", "skipped: the main thread did not answer within 5 s");
		// The portal dump and the room placements of the player's cell. With neither, the file is left out.
		if (!s.portals.empty() || Features::Portals::CaptureDump::HasPlacements(cell)) {
			auto text = s.portals.empty() ? fmt::format("DCLF capture {}: no portal dump: {}.\n", s.id, s.portalsAbsent) : std::move(s.portals);
			text += "\n[room placements]\n" + Features::Portals::CaptureDump::PlacementText(cell);
			Write(s, s.dir / "portals.txt", text, "portals.txt");
		} else
			s.Note("portals.txt", "skipped: " + s.portalsAbsent);
		// The portal history: a row per frame of the window, and the roots tested against each frame's programs and drawn camera.
		if (s.portalHistory) {
			std::error_code error;
			std::filesystem::create_directories(s.dir / "portals", error);
			try {
				for (const auto& [name, text] : Features::Portals::History::Files(*s.portalHistory))
					Write(s, s.dir / "portals" / name, text, "portals/" + name);
			} catch (const std::exception& e) {
				s.Note("portals/", fmt::format("failed: {}", e.what()));
			}
			s.portalHistory.reset();
		} else
			s.Note("portals/", "skipped: no portal history was recorded");
		// The main camera's culling per frame, from before the capture's start to its end.
		if (!s.cullHistory.empty()) {
			std::error_code error;
			std::filesystem::create_directories(s.dir / "cull", error);
			for (const auto& [name, text] : s.cullHistory)
				Write(s, s.dir / "cull" / name, text, "cull/" + name);
			s.cullHistory = {};
		}
		// The screen buffers' sizes and pictures, the findings in screen/summary.txt.
		if (s.screen) {
			std::error_code error;
			for (const auto* sub : { "before", "used", "detail", "surface" })
				std::filesystem::create_directories(s.dir / "screen" / sub, error);
			try {
				for (const auto& [name, bytes] : Screen::Files(*s.screen))
					Write(s, s.dir / "screen" / name, bytes, "screen/" + name);
			} catch (const std::exception& e) {
				s.Note("screen/", fmt::format("failed: {}", e.what()));
			}
			s.screen.reset();
		}

		// The logs beside CommunityShaders.log, DXVK's with its device fault dump, and the switch files.
		if (const auto logDir = logger::log_directory()) {
			std::error_code error;
			for (const auto& entry : std::filesystem::directory_iterator(*logDir, error)) {
				if (!entry.is_regular_file())
					continue;
				const auto name = Lower(entry.path().filename().string());
				const bool text = name == "communityshaders.log" || name.ends_with("_d3d11.log") || name.ends_with("_dxgi.log") ||
				                  name == "communityshaders-dclf.ini" || name == "communityshaders.env";
				// The watchdog's hang reports, with every thread's stack from when the render thread stopped presenting.
				const bool hangReport = name.starts_with("communityshaders-hang-") && name.ends_with(".txt");
				if (text || hangReport)
					CopyLog(s, entry.path(), true);
				else if (name.ends_with("_device_fault.bin"))
					CopyLog(s, entry.path(), false);
			}
		}
		// The tee wrote capture.log, so redact it in place.
		if (auto text = ReadClipped(s.dir / "capture.log", kLogHead * 64, 0))
			Write(s, s.dir / "capture.log", Redact(std::move(*text)), "capture.log");
		// The AMD GPU capture's profile, memory trace or crash dumps, and its tool's output.
		Radeon::Package(s);

		const auto zip = std::filesystem::path(s.dir).concat(".zip");
		Write(s, s.dir / "manifest.json", Manifest(s, {}), "manifest.json");
		if (const auto zipError = Zip(s.dir, zip); !zipError.empty()) {
			a_error = zipError + "; the capture is left as a folder";
			Write(s, s.dir / "manifest.json", Manifest(s, zipError), "manifest.json");
			return s.dir;
		}
		std::error_code error;
		std::filesystem::remove_all(s.dir, error);
		if (s.fromMenu) {
			// Ready to paste into a message, and shown in Explorer.
			Util::CopyFileToClipboard(zip);
			std::wstring arguments = L"/select,\"" + zip.wstring() + L"\"";
			ShellExecuteW(nullptr, L"open", L"explorer.exe", arguments.c_str(), nullptr, SW_SHOWNORMAL);
		}
		return zip;
	}
}
