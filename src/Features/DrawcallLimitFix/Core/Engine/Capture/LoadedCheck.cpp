// The check of captures taken at the load against the attaches' (LoadedCheck.h).

#include "Features/DrawcallLimitFix/Core/Engine/Capture/LoadedCheck.h"

#include "Features/DrawcallLimitFix/Core/Engine/Capture/LoadedCapture.h"
#include "Features/DrawcallLimitFix/Core/Engine/Capture/LoadedTable.h"
#include "Features/DrawcallLimitFix/Core/Engine/Capture/SceneWriter.h"
#include "Features/DrawcallLimitFix/Core/Engine/Capture/WriteNotes.h"
#include "Features/DrawcallLimitFix/Core/Engine/EngineReleases.h"
#include "Features/DrawcallLimitFix/Core/Engine/Lifetime.h"
#include "Features/DrawcallLimitFix/Core/Engine/LiveReads.h"
#include "Features/DrawcallLimitFix/Core/Engine/Walkers.h"
#include "Features/DrawcallLimitFix/Core/Gpu/ScenePublish.h"
#include "Features/DrawcallLimitFix/Core/Shading/LightingConstants.h"
#include "Features/DrawcallLimitFix/Core/Shading/MaterialPort.h"
#include "RenderGraph/Fatal.h"
#include "Testing/Testing.h"
#include "Utils/Switches.h"

#include <algorithm>
#include <bit>
#include <chrono>
#include <functional>
#include <map>
#include <mutex>
#include <unordered_map>

namespace DCLF::LoadedCheck
{
	namespace
	{
		using SceneCapture::AlphaRecord;
		using SceneCapture::GeometryRecord;
		using SceneCapture::NodeRecord;
		using SceneCapture::PropertyRecord;
		using SceneCapture::Records;
		using Stamps = WriteStamps<>;

		constexpr std::uint64_t kSettleNs = 500'000'000;     // a difference waits this long for its writer's note
		constexpr std::uint64_t kMaxAgeNs = 60'000'000'000;  // an entry with no attach is released after it
		constexpr std::size_t kMaxEntries = 20'000;
		constexpr std::size_t kMaxBytes = 512u << 20;
		constexpr std::uint32_t kAllFields = ~0u;

		std::uint64_t NowNs()
		{
			return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
		}

		// ---- The loaded capture ----

		struct NodeSeed
		{
			const void* key = nullptr;
			ScenePublish::SeedNode node;
			std::uint32_t formID = 0;
		};
		struct PropertySeed
		{
			const void* key = nullptr;
			LightingShadingInputs shading;
		};
		/** @brief A subtree as its load left it, with references on every object it names. */
		struct Loaded
		{
			Records records;
			std::vector<NodeSeed> nodes;
			std::vector<PropertySeed> properties;
			std::vector<std::unique_ptr<MaterialPort::MaterialSnapshot>> materials;
			std::vector<std::pair<const void*, Stamps::Stamp>> stamps;  // the records' and materials' keys
			std::vector<const void*> watched;
			std::uint64_t since = 0;  // WriteNotes' number before the first read
		};

		WriteNotes g_notes;
		auto& g_stamps = LoadedCapture::Detail::stamps;
		LoadedTable<Loaded> g_table;
		bool g_edits = false;
		bool g_strict = false;

		void Release(std::unique_ptr<Loaded> a_loaded)
		{
			if (!a_loaded)
				return;
			for (const void* key : a_loaded->watched)
				g_notes.Unwatch(key);
			EngineReleases::PushReferences(std::move(a_loaded->records.pins));
		}

		struct Totals
		{
			std::atomic<std::uint64_t> loads{ 0 }, loadNs{ 0 }, notParentless{ 0 }, attaches{ 0 }, compared{ 0 }, expired{ 0 }, changedWhileRead{ 0 };
			std::atomic<std::uint64_t> clean{ 0 }, dirty{ 0 }, falseDirty{ 0 }, repairable{ 0 }, repairs{ 0 }, stampMissed{ 0 }, unnamed{ 0 }, used{ 0 }, usedWrong{ 0 }, late{ 0 };
			std::atomic<std::uint64_t> objects{ 0 }, geometries{ 0 }, properties{ 0 }, materials{ 0 }, pins{ 0 }, bytes{ 0 }, maxBytes{ 0 };
			std::atomic<std::uint64_t> maxEntries{ 0 }, maxHeld{ 0 };
		} g_totals;

		void AddMax(std::atomic<std::uint64_t>& a_max, std::uint64_t a_value)
		{
			std::uint64_t at = a_max.load(std::memory_order_relaxed);
			while (at < a_value && !a_max.compare_exchange_weak(at, a_value, std::memory_order_relaxed)) {}
		}

		std::uint32_t OwnerID(const RE::NiAVObject& a_node)
		{
			const auto* owner = Engine::Lifetime::ReferenceAtHook(a_node);
			return owner ? owner->GetFormID() : 0u;
		}

		/** @brief a_property's material, read under a reference. Null when it has none to take. With a_watch its keys join that entry first. */
		std::unique_ptr<MaterialPort::MaterialSnapshot> CaptureMaterial(const RE::BSShaderProperty& a_property, Loaded* a_watch)
		{
			const auto taken = MaterialPort::TakeMaterial(a_property);
			if (!taken.referenced)
				return nullptr;
			const auto watch = [&](const void* a_key) {
				if (!a_key || !a_watch)
					return;
				a_watch->watched.push_back(a_key);
				g_notes.Watch(a_key);
			};
			watch(taken.material);
			if (a_watch)
				a_watch->stamps.emplace_back(taken.material, g_stamps.Of(taken.material));
			auto snapshot = std::make_unique<MaterialPort::MaterialSnapshot>();
			bool covered = MaterialPort::Capture(*taken.material, *snapshot);
			if (covered && a_watch) {
				// A texture still without its view gets one from its load, which is noted on the texture. Watched before the view is read.
				for (std::uint32_t i = 0; i < snapshot->textureCount; ++i)
					if (!snapshot->textures[i].view)
						watch(snapshot->At<const void*>(snapshot->textures[i].offset));
				*snapshot = {};
				covered = MaterialPort::Capture(*taken.material, *snapshot);
			}
			MaterialPort::ReleaseTaken(taken.material);
			return covered ? std::move(snapshot) : nullptr;
		}

		PropertyRecord CaptureHeldProperty(const RE::BSShaderProperty& a_property)
		{
			const auto taken = MaterialPort::TakeMaterial(a_property);
			auto record = SceneCapture::CaptureProperty(a_property, taken.freed ? nullptr : taken.material, taken.referenced);
			if (taken.referenced)
				MaterialPort::ReleaseTaken(taken.material);
			return record;
		}

