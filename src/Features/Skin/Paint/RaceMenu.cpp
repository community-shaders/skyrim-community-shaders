#include "../Runtime/Paint.h"
#include "I18n/I18n.h"
#include "Presets.h"
#include "Session.h"
#include <RE/M/Misc.h>
#include <cmath>

namespace SkinPaint
{
	bool IsSupported()
	{
		return !REL::Module::IsVR() && GetModuleHandleW(L"skee64.dll") && !GetModuleHandleW(L"PBRMakeup.dll");
	}

	namespace Picker
	{
		std::atomic_bool open{}, attached{}, pending{};
		std::atomic_uint generation{}, attempts{};
		constexpr const char* panelsPath = "_root.RaceSexMenuBaseInstance.RaceSexPanelsInstance";

		void NotifyTintChange()
		{
			RE::DebugMessageBox(T("feature.skin.paint_tint_changed", "The tint layer changed. Reopen the color picker and try again."));
		}

		// The UI can accept between two collections. Check the player's array
		// on the game thread, even if skin rendering has since been disabled.
		void ConfirmTint()
		{
			std::unique_lock lock(guard);
			if (!edit.awaitingTint())
				return;
			const bool applied = edit.confirmTint(ReadTintSlots());
			dirty = true;
			lock.unlock();
			if (!applied)
				NotifyTintChange();
		}

		class Bridge final : public RE::GFxFunctionHandler
		{
		public:
			explicit Bridge(unsigned stamp) : epoch(stamp) {}
			unsigned epoch;
			std::unique_ptr<Presets::Transaction> transaction;
			bool saving = false;

			bool replacePaint(Materials values)
			{
				std::scoped_lock lock(guard);
				if (!open || generation != epoch)
					return false;
				edit.invalidate();
				edit.saved.swap(values);
				dirty = true;
				return true;
			}

			void preset(Params& a, std::string_view cmd)
			{
				if (cmd == "abortPreset") {
					transaction.reset();
					return;
				}
				const bool finishing = cmd == "finishPreset";
				try {
					if (!finishing) {
						if (!a.movie || !a.retVal || a.argCount != 2 || !a.args[1].IsString() || transaction)
							return;
						saving = cmd == "prepareSave";
						Materials values;
						if (saving) {
							std::unique_lock lock(guard);
							if (edit.awaitingTint()) {
								lock.unlock();
								SKSE::GetTaskInterface()->AddTask([] {
									RE::DebugMessageBox(T("feature.skin.paint_pending", "A tint change is still being checked. Please save the preset again."));
								});
								return;
							}
							values = edit.saved;
						}
						transaction = std::make_unique<Presets::Transaction>(a.args[1].GetString(), saving ? &values : nullptr);
						a.movie->CreateString(a.retVal, transaction->nativePath().c_str());
						return;
					}
					auto current = std::move(transaction);
					if (!current)
						return;
					auto result = current->finish();
					auto count = result.size();
					if (!saving && !replacePaint(std::move(result)))
						return;
					if (a.retVal)
						a.retVal->SetNumber(double(count));
				} catch (const Presets::RecoveryRequired& ex) {
					logger::warn("[Advanced Skin] {}", ex.what());
					SKSE::GetTaskInterface()->AddTask([restored = ex.restoredOriginal] {
						if (restored)
							RE::DebugMessageBox(T("feature.skin.paint_restored", "Another editor saved this preset. Its version was restored. Your changes are in the .cs-*.tmp file beside it."));
						else
							RE::DebugMessageBox(T("feature.skin.paint_recovery", "Preset conflict. Check the .cs-*.bak and .cs-*.tmp files beside your preset before saving again."));
					});
				} catch (const std::exception& ex) {
					transaction.reset();
					logger::warn("[Advanced Skin] {} failed: {}", cmd, ex.what());
					// Only discard accepted paint if CharGen has actually changed the appearance.
					if (finishing && !saving && !replacePaint({}))
						return;
					SKSE::GetTaskInterface()->AddTask([save = saving, finishing] {
						if (save)
							RE::DebugMessageBox(T("feature.skin.paint_save_failed", "Could not save the preset. Check for another editor and try again."));
						else if (finishing)
							RE::DebugMessageBox(T("feature.skin.paint_load_failed", "Appearance loaded. Invalid paint settings were cleared."));
						else
							RE::DebugMessageBox(T("feature.skin.paint_open_failed", "Could not open the preset for reading. No changes were applied."));
					});
				}
			}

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
					if (replacePaint({}) && a.retVal)
						a.retVal->SetNumber(0);
					return;
				}
				if (cmd == "prepareSave" || cmd == "prepareLoad" || cmd == "finishPreset" || cmd == "abortPreset") {
					preset(a, cmd);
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
				std::unique_lock lock(guard);
				if (!open || generation != epoch)
					return;
				if (cmd == "editing") {
					if (a.retVal)
						a.retVal->SetNumber(edit.id ? 1 : 0);
					return;
				}
				if (cmd == "begin") {
					auto packed = edit.begin(x, y);
					if (a.retVal)
						a.retVal->SetNumber(packed);
				} else if (cmd == "resetMaterial") {
					edit.resetMaterial();
				} else if (cmd == "preview") {
					edit.update(x, y);
				} else if (cmd == "accept" || cmd == "cancel") {
					if (edit.finish(cmd == "accept")) {
						lock.unlock();
						SKSE::GetTaskInterface()->AddTask([] { ConfirmTint(); });
						return;
					}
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
			movie->CreateString(&label, T("feature.skin.paint_reset", "Reset Material"));
			menu.SetMember("pmReset", label);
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
					std::scoped_lock lock(guard);
					++generation;
					attempts = 0;
					attached = false;
					open = e->opening;
					edit.menuChanged(e->opening);
					dirty = true;
				}
				return RE::BSEventNotifyControl::kContinue;
			}
		};
		bool IsOpen() { return open; }
		bool Install()
		{
			auto* ui = RE::UI::GetSingleton();
			if (!ui || !RegisterRecords())
				return false;
			static Events events;
			ui->AddEventSink<RE::MenuOpenCloseEvent>(&events);
			return true;
		}
	}
}
