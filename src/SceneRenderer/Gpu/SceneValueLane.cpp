#include "SceneRenderer/Gpu/SceneValueLane.h"

#include "SceneRenderer/EngineAccess/Capture/SceneCapture.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/EngineAccess/Lifetime.h"
#include "SceneRenderer/EngineAccess/Walkers.h"
#include "SceneRenderer/Gpu/WriterPublish.h"
#include "SceneRenderer/Shading/LightingDescriptors.h"
#include "SceneRenderer/Shading/MaterialPort.h"

#include "Compat/Compat.h"
#include "RenderGraph/Fatal.h"

#include <ORGModuleServices/Async/SingleConsumerInbox.h>

namespace SceneRenderer::ScenePublish::ValueLane
{
	namespace
	{
		using Bytes = std::span<const std::byte>;
		using Palette = std::vector<std::array<float, 4>>;

		void (*g_wake)() = nullptr;
		std::atomic<PlacementSampler> g_sampler{ nullptr };
		// About thirty slots for each value that is written every update: a shared slot costs a log entry per read.
		ReadOrders<1u << 19>* g_orders = nullptr;
		AttachesUnderWay g_attaching;
		org::async::SingleConsumerInbox<std::vector<Latest::OwedRead>> g_owed;  // the main thread takes it

		/** @brief A skin outside an actor's body that HDT-SMP may move. attach: the attach that brought it. */
		struct PlacedSkin
		{
			const void* geometry = nullptr;
			std::uint64_t attach = 0;
			bool updated = false;  // by the engine's world update since
		};
		org::async::SingleConsumerInbox<std::vector<PlacedSkin>> g_placedSkins;  // for the main thread, only with HDT-SMP

		struct ColourTag;
		using ColourLogs = org::async::ThreadLogs<ColourTag, ColourWrite>;
		std::atomic<std::uint64_t> g_colourOrder{ 0 };

		struct
		{
			std::atomic<std::uint64_t> unreadable{ 0 };  // skins whose bones can't be read
			std::atomic<std::uint64_t> checks{ 0 }, checked{ 0 }, unreported{ 0 }, missing{ 0 };
			// Copied after the lane's passes.
			std::atomic<std::uint64_t> refused{ 0 }, waits{ 0 };
		} g_stats;
		void CountTo(std::atomic<std::uint64_t>& a_stat, std::uint64_t a_by = 1)
		{
			if (a_by)
				a_stat.fetch_add(a_by, std::memory_order_relaxed);
		}

		/** @brief LogRead with the plugin's orders, numbers and logs. */
		template <class Read>
		bool Log(const void* a_key, std::uint64_t a_number, bool a_always, Read&& a_read)
		{
			return LogRead<ValueTypes, Logs>(*g_orders, a_key, a_number, a_always, [] { return SceneCapture::NextSequence(); }, a_read);
		}

		const RE::NiAVObject& At(const void* a_object) { return *static_cast<const RE::NiAVObject*>(a_object); }  // lifetime-ok: the caller has it from a version of the tree or from records, which hold it

		PropertyFlags ReadFlags(const RE::BSShaderProperty& a_property)
		{
			return { a_property.flags.underlying(), Engine::Lifetime::FadeNodeKeyOf(&a_property), netimmerse_cast<const RE::BSLightingShaderProperty*>(&a_property) ? 1ull : 0ull };
		}
		MaterialAlpha ReadMaterialAlpha(const RE::BSShaderProperty& a_property)
		{
			if (!netimmerse_cast<const RE::BSLightingShaderProperty*>(&a_property))
				return {};
			const MaterialPort::ScopedMaterial held(a_property);
			const auto* material = static_cast<const RE::BSLightingShaderMaterialBase*>(held.Get());  // lifetime-ok: held
			return material ? MaterialAlpha{ material->materialAlpha } : MaterialAlpha{};
		}
		GeometryValues ReadPointers(const RE::BSGeometry& a_geometry)
		{
			const auto& data = a_geometry.GetGeometryRuntimeData();
			return { data.shaderProperty.get(), data.alphaProperty.get(), LayerPropertyOf(a_geometry) };
		}

		/** @brief In a write hook, for a skin no actor owns: whether a node above it, up to its reference's 3D, names the HDT-SMP physics file. */
		bool PlacedPhysicsSkin(const RE::BSGeometry& a_geometry)
		{
			static const RE::BSFixedString marker("HDT Skinned Mesh Physics Object");  // the extra data HDT-SMP itself looks for
			const RE::TESObjectREFR* owner = nullptr;
			bool marked = false;
			std::uint32_t depth = 0;
			for (const RE::NiAVObject* object = &a_geometry; object && depth < Engine::kMaxParentDepth; object = object->parent, ++depth) {  // lifetime-ok: as said above
				const auto* reference = Engine::Lifetime::ReferenceOf(*object);
				if (owner && reference != owner)
					break;  // above the reference's 3D, whose nodes all name it
				owner = reference;
				marked = marked || const_cast<RE::NiAVObject*>(object)->GetExtraData(marker);
			}
			return marked && (!owner || owner->GetFormType() != RE::FormType::ActorCharacter);
		}

