// The captures taken at the loads, and their use at the attaches (LoadedCapture.h).

#include "Features/DrawcallLimitFix/Core/Engine/Capture/LoadedCapture.h"

#include "Features/DrawcallLimitFix/Core/Engine/Capture/AttachTimes.h"
#include "Features/DrawcallLimitFix/Core/Engine/Capture/LoadedKeys.h"
#include "Features/DrawcallLimitFix/Core/Engine/Capture/LoadedTable.h"
#include "Features/DrawcallLimitFix/Core/Engine/Capture/SceneWriter.h"
#include "Features/DrawcallLimitFix/Core/Engine/EngineReleases.h"
#include "Features/DrawcallLimitFix/Core/Engine/Lifetime.h"
#include "Features/DrawcallLimitFix/Core/Engine/Walkers.h"
#include "Features/DrawcallLimitFix/Core/Extensions/MaterialPorts.h"
#include "Features/DrawcallLimitFix/Core/Shading/MaterialPort.h"
#include "Testing/Testing.h"
#include "Utils/Switches.h"

#include <algorithm>
#include <chrono>
#include <fstream>

namespace DCLF::LoadedCapture
{
	namespace
	{
		using Stamps = WriteStamps<>;
		using Keys = LoadedKeys<Stamps>;
		using SceneCapture::Records;
		using HeldMaterial = std::unique_ptr<MaterialPort::HeldSnapshot>;

		// Most loads attach within a second and the slowest within six. What waits longer is a dropped load.
		constexpr std::uint64_t kMaxAgeNs = 30'000'000'000;
		// About 1.2 times the most that a flight at 8,000 units a second left waiting.
		constexpr std::size_t kMaxEntries = 12'000;
		constexpr std::size_t kMaxBytes = 96u << 20;

		std::uint64_t NowNs()
		{
			return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
		}

		/** @brief One load's capture. Owns a reference on every object it names. Its last owner lets go of it on the engine lane. */
		struct Entry
		{
			Records records;  // properties and alphas in the order of the keys'
			Keys keys;
			std::vector<HeldMaterial> materials;  // in the order of the keys'

			Entry() = default;
			Entry(const Entry&) = delete;
			Entry& operator=(const Entry&) = delete;
			~Entry()
			{
				if (!records.pins.empty())
					Snapshot::Retire::ReleaseOnWorker(std::move(records.pins));
				for (auto& held : materials)
					if (held)
						MaterialPort::ReleaseTaken(std::exchange(held->reference, nullptr));
			}
		};
		using Table = LoadedTable<Entry>;
		Table& Waiting()
		{
			// Never destroyed: nothing may release engine objects while the process is torn down.
			static Table& table = *new Table{ kMaxEntries };
			return table;
		}

		struct Totals
		{
			std::atomic<std::uint64_t> loads{ 0 }, loadNs{ 0 }, bytes{ 0 }, taken{ 0 }, used{ 0 }, repaired{ 0 }, repairs{ 0 }, refused{ 0 }, rootRefused{ 0 };
			std::atomic<std::uint64_t> released{ 0 }, cleared{ 0 }, mostEntries{ 0 }, mostBytes{ 0 }, mostPins{ 0 }, waits{ 0 }, longestWaitNs{ 0 };
			std::atomic<std::int64_t> pins{ 0 };  // of the waiting entries, objects and materials
		} g_totals;

		void AddMax(std::atomic<std::uint64_t>& a_max, std::uint64_t a_value)
		{
			std::uint64_t at = a_max.load(std::memory_order_relaxed);
			while (at < a_value && !a_max.compare_exchange_weak(at, a_value, std::memory_order_relaxed)) {}
		}

		std::int64_t PinsOf(const Entry& a_entry) { return static_cast<std::int64_t>(a_entry.records.pins.size() + a_entry.materials.size()); }

