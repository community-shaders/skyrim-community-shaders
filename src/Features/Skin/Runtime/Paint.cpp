#include "Paint.h"
#include "../Editor/Files.h"
#include "Globals.h"
#include "PaintMasks.h"
#include "Surfaces.h"
#include <RE/T/TintMask.h>
#include <fstream>

namespace SkinPaint
{
	namespace
	{
		std::mutex guard;
		EditSession edit;
		std::atomic_bool dirty{};
		bool installed = false;
		namespace PresetFiles
		{
			using namespace SkinPaint::Presets;
			namespace fs = std::filesystem;
			fs::path checkedPath(const std::string& raw)
			{
				Check(!raw.empty() && raw.size() <= 2048 && raw.find('\0') == raw.npos, "Invalid path");
				auto path = fs::path(std::u8string(raw.begin(), raw.end()));
				for (const auto& part : path.relative_path()) {
					const auto& s = part.native();
					Check(s != L".." && s.find(L':') == s.npos && !s.ends_with(L' ') && (!s.ends_with(L'.') || s == L"."), "Invalid path component");
				}
				path = fs::absolute(path).lexically_normal();
				auto root = fs::absolute(L"Data\\SKSE\\Plugins\\CharGen\\Presets").lexically_normal();
				auto it = path.begin();
				for (auto& part : root) {
					Check(it != path.end() && !_wcsicmp(it->c_str(), part.c_str()), "Outside preset folder");
					++it;
				}
				Check(!_wcsicmp(path.extension().c_str(), L".jslot"), "Expected .jslot");
				return path;
			}

			// Keep all original JSON numbers byte-for-byte, including high precision sculpt data.
			Map Transfer(const std::string& raw, const Map* saving)
			{
				if (saving && saving->empty())
					return {};
				auto path = checkedPath(raw);
				std::ifstream input(path, std::ios::binary | std::ios::ate);
				auto size = input.tellg();
				Check(size > 0 && size <= 64 * 1024 * 1024, "Invalid preset size");
				std::string bytes(static_cast<size_t>(size), '\0');
				input.seekg(0);
				Check(bool(input.read(bytes.data(), size)), "Incomplete preset read");
				input.close();
				auto root = Json::parse(bytes);
				Check(root.is_object() && root.at("version").contains("formatVersion"), "Invalid RaceMenu header");
				if (!saving)
					return Decode(root);
				Check(!root.contains(key), "Unexpected existing paint data");
				auto pos = bytes.find_last_not_of(" \n\r\t");
				Check(pos != bytes.npos && bytes[pos] == '}', "Invalid preset object");
				pos = bytes.find_last_not_of(" \n\r\t", pos - 1) + 1;
				bytes.insert(pos, ",\n   \"pbrMakeup\" : " + Encode(*saving));
				const SkinEditor::Output output{ path, { bytes.begin(), bytes.end() } };
				SkinEditor::Publish(std::span(&output, 1), false);
				return *saving;
			}
		}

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