		/** @brief False for bones freed with their old skeleton: of a geometry that left the world, or kept from its reference's earlier 3D. */
		bool PaletteReadable(const RE::BSGeometry& a_geometry)
		{
			if (!SceneCapture::InWorld(&a_geometry))
				return false;
			const RE::TESObjectREFR* owner = Engine::Lifetime::ReferenceOf(a_geometry);
			std::uint32_t depth = 0;
			for (const RE::NiAVObject* node = a_geometry.parent; !owner && node && depth < Engine::kMaxParentDepth; node = node->parent, ++depth)  // lifetime-ok: in a write hook, on a geometry in the world
				owner = Engine::Lifetime::ReferenceOf(*node);
			return !owner || Engine::Lifetime::SkinBonesReadable(a_geometry, *owner);
		}

		/** @brief a_bytes takes the turn's and palette's rows. a_worldUpdated: the engine's world update has written the place. */
		PlacementWrite ReadPlacement(const RE::BSGeometry& a_geometry, PlacementSampler a_sample, bool a_worldUpdated, Bytes& a_bytes)
		{
			static thread_local Palette palette;
			BindlessPlacement row{};
			PlacementWrite write;
			const PlacementRows::Turn turn = a_sample(a_geometry, row, write.drawnIsWorld);
			std::memcpy(write.transform, &row, sizeof(write.transform));
			write.worldUpdated = a_worldUpdated;
			palette.clear();
			if (a_geometry.GetGeometryRuntimeData().skinInstance) {
				if (PaletteReadable(a_geometry) && WriterPublish::SamplePaletteRows(a_geometry, palette))
					a_bytes = std::as_bytes(std::span(palette));
				else
					CountTo(g_stats.unreadable);
			}
			if (turn) {
				palette.insert(palette.begin(), turn->begin(), turn->end());
				write.turnRows = static_cast<std::uint16_t>(turn->size());
				a_bytes = std::as_bytes(std::span(palette));
			}
			write.hash = ValueTypes::HashOf(&write, offsetof(PlacementWrite, hash));
			if (!a_bytes.empty())
				write.hash ^= std::rotl(ValueTypes::HashOf(a_bytes.data(), a_bytes.size()), 1);
			return write;
		}

		/** @brief a_read(key, the value's reader) for each shared property of a geometry that a_seen lacks. */
		template <class Read>
		void ReadShared(const GeometryValues& a_pointers, ankerl::unordered_dense::set<const void*>& a_seen, Read&& a_read)
		{
			for (const void* key : { a_pointers.property, a_pointers.layer })
				if (key && a_seen.insert(key).second) {
					const auto& property = *static_cast<const RE::BSShaderProperty*>(key);  // lifetime-ok: its geometry is in the world or an attach's records, and holds it
					(void)a_read(key, [&](Bytes&) { return ReadFlags(property); });
					(void)a_read(key, [&](Bytes&) { return ReadMaterialAlpha(property); });
					(void)a_read(key, [&](Bytes&) { return ReadShadingInputs(property); });
				}
			if (a_pointers.alpha && a_seen.insert(a_pointers.alpha).second)
				(void)a_read(a_pointers.alpha, [&](Bytes&) { return AlphaValues{ static_cast<const RE::NiAlphaProperty*>(a_pointers.alpha)->alphaFlags }; });  // lifetime-ok: as above
		}

		/** @brief False in its constructor, which calls the hooked setters while other members still hold whatever the memory held. */
		bool Named(const RE::BSShaderProperty& a_property) { return a_property.GetRefCount() != 0; }

		/** @brief What one hook read and logged. Its end wakes the lane. */
		struct HookReads
		{
			const std::uint64_t number;
			const bool always;
			const PlacementSampler sample = g_sampler.load(std::memory_order_acquire);
			std::uint32_t logged = 0;
			const void* under = nullptr;  // HangsUnder's a_last
			PlacesRead* places = nullptr;

