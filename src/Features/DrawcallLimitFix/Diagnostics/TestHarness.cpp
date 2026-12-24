// DCLF's test commands ("dclf:<name>=<arg>") and waits, registered with the test runner when DCLF installs.
#include "SceneRenderer/EngineAccess/Capture/LoadedCapture.h"
#include "SceneRenderer/Settings/Toggles.h"
#include "Utils/Zones.h"
#include "TestHarness.h"
#include "Testing/Testing.h"
#include "EnginePorts/Bink/Bink.h"
#include "Snapshot/EngineReads.h"

#include "Vram/MemProbe.h"
#include "Vram/SpillLab.h"
#include "SceneRenderer/Gpu/Pipelines/ShaderPrograms.h"
#include "SceneRenderer/Gpu/ScenePublish.h"
#include "SceneRenderer/Render/Epochs/GraphConditions.h"
#include "SceneRenderer/Render/Readback/Readbacks.h"
#include "SceneRenderer/Render/Resources/Helpers.h"
#include "SceneRenderer/Render/Snapshot/ViewBatches.h"
#include "SceneRenderer/Extensions/MaterialWrites.h"
#include "SceneRenderer/Scene/Coordinator/Coordinator.h"
#include "SceneRenderer/Scene/FrameView/FrameView.h"
#include "SceneRenderer/Settings/Switches.h"
#include "Features/DrawcallLimitFix/Diagnostics/PlayerParity.h"
#include "Features/DrawcallLimitFix/Diagnostics/Scene/FrameAudit.h"
#include "Features/DrawcallLimitFix/Diagnostics/TelemetryProfile.h"
#include "CSEditor/EditorWindow.h"
#include "Features/HDRDisplay.h"
#include "Features/PostProcessing.h"
#include "Features/ScreenshotFeature.h"
#include "Features/Upscaling.h"
#include "Globals.h"
#include "Menu.h"

#include <Tracy/Tracy.hpp>
#include "EnginePorts/Tripwire/Tripwire.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "ShaderCache.h"
#include "State.h"
#include "Vram/VramLedger.h"
#include "Features/DrawcallLimitFix/Features/ShadowMask/ShadowMask.h"
#include "Features/DrawcallLimitFix/Features/Shadows/Native/SunReuse.h"
#include "Features/DrawcallLimitFix/Features/TextureStreaming/TextureStreaming.h"
#include "TextureStreaming/Census.h"
#include "EnginePorts/Textures/TextureFeedback.h"
#include "TextureStreaming/Streamer.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"