		std::size_t BytesOf(const Loaded& a_loaded)
		{
			const auto& r = a_loaded.records;
			std::size_t bytes = sizeof(Loaded) + r.nodes.capacity() * sizeof(NodeRecord) + r.geometries.capacity() * sizeof(GeometryRecord) +
			                    r.properties.capacity() * sizeof(PropertyRecord) + r.alphas.capacity() * sizeof(AlphaRecord) + r.pins.capacity() * sizeof(void*) +
			                    a_loaded.stamps.capacity() * sizeof(a_loaded.stamps[0]);
			for (const auto& node : r.nodes)
				bytes += (node.children.capacity() + node.captured.capacity()) * sizeof(void*);
			for (const auto& geometry : r.geometries)
				bytes += geometry.partitions.capacity() * sizeof(GeometryRecord::Partition) + geometry.shown.capacity() + geometry.ranges.capacity() * sizeof(geometry.ranges[0]);
			// A material goes as a held snapshot, with its views.
			return bytes + a_loaded.materials.size() * sizeof(MaterialPort::HeldSnapshot);
		}

		/** @brief The loader's thread, with a_root parentless and nobody else's. Keys first, then the fields. */
		std::unique_ptr<Loaded> CaptureLoaded(const RE::NiAVObject& a_root)
		{
			auto loaded = std::make_unique<Loaded>();
			auto& records = loaded->records;
			loaded->since = g_notes.Now();
			std::vector<RE::NiAVObject*> objects;
			std::vector<RE::BSShaderProperty*> properties;
			std::vector<RE::NiAlphaProperty*> alphas;
			const auto watch = [&](const void* a_key) {
				if (!a_key)
					return;
				loaded->watched.push_back(a_key);
				g_notes.Watch(a_key);
			};
			const auto key = [&](const void* a_key) {
				watch(a_key);
				loaded->stamps.emplace_back(a_key, g_stamps.Of(a_key));
			};
			const auto add = [&](auto& a_list, auto* a_object) {
				if (!a_object || std::ranges::find(a_list, a_object) != a_list.end())
					return;
				key(a_object);
				records.pins.emplace_back(a_object);
				a_list.push_back(a_object);
			};
			Engine::ForEachLive(&a_root, [&](RE::NiAVObject& a_object, std::uint32_t) {
				key(&a_object);
				records.pins.emplace_back(&a_object);
				objects.push_back(&a_object);
				watch(Engine::Lifetime::ReferenceAtHook(a_object));
				if (auto* geometry = a_object.AsGeometry()) {
					auto& data = geometry->GetGeometryRuntimeData();
					add(properties, static_cast<RE::BSShaderProperty*>(data.shaderProperty.get()));
					add(alphas, data.alphaProperty.get());
					if (const void* skin = data.skinInstance.get())
						key(skin);
					if (geometry->GetType().get() == RE::BSGeometry::Type::kMultiIndexTriShape)
						add(properties, static_cast<RE::BSShaderProperty*>(
											static_cast<RE::BSMultiIndexTriShape*>(geometry)->GetMultiIndexTrishapeRuntimeData().additionalShaderProperty.get()));
				}
			});
			for (auto* object : objects) {
				records.nodes.push_back(SceneCapture::CaptureNode(*object));
				loaded->nodes.push_back({ object, ScenePublish::ReadSeedNode(*object), OwnerID(*object) });
				if (const auto* geometry = object->AsGeometry())
					records.geometries.push_back(SceneCapture::CaptureGeometry(*geometry));
			}
			for (const auto* property : properties) {
				if (auto material = CaptureMaterial(*property, loaded.get()); material && std::ranges::none_of(loaded->materials, [&](const auto& a_held) { return a_held->key == material->key; }))
					loaded->materials.push_back(std::move(material));
				records.properties.push_back(CaptureHeldProperty(*property));
				// The colour it points at is a key of its own, watched before its value is read.
				watch(ReadShadingInputs(*property).emissiveKey);
				loaded->properties.push_back({ property, ReadShadingInputs(*property) });
			}
			for (const auto* alpha : alphas)
				records.alphas.push_back(SceneCapture::CaptureAlpha(*alpha));
			for (const auto& geometry : records.geometries)
				if (geometry.property && std::ranges::find(properties, static_cast<const RE::BSShaderProperty*>(geometry.property)) == properties.end())
					g_totals.changedWhileRead.fetch_add(1, std::memory_order_relaxed);
			return loaded;
		}

		void OnLoaded(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			const auto* root = static_cast<const RE::NiAVObject*>(reinterpret_cast<const SWF_Loaded3DEvent*>(a_event)->object);
			if (root->parent) {
				g_totals.notParentless.fetch_add(1, std::memory_order_relaxed);
				return;
			}
			const auto start = NowNs();
			auto loaded = CaptureLoaded(*root);
			const auto now = NowNs();
			const auto bytes = BytesOf(*loaded);
			const auto& r = loaded->records;
			g_totals.loads.fetch_add(1, std::memory_order_relaxed);
			g_totals.loadNs.fetch_add(now - start, std::memory_order_relaxed);
			g_totals.objects.fetch_add(r.nodes.size(), std::memory_order_relaxed);
			g_totals.geometries.fetch_add(r.geometries.size(), std::memory_order_relaxed);
			g_totals.properties.fetch_add(r.properties.size(), std::memory_order_relaxed);
			g_totals.materials.fetch_add(loaded->materials.size(), std::memory_order_relaxed);
			g_totals.pins.fetch_add(r.pins.size(), std::memory_order_relaxed);
			g_totals.bytes.fetch_add(bytes, std::memory_order_relaxed);
			AddMax(g_totals.maxBytes, bytes);
			Release(g_table.Put(root, std::move(loaded), now, bytes));
			AddMax(g_totals.maxEntries, g_table.Size());
			AddMax(g_totals.maxHeld, g_table.Bytes());
			for (auto& old : g_table.Expire(now > kMaxAgeNs ? now - kMaxAgeNs : 0, kMaxEntries, kMaxBytes)) {
				g_totals.expired.fetch_add(1, std::memory_order_relaxed);
				Release(std::move(old));
			}
		}

		// ---- Differences and the notes that cover them ----

		struct Cover
		{
			const void* key = nullptr;
			NoteKind kind = NoteKind::Node;
			std::uint32_t fields = 0;
		};
		struct Difference
		{
			std::string field;   // "node hidden"
			std::string detail;  // the object and both values
			std::vector<Cover> covers;
			bool root = false;
		};
		/** @brief An attach's differences that no note covered yet, with the entry that keeps their objects and notes. */
		struct Waiting
		{
			std::unique_ptr<Loaded> loaded;
			std::vector<Difference> differences;
			std::vector<Difference> used;  // of the capture that the attach used
			std::uint64_t usedSince = 0;   // WriteNotes' number before that attach
			std::uint64_t until = 0;
		};
		struct Outcome
		{
			std::uint64_t root = 0, below = 0;
		};

		std::mutex g_lock;                                // the three members below
		std::map<std::string, Outcome> g_outcomes;        // by "<field> <- <hooks>"
		std::map<std::string, std::uint64_t> g_refusals;  // captures the stamps refused, by each hook that wrote below the root
		std::vector<Waiting> g_waiting;

		std::string WriterName(const NoteWriter& a_writer)
		{
			if (a_writer.event)
				return SceneWriter::EventName(a_writer.event);
			HMODULE module = nullptr;
			::GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<const char*>(a_writer.caller), &module);
			return fmt::format("{}+0x{:X}", module == ::GetModuleHandleA(nullptr) ? "game" : "CS",
				reinterpret_cast<std::uintptr_t>(a_writer.caller) - reinterpret_cast<std::uintptr_t>(module));
		}