			explicit HookReads(std::uint64_t a_number, bool a_always = false) :
				number(a_number), always(a_always) {}
			HookReads(const HookReads&) = delete;
			HookReads& operator=(const HookReads&) = delete;
			~HookReads()
			{
				if (logged)
					g_wake();
			}
			void Node(const RE::NiAVObject& a_node)
			{
				logged += Log(&a_node, number, always, [&](Bytes&) { return ReadNode(a_node); });
			}
			void Place(const RE::BSGeometry& a_geometry)
			{
				if (!sample)
					return;
				logged += Log(&a_geometry, number, always, [&](Bytes& a_bytes) {
					const auto write = ReadPlacement(a_geometry, sample, true, a_bytes);
					if (places)
						Collect(&a_geometry, write, a_bytes);
					return write;
				});
			}
			void Collect(const void* a_key, const PlacementWrite& a_write, Bytes a_bytes)
			{
				const auto* rows = reinterpret_cast<const Palette::value_type*>(a_bytes.data());
				const auto count = static_cast<std::uint32_t>(a_bytes.size() / sizeof(*rows));
				// Of two reads the later one counts.
				auto& place = places->places[a_key];
				std::ranges::copy(a_write.transform, place.transform);
				place.turn = a_write.turnRows ? std::make_shared<const PlacementRows::TurnRows>(rows, rows + a_write.turnRows) : nullptr;
				place.drawnIsWorld = a_write.drawnIsWorld;
				place.paletteAt = static_cast<std::uint32_t>(places->palettes.size());
				place.paletteRows = count - a_write.turnRows;
				places->palettes.insert(places->palettes.end(), rows + a_write.turnRows, rows + count);
			}
			/** @brief For what answers to a_under by the tree. */
			void Object(const void* a_key, bool a_geometry, bool a_watched, const void* a_under)
			{
				if (!HangsUnder<RE::NiAVObject>(At(a_key), a_under, under, [](const RE::NiAVObject& a_at) { return a_at.GetUserData(); }))  // lifetime-ok: a key, in a write hook
					return;
				if (a_geometry)
					Place(static_cast<const RE::BSGeometry&>(At(a_key)));
				if (a_watched)
					Node(At(a_key));
			}
			void Flags(const RE::BSShaderProperty& a_property)
			{
				logged += Log(&a_property, number, always, [&](Bytes&) { return ReadFlags(a_property); });
			}
			void Alpha(const RE::BSShaderProperty& a_property)
			{
				logged += Log(&a_property, number, always, [&](Bytes&) { return ReadMaterialAlpha(a_property); });
			}
			void Shading(const RE::BSShaderProperty& a_property)
			{
				logged += Log(&a_property, number, always, [&](Bytes&) { return ReadShadingInputs(a_property); });
			}
			void Blend(const RE::NiAlphaProperty& a_alpha)
			{
				logged += Log(&a_alpha, number, always, [&](Bytes&) { return AlphaValues{ a_alpha.alphaFlags }; });
			}
		};

		struct OwnAttach
		{
			std::uint64_t number = 0;
			std::weak_ptr<const SceneCapture::Records> records;  // the lane lets go of them once the tree has the attach
			AttachedObjects objects;
		};
		thread_local std::vector<OwnAttach> t_attaches;
		thread_local std::vector<AttachedObjects> t_spare;

		/** @brief Drops the attaches that the tree's newest version has. a_held keeps the others' objects. */
		void DropTaken(std::vector<std::shared_ptr<const SceneCapture::Records>>* a_held)
		{
			if (t_attaches.empty())
				return;
			const auto applied = TreeLane::Applied();
			// An attach asks for room only, and a cell brings hundreds between two versions.
			static thread_local std::uint64_t last = 0;
			if (std::exchange(last, applied) == applied && !a_held)
				return;
			std::erase_if(t_attaches, [&](OwnAttach& a_attach) {
				auto records = applied > a_attach.number ? nullptr : a_attach.records.lock();
				if (!records) {
					constexpr std::size_t kMostSpare = 64;
					if (t_spare.size() < kMostSpare)
						t_spare.push_back(std::move(a_attach.objects));
					return true;
				}
				if (a_held)
					a_held->push_back(std::move(records));
				return false;
			});
			// Acquire: pairs with the release of the lane's last reference, so a version read from here on has those attaches.
			std::atomic_thread_fence(std::memory_order_acquire);
		}

		/** @brief PublishWritten's hook. */
		struct KeyHook
		{
			const void* const key;
			HookReads& reads;
			std::vector<std::shared_ptr<const SceneCapture::Records>>& held;

			void DropTaken() { ValueLane::DropTaken(&held); }
			std::uint64_t Applied() const { return TreeLane::Applied(); }
			template <class Body>
			void WithTree(Body&& a_body)
			{
				Util::WhileHeld([] { return TreeLane::Read(); }, [&](const TreeLane::Tree::Reader& a_tree) { a_body(a_tree ? &*a_tree : nullptr); });
			}
			template <class Visit>
			void Own(Visit&& a_visit)
			{
				for (const auto& attach : t_attaches)
					a_visit(attach.objects);
			}
			void Object(const void* a_object, bool a_geometry, bool a_watched) { reads.Object(a_object, a_geometry, a_watched, key); }
			void Log(const KeyWrite& a_write)
			{
				// The lane needs no wake for a key, until many wait.
				if (Logs::Append(a_write))
					g_wake();
			}
		};