#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace DCLF
{
	namespace
	{
		// Texture streaming commands. tex-stats, tex-force=<top or -1>, tex-distance and tex-feedback=<0|1>, tex-budget=<MiB, 0 for driver>,
		// tex-offset=<mips>, tex-dump=<name> to texture-<name>.tsv, and tex-census, which needs CS_TEX_CENSUS=1.
		bool RunTextureStreamingCommand(const std::string& a_command)
		{
			if (a_command == "dclf:tex-stats") {
				const auto stats = TextureStreaming::GetStats();
				logger::info("[TextureStreaming] {} textures ({} with windows, {} pinned, {} full for native draws), {} MiB resident, {} MiB wanted, of {} MiB; {} windows built ({} upgrades, {} downgrades, {} under pressure asked), {} MiB read, {} notes, {} feedback reports ({} finer than distance), {} failed, {} bound before their base, {} needed their storage, {} left to the engine",
					stats.textures, stats.withWindow, stats.pinned, stats.nativeFull, stats.residentBytes >> 20, stats.wantedBytes >> 20, stats.fullBytes >> 20, stats.windowsBuilt, stats.upgrades, stats.downgrades, stats.pressureDowngrades,
					stats.bytesRead >> 20, stats.noted, stats.feedbackReported, stats.feedbackFiner, stats.loadFailures, stats.safetyNetLoads, stats.storageFills, stats.passedThrough);
				logger::info("[TextureStreaming] target {} of budget {} MiB (card {}, driver {}): {} used, {} of it in system memory, {} not windows ({} outside DXVK), {} allowed for windows, {} wanted, {} of that on screen; pulled back {:.2f} mips by distance, {:.2f} on screen; {} textures on screen coarser than asked for",
					stats.targetBytes >> 20, stats.budgetBytes >> 20, stats.cardBytes >> 20, stats.driverBudgetBytes >> 20, stats.usedBytes >> 20, stats.overflowBytes >> 20, stats.otherBytes >> 20, stats.outsideBytes >> 20, stats.allowanceBytes >> 20, stats.wantedBytes >> 20, stats.visibleBytes >> 20, stats.distancePullback, stats.visiblePullback, stats.behind);
				const auto readback = TextureFeedback::TakeReadbackStats();
				logger::info("[TextureStreaming] feedback readback since the last report: {} copies read, {:.1f} frames old on average when read, {} at most", readback.reads,
					readback.reads ? double(readback.ageFrames) / double(readback.reads) : 0.0, readback.maxAge);
				logger::info("[TextureStreaming] left to the engine: {} loads, {} of them failed", stats.passedThrough, stats.engineFailures);
				logger::info("[TextureStreaming] builds: {} first windows (read {} ms, create {} ms in all), {} later (read {} ms, create {} ms in all)", stats.baseBuilds, stats.baseReadMicroseconds / 1000,
					stats.baseCreateMicroseconds / 1000, stats.otherBuilds, stats.otherReadMicroseconds / 1000, stats.otherCreateMicroseconds / 1000);
				logger::info("[TextureStreaming] render graph windows: {} made, installed in {} frames", stats.graphWindows, stats.graphInstallFrames);
				return true;
			}
			if (a_command.rfind("dclf:tex-force=", 0) == 0) {
				TextureStreaming::ForceTop(std::atoi(a_command.c_str() + 15));
				return true;
			}
			if (a_command == "dclf:tex-dump" || a_command.rfind("dclf:tex-dump=", 0) == 0) {
				const auto name = a_command.size() > 14 ? a_command.substr(14) : std::string("dump");
				if (const auto directory = SKSE::log::log_directory())
					TextureStreaming::RequestDump(*directory / std::format("texture-{}.tsv", name));
				Features::Streaming::ReportBindings();
				return true;
			}
			if (a_command.rfind("dclf:tex-offset=", 0) == 0) {
				auto settings = TextureStreaming::GetSettings();
				settings.visibleOffset = static_cast<float>(std::atof(a_command.c_str() + 16));
				TextureStreaming::SetSettings(settings);
				return true;
			}
			if (a_command.rfind("dclf:tex-budget=", 0) == 0) {
				auto settings = TextureStreaming::GetSettings();
				settings.budgetMB = static_cast<std::uint32_t>(std::atoi(a_command.c_str() + 16));
				TextureStreaming::SetSettings(settings);
				return true;
			}
			if (a_command.rfind("dclf:tex-distance=", 0) == 0 || a_command.rfind("dclf:tex-feedback=", 0) == 0) {
				auto settings = TextureStreaming::GetSettings();
				(a_command[9] == 'd' ? settings.distance : settings.feedback) = a_command.back() != '0';
				TextureStreaming::SetSettings(settings);
				return true;
			}
			if (a_command == "dclf:tex-census") {
				const auto path = TextureStreaming::Census::WriteJson(logger::log_directory().value_or(std::filesystem::path{}));
				logger::info("[DCLF] Texture census written to {}", path.string());
				return true;
			}
			return false;
		}
	}
}