		std::vector<WriteNotes::Note> NotesOn(const Difference& a_difference, std::uint64_t a_since)
		{
			std::vector<WriteNotes::Note> by;
			for (const auto& cover : a_difference.covers)
				g_notes.Covered(cover.key, cover.kind, cover.fields, a_since, &by);
			return by;
		}

		/** @brief Counts a_difference under the hooks that cover it. False when none does. */
		bool Name(const Difference& a_difference, std::uint64_t a_since)
		{
			const auto by = NotesOn(a_difference, a_since);
			if (by.empty())
				return false;
			std::vector<std::string> names;
			for (const auto& note : by)
				names.push_back(WriterName(note.writer));
			std::ranges::sort(names);
			names.erase(std::ranges::unique(names).begin(), names.end());
			std::string line = a_difference.field + " <- ";
			for (std::size_t i = 0; i < names.size(); ++i)
				line += (i ? ", " : "") + names[i];
			const std::scoped_lock lock(g_lock);
			auto& outcome = g_outcomes[line];
			++(a_difference.root ? outcome.root : outcome.below);
			return true;
		}

		void CountUnnamed(const Difference& a_difference)
		{
			{
				const std::scoped_lock lock(g_lock);
				auto& outcome = g_outcomes[a_difference.field + " <- no hook"];
				++(a_difference.root ? outcome.root : outcome.below);
			}
			if (a_difference.root)
				return;
			const auto count = g_totals.unnamed.fetch_add(1, std::memory_order_relaxed);
			const auto line = fmt::format("loaded check: {} changed between the load and the attach with no hook: {}", a_difference.field, a_difference.detail);
			if (g_strict)
				::RenderGraph::Fatal("scene mirror", line + " (CS_DCLF_MIRROR_STRICT=1)");
			if (count < 64)
				logger::error("[DCLF] {} <- UNNAMED", line);
		}

		/** @brief An attach used a value that a write before it had replaced: the write was not seen, or no hook has it. */
		void CountUsedWrong(const Difference& a_difference)
		{
			const auto count = g_totals.usedWrong.fetch_add(1, std::memory_order_relaxed);
			const auto line = fmt::format("loaded check: an attach used an old {}: {}", a_difference.field, a_difference.detail);
			if (g_strict)
				::RenderGraph::Fatal("scene mirror", line + " (CS_DCLF_MIRROR_STRICT=1)");
			if (count < 64)
				logger::error("[DCLF] {} <- STALE", line);
		}

		/** @brief Judges the differences whose wait is over, all of them with a_all. */
		void Settle(std::uint64_t a_now, bool a_all)
		{
			std::vector<Waiting> due;
			{
				const std::scoped_lock lock(g_lock);
				const auto over = std::ranges::partition(g_waiting, [&](const Waiting& a_waiting) { return !a_all && a_waiting.until > a_now; });
				std::ranges::move(over, std::back_inserter(due));
				g_waiting.erase(over.begin(), over.end());
			}
			for (auto& waiting : due) {
				for (const auto& difference : waiting.differences)
					if (Name(difference, waiting.loaded->since))
						g_totals.late.fetch_add(1, std::memory_order_relaxed);
					else
						CountUnnamed(difference);
				for (const auto& difference : waiting.used)
					if (NotesOn(difference, waiting.usedSince).empty())
						CountUsedWrong(difference);
				Release(std::move(waiting.loaded));
			}
		}

		// ---- The comparison ----

		std::string Describe(const void* a_object)
		{
			return Engine::LiveReads::Describe(static_cast<const RE::NiAVObject*>(a_object), "object");
		}

		enum ShadingField : std::uint32_t
		{
			kShadingFlags,
			kShadingEnvmap,
			kShadingSpecular,
			kShadingAlpha,
			kShadingMaterialAlpha,
			kShadingRefraction,
			kShadingEmissiveMult,
			kShadingEmissive,
			kShadingEmissiveKey,
			kShadingMaterial,
			kShadingFields
		};
		constexpr std::array<const char*, kShadingFields> kShadingNames{ "flags", "envmap fade", "specular fade", "alpha", "material alpha", "refraction power",
			"emissive multiplier", "emissive colour", "emissive source", "has material or emissive" };
		// The property record's fields whose writers move each.
		constexpr std::array<std::uint32_t, kShadingFields> kShadingWriters{ PropertyRecord::kFlags, 0, 0, PropertyRecord::kAlphaValue,
			PropertyRecord::kMaterialAlpha | PropertyRecord::kMaterial, PropertyRecord::kMaterial, 0, PropertyRecord::kEmissive, PropertyRecord::kEmissive,
			PropertyRecord::kMaterial | PropertyRecord::kEmissive };

		std::uint32_t DifferShading(const LightingShadingInputs& a_held, const LightingShadingInputs& a_now)
		{
			const auto differ = [](float a_left, float a_right) { return std::bit_cast<std::uint32_t>(a_left) != std::bit_cast<std::uint32_t>(a_right); };
			std::uint32_t d = 0;
			const auto note = [&](bool a_differs, ShadingField a_field) { d |= a_differs ? 1u << a_field : 0u; };
			note(a_held.flags != a_now.flags, kShadingFlags);
			note(differ(a_held.envmapLODFade, a_now.envmapLODFade), kShadingEnvmap);
			note(differ(a_held.specularLODFade, a_now.specularLODFade), kShadingSpecular);
			note(differ(a_held.alpha, a_now.alpha), kShadingAlpha);
			note(differ(a_held.materialAlpha, a_now.materialAlpha), kShadingMaterialAlpha);
			note(differ(a_held.refractionPower, a_now.refractionPower), kShadingRefraction);
			note(differ(a_held.emissiveMult, a_now.emissiveMult), kShadingEmissiveMult);
			note(std::memcmp(a_held.emissive, a_now.emissive, sizeof(a_held.emissive)) != 0, kShadingEmissive);
			note(a_held.emissiveKey != a_now.emissiveKey, kShadingEmissiveKey);
			note(a_held.hasMaterial != a_now.hasMaterial || a_held.hasEmissive != a_now.hasEmissive, kShadingMaterial);
			return d;
		}

		template <class Record>
		using ByKey = std::unordered_map<const void*, const Record*>;
		template <class Record>
		ByKey<Record> Index(const std::vector<Record>& a_records)
		{
			ByKey<Record> at;
			for (const auto& record : a_records)
				at.emplace(record.key, &record);
			return at;
		}