		/** @brief Whether a_world is a_parent's world times a_local, up to the engine's float error. */
		bool ComposedWorld(const RE::NiTransform& a_parent, const RE::NiTransform& a_local, const RE::NiTransform& a_world)
		{
			const RE::NiTransform composed = a_parent * a_local;
			// Far looser than the multiply's rounding, far tighter than the gap to a stale world.
			constexpr float kRotate = 1e-3f;
			if (std::abs(composed.scale - a_world.scale) > kRotate * (std::max)(1.0f, std::abs(composed.scale)))
				return false;
			for (int i = 0; i < 3; ++i)
				for (int j = 0; j < 3; ++j)
					if (std::abs(composed.rotate.entry[i][j] - a_world.rotate.entry[i][j]) > kRotate)
						return false;
			const auto& t = composed.translate;
			const float limit = 0.05f + 1e-5f * (std::max)({ std::abs(t.x), std::abs(t.y), std::abs(t.z) });
			return std::abs(t.x - a_world.translate.x) <= limit && std::abs(t.y - a_world.translate.y) <= limit && std::abs(t.z - a_world.translate.z) <= limit;
		}

		/**
		 * @brief False for a subtree attached before its update, which still holds the worlds it was loaded with or an earlier place. A billboard
		 * node isn't compared, since a cull turns its world to the camera.
		 */
		bool ComposedWorld(const RE::NiAVObject& a_object)
		{
			static const REL::Relocation<const RE::NiRTTI*> billboard{ RE::NiBillboardNode::Ni_RTTI };
			const auto* parent = a_object.parent;  // lifetime-ok: in the attach's hook
			return !parent || const_cast<RE::NiAVObject&>(a_object).GetRTTI() == billboard.get() || ComposedWorld(parent->world, a_object.local, a_object.world);
		}

		/** @brief SeedAttach's attach. The caller keeps the records, which hold the objects. */
		struct AttachReads
		{
			const RE::NiAVObject& root;
			const std::uint64_t number;
			const SceneCapture::Records& records;
			ankerl::unordered_dense::set<const RE::NiAVObject*>& placed;
			ankerl::unordered_dense::set<const void*>& shared;  // copies of a model share their properties
			std::shared_ptr<AttachValues> out{};
			AttachedObjects objects{};
			PlacementSampler sample = nullptr;
			bool physics = false;
			std::vector<PlacedSkin> skins{};

			const std::vector<AttachedObjects::Object>& Objects()
			{
				out = std::make_shared<AttachValues>();
				if (!t_spare.empty()) {
					objects = std::move(t_spare.back());
					t_spare.pop_back();
				}
				objects.Assign(records.nodes);
				for (const RE::NiAVObject* at = root.parent; at; at = at->parent) {  // lifetime-ok: in the attach's hook
					objects.AddAbove(at);
					if (const void* reference = at->GetUserData())  // lifetime-ok: a key, in the attach's hook
						objects.AddAbove(reference);
				}
				sample = g_sampler.load(std::memory_order_acquire);
				const auto empty = [](auto& a_set) {
					// Emptying takes as long as the most it ever held.
					constexpr std::size_t kLarge = 1024;
					if (a_set.bucket_count() > kLarge)
						a_set = {};
					else
						a_set.clear();
				};
				empty(placed), empty(shared);
				static const bool smp = Compat::IsLoaded(Compat::Mod::HdtSmp);
				physics = smp;
				out->Expect(records.geometries.size());
				return objects.objects;
			}
			static const RE::BSGeometry& Geometry(const void* a_key) { return static_cast<const RE::BSGeometry&>(At(a_key)); }
			NodeValues Node(const void* a_key) const { return ReadNode(At(a_key)); }
			bool HasPlace(const void* a_key)
			{
				const auto& geometry = Geometry(a_key);
				if (physics && geometry.GetGeometryRuntimeData().skinInstance && PlacedPhysicsSkin(geometry))
					skins.push_back({ &geometry, number });
				return sample != nullptr;
			}
			bool Updated(const void* a_key)
			{
				return Placed<RE::NiAVObject>(Geometry(a_key), root, placed, [](const RE::NiAVObject& a_object) { return ComposedWorld(a_object); });
			}
			PlacementWrite Place(const void* a_key, bool a_updated, Bytes& a_bytes)
			{
				return ReadPlacement(Geometry(a_key), sample, a_updated, a_bytes);
			}
			GeometryValues Pointers(const void* a_key) const { return ReadPointers(Geometry(a_key)); }
			template <class Seed>
			void Shared(const GeometryValues& a_pointers, Seed&& a_seed)
			{
				ReadShared(a_pointers, shared, a_seed);
			}
			template <class W>
			void Add(const OrderedRead<W>& a_read)
			{
				out->Add(a_read.write, a_read.bytes);
			}
		};

		/** @brief For Check. */
		struct Reads
		{
			std::uint64_t version = 0;  // of the tree that named them
			AttachValues values;
			struct Link
			{
				const void *key, *parent;
				std::uint32_t slot;
			};
			std::vector<Link> links;
			std::uint64_t linksNumber = 0;
		};
		org::async::SingleConsumerInbox<std::unique_ptr<Reads>> g_reads;  // for the lane