namespace DCLF
{
	namespace
	{
		/** @brief Runs one "dclf:<name>=<arg>" line. Returns false with a_error set for an unknown name. A bad argument is logged and ignored. */
		bool RunDclfCommand(const std::string& a_command, SceneRenderer::ToggleSet& a_toggles, std::string& a_error)
		{
			const std::string& command = a_command;
			// Timing runs find their phases in the Tracy capture by this zone.
			DCLF_ZONE("CS.DCLF.TestCommand");
			ZoneText(command.data(), command.size());
			// "dclf:compat=0|1" toggles the compatibility monitor. "dclf:compat-report" writes its report.
			if (command == "dclf:compat=0" || command == "dclf:compat=1") {
				Diagnostics::PlayerParity::Request(command == "dclf:compat=1");
				return true;
			}
			// "dclf:fade-track=1|0" starts or stops the fade track, "dclf:fade-track=report" logs its counts (Readbacks.h, FadeTrack).
			if (command == "dclf:fade-track=1" || command == "dclf:fade-track=0") {
				Draws::FadeTrack::Enable(command.back() == '1');
				return true;
			}
			if (command == "dclf:fade-track=report") {
				Draws::FadeTrack::Report();
				return true;
			}
			if (command == "dclf:compat-report") {
				logger::info("[DCLF] test command: compatibility report {}", Diagnostics::PlayerParity::WriteReport());
				return true;
			}
			// "dclf:foreign-write=<n>" fakes a foreign plugin's write for the monitor to find. It stores the alpha threshold of up to n
			// nearby alpha-tested geometries straight into the property on the main thread, where no hook sees it.
			if (command.rfind("dclf:foreign-write=", 0) == 0) {
				const auto wanted = static_cast<std::uint32_t>(std::strtoul(command.c_str() + 19, nullptr, 10));
				if (auto* tasks = SKSE::GetTaskInterface())
					tasks->AddTask([wanted] {
						auto* tes = CS_ENGINE_READ(TES, Other, RE::TES::GetSingleton());
						auto* player = CS_ENGINE_READ(Player, Other, RE::PlayerCharacter::GetSingleton());
						if (!tes || !player)
							return;
						std::uint32_t written = 0;
						tes->ForEachReferenceInRange(player, 4096.0f, [&](RE::TESObjectREFR* a_reference) {
							auto* root = a_reference && a_reference != player ? a_reference->Get3D() : nullptr;
							if (!root)
								return RE::BSContainer::ForEachResult::kContinue;
							RE::BSVisit::TraverseScenegraphGeometries(root, [&](RE::BSGeometry* a_geometry) {
								auto* alpha = a_geometry->GetGeometryRuntimeData().alphaProperty.get();
								if (!alpha)
									return RE::BSVisit::BSVisitControl::kContinue;
								alpha->alphaThreshold = static_cast<std::uint8_t>(alpha->alphaThreshold ^ 1);
								const auto* file = a_reference->GetFile(0);
								logger::info("[DCLF] test command: foreign write, alpha threshold of '{}' under reference {:08X} ({}) now {}", a_geometry->name.c_str(),
									a_reference->GetFormID(), file ? file->GetFilename() : "created in game", alpha->alphaThreshold);
								++written;
								return RE::BSVisit::BSVisitControl::kStop;
							});
							return written < wanted ? RE::BSContainer::ForEachResult::kContinue : RE::BSContainer::ForEachResult::kStop;
						});
					});
				return true;
			}
			// "dclf:reset3d=<n>" rebuilds the 3D of the n nearest loaded actors other than the player (Actor::DoReset3D), so their old
			// skeletons, skins and worn weapons are released while DCLF may still keep geometry from them. The lifetime-churn config
			// uses it with CS_DCLF_LIFETIME_CHECK. On the main thread.
			if (command.rfind("dclf:reset3d=", 0) == 0) {
				const auto wanted = static_cast<std::uint32_t>(std::strtoul(command.c_str() + 13, nullptr, 10));
				if (auto* tasks = SKSE::GetTaskInterface())
					tasks->AddTask([wanted] {
						auto* tes = CS_ENGINE_READ(TES, Other, RE::TES::GetSingleton());
						auto* player = CS_ENGINE_READ(Player, Other, RE::PlayerCharacter::GetSingleton());
						if (!tes || !player)
							return;
						std::uint32_t reset = 0;
						tes->ForEachReferenceInRange(player, 4096.0f, [&](RE::TESObjectREFR* a_reference) {
							auto* actor = a_reference && a_reference != player ? a_reference->As<RE::Actor>() : nullptr;
							if (!actor || !actor->Get3D())
								return RE::BSContainer::ForEachResult::kContinue;
							actor->DoReset3D(false);
							logger::info("[DCLF] test command: reset 3D of actor {:08X}", actor->GetFormID());
							++reset;
							return reset < wanted ? RE::BSContainer::ForEachResult::kContinue : RE::BSContainer::ForEachResult::kStop;
						});
					});
				return true;
			}
			// "dclf:actor-alpha=<alpha>:<n>" calls Actor::SetAlpha on the n nearest loaded actors other than the player, as a script's
			// SetAlpha does. On the main thread.
			if (command.rfind("dclf:actor-alpha=", 0) == 0) {
				char* end = nullptr;
				const float alpha = std::strtof(command.c_str() + 17, &end);
				const auto wanted = end && *end == ':' ? static_cast<std::uint32_t>(std::strtoul(end + 1, nullptr, 10)) : 1u;
				if (auto* tasks = SKSE::GetTaskInterface())
					tasks->AddTask([alpha, wanted] {
						auto* tes = CS_ENGINE_READ(TES, Other, RE::TES::GetSingleton());
						auto* player = CS_ENGINE_READ(Player, Other, RE::PlayerCharacter::GetSingleton());
						if (!tes || !player)
							return;
						std::uint32_t set = 0;
						tes->ForEachReferenceInRange(player, 4096.0f, [&](RE::TESObjectREFR* a_reference) {
							auto* actor = a_reference && a_reference != player ? a_reference->As<RE::Actor>() : nullptr;
							if (!actor || !actor->Get3D())
								return RE::BSContainer::ForEachResult::kContinue;
							actor->SetAlpha(alpha);
							logger::info("[DCLF] test command: alpha {:.2f} on actor {:08X}", alpha, actor->GetFormID());
							++set;
							return set < wanted ? RE::BSContainer::ForEachResult::kContinue : RE::BSContainer::ForEachResult::kStop;
						});
					});
				return true;
			}
			// "dclf:script-fade=disable:<n>" disables the n nearest static references with a fade node through Papyrus Disable's
			// implementation with a fade (SE 56037 / AE 56491); "dclf:script-fade=enable" enables them through Papyrus Enable's
			// (SE 56038 / AE 56492), which resets the 3D's LOD type of 9 inline, and logs each root's type after it. On the main thread.
			if (command.rfind("dclf:script-fade=", 0) == 0) {
				const std::string what = command.substr(17);
				const bool disable = what.rfind("disable:", 0) == 0;
				if (!disable && what != "enable") {
					logger::warn("[DCLF] test command {}: expected disable:<n> or enable", command);
					return true;
				}
				const auto wanted = disable ? static_cast<std::uint32_t>(std::strtoul(what.c_str() + 8, nullptr, 10)) : 0u;
				if (auto* tasks = SKSE::GetTaskInterface())
					tasks->AddTask([disable, wanted] {
						using Impl = bool (*)(RE::TESObjectREFR*, bool, bool, void*, std::uint32_t);
						static REL::Relocation<Impl> disableImpl{ REL::RelocationID(56037, 56491) };
						static REL::Relocation<Impl> enableImpl{ REL::RelocationID(56038, 56492) };
						static std::vector<RE::ObjectRefHandle> faded;
						const auto typeOf = [](RE::TESObjectREFR* a_reference) {
							auto* root = a_reference ? a_reference->Get3D() : nullptr;
							auto* fade = root ? root->AsFadeNode() : nullptr;
							return fade ? static_cast<int>(*reinterpret_cast<const std::uint8_t*>(reinterpret_cast<const std::byte*>(fade) + 0x153) & 0xF) : -1;
						};
						if (!disable) {
							for (const auto& handle : faded)
								if (const auto reference = handle.get()) {
									enableImpl(reference.get(), true, false, nullptr, 0);
									logger::info("[DCLF] test command: script enable of {:08X}, LOD type now {}", reference->GetFormID(), typeOf(reference.get()));
								}
							faded.clear();
							return;
						}
						auto* tes = CS_ENGINE_READ(TES, Other, RE::TES::GetSingleton());
						auto* player = CS_ENGINE_READ(Player, Other, RE::PlayerCharacter::GetSingleton());
						if (!tes || !player)
							return;
						std::vector<std::pair<float, RE::TESObjectREFR*>> candidates;
						tes->ForEachReferenceInRange(player, 1500.0f, [&](RE::TESObjectREFR* a_reference) {
							if (a_reference && a_reference != player && !a_reference->IsDisabled() && !a_reference->As<RE::Actor>() && typeOf(a_reference) >= 0)
								candidates.emplace_back(a_reference->GetPosition().GetSquaredDistance(player->GetPosition()), a_reference);
							return RE::BSContainer::ForEachResult::kContinue;
						});
						std::ranges::sort(candidates, {}, &std::pair<float, RE::TESObjectREFR*>::first);
						for (std::size_t i = 0; i < candidates.size() && faded.size() < wanted; ++i) {
							auto* reference = candidates[i].second;
							disableImpl(reference, true, false, nullptr, 0);
							faded.push_back(reference->GetHandle());
							logger::info("[DCLF] test command: script disable with a fade of {:08X}, LOD type now {}", reference->GetFormID(), typeOf(reference));
						}
					});
				return true;
			}
			// "dclf:player-dump=<label>" logs every geometry of the player's third-person 3D: its property's flags, its material's kind and
			// diffuse, and its phases in the frame's DCLF set (member or waiting). On the main thread.
			if (command.rfind("dclf:player-dump=", 0) == 0) {
				if (auto* tasks = SKSE::GetTaskInterface())
					tasks->AddTask([label = command.substr(17)] {
						auto* player = CS_ENGINE_READ(Player, Other, RE::PlayerCharacter::GetSingleton());
						auto* root = player ? player->Get3D(false) : nullptr;
						if (!root)
							return;
						const auto set = Scene::FrameView::Get().FrameClaims();
						std::uint32_t count = 0;
						RE::BSVisit::TraverseScenegraphGeometries(root, [&](RE::BSGeometry* a_geometry) {
							const auto* property = a_geometry->GetGeometryRuntimeData().shaderProperty.get();
							const auto* lighting = property ? netimmerse_cast<const RE::BSLightingShaderProperty*>(property) : nullptr;
							const auto* material = lighting ? static_cast<const RE::BSLightingShaderMaterialBase*>(lighting->material) : nullptr;
							const auto* diffuse = material ? material->diffuseTexture.get() : nullptr;
							bool hidden = false;
							for (const RE::NiAVObject* o = a_geometry; o; o = o->parent)
								hidden = hidden || o->GetFlags().any(RE::NiAVObject::Flag::kHidden);
							const auto pending = set ? set->pending.find(a_geometry) : decltype(set->pending.end()){};
							logger::info("[DCLF] player dump {}: '{}' type {} {}{} flags {:016X} material {} feature {} refraction {:.2f} diffuse {} (renderer {}) phases {:02X} pending {:02X}{}",
								label, a_geometry->name.c_str() ? a_geometry->name.c_str() : "", static_cast<int>(a_geometry->GetType().get()),
								property ? property->GetRTTI()->GetName() : "no property", lighting && lighting->effectData ? " with effect data" : "",
								property ? property->flags.underlying() : 0ull, static_cast<const void*>(material), material ? static_cast<int>(material->GetFeature()) : -1,
								material ? material->refractionPower : 0.0f, static_cast<const void*>(diffuse),
								diffuse && static_cast<const RE::NiSourceTexture*>(diffuse)->rendererTexture ? "yes" : "no",
								set ? set->PhasesOf(a_geometry) : 0, set && pending != set->pending.end() ? pending->second : 0, hidden ? ", hidden" : "");
							++count;
							return RE::BSVisit::BSVisitControl::kContinue;
						});
						logger::info("[DCLF] player dump {}: {} geometries", label, count);
					});
				return true;
			}
			// "dclf:shadow-map-watch=0|1" turns the sun maps' watch on or off (Features/ShadowMask, SetMapWatch).
			if (command.rfind("dclf:shadow-map-watch=", 0) == 0) {
				Features::ShadowMask::SetMapWatch(command.substr(22) != "0");
				return true;
			}
			// "dclf:slot-table=<name>" writes the object slots by name into the run folder, as a capture's slots.txt.
			if (command.rfind("dclf:slot-table=", 0) == 0) {
				const auto path = ::Testing::RunDirectory() / (command.substr(16) + ".txt");
				if (!Diagnostics::WriteSlotTable(path))
					a_error = fmt::format("{}: could not write {}", command, path.string());
				return true;
			}
			// "dclf:sun-reuse=0|1" draws the far sun cascades every frame, or reuses their maps (Features/Shadows/Native/SunReuse.h).
			if (command.rfind("dclf:sun-reuse=", 0) == 0) {
				Features::Shadows::Native::SetSunReuse(command.substr(15) != "0");
				return true;
			}
			// "dclf:shadow-min-texels=<texels>" sets the sun cascades' size cull, 0 for off.
			if (command.rfind("dclf:shadow-min-texels=", 0) == 0) {
				SceneRenderer::Draws::shadowMinTexels.store(std::strtof(command.c_str() + 23, nullptr), std::memory_order_relaxed);
				return true;
			}
			// "dclf:cull=off|frustum|occlusion" sets GPU culling's live mode.
			if (command.rfind("dclf:cull=", 0) == 0) {
				const std::string value = command.substr(10);
				a_toggles.cullMode = value == "occlusion" ? 2 : value == "frustum" ? 1 : 0;
				return true;
			}
			// "dclf:pipeline=auto|gpu|cpu" applies with the revision that carries it. Also cpu-record=serial|indirect and cpu-batch, which
			// applies from the next snapshot.
			if (command.rfind("dclf:pipeline=", 0) == 0) {
				if (const auto pipeline = SceneRenderer::PipelineOf(command.substr(14)))
					a_toggles.pipeline = *pipeline;
				else
					a_error = fmt::format("{}: not a pipeline (auto, gpu, cpu)", command);
				return true;
			}
			if (command.rfind("dclf:cpu-batch=", 0) == 0) {
				SceneRenderer::Draws::SetBatchLanes(static_cast<std::uint32_t>(std::strtoul(command.c_str() + 15, nullptr, 10)));
				return true;
			}
			if (command.rfind("dclf:cpu-record=", 0) == 0) {
				const auto record = command.substr(16);
				a_toggles.cpuRecord = record == "serial" ? 0 : 2;
				return true;
			}
			// "dclf:loaded-capture=<0|1>": references captured on their loader threads, or every attach captures its subtree.
			if (command.rfind("dclf:loaded-capture=", 0) == 0) {
				SceneRenderer::LoadedCapture::Enable(command.substr(20) != "0");
				return true;
			}
			if (RunTextureStreamingCommand(command))
				return true;
			// "dclf:<toggle name>=<0|1>" sets a live toggle as the menu does.
			if (command.rfind("dclf:", 0) == 0) {
				const auto equals = command.find('=');
				const auto name = command.substr(5, equals == std::string::npos ? std::string::npos : equals - 5);
				const bool on = equals != std::string::npos && command.substr(equals + 1) != "0";
				bool found = false;
				for (const auto& info : SceneRenderer::ToggleTable())
					if (info.name == name) {
						SceneRenderer::SetToggleValue(a_toggles, info, on);
						found = true;
					}
				if (!found)
					a_error = fmt::format("no DCLF command or toggle named '{}'", name);
				return found;
			}
			a_error = fmt::format("'{}' is not a DCLF command", command);
			return false;
		}
	}