		/** @brief Every field of one record type that differs, each given to a_more for its other covers and its detail. */
		template <class Record, class More>
		void CompareRecords(const std::vector<Record>& a_held, const ByKey<Record>& a_now, NoteKind a_kind, const char* a_what, const void* a_root, std::vector<Difference>& a_out, More&& a_more)
		{
			for (const auto& held : a_held) {
				const auto it = a_now.find(held.key);
				// An object that left the subtree: its old parent's child list differs, and that difference needs its hook.
				if (it == a_now.end())
					continue;
				std::uint32_t fields = it->second->Differ(held);
				if constexpr (std::is_same_v<Record, NodeRecord>)
					if (held.key == a_root)
						fields &= ~static_cast<std::uint32_t>(NodeRecord::kParent);
				for (; fields; fields &= fields - 1) {
					const std::uint32_t bit = fields & (~fields + 1);
					Difference difference;
					difference.field = fmt::format("{} {}", a_what, Record::kFieldNames[std::countr_zero(bit)]);
					difference.root = held.key == a_root;
					difference.covers.push_back({ held.key, a_kind, bit });
					a_more(held, *it->second, bit, difference);
					a_out.push_back(std::move(difference));
				}
			}
		}

		/** @brief Every field that a_captured, or a live read now, holds differently from a_loaded. In the attach hook. */
		std::vector<Difference> Compare(const Loaded& a_loaded, const Records& a_captured, const RE::NiAVObject& a_root)
		{
			std::vector<Difference> out;
			const auto nodes = Index(a_captured.nodes);
			const auto properties = Index(a_captured.properties);
			CompareRecords(a_loaded.records.nodes, nodes, NoteKind::Node, "node", &a_root, out, [&](const NodeRecord& a_held, const NodeRecord& a_now, std::uint32_t, Difference& a_out) {
				a_out.detail = fmt::format("{} (flags {:X}/{:X}, {}/{} children, fade {}/{}, type {}/{})", Describe(a_held.key), a_held.flags, a_now.flags, a_held.children.size(),
					a_now.children.size(), a_held.currentFade, a_now.currentFade, a_held.fadeType, a_now.fadeType);
			});
			CompareRecords(a_loaded.records.geometries, Index(a_captured.geometries), NoteKind::Geometry, "geometry", &a_root, out,
				[&](const GeometryRecord& a_held, const GeometryRecord& a_now, std::uint32_t a_bit, Difference& a_out) {
					// The dismember setter knows only the skin.
					if (a_held.skin)
						a_out.covers.push_back({ a_held.skin, NoteKind::Geometry, a_bit });
					const auto shown = [](const GeometryRecord& a_record) {
						std::string bits;
						for (const auto part : a_record.shown)
							bits += part ? '1' : '0';
						return bits;
					};
					a_out.detail = fmt::format("{} (skin {}/{}, partitions shown {}/{})", Describe(a_held.key), a_held.skin, a_now.skin, shown(a_held), shown(a_now));
				});
			std::unordered_map<const void*, const void*> userOf;  // a property's or alpha's first geometry
			for (const auto& geometry : a_loaded.records.geometries)
				for (const void* used : { geometry.property, geometry.layerProperty, geometry.alpha })
					if (used)
						userOf.emplace(used, geometry.key);
			const auto user = [&](const void* a_key) {
				const auto it = userOf.find(a_key);
				return it == userOf.end() ? std::string("no geometry") : Describe(it->second);
			};
			CompareRecords(a_loaded.records.properties, properties, NoteKind::Property, "property", &a_root, out,
				[&](const PropertyRecord& a_held, const PropertyRecord& a_now, std::uint32_t a_bit, Difference& a_out) {
					constexpr std::uint32_t kOfMaterial = PropertyRecord::kMaterialAlpha | PropertyRecord::kMaterialOther | PropertyRecord::kLandBlend | PropertyRecord::kProjected;
					if (a_held.material && (a_bit & kOfMaterial))
						a_out.covers.push_back({ a_held.material, NoteKind::Material, kAllFields });
					if (a_bit & PropertyRecord::kMaterialOther)
						for (const auto& material : a_loaded.materials)
							if (material->key == a_held.material)
								for (std::uint32_t i = 0; i < material->textureCount; ++i)
									if (!material->textures[i].view)
										a_out.covers.push_back({ material->At<const void*>(material->textures[i].offset), NoteKind::Texture, kAllFields });
					a_out.detail = fmt::format("{} (flags {:X}/{:X}, material alpha {}/{}, alpha {}/{})", user(a_held.key), a_held.flags, a_now.flags, a_held.materialAlpha,
						a_now.materialAlpha, a_held.alpha, a_now.alpha);
				});
			CompareRecords(a_loaded.records.alphas, Index(a_captured.alphas), NoteKind::Alpha, "alpha", &a_root, out,
				[&](const AlphaRecord& a_held, const AlphaRecord& a_now, std::uint32_t, Difference& a_out) {
					a_out.detail = fmt::format("{} (flags {:X}/{:X}, threshold {}/{})", user(a_held.key), a_held.flags, a_now.flags, a_held.threshold, a_now.threshold);
				});

			std::unordered_map<const void*, const NodeRecord*> loadedNodes = Index(a_loaded.records.nodes);
			const auto seed = [&](const NodeSeed& a_held, const char* a_field, std::vector<Cover> a_covers, const std::string& a_values) {
				out.push_back({ a_field, fmt::format("{} ({})", Describe(a_held.key), a_values), std::move(a_covers), a_held.key == &a_root });
			};
			for (const auto& held : a_loaded.nodes) {
				if (!nodes.contains(held.key))
					continue;
				const auto& object = *static_cast<const RE::NiAVObject*>(held.key);
				const auto live = ScenePublish::ReadSeedNode(object);
				if (std::memcmp(held.node.bound, live.bound, sizeof(live.bound)) != 0) {
					// A world update writes the bounds of everything under the object its hook names, or under that object's reference.
					std::vector<Cover> covers;
					for (auto at = loadedNodes.find(held.key); at != loadedNodes.end(); at = loadedNodes.find(at->second->parent)) {
						covers.push_back({ at->second->key, NoteKind::Bound, kAllFields });
						if (at->second->userData)
							covers.push_back({ at->second->userData, NoteKind::Bound, kAllFields });
					}
					const auto &a = held.node.bound, &b = live.bound;
					seed(held, "bound", std::move(covers), fmt::format("{} {} {} {} / {} {} {} {}", a[0], a[1], a[2], a[3], b[0], b[1], b[2], b[3]));
				}
				if (held.node.lodType != live.lodType)
					seed(held, "LOD type", { { held.key, NoteKind::Node, NodeRecord::kFadeType } }, fmt::format("{:X}/{:X}", held.node.lodType, live.lodType));
				if (held.node.ignoreFade != live.ignoreFade)
					seed(held, "ignore fade", { { held.key, NoteKind::Node, NodeRecord::kHidden | NodeRecord::kFlags } }, fmt::format("{}/{}", held.node.ignoreFade, live.ignoreFade));
				if (held.node.gate != live.gate || held.node.cullingMode != live.cullingMode || held.node.shape != live.shape)
					seed(held, "gate", {},
						fmt::format("kind {}/{}, culling mode {}/{}, shape {}/{}", held.node.gate, live.gate, held.node.cullingMode, live.cullingMode, held.node.shape, live.shape));
				if (const auto id = OwnerID(object); held.formID != id)
					seed(held, "owner form ID", { { held.key, NoteKind::Node, NodeRecord::kUserData } }, fmt::format("{:08X}/{:08X}", held.formID, id));
			}

			for (const auto& held : a_loaded.properties) {
				const auto it = properties.find(held.key);
				if (it == properties.end())
					continue;
				const auto live = ReadShadingInputs(*static_cast<const RE::BSShaderProperty*>(held.key));
				for (std::uint32_t fields = DifferShading(held.shading, live); fields; fields &= fields - 1) {
					const auto at = static_cast<std::uint32_t>(std::countr_zero(fields));
					Difference difference;
					difference.field = fmt::format("shading {}", kShadingNames[at]);
					difference.covers.push_back({ held.key, NoteKind::Shading, kAllFields });
					if (kShadingWriters[at])
						difference.covers.push_back({ held.key, NoteKind::Property, kShadingWriters[at] });
					if (at == kShadingMaterialAlpha || at == kShadingRefraction)
						difference.covers.push_back({ it->second->material, NoteKind::Material, kAllFields });
					if (at == kShadingEmissive)
						difference.covers.push_back({ held.shading.emissiveKey, NoteKind::Shading, kAllFields });
					difference.detail = fmt::format("{} (flags {:X}/{:X}, fades {} {}/{} {}, alpha {}/{}, material alpha {}/{}, emissive x{}/{})", user(held.key), held.shading.flags,
						live.flags, held.shading.envmapLODFade, held.shading.specularLODFade, live.envmapLODFade, live.specularLODFade, held.shading.alpha, live.alpha,
						held.shading.materialAlpha, live.materialAlpha, held.shading.emissiveMult, live.emissiveMult);
					out.push_back(std::move(difference));
				}
			}

			// Only a material its property still names: a swapped one is the property's difference.
			std::vector<const void*> done;
			for (const auto& [key, record] : properties) {
				const auto held = std::ranges::find_if(a_loaded.materials, [&](const auto& a_held) { return a_held->key == record->material; });
				if (held == a_loaded.materials.end() || std::ranges::find(done, record->material) != done.end())
					continue;
				const auto live = CaptureMaterial(*static_cast<const RE::BSShaderProperty*>(key), nullptr);
				if (!live || live->key != (*held)->key)
					continue;
				done.push_back(record->material);
				const auto& before = **held;
				if (MaterialPort::SnapshotChangeOf(before, *live) == MaterialPort::SnapshotChange::None)
					continue;
				// Past the vtable and the reference count.
				std::uint32_t byte = 0xC;
				const std::uint32_t size = std::min(before.size, live->size);
				while (byte < size && before.bytes[byte] == live->bytes[byte])
					++byte;
				if (byte < size)
					out.push_back({ "material bytes", fmt::format("{}: feature {}, first at +0x{:X} of 0x{:X}", user(key), live->feature, byte, size),
						{ { live->key, NoteKind::Material, kAllFields } } });
				for (std::uint32_t i = 0; i < std::min(before.textureCount, live->textureCount); ++i)
					if (before.textures[i].view != live->textures[i].view)
						out.push_back({ "material texture view",
							fmt::format("{}: feature {}, field +0x{:X}, {}", user(key), live->feature, live->textures[i].offset, before.textures[i].view ? "replaced" : "made"),
							{ { live->key, NoteKind::Material, kAllFields }, { before.At<const void*>(before.textures[i].offset), NoteKind::Texture, kAllFields } } });
			}
			return out;
		}