		/** @brief What a read should have found by a_held, the lane's value. Where the two may differ without a write a hook sees, a_read's own. */
		template <class W, class V>
		W Expected(const V& a_held, const W& a_read)
		{
			if constexpr (std::is_same_v<W, PropertyFlags>)
				return a_held.flags;
			else if constexpr (std::is_same_v<W, MaterialAlpha>)
				return a_held.material;
			else if constexpr (std::is_same_v<W, LightingShadingInputs>) {
				// The colour under a key is the Sky's own value.
				auto held = a_held.shading;
				std::ranges::copy(a_read.emissive, held.emissive);
				return held;
			} else if constexpr (std::is_same_v<W, PlacementWrite>) {
				auto held = a_read;
				if (a_held.worldUpdated)
					std::ranges::copy(a_held.values.transform, held.transform);
				return held;
			} else
				return a_held;
		}

		/** @brief Each word that differs, by its offset. */
		std::string Differences(const void* a_held, const void* a_read, std::size_t a_bytes)
		{
			std::string out;
			for (std::size_t at = 0; at + sizeof(std::uint32_t) <= a_bytes; at += sizeof(std::uint32_t)) {
				std::uint32_t held, read;
				std::memcpy(&held, static_cast<const std::byte*>(a_held) + at, sizeof(held));
				std::memcpy(&read, static_cast<const std::byte*>(a_read) + at, sizeof(read));
				if (held != read)
					out += fmt::format(" +{:#x} has {:08X}, is {:08X};", at, held, read);
			}
			return out;
		}
	}

	void Install(void (*a_wake)())
	{
		g_wake = a_wake;
		g_orders = new std::remove_pointer_t<decltype(g_orders)>();
	}

	NodeValues ReadNode(const RE::NiAVObject& a_node)
	{
		NodeValues values;
		const auto& bound = a_node.worldBound;
		std::ranges::copy(std::array{ bound.center.x, bound.center.y, bound.center.z, bound.radius }, values.bound);
		if (const_cast<RE::NiAVObject&>(a_node).AsFadeNode()) {
			const auto* bytes = reinterpret_cast<const std::byte*>(&a_node);
			values.currentFade = *reinterpret_cast<const float*>(bytes + 0x130);
			values.lodType = *reinterpret_cast<const std::uint8_t*>(bytes + 0x153);
		}
		values.ignoreFade = a_node.GetFlags().any(RE::NiAVObject::Flag::kIgnoreFade);
		return values;
	}

	void SetSampler(PlacementSampler a_sample) { g_sampler.store(a_sample, std::memory_order_release); }

	void PublishKey(const void* a_key, bool a_under, PlacesRead* a_read)
	{
		static thread_local std::vector<std::shared_ptr<const SceneCapture::Records>> held;
		HookReads reads(SceneCapture::NextSequence());
		reads.places = a_read;
		KeyHook hook{ a_key, reads, held };
		(void)PublishWritten(hook, a_key, a_under, reads.number, ThreadNumber(), g_attaching);
		held.clear();
	}

	void PublishNode(const RE::NiAVObject& a_node) { HookReads(SceneCapture::NextSequence()).Node(a_node); }
	void PublishObject(const void* a_object)
	{
		bool found = false;
		Util::WhileHeld([] { return TreeLane::Read(); }, [&](const TreeLane::Tree::Reader& a_tree) {
			const auto* entry = a_tree ? a_tree->FindDescribed(a_object) : nullptr;
			found = entry != nullptr;
			if (found && a_tree->Kept(*entry))
				HookReads(SceneCapture::NextSequence()).Object(a_object, entry->Geometry(), a_tree->Watched(*entry), a_object); });
		// One that is on its way there is found by its key.
		if (!found)
			PublishKey(a_object, false);
	}
	void PublishIfFade(const void* a_object)
	{
		// Only the tree may say what it is: a flag write's address can be something else than a scene object.
		bool found = false;
		Util::WhileHeld([] { return TreeLane::Read(); }, [&](const TreeLane::Tree::Reader& a_tree) {
			const auto* entry = a_tree ? a_tree->FindDescribed(a_object) : nullptr;
			found = entry != nullptr;
			if (found && (entry->kind & SceneCapture::kKindFadeNode))
				PublishNode(At(a_object)); });
		// One that is on its way there is found by its key.
		if (!found)
			PublishKey(a_object, false);
	}
	void PublishFlags(const RE::BSShaderProperty& a_property)
	{
		if (Named(a_property))
			HookReads(SceneCapture::NextSequence()).Flags(a_property);
	}
	void PublishMaterialAlpha(const RE::BSShaderProperty& a_property)
	{
		if (Named(a_property))
			HookReads(SceneCapture::NextSequence()).Alpha(a_property);
	}
	void PublishShading(const RE::BSShaderProperty* a_property)
	{
		if (a_property && Named(*a_property))
			HookReads(SceneCapture::NextSequence()).Shading(*a_property);
	}
	void PublishAlpha(const RE::NiAlphaProperty& a_alpha) { HookReads(SceneCapture::NextSequence()).Blend(a_alpha); }