		/** @brief Any thread. Dropping an entry can run the engine's destructors, so the engine lane does it. */
		void LetGo(std::unique_ptr<Entry>&& a_entry)
		{
			EngineReleases::PushOwner(std::shared_ptr<Entry>(std::move(a_entry)));
		}

		void Release(std::vector<std::unique_ptr<Entry>>&& a_entries, std::atomic<std::uint64_t>& a_count)
		{
			for (auto& entry : a_entries) {
				g_totals.pins.fetch_sub(PinsOf(*entry), std::memory_order_relaxed);
				a_count.fetch_add(1, std::memory_order_relaxed);
				LetGo(std::move(entry));
			}
		}

		/** @brief A property's record with the material it names now, and that material's capture numbered a_sequence. */
		struct ReadProperty
		{
			SceneCapture::PropertyRecord record;
			HeldMaterial material;  // null for a property whose material is not captured, and for one that could not be referenced
			Stamps::Stamp stamp;    // the material's, from before its first field was read
			bool unread = false;    // the material could not be referenced
		};
		ReadProperty Read(const RE::BSShaderProperty& a_property, std::uint64_t a_sequence)
		{
			ReadProperty out;
			if (!netimmerse_cast<const RE::BSLightingShaderProperty*>(&a_property) &&
				!Extensions::PortOn(Extensions::PortOfRtti(const_cast<RE::BSShaderProperty&>(a_property).GetRTTI()))) {
				out.record = SceneCapture::CaptureProperty(a_property);
				return out;
			}
			// Another thread may swap the material and free the old one, so it is read only under a reference.
			const auto taken = MaterialPort::TakeMaterial(a_property);
			out.unread = taken.material && !taken.referenced;
			if (taken.referenced)
				out.stamp = Detail::stamps.Of(taken.material);
			out.record = SceneCapture::CaptureProperty(a_property, taken.freed ? nullptr : taken.material, taken.referenced);
			if (taken.referenced)
				out.material = MaterialPort::HoldSnapshot(taken.material, a_sequence);
			return out;
		}

		std::size_t BytesOf(const Entry& a_entry)
		{
			const auto& r = a_entry.records;
			const auto& k = a_entry.keys;
			std::size_t bytes = sizeof(Entry) + r.nodes.capacity() * sizeof(r.nodes[0]) + r.geometries.capacity() * sizeof(r.geometries[0]) +
			                    r.properties.capacity() * sizeof(r.properties[0]) + r.alphas.capacity() * sizeof(r.alphas[0]) + r.pins.capacity() * sizeof(void*) +
			                    k.structure.capacity() * sizeof(k.structure[0]) + k.properties.capacity() * sizeof(k.properties[0]) + k.alphas.capacity() * sizeof(k.alphas[0]) +
			                    k.materials.capacity() * sizeof(k.materials[0]) + a_entry.materials.size() * (sizeof(void*) + sizeof(MaterialPort::HeldSnapshot));
			for (const auto& node : r.nodes)
				bytes += (node.children.capacity() + node.captured.capacity()) * sizeof(void*);
			for (const auto& geometry : r.geometries)
				bytes += geometry.partitions.capacity() * sizeof(geometry.partitions[0]) + geometry.shown.capacity() + geometry.ranges.capacity() * sizeof(geometry.ranges[0]);
			return bytes;
		}