		/**
		 * @brief What a_used, the records that an attach took over from the load, holds differently from a_live, captured right after. A write
		 * between the two is numbered above the attach and is replayed over it, so a difference with such a note is none.
		 */
		std::vector<Difference> CompareUsed(const Records& a_used, const Records& a_live)
		{
			std::vector<Difference> out;
			const auto nodes = Index(a_live.nodes);
			const auto geometries = Index(a_live.geometries);
			const auto properties = Index(a_live.properties);
			const auto alphas = Index(a_live.alphas);
			CompareRecords(a_used.nodes, nodes, NoteKind::Node, "node", nullptr, out, [](const NodeRecord& a_held, const NodeRecord&, std::uint32_t, Difference& a_out) {
				a_out.detail = Describe(a_held.key);
			});
			CompareRecords(a_used.geometries, geometries, NoteKind::Geometry, "geometry", nullptr, out,
				[](const GeometryRecord& a_held, const GeometryRecord&, std::uint32_t a_bit, Difference& a_out) {
					if (a_held.skin)
						a_out.covers.push_back({ a_held.skin, NoteKind::Geometry, a_bit });
					a_out.detail = Describe(a_held.key);
				});
			CompareRecords(a_used.properties, properties, NoteKind::Property, "property", nullptr, out,
				[](const PropertyRecord& a_held, const PropertyRecord& a_now, std::uint32_t, Difference& a_out) {
					for (const void* material : { a_held.material, a_now.material })
						if (material)
							a_out.covers.push_back({ material, NoteKind::Material, kAllFields });
					a_out.detail = fmt::format("{} (material {}/{}, flags {:X}/{:X})", a_held.key, a_held.material, a_now.material, a_held.flags, a_now.flags);
				});
			CompareRecords(a_used.alphas, alphas, NoteKind::Alpha, "alpha", nullptr, out,
				[](const AlphaRecord& a_held, const AlphaRecord& a_now, std::uint32_t, Difference& a_out) {
					a_out.detail = fmt::format("{} (flags {:X}/{:X})", a_held.key, a_held.flags, a_now.flags);
				});
			// The same objects. Another list of children shows as a node's difference already.
			if (out.empty() && (a_used.nodes.size() != nodes.size() || a_used.geometries.size() != geometries.size() || a_used.properties.size() != properties.size() ||
								   a_used.alphas.size() != alphas.size()))
				out.push_back({ "set of records", fmt::format("{} ({}/{} nodes, {}/{} geometries, {}/{} properties, {}/{} alphas)", Describe(a_used.nodes[0].key), a_used.nodes.size(),
													  nodes.size(), a_used.geometries.size(), geometries.size(), a_used.properties.size(), properties.size(), a_used.alphas.size(), alphas.size()) });
			return out;
		}

		// ---- The deliberate edits ----

		using Undo = std::function<void()>;

		struct Edit
		{
			const char* field;  // the difference it must show as
			/** @brief Edits one live field under a_root. Returns what puts it back, empty when the subtree has no such field. */
			Undo (*apply)(const Loaded& a_loaded, const RE::NiAVObject& a_root);
			std::atomic<std::uint32_t> tries{ 0 }, shown{ 0 };
		};

		template <class T>
		Undo Swap(void* a_at, T a_value)
		{
			auto* at = static_cast<T*>(a_at);
			const T before = *at;
			*at = a_value;
			return [at, before] { *at = before; };
		}
		void* Field(void* a_object, std::size_t a_offset) { return static_cast<std::byte*>(a_object) + a_offset; }
		/** @brief Flips a bit of a word whose other bits other threads write. */
		Undo Flip(void* a_at, std::uint32_t a_bit)
		{
			auto* at = reinterpret_cast<volatile long*>(static_cast<std::byte*>(a_at) + a_bit / 32 * 4);
			const long bits = static_cast<long>(1u << (a_bit % 32));
			_InterlockedXor(at, bits);
			return [at, bits] { _InterlockedXor(at, bits); };
		}