	void PublishEmittance(const RE::NiColor* a_colour)
	{
		if (!a_colour)
			return;
		ColourWrite write{ a_colour, g_colourOrder.fetch_add(1, std::memory_order_seq_cst) + 1 };
		write.colour = { a_colour->red, a_colour->green, a_colour->blue };
		(void)ColourLogs::Append(write);
	}

	void TakeColours(const std::function<void(const ColourWrite&)>& a_visit)
	{
		(void)ColourLogs::TakeAll([&](const ColourWrite& a_write, std::span<const std::byte>) { a_visit(a_write); });
	}

	void PublishPointers(const RE::BSGeometry& a_geometry)
	{
		SceneCapture::HoldSequence("a geometry's properties", &a_geometry, [&] {
			HookReads reads(SceneCapture::NextSequence(), true);
			PublishSwap(
				[&] { return ReadPointers(a_geometry); },
				[&](const GeometryValues& a_now) {
					for (const void* key : { a_now.property, a_now.layer })
						if (key) {
							const auto& property = *static_cast<const RE::BSShaderProperty*>(key);  // lifetime-ok: in its swap's hook, the geometry holds it
							reads.Flags(property), reads.Alpha(property), reads.Shading(property);
						}
					if (a_now.alpha)
						reads.Blend(*static_cast<const RE::NiAlphaProperty*>(a_now.alpha));  // lifetime-ok: as above
				},
				[&] { reads.logged += Log(&a_geometry, reads.number, false, [&](Bytes&) { return ReadPointers(a_geometry); }); });
		});
	}

	std::shared_ptr<const AttachValues> ReadAttached(const RE::NiAVObject& a_root, std::uint64_t a_number, const std::shared_ptr<const SceneCapture::Records>& a_records)
	{
		static thread_local ankerl::unordered_dense::set<const RE::NiAVObject*> placed;
		static thread_local ankerl::unordered_dense::set<const void*> shared;
		AttachReads reads{ a_root, a_number, *a_records, placed, shared };
		SeedAttach<ValueTypes>(g_attaching, *g_orders, a_number, reads);
		if (!reads.skins.empty())
			g_placedSkins.Push(std::move(reads.skins));
		DropTaken(nullptr);
		t_attaches.push_back({ a_number, a_records, std::move(reads.objects) });
		return std::move(reads.out);
	}

	void PublishOwed()
	{
		static std::vector<Latest::OwedRead> owed;  // the main thread's
		owed.clear();
		(void)g_owed.TakeAll([&](std::vector<Latest::OwedRead>&& a_owed) { owed.insert(owed.end(), a_owed.begin(), a_owed.end()); });
		if (owed.empty())
			return;
		// For the hook that could not. The tree's version holds the object.
		HookReads reads(SceneCapture::NextSequence(), true);
		Util::WhileHeld([] { return TreeLane::Read(); }, [&](const TreeLane::Tree::Reader& a_tree) {
			for (const auto& [key, place] : owed)
				// The tree holds a kept entry's object. One that ended since it was owed may be freed.
				if (const auto* entry = a_tree->Find(key); entry && a_tree->Kept(*entry) && (!place || entry->Geometry()) && SceneCapture::InWorld(&At(key))) {
					if (place)
						reads.Place(static_cast<const RE::BSGeometry&>(At(key)));
					else
						reads.Node(At(key));
				} });
	}

	void PublishPhysicsSkins()
	{
		static ankerl::unordered_dense::map<const void*, PlacedSkin> followed;
		(void)g_placedSkins.TakeAll([&](std::vector<PlacedSkin>&& a_skins) {
			for (const auto& skin : a_skins)
				if (auto& last = followed[skin.geometry]; last.attach < skin.attach)
					last = skin;
		});
		if (followed.empty())
			return;
		HookReads reads(SceneCapture::NextSequence());
		// Before the version is read: an attach below it is in that version.
		const auto applied = TreeLane::Applied();
		const auto table = NewestTable();
		// A read here says that the place is the world update's, so the engine's own writer has to have said so first.
		const auto updated = [&](const PlacedSkin& a_skin) {
			const Placement* placement = nullptr;
			return table && table->floor > a_skin.attach && table->PlacementOf(a_skin.geometry, placement) == ChainState::Known;
		};
		Util::WhileHeld([] { return TreeLane::Read(); }, [&](const TreeLane::Tree::Reader& a_tree) {
			for (auto it = followed.begin(); it != followed.end();) {
				auto& [key, skin] = *it;
				const auto* entry = a_tree ? a_tree->Find(key) : nullptr;
				// The tree holds a kept entry's object, so only that one is read.
				if (entry && a_tree->Kept(*entry) && entry->Geometry() && SceneCapture::InWorld(&At(key))) {
					skin.updated = skin.updated || updated(skin);
					if (skin.updated)
						reads.Place(static_cast<const RE::BSGeometry&>(At(key)));
					++it;
				} else if (applied > skin.attach)
					it = followed.erase(it);  // it left the world
				else
					++it;
			} });
	}