		/**
		 * @brief The loader's thread, while only it can reach a_root. Every key's counters first, then the fields. The walk reads only child
		 * lists and geometries' pointers, which no other thread writes yet.
		 */
		std::unique_ptr<Entry> Capture(const RE::NiAVObject& a_root)
		{
			auto entry = std::make_unique<Entry>();
			auto& records = entry->records;
			auto& keys = entry->keys;
			std::vector<RE::NiAVObject*> objects;
			const auto keyOf = [](const void* a_key) { return Keys::Key{ a_key, Detail::stamps.Of(a_key) }; };
			const auto addProperty = [&](RE::NiProperty* a_property) {
				if (!a_property || std::ranges::find(keys.properties, static_cast<const void*>(a_property), &Keys::Property::key) != keys.properties.end())
					return;
				keys.properties.push_back({ keyOf(a_property) });
				records.pins.emplace_back(a_property);
			};
			Engine::ForEachLive(&a_root, [&](RE::NiAVObject& a_object, std::uint32_t) {
				objects.push_back(&a_object);
				records.pins.emplace_back(&a_object);
				// The attach reads the root again, so a write on it alone refuses nothing.
				if (&a_object != &a_root)
					keys.structure.push_back(keyOf(&a_object));
				auto* geometry = a_object.AsGeometry();
				if (!geometry)
					return;
				auto& data = geometry->GetGeometryRuntimeData();
				// The dismember writers know only the skin.
				if (const auto* skin = data.skinInstance.get())
					keys.structure.push_back(keyOf(skin));
				addProperty(data.shaderProperty.get());
				if (geometry->GetType().get() == RE::BSGeometry::Type::kMultiIndexTriShape)
					addProperty(static_cast<RE::BSMultiIndexTriShape*>(geometry)->GetMultiIndexTrishapeRuntimeData().additionalShaderProperty.get());  // lifetime-ok: a live geometry's field
				if (auto* alpha = data.alphaProperty.get(); alpha && std::ranges::find(keys.alphas, static_cast<const void*>(alpha), &Keys::Key::key) == keys.alphas.end()) {
					keys.alphas.push_back(keyOf(alpha));
					records.pins.emplace_back(alpha);
				}
			});
			records.nodes.reserve(objects.size());
			for (auto* object : objects) {
				records.nodes.push_back(SceneCapture::CaptureNode(*object));
				if (const auto* geometry = object->AsGeometry())
					records.geometries.push_back(SceneCapture::CaptureGeometry(*geometry));
			}
			for (auto& key : keys.properties) {
				auto read = Read(*static_cast<const RE::BSShaderProperty*>(key.key), 0);  // lifetime-ok: pinned above
				records.properties.push_back(std::move(read.record));
				key.unread = read.unread;
				if (!read.material)
					continue;
				const void* material = read.material->reference;
				const auto at = std::ranges::find(keys.materials, material, &Keys::Key::key);
				key.material = static_cast<std::uint32_t>(at - keys.materials.begin());
				if (at == keys.materials.end()) {
					keys.materials.push_back({ material, read.stamp });
					entry->materials.push_back(std::move(read.material));
				} else {
					// The first capture's counters are older than this record, so they answer for both.
					MaterialPort::ReleaseTaken(std::exchange(read.material->reference, nullptr));
				}
			}
			for (const auto& key : keys.alphas)
				records.alphas.push_back(SceneCapture::CaptureAlpha(*static_cast<const RE::NiAlphaProperty*>(key.key)));  // lifetime-ok: pinned above
			return entry;
		}

		void OnLoaded(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			const auto* root = static_cast<const RE::NiAVObject*>(reinterpret_cast<const SWF_Loaded3DEvent*>(a_event)->object);  // lifetime-ok: in the event, which holds it
			// A root that is a geometry is written by the attach itself, so nothing of it would hold.
			if (!On() || root->parent || const_cast<RE::NiAVObject*>(root)->AsGeometry())  // lifetime-ok: as above
				return;
			const auto start = NowNs();
			auto entry = Capture(*root);
			const auto bytes = BytesOf(*entry);
			const auto now = NowNs();
			const auto pins = g_totals.pins.fetch_add(PinsOf(*entry), std::memory_order_relaxed) + PinsOf(*entry);
			g_totals.loads.fetch_add(1, std::memory_order_relaxed);
			g_totals.loadNs.fetch_add(now - start, std::memory_order_relaxed);
			g_totals.bytes.fetch_add(bytes, std::memory_order_relaxed);
			AddMax(g_totals.mostPins, static_cast<std::uint64_t>(std::max<std::int64_t>(pins, 0)));
			std::vector<std::unique_ptr<Entry>> old;
			if (auto replaced = Waiting().Put(root, std::move(entry), now, bytes))
				old.push_back(std::move(replaced));
			AddMax(g_totals.mostEntries, Waiting().Size());
			AddMax(g_totals.mostBytes, Waiting().Bytes());
			std::ranges::move(Waiting().Expire(now - std::min(now, kMaxAgeNs), kMaxEntries, kMaxBytes), std::back_inserter(old));
			Release(std::move(old), g_totals.released);
		}