		template <class Visit>
		Undo FirstNode(const Loaded& a_loaded, const RE::NiAVObject* a_skip, Visit&& a_visit)
		{
			for (const auto& node : a_loaded.records.nodes)
				if (node.key != a_skip)
					if (Undo undo = a_visit(node, *static_cast<RE::NiAVObject*>(const_cast<void*>(node.key))))
						return undo;
			return {};
		}
		template <class Visit>
		Undo FirstGeometry(const Loaded& a_loaded, Visit&& a_visit)
		{
			for (const auto& geometry : a_loaded.records.geometries)
				if (Undo undo = a_visit(geometry, *static_cast<RE::BSGeometry*>(const_cast<void*>(geometry.key))))
					return undo;
			return {};
		}
		RE::BSLightingShaderProperty* FirstLighting(const Loaded& a_loaded)
		{
			for (const auto& property : a_loaded.records.properties)
				if (property.lighting && property.material)
					return static_cast<RE::BSLightingShaderProperty*>(const_cast<void*>(property.key));
			return nullptr;
		}
		RE::NiAlphaProperty* FirstAlpha(const Loaded& a_loaded)
		{
			return a_loaded.records.alphas.empty() ? nullptr : static_cast<RE::NiAlphaProperty*>(const_cast<void*>(a_loaded.records.alphas[0].key));
		}

		constexpr std::size_t kFlagsAt = 0xF4;

		Undo EditHidden(const Loaded& a_loaded, const RE::NiAVObject& a_root)
		{
			return FirstNode(a_loaded, &a_root, [](const NodeRecord&, RE::NiAVObject& a_node) { return Flip(Field(&a_node, kFlagsAt), 0); });
		}
		Undo EditFlags(const Loaded& a_loaded, const RE::NiAVObject& a_root)
		{
			return FirstNode(a_loaded, &a_root,
				[](const NodeRecord& a_record, RE::NiAVObject& a_node) { return a_record.kind & SceneCapture::kKindGeometry ? Flip(Field(&a_node, kFlagsAt), 12) : Undo{}; });
		}
		Undo EditChildren(const Loaded& a_loaded, const RE::NiAVObject& a_root)
		{
			return FirstNode(a_loaded, &a_root, [](const NodeRecord& a_record, RE::NiAVObject& a_node) -> Undo {
				if (a_record.children.size() < 2 || a_record.children[0] == a_record.children[1])
					return {};
				auto* slots = reinterpret_cast<void**>(const_cast<RE::NiPointer<RE::NiAVObject>*>(Engine::Children(*a_node.AsNode()).data()));
				std::swap(slots[0], slots[1]);
				return [slots] { std::swap(slots[0], slots[1]); };
			});
		}
		Undo EditSwitch(const Loaded& a_loaded, const RE::NiAVObject&)
		{
			return FirstNode(a_loaded, nullptr, [](const NodeRecord& a_record, RE::NiAVObject& a_node) {
				return (a_record.kind & SceneCapture::kKindSwitch) && a_record.switchIndex >= 0 ? Swap<std::int32_t>(Field(&a_node, 0x12C), -1) : Undo{};
			});
		}
		Undo EditFadeNear(const Loaded& a_loaded, const RE::NiAVObject&)
		{
			return FirstNode(a_loaded, nullptr, [](const NodeRecord& a_record, RE::NiAVObject& a_node) {
				return a_record.kind & SceneCapture::kKindFadeNode ? Swap<float>(Field(&a_node, 0x128), a_record.fadeNear + 1.0f) : Undo{};
			});
		}
		Undo EditOwner(const Loaded& a_loaded, const RE::NiAVObject& a_root)
		{
			return a_loaded.nodes[0].formID ? Swap<void*>(Field(&const_cast<RE::NiAVObject&>(a_root), 0xF8), nullptr) : Undo{};
		}
		Undo EditBound(const Loaded& a_loaded, const RE::NiAVObject& a_root)
		{
			return FirstNode(a_loaded, &a_root, [](const NodeRecord&, RE::NiAVObject& a_node) { return Swap<float>(&a_node.worldBound.radius, a_node.worldBound.radius + 1.0f); });
		}
		Undo EditGate(const Loaded& a_loaded, const RE::NiAVObject&)
		{
			for (const auto& node : a_loaded.nodes)
				if (node.node.gate) {
					auto& mode = static_cast<RE::BSMultiBoundNode*>(static_cast<RE::NiAVObject*>(const_cast<void*>(node.key)))->GetRuntimeData().cullingMode;
					return Flip(&mode, 0);
				}
			return {};
		}
		Undo EditTriangles(const Loaded& a_loaded, const RE::NiAVObject&)
		{
			return FirstGeometry(a_loaded, [](const GeometryRecord& a_record, RE::BSGeometry& a_geometry) -> Undo {
				if (!a_record.triangleCount)
					return {};
				auto& count = static_cast<RE::BSTriShape&>(a_geometry).GetTrishapeRuntimeData().triangleCount;
				--count;
				return [&count] { ++count; };
			});
		}
		Undo EditDismember(const Loaded& a_loaded, const RE::NiAVObject&)
		{
			return FirstGeometry(a_loaded, [](const GeometryRecord& a_record, RE::BSGeometry& a_geometry) -> Undo {
				if (a_record.shown.empty())
					return {};
				auto& visible = static_cast<RE::BSDismemberSkinInstance*>(a_geometry.GetGeometryRuntimeData().skinInstance.get())->GetRuntimeData().partitions[0].editorVisible;
				visible = !visible;
				return [&visible] { visible = !visible; };
			});
		}
		Undo EditGeometryAlpha(const Loaded& a_loaded, const RE::NiAVObject&)
		{
			return FirstGeometry(a_loaded, [](const GeometryRecord& a_record, RE::BSGeometry& a_geometry) {
				return a_record.alpha ? Swap<void*>(&a_geometry.GetGeometryRuntimeData().alphaProperty, nullptr) : Undo{};
			});
		}
		Undo EditPropertyFlags(const Loaded& a_loaded, const RE::NiAVObject&)
		{
			auto* property = FirstLighting(a_loaded);
			return property ? Flip(&property->flags, static_cast<std::uint32_t>(std::countr_zero(static_cast<std::uint64_t>(RE::BSShaderProperty::EShaderPropertyFlag::kMenuScreen)))) : Undo{};
		}
		Undo EditPropertyAlpha(const Loaded& a_loaded, const RE::NiAVObject&)
		{
			auto* property = FirstLighting(a_loaded);
			return property ? Swap<float>(&property->alpha, property->alpha * 0.5f + 0.125f) : Undo{};
		}
		Undo EditAlphaThreshold(const Loaded& a_loaded, const RE::NiAVObject&)
		{
			auto* alpha = FirstAlpha(a_loaded);
			return alpha ? Swap<std::uint8_t>(&alpha->alphaThreshold, static_cast<std::uint8_t>(alpha->alphaThreshold ^ 1)) : Undo{};
		}
		Undo EditAlphaFlags(const Loaded& a_loaded, const RE::NiAVObject&)
		{
			auto* alpha = FirstAlpha(a_loaded);
			return alpha ? Swap<std::uint16_t>(&alpha->alphaFlags, static_cast<std::uint16_t>(alpha->alphaFlags ^ 0x8000)) : Undo{};
		}
		Undo EditMaterial(const Loaded& a_loaded, const RE::NiAVObject&)
		{
			auto* property = FirstLighting(a_loaded);
			if (!property)
				return {};
			auto& power = static_cast<RE::BSLightingShaderMaterialBase*>(property->material)->specularPower;
			return Swap<float>(&power, power + 1.0f);
		}
		Undo EditShading(const Loaded& a_loaded, const RE::NiAVObject&)
		{
			auto* property = FirstLighting(a_loaded);
			return property ? Swap<float>(&property->emissiveMult, property->emissiveMult + 1.0f) : Undo{};
		}