	void SendOwed(std::vector<Latest::OwedRead>&& a_owed)
	{
		if (!a_owed.empty())
			g_owed.Push(std::move(a_owed));
	}

	void ReadToCheck()
	{
		const auto tree = TreeLane::Read();
		if (!tree)
			return;
		if (SceneCapture::WorldRoot() != RE::Main::WorldRootNode())
			RenderGraph::Fatal("scene publication", "the engine has another world root");
		auto reads = std::make_unique<Reads>();
		reads->version = tree->number;
		const auto sample = g_sampler.load(std::memory_order_acquire);
		// Without a mark: a hook's next read of the value isn't left out, whatever it finds.
		const auto read = [&](const void* a_key, auto&& a_read) {
			Bytes bytes;
			using W = std::invoke_result_t<decltype(a_read)&, Bytes&>;
			ObjectWrite<W> write;
			write.key = a_key;
			write.order = g_orders->Next(a_key, ValueTypes::kSlot<W>);
			write.value = a_read(bytes);
			reads->values.Add(write, bytes);
		};
		reads->linksNumber = SceneCapture::NextSequence();
		ankerl::unordered_dense::map<const RE::NiAVObject*, std::uint32_t> slots;  // of the children of the nodes in parents
		ankerl::unordered_dense::set<const RE::NiAVObject*> linked, parents;
		const auto link = [&](const RE::NiAVObject& a_object) {
			for (const auto* at = &a_object; at->parent && linked.insert(at).second; at = at->parent) {  // lifetime-ok: in the world
				if (parents.insert(at->parent).second) {                                                 // lifetime-ok: a key
					const auto children = Engine::Children(*at->parent);                                 // lifetime-ok: in the world, on the main thread
					for (std::uint32_t slot = 0; slot < children.size(); ++slot)
						if (const auto* child = children[slot].get(); child && child->parent == at->parent)
							slots[child] = slot;
				}
				// A particle system that is simulated in the world's space isn't in its parent's list.
				if (const auto it = slots.find(at); it != slots.end())
					reads->links.push_back({ at, at->parent, it->second });  // lifetime-ok: a key
			}
		};
		ankerl::unordered_dense::set<const void*> shared;
		for (std::uint32_t at = 0; at < tree->entries.Size(); ++at) {
			const auto& entry = tree->entries[at];
			if (!entry.key || !tree->Kept(entry) || !tree->InWorld(entry) || !SceneCapture::InWorld(&At(entry.key)))
				continue;
			link(At(entry.key));
			if (tree->Watched(entry))
				read(entry.key, [&](Bytes&) { return ReadNode(At(entry.key)); });
			if (!entry.Geometry())
				continue;
			const auto& geometry = static_cast<const RE::BSGeometry&>(At(entry.key));
			if (sample)
				read(entry.key, [&](Bytes& a_bytes) { return ReadPlacement(geometry, sample, true, a_bytes); });
			read(entry.key, [&](Bytes&) { return ReadPointers(geometry); });
			ReadShared(ReadPointers(geometry), shared, read);
		}
		g_reads.Push(std::move(reads));
	}

