// The captures taken at the loads, and their use at the attaches (LoadedCapture.h).

#include "SceneRenderer/EngineAccess/Capture/LoadedCapture.h"
#include "Snapshot/Holders.h"

#include "SceneRenderer/EngineAccess/Capture/LoadedKeys.h"
#include "SceneRenderer/EngineAccess/Capture/LoadedTable.h"
#include "SceneRenderer/EngineAccess/Capture/SceneWriter.h"
#include "SceneRenderer/EngineAccess/Lifetime.h"
#include "SceneRenderer/EngineAccess/Walkers.h"
#include "SceneRenderer/Shading/LightingDescriptors.h"
#include "SceneRenderer/Shading/MaterialPort.h"
#include "Snapshot/Retire.h"
#include "Utils/Clocks.h"

#include <algorithm>

namespace SceneRenderer::LoadedCapture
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
				Snapshot::Retire::ReleaseAll(std::move(records.pins));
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

		/** @brief Any thread. Dropping an entry can run the engine's destructors, so the engine lane does it. */
		void LetGo(std::unique_ptr<Entry>&& a_entry)
		{
			Snapshot::Retire::PushOwner(std::shared_ptr<Entry>(std::move(a_entry)));
		}

		void Release(std::vector<std::unique_ptr<Entry>>&& a_entries)
		{
			for (auto& entry : a_entries)
				LetGo(std::move(entry));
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
			if (!SceneCapture::CapturesMaterial(a_property)) {
				out.record = SceneCapture::CaptureProperty(a_property);
				return out;
			}
			// Another thread may swap the material and free the old one, so it is read only under a reference.
			const auto taken = MaterialPort::TakeMaterial(a_property);
			out.unread = taken.material && !taken.referenced;
			StampThenRead(
				[&] {
					if (taken.referenced)
						out.stamp = Detail::stamps.Of(taken.material);
				},
				[&] {
					out.record = SceneCapture::CaptureProperty(a_property, taken.freed ? nullptr : taken.material, taken.referenced);
					if (taken.referenced)
						out.material = MaterialPort::HoldSnapshot(taken.material, a_sequence);
				});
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
				bytes += geometry.shown.capacity() + geometry.ranges.capacity() * sizeof(geometry.ranges[0]);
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
			const auto stamp = [&] {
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
					// A plugin that swaps a mesh names only the old mesh, by its release.
					if (const void* mesh = data.rendererData)
						keys.structure.push_back(keyOf(mesh));
					addProperty(data.shaderProperty.get());
					if (MultiIndexGeometryType(static_cast<std::uint8_t>(geometry->GetType().get())))
						addProperty(static_cast<RE::BSMultiIndexTriShape*>(geometry)->GetMultiIndexTrishapeMaterialData().additionalShaderProperty.get());  // lifetime-ok: a live geometry's field
					if (auto* alpha = data.alphaProperty.get(); alpha && std::ranges::find(keys.alphas, static_cast<const void*>(alpha), &Keys::Key::key) == keys.alphas.end()) {
						keys.alphas.push_back(keyOf(alpha));
						records.pins.emplace_back(alpha);
					}
				});
			};
			const auto read = [&] {
				records.nodes.reserve(objects.size());
				for (auto* object : objects) {
					records.nodes.push_back(SceneCapture::CaptureNode(*object));
					if (const auto* geometry = object->AsGeometry())
						records.geometries.push_back(SceneCapture::CaptureGeometry(*geometry));
				}
				for (auto& key : keys.properties) {
					auto property = Read(*static_cast<const RE::BSShaderProperty*>(key.key), 0);  // lifetime-ok: pinned above
					records.properties.push_back(std::move(property.record));
					key.unread = property.unread;
					if (!property.material)
						continue;
					const void* material = property.material->reference;
					const auto at = std::ranges::find(keys.materials, material, &Keys::Key::key);
					key.material = static_cast<std::uint32_t>(at - keys.materials.begin());
					if (at == keys.materials.end()) {
						keys.materials.push_back({ material, property.stamp });
						entry->materials.push_back(std::move(property.material));
					} else {
						// The first capture's counters are older than this record, so they answer for both.
						MaterialPort::ReleaseTaken(std::exchange(property.material->reference, nullptr));
					}
				}
				for (const auto& key : keys.alphas)
					records.alphas.push_back(SceneCapture::CaptureAlpha(*static_cast<const RE::NiAlphaProperty*>(key.key)));  // lifetime-ok: pinned above
			};
			StampThenRead(stamp, read);
			return entry;
		}

		void OnLoaded(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			const auto* root = static_cast<const RE::NiAVObject*>(reinterpret_cast<const SWF_Loaded3DEvent*>(a_event)->object);  // lifetime-ok: in the event, which holds it
			// A root that is a geometry is written by the attach itself, so nothing of it would hold.
			if (root->parent || const_cast<RE::NiAVObject*>(root)->AsGeometry())  // lifetime-ok: as above
				return;
			auto entry = Capture(*root);
			const auto bytes = BytesOf(*entry);
			const std::uint64_t now = Util::ClockNs();
			std::vector<std::unique_ptr<Entry>> old;
			if (auto replaced = Waiting().Put(root, std::move(entry), now, bytes))
				old.push_back(std::move(replaced));
			std::ranges::move(Waiting().Expire(now - std::min(now, kMaxAgeNs), kMaxEntries, kMaxBytes), std::back_inserter(old));
			Release(std::move(old));
		}

		/** @brief Whether a texture that had no renderer view at the load has one now: its load writes neither the material nor its key. */
		bool ViewMade(const MaterialPort::MaterialSnapshot& a_snapshot)
		{
			for (std::uint32_t i = 0; i < a_snapshot.textureCount; ++i)
				if (!a_snapshot.textures[i].view && MaterialPort::ViewOf(a_snapshot.At<const void*>(a_snapshot.textures[i].offset)))
					return true;
			return false;
		}

		/** @brief UseLoaded's attach, for a_out's number. */
		struct EntryUse
		{
			Entry& entry;
			const RE::NiAVObject& root;
			const std::uint64_t number;

			bool Changed(std::size_t a_at) const
			{
				// A material's textures are alive while its key has not moved, and only then are they asked for a view.
				const auto& key = entry.keys.materials[a_at];
				return !Detail::stamps.Moved(key.key, key.stamp) && ViewMade(entry.materials[a_at]->snapshot);
			}
			bool Root()
			{
				auto now = SceneCapture::CaptureNode(root);
				if (now.children != entry.records.nodes[0].children)
					return false;
				entry.records.nodes[0] = std::move(now);
				return true;
			}
			void Alpha(std::uint32_t a_at)
			{
				entry.records.alphas[a_at] = SceneCapture::CaptureAlpha(*static_cast<const RE::NiAlphaProperty*>(entry.keys.alphas[a_at].key));  // lifetime-ok: the entry's pin
			}
			void Property(std::uint32_t a_at)
			{
				auto read = Read(*static_cast<const RE::BSShaderProperty*>(entry.keys.properties[a_at].key), number);  // lifetime-ok: the entry's pin
				entry.records.properties[a_at] = std::move(read.record);
				if (read.material)
					MaterialPort::captures.Push(std::move(read.material));
			}
			void Material(std::size_t a_at)
			{
				// Numbered as the attach: every write below that number is in it, and the scene work keeps a capture only while an event below its
				// number is still to come.
				entry.materials[a_at]->sequence = number;
				MaterialPort::captures.Push(std::move(entry.materials[a_at]));
			}
		};

		bool Use(Entry& a_entry, const RE::NiAVObject& a_root, Records& a_out)
		{
			auto& records = a_entry.records;
			EntryUse attach{ a_entry, a_root, a_out.sequence };
			if (!UseLoaded(Detail::stamps, a_entry.keys, attach))
				return false;
			// A property's fade node is the root or below it, or on the chain above, whose references the attach takes itself.
			a_out.nodes = std::move(records.nodes);
			a_out.geometries = std::move(records.geometries);
			a_out.properties = std::move(records.properties);
			a_out.alphas = std::move(records.alphas);
			a_out.pins = std::exchange(records.pins, {});
			return true;
		}
	}

	void Install() { SceneWriter::Follow(SWF_EVENT_3D_LOADED, &OnLoaded); }

	bool TakeOver(const RE::NiAVObject& a_root, Records& a_out)
	{
		auto entry = Waiting().Take(&a_root);
		if (!entry)
			return false;
		const bool used = Use(*entry, a_root, a_out);
		// A used entry keeps only what no property names any more.
		if (!used || std::ranges::any_of(entry->materials, [](const auto& a_held) { return a_held != nullptr; }))
			LetGo(std::move(entry));
		return used;
	}

	void Update()
	{
		static std::uint64_t next = 0;
		const std::uint64_t now = Util::ClockNs();
		if (now < next)
			return;
		next = now + 1'000'000'000;
		Release(Waiting().Expire(now - std::min(now, kMaxAgeNs), kMaxEntries, kMaxBytes));
	}

	void Clear()
	{
		Release(Waiting().Expire(~0ull, 0, 0));
	}

	namespace
	{
		[[maybe_unused]] const bool g_loadedCaptureHolders = Snapshot::Holders::Register({ .name = "DCLF.LoadedCapture", .bound = Snapshot::Holders::Bound::World, .side = Snapshot::Holders::Side::Any, .count = [] { return Snapshot::Holders::Count{ .items = Waiting().Size(), .bytes = Waiting().Bytes() }; }, .holds = "a loaded root's captured subtree waiting for a batch, and its pins", .end = &Clear, .order = Snapshot::Holders::EndOrder::LoadedCapture });
	}
}