		Edit g_editList[] = {
			{ "node hidden", &EditHidden },
			{ "node flags", &EditFlags },
			{ "node children", &EditChildren },
			{ "node switch", &EditSwitch },
			{ "node fade near", &EditFadeNear },
			{ "node user data", &EditOwner },
			{ "owner form ID", &EditOwner },
			{ "bound", &EditBound },
			{ "gate", &EditGate },
			{ "geometry renderer", &EditTriangles },
			{ "geometry dismember", &EditDismember },
			{ "geometry alpha", &EditGeometryAlpha },
			{ "property flags", &EditPropertyFlags },
			{ "property alpha", &EditPropertyAlpha },
			{ "alpha threshold", &EditAlphaThreshold },
			{ "alpha flags", &EditAlphaFlags },
			{ "material bytes", &EditMaterial },
			{ "shading emissive multiplier", &EditShading },
		};

		/** @brief Applies the least tried of the edits not shown yet that a_loaded has a field for. */
		std::pair<Edit*, Undo> ApplyEdit(const Loaded& a_loaded, const RE::NiAVObject& a_root)
		{
			std::vector<Edit*> edits;
			for (auto& edit : g_editList)
				if (!edit.shown.load(std::memory_order_relaxed))
					edits.push_back(&edit);
			std::ranges::stable_sort(edits, {}, [](const Edit* a_edit) { return a_edit->tries.load(std::memory_order_relaxed); });
			for (auto* edit : edits)
				if (Undo undo = edit->apply(a_loaded, a_root))
					return { edit, std::move(undo) };
			return {};
		}

		// ---- The report ----

		void Report()
		{
			Settle(0, true);
			const auto& t = g_totals;
			const auto loads = static_cast<double>(std::max<std::uint64_t>(t.loads.load(), 1));
			const auto each = [&](const std::atomic<std::uint64_t>& a_total) { return static_cast<double>(a_total.load()) / loads; };
			logger::info("[DCLF] loaded check: {} loads captured in {:.1f} ms on their threads, {} of the {} attaches compared; {} entries left, {} expired, {} loaded with a parent, {} changed while read",
				t.loads.load(), static_cast<double>(t.loadNs.load()) / 1e6, t.compared.load(), t.attaches.load(), g_table.Size(), t.expired.load(), t.notParentless.load(),
				t.changedWhileRead.load());
			logger::info("[DCLF] loaded check: an entry holds {:.1f} objects, {:.1f} geometries, {:.1f} properties, {:.1f} materials, {:.1f} references, {:.1f} KB (most {:.1f} KB); most at once {} entries, {:.1f} MB",
				each(t.objects), each(t.geometries), each(t.properties), each(t.materials), each(t.pins), each(t.bytes) / 1024.0, static_cast<double>(t.maxBytes.load()) / 1024.0,
				t.maxEntries.load(), static_cast<double>(t.maxHeld.load()) / 1048576.0);
			logger::info("[DCLF] loaded check: by the write stamps {} captures usable, {} not ({} with no write noted; {} for {} shared properties, alphas and materials alone); {} writes the stamps missed", t.clean.load(),
				t.dirty.load(), t.falseDirty.load(), t.repairable.load(), t.repairs.load(), t.stampMissed.load());
			{
				const std::scoped_lock lock(g_lock);
				for (const auto& [line, outcome] : g_outcomes)
					logger::info("[DCLF] loaded check: {}: {} below the root, {} at the root", line, outcome.below, outcome.root);
				for (const auto& [line, count] : g_refusals)
					logger::info("[DCLF] loaded check: {} captures not usable for writes below the root by: {}", count, line.empty() ? "no noted write" : line);
			}
			if (g_edits)
				for (const auto& edit : g_editList)
					logger::info("[DCLF] loaded check: edit of {}: {}", edit.field,
						edit.shown.load() ? "named" : edit.tries.load() ? fmt::format("NOT NAMED in {} tries", edit.tries.load()) :
																		  "no attach had the field");
			logger::info("[DCLF] loaded check: {} captures that an attach used compared, {} old values in them", t.used.load(), t.usedWrong.load());
			const bool clean = !t.unnamed.load() && !t.stampMissed.load() && !t.usedWrong.load();
			logger::info("[DCLF] loaded check: {} differences below a root with no hook, {} named late {}", t.unnamed.load(), t.late.load(), clean ? "<- OK" : "<- DIFFERS");
		}

		void Note(const void* a_key, NoteKind a_kind, std::uint32_t a_fields)
		{
			if (!a_key)
				return;
			g_notes.Add(a_key, a_kind, a_fields, [] {
				NoteWriter writer{ SceneWriter::CurrentEvent() };
				if (!writer.event) {
					// Past this lambda, Note and the caller in this file.
					void* frames[1]{};
					writer.caller = ::RtlCaptureStackBackTrace(3, 1, frames, nullptr) ? frames[0] : nullptr;
				}
				return writer;
			});
		}

