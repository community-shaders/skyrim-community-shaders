#include "I18n/I18n.h"
#include "Presets.h"
#include "Session.h"
#include <RE/M/Misc.h>
#include <cmath>

namespace SkinPaint
{
	namespace Picker
	{
		std::atomic_bool open{}, attached{}, pending{};
		std::atomic_uint generation{}, attempts{};
		constexpr const char* panelsPath = "_root.RaceSexMenuBaseInstance.RaceSexPanelsInstance";
		class Bridge final : public RE::GFxFunctionHandler
		{
		public:
			explicit Bridge(unsigned stamp) : epoch(stamp) {}
			unsigned epoch;
			void Call(Params& a) override
			{
				if (a.retVal)
					a.retVal->SetNumber(-1);
				if (!open || generation != epoch || a.argCount == 0 || !a.args[0].IsString())
					return;
				std::string_view cmd = a.args[0].GetString();
				if (cmd == "ready") {
					attached = true;
					return;
				}

				if (cmd == "clearPreset") {
					// Native binary .slot files have no paint extension.
					std::scoped_lock lock(guard);
					if (!open || generation != epoch)
						return;
					edit.finish(false);
					edit.saved.clear();
					dirty = true;
					if (a.retVal)
						a.retVal->SetNumber(0);
					return;
				}
				if (cmd == "savePreset" || cmd == "loadPreset") {
					if (a.argCount != 2 || !a.args[1].IsString())
						return;
					const bool saving = cmd == "savePreset";
					try {
						Materials values;
						if (saving) {
							std::scoped_lock lock(guard);
							values = edit.saved;
						}
						auto result = Presets::Transfer(a.args[1].GetString(), saving ? &values : nullptr);
						auto count = result.size();
						if (!saving) {
							std::scoped_lock lock(guard);
							if (!open || generation != epoch)
								return;
							edit.finish(false);
							edit.saved.swap(result);
							dirty = true;
						}

						if (a.retVal)
							a.retVal->SetNumber(double(count));
					} catch (const Presets::RecoveryRequired& ex) {
						logger::warn("[Advanced Skin] {}", ex.what());
						SKSE::GetTaskInterface()->AddTask([] {
							RE::DebugMessageBox(T("feature.skin.paint_recovery", "Preset save conflict. Check the .cs-*.bak file beside your preset before saving again."));
						});
					} catch (const std::exception& ex) {
						logger::warn("[Advanced Skin] {} failed: {}", cmd, ex.what());
						if (!saving) {
							// CharGen has already changed the face. Never reuse the last preset's paint.
							std::scoped_lock lock(guard);
							if (!open || generation != epoch)
								return;
							edit.finish(false);
							edit.saved.clear();
							dirty = true;
						}
						SKSE::GetTaskInterface()->AddTask([saving] {
							RE::DebugMessageBox(saving ?
													T("feature.skin.paint_save_failed", "Appearance saved without paint. Could not save paint settings.") :
													T("feature.skin.paint_load_failed", "Appearance loaded. Invalid paint settings were cleared."));
						});
					}
					return;
				}
				int x = -1, y = -1;
				if (cmd == "begin" || cmd == "preview") {
					if (a.argCount != 3 || !a.args[1].IsNumber() || !a.args[2].IsNumber())
						return;
					auto m = a.args[1].GetNumber(), n = a.args[2].GetNumber();
					if (!std::isfinite(m) || !std::isfinite(n) || m < 0 || m > 4095 || n < 0 || n > 4095)
						return;
					x = int(m);
					y = int(n);
				}
				std::scoped_lock lock(guard);
				if (!open || generation != epoch)
					return;
				if (cmd == "begin") {
					auto packed = edit.begin(x, y);
					if (a.retVal)
						a.retVal->SetNumber(packed);
				} else if (cmd == "preview") {
					edit.update(x, y);
				} else if (cmd == "accept" || cmd == "cancel") {
					edit.finish(cmd == "accept");
				}
				dirty = true;
			}
		};
		void mount(unsigned stamp)
		{
			if (!open || attached || stamp != generation)
				return;
			auto ui = RE::UI::GetSingleton();
			if (!ui)
				return;
			auto movie = ui->GetMovieView(RE::RaceSexMenu::MENU_NAME);
			if (!movie)
				return;

			RE::GFxValue menu, field, host, bridge, loader, result;
			if (!movie->GetVariable(&menu, panelsPath) || !menu.IsDisplayObject() || !menu.GetMember("colorField", &field) || !field.IsDisplayObject())
				return;
			RE::GFxValue label;
			movie->CreateString(&label, T("feature.skin.paint_roughness", "Roughness"));
			menu.SetMember("pmRoughness", label);
			movie->CreateString(&label, T("feature.skin.paint_metallic", "Metallic"));
			menu.SetMember("pmMetallic", label);
			RE::GFxValue existing;
			if (field.GetMember("pmRows", &existing) && existing.IsDisplayObject()) {
				auto handler = new Bridge(stamp);
				movie->CreateFunction(&bridge, handler);
				handler->Release();
				attached = menu.SetMember("pmBridge", bridge);
				return;
			}
			auto handler = new Bridge(stamp);
			movie->CreateFunction(&bridge, handler);
			handler->Release();
			if (!menu.SetMember("pmBridge", bridge)) {
				return;
			}
			if (!menu.GetMember("pmControlLoader", &host) || !host.IsDisplayObject()) {
				if (!menu.CreateEmptyMovieClip(&host, "pmControlLoader", 17340))
					return;
			}
			auto number = ++attempts;
			const char* path = number == 3 ? "Interface/CSPaint.swf" : "CSPaint.swf";
			bool ok = false;
			if (number != 2) {
				movie->CreateObject(&loader, "MovieClipLoader");
				if (loader.IsObject()) {
					menu.SetMember("pmMovieLoader", loader);
					RE::GFxValue args[] = { RE::GFxValue(path), host };
					ok = loader.Invoke("loadClip", &result, args, 2) && (!result.IsBool() || result.GetBool());
				}
			}
			if (!ok) {
				RE::GFxValue arg(path);
				host.Invoke("loadMovie", nullptr, &arg, 1);
			}
		}
		void Schedule(uint64_t now)
		{
			static unsigned prev = 0;
			static uint64_t last = 0;
			unsigned stamp = generation;
			if (!open || attached || pending || attempts >= 3)
				return;
			if (prev == stamp && now - last < (attempts ? 1800u : 150u))
				return;
			prev = stamp;
			last = now;
			pending = true;
			SKSE::GetTaskInterface()->AddUITask([stamp] {
				mount(stamp);
				pending = false;
			});
		}
		class Events final : public RE::BSTEventSink<RE::MenuOpenCloseEvent>
		{
		public:
			RE::BSEventNotifyControl ProcessEvent(const RE::MenuOpenCloseEvent* e, RE::BSTEventSource<RE::MenuOpenCloseEvent>*) override
			{
				if (e && e->menuName == RE::RaceSexMenu::MENU_NAME) {
					++generation;
					attempts = 0;
					attached = false;
					open = e->opening;
					std::scoped_lock lock(guard);
					edit.finish(false);
					dirty = true;
				}
				return RE::BSEventNotifyControl::kContinue;
			}
		};
		bool IsOpen() { return open; }
		bool Install()
		{
			auto* ui = RE::UI::GetSingleton();
			if (REL::Module::IsVR() || !GetModuleHandleW(L"skee64.dll") || GetModuleHandleW(L"PBRMakeup.dll") || !ui || !RegisterRecords())
				return false;
			static Events events;
			ui->AddEventSink<RE::MenuOpenCloseEvent>(&events);
			return true;
		}
	}
}