	void RegisterTestCommands()
	{
		Testing::RegisterCommandPrefix("dclf:", [](const std::string& a_name, const std::string& a_arg, std::string& a_error) {
			// A toggle command edits a copy of the requested set. Committing writes the toggles' setting, so it takes effect with its
			// revision. Other commands leave the set as it was, which is no event.
			auto toggles = SceneRenderer::Toggles::Get().Requested();
			const bool ran = RunDclfCommand(a_arg.empty() ? a_name : a_name + "=" + a_arg, toggles, a_error);
			SceneRenderer::Toggles::Get().Commit(toggles, "cs-test");
			return ran;
		});
		// "settled" waits until frames draw under the requested toggles. Immediate with the feature off.
		Testing::RegisterWait("settled", [] {
			if (globals::state->IsFeatureDisabled("DrawcallLimitFix"))
				return true;
			const auto& requested = SceneRenderer::Toggles::Get().Requested();
			return SceneRenderer::Toggles::Get().Frame() == requested &&
			       SceneRenderer::Draws::GraphBuiltForCpu() == SceneRenderer::Draws::CpuPipelineForCell(requested, SceneRenderer::Draws::AttachedGraphConditions().interior);
		});
		Testing::RegisterExitReport([] {
			const auto moves = SceneRenderer::Extensions::TransformMoveStats();
			logger::info("[DCLF] transform moves at exit: {} spilled (allocated past the queue), {} dropped while no build drained", moves.spilled, moves.dropped);
		});
	}
}