		/** @brief Writes noted up to a_noted whose key the stamps, read after that, call unmoved. Such a capture would be used with the old field. */
		void CheckStamps(const Loaded& a_loaded, const Difference& a_difference, const std::vector<const void*>& a_moved, std::uint64_t a_noted)
		{
			for (const auto& cover : a_difference.covers) {
				// The old parent's key answers for a child that left it.
				const bool parent = cover.kind == NoteKind::Node && cover.fields == NodeRecord::kParent;
				if (parent || cover.kind == NoteKind::Bound || cover.kind == NoteKind::Shading || std::ranges::find(a_moved, cover.key) != a_moved.end() ||
					std::ranges::find(a_loaded.stamps, cover.key, &std::pair<const void*, Stamps::Stamp>::first) == a_loaded.stamps.end())
					continue;
				std::vector<WriteNotes::Note> by;
				g_notes.Covered(cover.key, cover.kind, cover.fields, a_loaded.since, &by);
				if (std::ranges::none_of(by, [&](const auto& a_note) { return a_note.number <= a_noted; }))
					continue;
				if (g_totals.stampMissed.fetch_add(1, std::memory_order_relaxed) < 16)
					logger::error("[DCLF] loaded check: {} was written by a hook the stamps did not show: {}", a_difference.field, a_difference.detail);
			}
		}
	}

	void Init()
	{
		const auto mode = Switches::Number("CS_DCLF_LOADED_CHECK");
		if (!mode)
			return;
		g_edits = mode >= 2;
		g_strict = Switches::On("CS_DCLF_MIRROR_STRICT");
		SceneWriter::ObserveHandlers();
		Detail::on = true;
	}

	void Install()
	{
		if (!On())
			return;
		if (!SceneWriter::Has(SWF_CAP_LOADED_3D) || !SceneWriter::Subscribe(SWF_EVENT_3D_LOADED, &OnLoaded)) {
			Detail::on = false;
			logger::warn("[DCLF] loaded check: SceneWriterFramework has no 3D loaded event; off");
			return;
		}
		::Testing::RegisterExitReport(&Report);
		logger::info("[DCLF] loaded check: captures taken at the load are compared at the attach{}{}", g_edits ? ", with deliberate edits" : "", g_strict ? ", strict" : "");
	}

	std::unique_ptr<Records> CaptureAttached(const RE::NiAVObject& a_root, const RE::NiAVObject* a_parent)
	{
		if (!On())
			return SceneCapture::CaptureAttached(a_root, true);
		NoteChildEdit(&a_root, a_parent);
		Settle(NowNs(), false);
		// Attached below a parent that waits itself: its own entry stays for the attach that brings it into the world.
		auto loaded = SceneCapture::InWorld(&a_root) ? g_table.Take(&a_root) : nullptr;
		auto [edit, undo] = loaded && g_edits ? ApplyEdit(*loaded, a_root) : std::pair<Edit*, Undo>{};
		const auto noted = g_notes.Now();
		auto used = SceneCapture::CaptureAttached(a_root, true);
		auto live = used && used->loaded ? SceneCapture::CaptureAttached(a_root) : nullptr;
		auto& captured = live ? live : used;  // read at the attach
		g_totals.attaches.fetch_add(captured ? 1 : 0, std::memory_order_relaxed);
		if (!loaded || !captured) {
			if (undo)
				undo();
			Release(std::move(loaded));
			return std::move(used);
		}
		g_totals.compared.fetch_add(1, std::memory_order_relaxed);
		// A hook marks before it notes, so the stamps know every write noted before the attach.
		std::vector<const void*> moved;
		for (const auto& [key, stamp] : loaded->stamps)
			if (key != &a_root && g_stamps.Moved(key, stamp))
				moved.push_back(key);
		auto differences = Compare(*loaded, *captured, a_root);
		if (undo) {
			undo();
			edit->tries.fetch_add(1, std::memory_order_relaxed);
			const auto found = std::ranges::find(differences, std::string_view(edit->field), &Difference::field);
			if (found != differences.end() && NotesOn(*found, loaded->since).empty()) {
				edit->shown.fetch_add(1, std::memory_order_relaxed);
				logger::info("[DCLF] loaded check: deliberate edit named: {} of {}", found->field, found->detail);
			}
			// The mirror takes the subtree as the engine left it, and the edit's differences are not the engine's.
			auto after = SceneCapture::CaptureAttached(a_root);
			Release(std::move(loaded));
			return after;
		}
		(moved.empty() ? g_totals.clean : g_totals.dirty).fetch_add(1, std::memory_order_relaxed);
		if (!moved.empty()) {
			// Only shared records moved: the subtree is as it was loaded, and reading those again would be enough.
			const bool structure = std::ranges::any_of(moved, [&](const void* a_key) { return std::ranges::find(loaded->records.nodes, a_key, &NodeRecord::key) != loaded->records.nodes.end(); });
			g_totals.repairable.fetch_add(structure ? 0 : 1, std::memory_order_relaxed);
			g_totals.repairs.fetch_add(structure ? 0 : moved.size(), std::memory_order_relaxed);
			std::vector<WriteNotes::Note> by;
			for (const void* key : moved)
				for (const auto kind : { NoteKind::Node, NoteKind::Geometry, NoteKind::Property, NoteKind::Alpha, NoteKind::Material })
					g_notes.Covered(key, kind, kAllFields, loaded->since, &by);
			if (by.empty())
				g_totals.falseDirty.fetch_add(1, std::memory_order_relaxed);
			std::vector<std::string> names;
			for (const auto& note : by)
				names.push_back(WriterName(note.writer));
			std::ranges::sort(names);
			names.erase(std::ranges::unique(names).begin(), names.end());
			std::string line;
			for (const auto& name : names)
				line += (line.empty() ? "" : ", ") + name;
			const std::scoped_lock lock(g_lock);
			++g_refusals[line];
		}
		std::vector<Difference> waiting;
		for (auto& difference : differences) {
			if (!difference.root)
				CheckStamps(*loaded, difference, moved, noted);
			if (!Name(difference, loaded->since))
				waiting.push_back(std::move(difference));
		}
		std::vector<Difference> wrong;
		if (live) {
			g_totals.used.fetch_add(1, std::memory_order_relaxed);
			wrong = CompareUsed(*used, *live);
			std::erase_if(wrong, [&](const auto& a_difference) { return !NotesOn(a_difference, noted).empty(); });
		}
		if (waiting.empty() && wrong.empty()) {
			Release(std::move(loaded));
			return std::move(used);
		}
		const std::scoped_lock lock(g_lock);
		g_waiting.push_back({ std::move(loaded), std::move(waiting), std::move(wrong), noted, NowNs() + kSettleNs });
		return std::move(used);
	}

	void NoteUpdate(const SceneCapture::Update& a_update)
	{
		std::visit(
			[&](const auto& a_record) {
				using Record = std::remove_cvref_t<decltype(a_record)>;
				if constexpr (std::is_same_v<Record, NodeRecord>)
					Note(a_record.key, NoteKind::Node, a_update.fields);
				else if constexpr (std::is_same_v<Record, PropertyRecord>)
					Note(a_record.key, NoteKind::Property, a_update.fields);
				else if constexpr (std::is_same_v<Record, AlphaRecord>)
					Note(a_record.key, NoteKind::Alpha, a_update.fields);
				else
					Note(a_record.key ? a_record.key : a_record.skin, NoteKind::Geometry, a_update.fields);
			},
			a_update.record);
	}

	void NoteLeaf(const RE::BSGeometry& a_geometry)
	{
		Note(&a_geometry, NoteKind::Geometry, GeometryRecord::kProperty | GeometryRecord::kAlpha | GeometryRecord::kLayer);
		Note(a_geometry.GetGeometryRuntimeData().shaderProperty.get(), NoteKind::Property, PropertyRecord::kFadeNode);
	}

	void NoteChildEdit(const void* a_child, const void* a_parent)
	{
		Note(a_parent, NoteKind::Node, NodeRecord::kChildren | NodeRecord::kSwitch | NodeRecord::kCaptured);
		Note(a_child, NoteKind::Node, NodeRecord::kParent);
	}

	void NoteMaterial(const void* a_material) { Note(a_material, NoteKind::Material, kAllFields); }
	void NoteTexture(const void* a_texture) { Note(a_texture, NoteKind::Texture, kAllFields); }
	void NoteShading(const void* a_property) { Note(a_property, NoteKind::Shading, kAllFields); }
	void NoteColour(const void* a_colour) { Note(a_colour, NoteKind::Shading, kAllFields); }
	void NoteBounds(const void* a_key) { Note(a_key, NoteKind::Bound, kAllFields); }
}