		/** @brief Whether a texture that had no renderer view at the load has one now: its load writes neither the material nor its key. */
		bool ViewMade(const MaterialPort::MaterialSnapshot& a_snapshot)
		{
			for (std::uint32_t i = 0; i < a_snapshot.textureCount; ++i)
				if (!a_snapshot.textures[i].view && MaterialPort::ViewOf(a_snapshot.At<const void*>(a_snapshot.textures[i].offset)))
					return true;
			return false;
		}

		bool Use(Entry& a_entry, const RE::NiAVObject& a_root, Records& a_out)
		{
			auto& records = a_entry.records;
			// A material's textures are alive while its key has not moved, and only then are they asked for a view.
			const auto verdict = JudgeLoaded(Detail::stamps, a_entry.keys, [&](std::size_t a_at) {
				const auto& key = a_entry.keys.materials[a_at];
				return !Detail::stamps.Moved(key.key, key.stamp) && ViewMade(a_entry.materials[a_at]->snapshot);
			});
			if (verdict.refused) {
				g_totals.refused.fetch_add(1, std::memory_order_relaxed);
				return false;
			}
			auto root = SceneCapture::CaptureNode(a_root);
			if (root.children != records.nodes[0].children) {
				g_totals.rootRefused.fetch_add(1, std::memory_order_relaxed);
				return false;
			}
			records.nodes[0] = std::move(root);
			for (const auto at : verdict.alphas)
				records.alphas[at] = SceneCapture::CaptureAlpha(*static_cast<const RE::NiAlphaProperty*>(a_entry.keys.alphas[at].key));  // lifetime-ok: the entry's pin
			for (const auto at : verdict.properties) {
				auto read = Read(*static_cast<const RE::BSShaderProperty*>(a_entry.keys.properties[at].key), a_out.sequence);  // lifetime-ok: the entry's pin
				records.properties[at] = std::move(read.record);
				if (read.material)
					MaterialPort::captures.Push(std::move(read.material));
			}
			// Numbered as the attach: every write below that number is in them, and the scene work keeps a capture only while an event below its
			// number is still to come.
			for (std::size_t i = 0; i < a_entry.materials.size(); ++i)
				if (verdict.materials[i]) {
					a_entry.materials[i]->sequence = a_out.sequence;
					MaterialPort::captures.Push(std::move(a_entry.materials[i]));
				}
			const auto repairs = verdict.properties.size() + verdict.alphas.size();
			g_totals.used.fetch_add(1, std::memory_order_relaxed);
			g_totals.repaired.fetch_add(repairs ? 1 : 0, std::memory_order_relaxed);
			g_totals.repairs.fetch_add(repairs, std::memory_order_relaxed);
			// A property's fade node is the root or below it, or on the chain above, whose references the attach takes itself.
			a_out.nodes = std::move(records.nodes);
			a_out.geometries = std::move(records.geometries);
			a_out.properties = std::move(records.properties);
			a_out.alphas = std::move(records.alphas);
			a_out.pins = std::exchange(records.pins, {});
			a_out.loaded = true;
			return true;
		}

		struct Sample
		{
			std::uint64_t ns = 0, entries = 0, bytes = 0;
			std::int64_t pins = 0;
		};
		std::vector<Sample> g_samples;  // main thread, with CS_DCLF_ATTACH_TIMES