	void Check(const Latest& a_latest, const TreeLane::Tree& a_tree, const std::function<const PlacementEntry*(const void*)>& a_placement)
	{
		// Compared at the next reads: a hook that had yet to read when the main thread did has told the lane by then.
		static std::unique_ptr<Reads> last;
		std::unique_ptr<Reads> next;
		(void)g_reads.TakeAll([&](std::unique_ptr<Reads>&& a_reads) { next = std::move(a_reads); });
		if (!next)
			return;
		const auto reads = std::exchange(last, std::move(next));
		if (!reads)
			return;
		CountTo(g_stats.checks);
		const auto& tree = a_tree.Last();
		static std::array<ankerl::unordered_dense::set<const void*>, std::tuple_size_v<ValueTypes::Writes>> logged;
		const auto name = [&](const void* a_key) -> std::string {
			const auto* entry = tree.Find(a_key);
			if (!entry || !tree.InWorld(*entry))
				return "a property";
			// With the first name above it, where it has none.
			const auto text = [&](const RE::NiAVObject& a_object) { return a_object.name.c_str() ? a_object.name.c_str() : ""; };
			std::string out = fmt::format("'{}' ({:08X})", text(At(a_key)), tree.OwnerOf(*entry).formID);
			if (!*text(At(a_key)))
				for (const auto* above = At(a_key).parent; above; above = above->parent)  // lifetime-ok: in the world, so the tree holds them
					if (*text(*above)) {
						out += fmt::format(" under '{}'", text(*above));
						break;
					}
			return out;
		};
		reads->values.ForEach([&]<class W>(const ObjectWrite<W>& a_read, Bytes a_bytes) {
			CountTo(g_stats.checked);
			const auto& value = a_read.value;
			bool newer = false;
			const auto* held = [&] {
				if constexpr (std::is_same_v<W, PlacementWrite>)
					return a_latest.Before(a_read, newer) ? a_placement(a_read.key) : nullptr;
				else
					return a_latest.Before(a_read, newer);
			}();
			if (newer)
				return;
			std::string differs;
			if (held) {
				const W expected = Expected(*held, value);
				const bool same = [&] {
					if constexpr (std::equality_comparable<W>)
						return expected == value;
					else
						return ValueTypes::Equal(expected, value);
				}();
				if (!same)
					differs = Differences(&expected, &value, sizeof(W));
				// A palette that could not be read isn't compared.
				if constexpr (std::is_same_v<W, PlacementWrite>)
					if (const auto palette = a_bytes.subspan(value.turnRows * sizeof(Palette::value_type)); held->worldUpdated && !palette.empty() &&
																											(!held->values.palette || !std::ranges::equal(std::as_bytes(std::span(*held->values.palette)), palette)))
						differs += " has another palette";
				if (differs.empty())
					return;
			}
			constexpr auto kind = ValueTypes::Of(std::type_identity<W>{}).kind;
			if constexpr (kind == ValueTypes::kNode || kind == ValueTypes::kPlace || kind == ValueTypes::kPointers) {
				// One that left since has none, and what came since may be another object at its address.
				if (const auto* entry = tree.Find(a_read.key); !held && (!entry || !tree.InWorld(*entry) || a_tree.EnteredWith(a_read.key).version > reads->version))
					return;
			} else if (!held)
				return;  // its geometry left or took another
			CountTo(held ? g_stats.unreported : g_stats.missing);
			static constexpr std::array<const char*, std::tuple_size_v<ValueTypes::Writes>> kNames{ "the bound or fade", "the flags", "the material alpha", "the shading inputs", "the alpha flags", "the properties", "the placement" };
			constexpr auto slot = ValueTypes::kSlot<W>;
			if (auto& of = logged[slot]; of.size() < 60 && of.insert(a_read.key).second)
				logger::error("[SimPub] value check: {} of {} {:p}:{}", kNames[slot], name(a_read.key), a_read.key, held ? differs : std::string(" the lane has none"));
		});
		static ankerl::unordered_dense::set<const void*> loggedLinks;
		// Made when an object is missing, which is seldom.
		ankerl::unordered_dense::map<const void*, const Reads::Link*> later;
		const auto stillThere = [&](const Reads::Link& a_link) {
			if (later.empty())
				for (const auto& link : last->links)
					later.emplace(link.key, &link);
			const auto it = later.find(a_link.key);
			return it != later.end() && it->second->parent == a_link.parent && it->second->slot == a_link.slot;
		};
		for (const auto& link : reads->links) {
			CountTo(g_stats.checked);
			const auto* entry = tree.Find(link.key);
			if (entry && (entry->link > reads->linksNumber || !tree.InWorld(*entry)))
				continue;
			// One that left since may be forgotten already.
			if (!entry && !stillThere(link))
				continue;
			const void* parent = entry ? tree.entries[entry->parent].key : nullptr;
			if (parent == link.parent && entry->slot == link.slot)
				continue;
			CountTo(entry ? g_stats.unreported : g_stats.missing);
			if (loggedLinks.size() < 60 && loggedLinks.insert(link.key).second)
				logger::error("[SimPub] value check: the place of {} {:p} in the scene: has slot {} of {:p}, is slot {} of {:p}", entry ? name(link.key) : std::string("an unknown object"), link.key,
					entry ? entry->slot : 0u, parent, link.slot, link.parent);
		}
	}

	void NoteCounts(const Latest& a_latest)
	{
		g_stats.refused.store(a_latest.counts.refused, std::memory_order_relaxed);
		g_stats.waits.store(a_latest.Waits(), std::memory_order_relaxed);
	}

	std::string Stats()
	{
		const auto load = [](const auto& a_stat) { return a_stat.load(std::memory_order_relaxed); };
		std::string out;
		if (const auto unreadable = load(g_stats.unreadable))
			out += fmt::format("; values: {} reads of skins without readable bones", unreadable);
		if (const auto refused = load(g_stats.refused))
			out += fmt::format("; {} values refused after they waited for their object", refused);
		if (const auto checks = load(g_stats.checks))
			out += fmt::format("; value checks: {} ({} values), {} changed with no hook, {} missing", checks, load(g_stats.checked), load(g_stats.unreported), load(g_stats.missing));
		// A hook holds its numbers for microseconds, so one held from report to report is stuck, and nothing that waits can go.
		static std::atomic<std::uint64_t> heldBefore{ 0 };
		const auto hold = SceneCapture::LowestHold();
		if (heldBefore.exchange(hold.number, std::memory_order_relaxed) == hold.number && hold.number && load(g_stats.waits))
			out += fmt::format("; STUCK: thread {} has held number {} since the last report, and {} wait for it", hold.thread, hold.number, load(g_stats.waits));
		return out;
	}
}