					if (cmd == "savePreset" || cmd == "loadPreset") {
						if (a.argCount != 2 || !a.args[1].IsString())
							return;
						const bool saving = cmd == "savePreset";
						try {
							EditSession::Map values;
							if (saving) {
								std::scoped_lock lock(guard);
								values = edit.saved;
							}
							auto result = PresetFiles::Transfer(a.args[1].GetString(), saving ? &values : nullptr);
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
						} catch (const std::exception& ex) {
							logger::warn("[Advanced Skin] {} failed: {}", cmd, ex.what());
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
				using V = RE::GFxValue;
				V menu, field, host, bridge, loader, result;
				if (!movie->GetVariable(&menu, panelsPath) || !menu.IsDisplayObject() || !menu.GetMember("colorField", &field) || !field.IsDisplayObject())
					return;
				V existing;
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
						V args[] = { V(path), host };
						ok = loader.Invoke("loadClip", &result, args, 2) && (!result.IsBool() || result.GetBool());
					}
				}
				if (!ok) {
					V arg(path);
					host.Invoke("loadMovie", nullptr, &arg, 1);
				}
			}
			void schedule(uint64_t now)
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
			Events events;
		}
		using S = SKSE::SerializationInterface;
		struct Record
		{
			char name[96];
			Pair v;
		};
		constexpr uint32_t tag = 0x504D4B31;
		void save(S* s)
		{
			std::scoped_lock lock(guard);
			for (auto& [n, v] : edit.saved) {
				Record r{};
				if (!strcpy_s(r.name, n.c_str())) {
					r.v = v;
					s->WriteRecord(tag, 1, r);
				}
			}
		}
		void load(S* s)
		{
			std::scoped_lock lock(guard);
			edit = {};
			dirty = true;
			uint32_t t, v, len;
			while (s->GetNextRecordInfo(t, v, len)) {
				Record r{};
				if (t == tag && v == 1 && len == sizeof r &&
					s->ReadRecordData(r) == sizeof r && !r.name[95] &&
					unsigned(r.v.r) <= 100 && unsigned(r.v.m) <= 100) {
					auto key = OverlayKey(r.name);
					if (key.empty())
						key = r.name;
					if (Presets::LayerName(key))
						edit.saved[key] = r.v;
				}
			}
		}

		// Only the main-thread task reads the player tint list and loads game textures.
		// The render thread consumes a complete snapshot and keeps SRVs alive between draws.
		struct Snapshot
		{
			EditSession::Map settings;
			Masks::Stack tints;
		};
		Snapshot next, current;
		bool changed = false;
		std::atomic_bool scheduled{};
		std::atomic_uint world{};
		Masks::TintCompositor composite;
		Masks::SRV* mask = nullptr;

		void Collect(unsigned epoch)
		{
			if (epoch != world)
				return;
			auto* pc = RE::PlayerCharacter::GetSingleton();
			if (!pc)
				return;
			Snapshot data;
			{
				std::scoped_lock lock(guard);
				data.settings = edit.effective();
			}
			std::map<std::pair<int, int>, std::string> lookup;
			auto& runtime = pc->GetPlayerRuntimeData();
			auto* list = runtime.overlayTintMasks;
			if (!list || list->empty())
				list = &runtime.tintMasks;
			if (list && list->size() <= 4096) {
				std::array<int, 256> counts{};
				for (unsigned i = 0; i < list->size(); ++i) {
					auto* tint = (*list)[i];
					if (!tint)
						continue;
					auto type = static_cast<unsigned>(tint->type.underlying());
					if (type >= counts.size())
						continue;
					auto id = std::format("Tint [{}]", i);
					lookup[{ int(type), counts[type]++ }] = id;
					auto value = data.settings.find(id);
					if (value == data.settings.end() || !tint->texture || !std::isfinite(tint->alpha) || tint->alpha <= 0)
						continue;
					const auto* textureName = tint->texture->textureName.c_str();
					if (!textureName)
						continue;
					std::string path = textureName;
					if (path.empty() || path.contains("..") || path.contains(':'))
						continue;
					if (_strnicmp(path.c_str(), "textures\\", 9))
						path = "textures\\" + path;
					RE::NiPointer<RE::NiTexture> tex;
					RE::BSShaderManager::GetTexture(path.c_str(), true, tex, false);
					if (!tex || tex->GetRTTI() != globals::rtti::NiSourceTextureRTTI.get())
						continue;
					auto* resource = static_cast<RE::NiSourceTexture*>(tex.get())->rendererTexture;
					if (resource && resource->resourceView)
						data.tints.push_back({ reinterpret_cast<Masks::SRV*>(resource->resourceView), value->second, std::min(tint->alpha, 1.f) });
				}
			}
			std::scoped_lock lock(guard);
			if (epoch != world)
				return;
			edit.masks.swap(lookup);
			next = std::move(data);
			changed = true;
		}
	}
	void Install()
	{
		if (installed || REL::Module::IsVR() || !GetModuleHandleW(L"skee64.dll") || GetModuleHandleW(L"PBRMakeup.dll"))
			return;
		auto* s = SKSE::GetSerializationInterface();
		auto* ui = RE::UI::GetSingleton();
		if (!s || !ui)
			return;
		// Preserve the standalone record layout and never register both handlers.
		s->SetUniqueID(tag);
		s->SetSaveCallback(save);
		s->SetLoadCallback(load);
		s->SetRevertCallback([](S*) {
			std::scoped_lock lock(guard);
			edit = {};
			dirty = true;
		});
		ui->AddEventSink<RE::MenuOpenCloseEvent>(&Picker::events);
		installed = true;
	}
	void Reset()
	{
		std::scoped_lock lock(guard);
		++world;
		next = {};
		current = {};
		mask = nullptr;
		composite = {};
		changed = false;
		edit.finish(false);
		edit.masks.clear();
		dirty = true;
	}
	void Prepass(bool a_enabled)
	{
		if (!installed)
			return;
		if (!a_enabled) {
			current = {};
			mask = nullptr;
			dirty = true;
			return;
		}
		const auto now = GetTickCount64();
		static uint64_t last = 0;
		if (!scheduled && (dirty.exchange(false) || ((Picker::open || !current.tints.empty()) && now - last > (Picker::open ? 120u : 900u)))) {
			last = now;
			scheduled = true;
			SKSE::GetTaskInterface()->AddTask([epoch = world.load()] {
				Collect(epoch);
				scheduled = false;
			});
		}
		Picker::schedule(now);
		{
			std::scoped_lock lock(guard);
			if (!changed)
				return;
			current = std::move(next);
			changed = false;
		}
		mask = nullptr;
		if (!current.tints.empty())
			mask = composite.get(globals::d3d::device, globals::d3d::context, current.tints);
		else
			composite.last.clear();
	}
	void Bind(RE::BSRenderPass* a_pass, bool a_overlay, float4& a_params, winrt::com_ptr<ID3D11ShaderResourceView>& a_mask)
	{
		if (current.settings.empty() || !a_pass || !a_pass->geometry)
			return;
		auto* g = a_pass->geometry;
		const auto* material = a_pass->shaderProperty ? a_pass->shaderProperty->material : nullptr;
		if (!a_overlay && (!mask || !material || material->GetFeature() != RE::BSShaderMaterial::Feature::kFaceGen))
			return;
		if (!SkinSurfaces::Belongs(g, RE::PlayerCharacter::GetSingleton()))
			return;
		if (a_overlay) {
			auto it = current.settings.find(OverlayKey(g->name.c_str()));
			if (it != current.settings.end())
				a_params = { it->second.r / 100.f, it->second.m / 100.f, 1, 0 };
		} else if (SkinSurfaces::IsHead(g)) {
			a_mask.copy_from(mask);
			a_params = { 0, 0, 0, 1 };
		}
	}
}