		void Report()
		{
			const auto& t = g_totals;
			const auto loads = static_cast<double>(std::max<std::uint64_t>(t.loads.load(), 1));
			logger::info(
				"[DCLF] loaded capture: {} loads captured in {:.1f} ms on their threads, {:.1f} KB each; {} attaches found one: {} used, {} of them with {} shared records read again; "
				"{} refused by a write below the root, {} by the root's children",
				t.loads.load(), static_cast<double>(t.loadNs.load()) / 1e6, static_cast<double>(t.bytes.load()) / loads / 1024.0, t.taken.load(), t.used.load(), t.repaired.load(),
				t.repairs.load(), t.refused.load(), t.rootRefused.load());
			logger::info(
				"[DCLF] loaded capture: most at once {} entries, {:.1f} MB, {} references; left {} entries, {:.1f} MB, {} references; {} released by age or limit, {} by a game load; "
				"{} attaches waited for the table, the longest {:.1f} us",
				t.mostEntries.load(), static_cast<double>(t.mostBytes.load()) / 1048576.0, t.mostPins.load(), Waiting().Size(), static_cast<double>(Waiting().Bytes()) / 1048576.0,
				t.pins.load(), t.released.load(), t.cleared.load(), t.waits.load(), static_cast<double>(t.longestWaitNs.load()) / 1e3);
			if (!AttachTimes::On())
				return;
			std::ofstream rows(::Testing::RunDirectory() / "loaded-captures.csv");
			rows << "ns,entries,bytes,references\n";
			for (const auto& sample : g_samples)
				rows << sample.ns << ',' << sample.entries << ',' << sample.bytes << ',' << sample.pins << '\n';
		}
	}

	void Install()
	{
		if (!SceneWriter::Has(SWF_CAP_LOADED_3D) || !SceneWriter::Subscribe(SWF_EVENT_3D_LOADED, &OnLoaded)) {
			logger::warn("[DCLF] loaded capture: SceneWriterFramework has no 3D loaded event; every attach captures its subtree");
			return;
		}
		Enable(!Switches::Off("CS_DCLF_LOADED_CAPTURE"));
		::Testing::RegisterExitReport(&Report);
	}

	void Enable(bool a_on)
	{
		if (!SceneWriter::Has(SWF_CAP_LOADED_3D))
			return;
		Detail::on.store(a_on, std::memory_order_relaxed);
		logger::info("[DCLF] loaded capture: {}", a_on ? "references are captured on their loader threads" : "off; every attach captures its subtree");
	}

	bool TakeOver(const RE::NiAVObject& a_root, Records& a_out)
	{
		if (!On())
			return false;
		std::uint64_t waited = 0;
		auto entry = Waiting().Take(&a_root, &waited);
		if (waited) {
			g_totals.waits.fetch_add(1, std::memory_order_relaxed);
			AddMax(g_totals.longestWaitNs, waited);
		}
		if (!entry)
			return false;
		g_totals.taken.fetch_add(1, std::memory_order_relaxed);
		g_totals.pins.fetch_sub(PinsOf(*entry), std::memory_order_relaxed);
		const bool used = Use(*entry, a_root, a_out);
		// A used entry keeps only what no property names any more.
		if (!used || std::ranges::any_of(entry->materials, [](const auto& a_held) { return a_held != nullptr; }))
			LetGo(std::move(entry));
		return used;
	}

	void Update()
	{
		static std::uint64_t next = 0;
		const auto now = NowNs();
		if (now < next)
			return;
		next = now + 1'000'000'000;
		Release(Waiting().Expire(now - std::min(now, kMaxAgeNs), kMaxEntries, kMaxBytes), g_totals.released);
		if (AttachTimes::On())
			g_samples.push_back({ now, Waiting().Size(), Waiting().Bytes(), g_totals.pins.load(std::memory_order_relaxed) });
	}

	void Clear()
	{
		Release(Waiting().Expire(~0ull, 0, 0), g_totals.cleared);
	}
}
