// The write hooks' reads of the scene's values and the logs that take them to the composer's lane. See SceneValueLane.h.

#include "Features/DrawcallLimitFix/Core/Gpu/SceneValueLane.h"

#include "Features/DrawcallLimitFix/Core/Engine/Capture/AttachTimes.h"
#include "Features/DrawcallLimitFix/Core/Engine/Capture/SceneCapture.h"
#include "Features/DrawcallLimitFix/Core/Engine/EngineAccess.h"
#include "Features/DrawcallLimitFix/Core/Engine/Lifetime.h"
#include "Features/DrawcallLimitFix/Core/Engine/LiveReads.h"
#include "Features/DrawcallLimitFix/Core/Engine/Walkers.h"
#include "Features/DrawcallLimitFix/Core/Gpu/WriterPublish.h"
#include "Features/DrawcallLimitFix/Core/Shading/LightingDescriptors.h"

#include "RenderGraph/Fatal.h"

#include <ORGModuleServices/Async/SingleConsumerInbox.h>

#include <algorithm>
#include <atomic>
#include <cmath>

namespace DCLF::ScenePublish::ValueLane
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

		struct
		{
			std::atomic<std::uint64_t> keys{ 0 }, under{ 0 }, keysLogged{ 0 }, nodes{ 0 }, places{ 0 }, palettes{ 0 }, logged{ 0 }, own{ 0 }, unreadable{ 0 };
			std::atomic<std::uint64_t> beforeUpdate{ 0 }, owedRead{ 0 }, owedGone{ 0 };
			std::atomic<std::uint64_t> checks{ 0 }, checked{ 0 }, unreported{ 0 }, missing{ 0 };
			// The lane's, copied after its passes.
			std::atomic<std::uint64_t> taken{ 0 }, same{ 0 }, older{ 0 }, waited{ 0 }, refused{ 0 }, keysChecked{ 0 }, owed{ 0 }, waits{ 0 }, owes{ 0 };
			std::array<std::atomic<std::uint64_t>, std::tuple_size_v<ValueTypes::Values>> held{};
		} g_stats;

		/** @brief A value's newest read, so far with no one told of it. */
		template <class W>
		struct Found
		{
			ObjectWrite<W> write;
			Bytes bytes;  // until this thread's next read
			bool repeats = false;
		};
		/** @brief a_read(bytes) as the next read of a_key's value. */
		template <class Read>
		auto Next(const void* a_key, std::uint64_t a_number, Read&& a_read)
		{
			using W = std::invoke_result_t<Read, Bytes&>;
			constexpr auto slot = ValueTypes::kSlot<W>;
			Found<W> found{ { a_key, a_number } };
			found.write.order = g_orders->Next(a_key, slot);
			found.write.value = a_read(found.bytes);
			found.repeats = g_orders->Repeats(a_key, slot, found.write.order, ValueTypes::Hash(found.write.value, found.bytes));
			return found;
		}
		/** @brief The hook's value to the lane. a_always: the lane may have nothing for it yet. Whether it was logged. */
		template <class Read>
		bool Log(const void* a_key, std::uint64_t a_number, bool a_always, Read&& a_read)
		{
			auto found = Next(a_key, a_number, a_read);
			if (found.repeats && !a_always)
				return false;
			found.write.after = SceneCapture::NextSequence();
			(void)Logs::Append(found.write, found.bytes);
			return true;
		}

		const RE::NiAVObject& At(const void* a_object) { return *static_cast<const RE::NiAVObject*>(a_object); }

		PropertyFlags ReadFlags(const RE::BSShaderProperty& a_property)
		{
			return { a_property.flags.underlying(), Engine::Lifetime::FadeNodeKeyOf(&a_property).Raw(), netimmerse_cast<const RE::BSLightingShaderProperty*>(&a_property) ? 1ull : 0ull };
		}
		MaterialAlpha ReadMaterialAlpha(const RE::BSShaderProperty& a_property)
		{
			const auto* lighting = netimmerse_cast<const RE::BSLightingShaderProperty*>(&a_property);
			const auto* material = lighting ? static_cast<const RE::BSLightingShaderMaterialBase*>(lighting->material) : nullptr;
			return material ? MaterialAlpha{ material->materialAlpha } : MaterialAlpha{};
		}
		GeometryValues ReadPointers(const RE::BSGeometry& a_geometry)
		{
			const auto& data = a_geometry.GetGeometryRuntimeData();
			return { data.shaderProperty.get(), data.alphaProperty.get(), LayerPropertyOf(a_geometry) };
		}

		/**
		* @brief Whether a_geometry's skin bones may be read. The tree may still have one that left the world, whose bones are freed with its
		* old skeleton. A skin kept from its reference's earlier 3D names bones in that 3D's freed skeleton too.
		*/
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

		/** @brief a_geometry's placement, its turn's and palette's rows in a_bytes. a_worldUpdated: the engine's world update has written the place. */
		PlacementWrite ReadPlacement(const RE::BSGeometry& a_geometry, PlacementSampler a_sample, bool a_worldUpdated, Bytes& a_bytes)
		{
			static thread_local Palette palette;
			BindlessPlacement row{};
			PlacementWrite write;
			PlacementRows::Turn turn;
			{
				const AttachTimes::PartTime part(AttachTimes::Part::kSample);
				turn = a_sample(a_geometry, row, write.moving, write.drawnIsWorld);
			}
			std::memcpy(write.transform, &row, sizeof(write.transform));
			write.worldUpdated = a_worldUpdated;
			palette.clear();
			if (a_geometry.GetGeometryRuntimeData().skinInstance) {
				const AttachTimes::PartTime part(AttachTimes::Part::kPalette);
				if (PaletteReadable(a_geometry) && WriterPublish::SamplePaletteRows(a_geometry, palette))
					a_bytes = std::as_bytes(std::span(palette));
				else
					g_stats.unreadable.fetch_add(1, std::memory_order_relaxed);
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

		/**
		* @brief Whether anything holds a_property. Its constructor calls the hooked setters while other members, the colour's pointer among them,
		* still are whatever the memory held, and nothing holds it then. What names it later reads it.
		*/
		bool Named(const RE::BSShaderProperty& a_property) { return a_property.GetRefCount() != 0; }

		/** @brief What one hook read and logged: counted once at its end, which wakes the lane for what it logged. */
		struct HookReads
		{
			const std::uint64_t number;
			const bool always;
			const PlacementSampler sample = g_sampler.load(std::memory_order_acquire);
			std::uint32_t nodes = 0, places = 0, logged = 0;
			const void* under = nullptr;  // a parent that Under found to be

			explicit HookReads(std::uint64_t a_number, bool a_always = false) :
				number(a_number), always(a_always) {}
			HookReads(const HookReads&) = delete;
			HookReads& operator=(const HookReads&) = delete;
			~HookReads()
			{
				const auto add = [](auto& a_to, std::uint32_t a_count) {
					if (a_count)
						a_to.fetch_add(a_count, std::memory_order_relaxed);
				};
				add(g_stats.nodes, nodes), add(g_stats.places, places), add(g_stats.logged, logged);
				if (logged)
					g_wake();
			}
			void Node(const RE::NiAVObject& a_node)
			{
				++nodes;
				logged += Log(&a_node, number, always, [&](Bytes&) { return ReadNode(a_node); });
			}
			void Place(const RE::BSGeometry& a_geometry)
			{
				if (!sample)
					return;
				++places;
				logged += Log(&a_geometry, number, always, [&](Bytes& a_bytes) { return ReadPlacement(a_geometry, sample, true, a_bytes); });
			}
			/** @brief What answers to a_under, by the tree. */
			void Object(const void* a_key, bool a_geometry, bool a_watched, const void* a_under)
			{
				if (!Under(At(a_key), a_under))
					return;
				if (a_geometry)
					Place(static_cast<const RE::BSGeometry&>(At(a_key)));
				if (a_watched)
					Node(At(a_key));
			}
			/**
			* @brief Whether a_object still hangs under the node a_key, or a node of that reference. The tree may list one that left, and whoever works on
			* that now swaps its properties with no regard to this thread.
			*/
			bool Under(const RE::NiAVObject& a_object, const void* a_key)
			{
				const auto is = [&](const RE::NiAVObject* a_at) { return a_at == a_key || a_at->GetUserData() == a_key; };
				if (is(&a_object))
					return true;
				const auto* const parent = a_object.parent;  // lifetime-ok: in a write hook
				if (parent && parent == under)
					return true;  // as the last one
				for (const auto* at = parent; at; at = at->parent)
					if (is(at)) {
						under = parent;
						return true;
					}
				return false;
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

		/** @brief An attach of this thread that the tree may not have yet. */
		struct OwnAttach
		{
			std::uint64_t number = 0;
			std::weak_ptr<const SceneCapture::Records> records;  // the lane lets go of them once the tree has the attach. They keep the objects alive
			AttachedObjects objects;
		};
		thread_local std::vector<OwnAttach> t_attaches;
		thread_local std::vector<AttachedObjects> t_spare;  // the memory of those let go of

		/** @brief Lets go of the attaches that the tree's newest version has. a_held keeps the objects of the others. */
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

		/** @brief Whether a_world is a_parent's world times a_local, up to the float error of the engine's multiply. */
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
			const float t[3]{ composed.translate.x - a_world.translate.x, composed.translate.y - a_world.translate.y, composed.translate.z - a_world.translate.z };
			const float reach = (std::max)({ std::abs(composed.translate.x), std::abs(composed.translate.y), std::abs(composed.translate.z) });
			const float limit = 0.05f + 1e-5f * reach;
			return std::abs(t[0]) <= limit && std::abs(t[1]) <= limit && std::abs(t[2]) <= limit;
		}

		/**
		* @brief Placed's question. A subtree attached before its update still holds the worlds it was loaded with (identity at the origin) or
		* an earlier place. A cull turns a billboard node's world to its camera, so its own world is not compared.
		*/
		bool ComposedWorld(const RE::NiAVObject& a_object)
		{
			static const REL::Relocation<const RE::NiRTTI*> billboard{ RE::NiBillboardNode::Ni_RTTI };
			const auto* parent = a_object.parent;  // lifetime-ok: in the attach's hook
			return !parent || const_cast<RE::NiAVObject&>(a_object).GetRTTI() == billboard.get() || ComposedWorld(parent->world, a_object.local, a_object.world);
		}

		// ---- The check ----

		/** @brief Everything in the world as the main thread read it, each with its order. */
		struct Reads
		{
			std::uint64_t version = 0;  // of the tree that named them
			std::vector<ObjectWrite<NodeValues>> nodes;
			std::vector<ObjectWrite<PlacementWrite>> places;
			std::vector<ObjectWrite<GeometryValues>> pointers;
			std::vector<ObjectWrite<PropertyFlags>> flags;
			std::vector<ObjectWrite<MaterialAlpha>> materials;
			std::vector<ObjectWrite<LightingShadingInputs>> shading;
			std::vector<ObjectWrite<AlphaValues>> alphas;
			struct Link
			{
				const void *key, *parent;
				std::uint32_t slot;
			};
			std::vector<Link> links;
			std::uint64_t linksNumber = 0;  // before the first was read
		};
		org::async::SingleConsumerInbox<std::unique_ptr<Reads>> g_reads;  // the lane takes it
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
		values.bound[0] = bound.center.x;
		values.bound[1] = bound.center.y;
		values.bound[2] = bound.center.z;
		values.bound[3] = bound.radius;
		if (const_cast<RE::NiAVObject&>(a_node).AsFadeNode()) {
			const auto* bytes = reinterpret_cast<const std::byte*>(&a_node);
			values.currentFade = *reinterpret_cast<const float*>(bytes + 0x130);
			values.lodType = *reinterpret_cast<const std::uint8_t*>(bytes + 0x153);
		}
		values.ignoreFade = a_node.GetFlags().any(RE::NiAVObject::Flag::kIgnoreFade);
		return values;
	}

	void SetSampler(PlacementSampler a_sample) { g_sampler.store(a_sample, std::memory_order_release); }

	void PublishKey(const void* a_key, bool a_under)
	{
		static thread_local std::vector<std::shared_ptr<const SceneCapture::Records>> held;
		HookReads reads(SceneCapture::NextSequence());
		std::uint32_t own = 0, keysLeftOut = 0;
		// Before the version is read: what goes here is in it.
		DropTaken(&held);
		{
			const bool whole = g_attaching.None(TreeLane::Applied());
			const auto tree = TreeLane::Read();
			const auto write = ScenePublish::PublishKey(
				a_key, a_under, reads.number, ThreadNumber(), tree ? &*tree : nullptr,
				[&](auto&& a_visit) {
					for (const auto& attach : t_attaches)
						a_visit(attach.objects), ++own;
				},
				[&](const void* a_object, bool a_geometry, bool a_watched) { reads.Object(a_object, a_geometry, a_watched, a_key); });
			// The lane needs no wake for a key, until many wait.
			if (!whole && Logs::Append(write))
				g_wake();
			keysLeftOut += whole;
		}
		held.clear();
		(a_under ? g_stats.under : g_stats.keys).fetch_add(1, std::memory_order_relaxed);
		if (!keysLeftOut)
			g_stats.keysLogged.fetch_add(1, std::memory_order_relaxed);
		if (own)
			g_stats.own.fetch_add(own, std::memory_order_relaxed);
	}

	void PublishNode(const RE::NiAVObject& a_node) { HookReads(SceneCapture::NextSequence()).Node(a_node); }
	void PublishObject(const void* a_object)
	{
		{
			const auto tree = TreeLane::Read();
			if (const auto* entry = tree ? tree->Find(a_object) : nullptr; entry && !entry->gone) {
				if (tree->Kept(*entry))
					HookReads(SceneCapture::NextSequence()).Object(a_object, entry->Geometry(), tree->Watched(*entry), a_object);
				return;
			}
		}
		PublishKey(a_object, false);
	}
	void PublishIfFade(const void* a_object)
	{
		// Only the tree may say what it is: a flag write's address can be something else than a scene object.
		{
			const auto tree = TreeLane::Read();
			if (const auto* entry = tree ? tree->Find(a_object) : nullptr; entry && !entry->gone) {
				if (entry->kind & SceneCapture::kKindFadeNode)
					PublishNode(At(a_object));
				return;
			}
		}
		// One that is on its way there is found by its key.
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
	void PublishShading(const RE::BSShaderProperty& a_property)
	{
		if (Named(a_property))
			HookReads(SceneCapture::NextSequence()).Shading(a_property);
	}
	void PublishAlpha(const RE::NiAlphaProperty& a_alpha) { HookReads(SceneCapture::NextSequence()).Blend(a_alpha); }

	void PublishPointers(const RE::BSGeometry& a_geometry)
	{
		// Until the pointers are logged: the lane keeps the values of a property that nothing names yet while the floor is below their number.
		const SceneCapture::SequenceHold hold;
		HookReads reads(SceneCapture::NextSequence(), true);
		const auto now = ReadPointers(a_geometry);
		for (const void* key : { now.property, now.layer })
			if (key) {
				const auto& property = *static_cast<const RE::BSShaderProperty*>(key);
				reads.Flags(property), reads.Alpha(property), reads.Shading(property);
			}
		if (now.alpha)
			reads.Blend(*static_cast<const RE::NiAlphaProperty*>(now.alpha));
		// Read again: another swap may have come since, and that one's hook logs what it brought.
		reads.logged += Log(&a_geometry, reads.number, false, [&](Bytes&) { return ReadPointers(a_geometry); });
	}

	std::shared_ptr<const AttachValues> ReadAttached(const RE::NiAVObject& a_root, std::uint64_t a_number, const std::shared_ptr<const SceneCapture::Records>& a_records)
	{
		// An attach is a write hook.
		const Engine::LiveReads::HookScope hook;
		g_attaching.Begin(a_number);
		auto out = std::make_shared<AttachValues>();
		const auto seed = [&](const void* a_key, auto&& a_read) {
			// The lane may hold nothing for it, so also what repeats the last read goes.
			const auto found = Next(a_key, a_number, a_read);
			out->Add(found.write, found.bytes);
			return found.write.value;
		};
		AttachedObjects objects = [&] {
			const AttachTimes::PartTime part(AttachTimes::Part::kObjects);
			AttachedObjects all;
			if (!t_spare.empty()) {
				all = std::move(t_spare.back());
				t_spare.pop_back();
			}
			all.Assign(a_records->nodes);
			for (const RE::NiAVObject* at = a_root.parent; at; at = at->parent) {  // lifetime-ok: in the attach's hook
				all.AddAbove(at);
				if (const void* reference = at->GetUserData())
					all.AddAbove(reference);
			}
			return all;
		}();
		const auto sample = g_sampler.load(std::memory_order_acquire);
		static thread_local ankerl::unordered_dense::set<const RE::NiAVObject*> placed;
		static thread_local ankerl::unordered_dense::set<const void*> shared;  // copies of a model share their properties
		const auto empty = [](auto& a_set) {
			// Emptying takes as long as the most it ever held.
			constexpr std::size_t kLarge = 1024;
			if (a_set.bucket_count() > kLarge)
				a_set = {};
			else
				a_set.clear();
		};
		empty(placed), empty(shared);
		out->Expect(a_records->geometries.size());
		std::uint64_t before = 0;
		for (const auto& object : objects.objects) {
			if (object.watched)
				(void)seed(object.key, [&](Bytes&) { return ReadNode(At(object.key)); });
			if (!object.geometry)
				continue;
			const auto& geometry = static_cast<const RE::BSGeometry&>(At(object.key));
			if (sample)
				before += !seed(&geometry, [&](Bytes& a_bytes) {
					const bool updated = [&] {
						const AttachTimes::PartTime part(AttachTimes::Part::kPlaced);
						return Placed<RE::NiAVObject>(geometry, a_root, placed, [](const RE::NiAVObject& a_object) { return ComposedWorld(a_object); });
					}();
					return ReadPlacement(geometry, sample, updated, a_bytes);
				}).worldUpdated;
			const auto pointers = [&] {
				const AttachTimes::PartTime part(AttachTimes::Part::kPointers);
				return seed(&geometry, [&](Bytes&) { return ReadPointers(geometry); });
			}();
			const AttachTimes::PartTime part(AttachTimes::Part::kProperties);
			for (const void* key : { pointers.property, pointers.layer })
				if (key && shared.insert(key).second) {
					const auto& property = *static_cast<const RE::BSShaderProperty*>(key);
					(void)seed(key, [&](Bytes&) { return ReadFlags(property); });
					(void)seed(key, [&](Bytes&) { return ReadMaterialAlpha(property); });
					(void)seed(key, [&](Bytes&) { return ReadShadingInputs(property); });
				}
			if (pointers.alpha && shared.insert(pointers.alpha).second)
				(void)seed(pointers.alpha, [&](Bytes&) { return AlphaValues{ static_cast<const RE::NiAlphaProperty*>(pointers.alpha)->alphaFlags }; });
		}
		if (before)
			g_stats.beforeUpdate.fetch_add(before, std::memory_order_relaxed);
		const AttachTimes::PartTime part(AttachTimes::Part::kKept);
		DropTaken(nullptr);
		t_attaches.push_back({ a_number, a_records, std::move(objects) });
		return out;
	}

	void PublishOwed()
	{
		static std::vector<Latest::OwedRead> owed;  // the main thread's
		owed.clear();
		(void)g_owed.TakeAll([&](std::vector<Latest::OwedRead>&& a_owed) { owed.insert(owed.end(), a_owed.begin(), a_owed.end()); });
		if (owed.empty())
			return;
		// For the hook that could not: the object is held by the tree's version.
		const Engine::LiveReads::HookScope hook;
		HookReads reads(SceneCapture::NextSequence(), true);
		const auto tree = TreeLane::Read();
		std::uint64_t gone = 0;
		for (const auto& [key, place] : owed)
			// The tree holds a kept entry's object. One that ended since it was owed may be freed.
			if (const auto* entry = tree->Find(key); entry && tree->Kept(*entry) && (!place || entry->Geometry()) && SceneCapture::InWorld(&At(key))) {
				if (place)
					reads.Place(static_cast<const RE::BSGeometry&>(At(key)));
				else
					reads.Node(At(key));
			} else
				++gone;
		g_stats.owedRead.fetch_add(owed.size() - gone, std::memory_order_relaxed);
		g_stats.owedGone.fetch_add(gone, std::memory_order_relaxed);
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
		const Engine::LiveReads::HookScope hook;
		auto reads = std::make_unique<Reads>();
		reads->version = tree->number;
		const auto sample = g_sampler.load(std::memory_order_acquire);
		// Without a mark: a hook's next read of the value isn't left out, whatever it finds.
		const auto read = [](auto& a_out, const void* a_key, auto&& a_read) {
			auto& write = a_out.emplace_back();
			using W = std::remove_cvref_t<decltype(write.value)>;
			write.key = a_key;
			write.order = g_orders->Next(a_key, ValueTypes::kSlot<W>);
			write.value = a_read();
		};
		reads->linksNumber = SceneCapture::NextSequence();
		ankerl::unordered_dense::map<const RE::NiAVObject*, std::uint32_t> slots;  // of the children of the nodes in parents
		ankerl::unordered_dense::set<const RE::NiAVObject*> linked, parents;
		const auto link = [&](const RE::NiAVObject& a_object) {
			for (const auto* at = &a_object; at->parent && linked.insert(at).second; at = at->parent) {  // lifetime-ok: in the world
				if (parents.insert(at->parent).second) {
					const auto children = Engine::Children(*at->parent);
					for (std::uint32_t slot = 0; slot < children.size(); ++slot)
						if (const auto* child = children[slot].get(); child && child->parent == at->parent)
							slots[child] = slot;
				}
				// A particle system that is simulated in the world's space isn't in its parent's list.
				if (const auto it = slots.find(at); it != slots.end())
					reads->links.push_back({ at, at->parent, it->second });
			}
		};
		ankerl::unordered_dense::set<const void*> shared;
		for (std::uint32_t at = 0; at < tree->entries.Size(); ++at) {
			const auto& entry = tree->entries[at];
			if (!entry.key || !tree->Kept(entry) || !tree->InWorld(entry) || !SceneCapture::InWorld(&At(entry.key)))
				continue;
			link(At(entry.key));
			if (tree->Watched(entry))
				read(reads->nodes, entry.key, [&] { return ReadNode(At(entry.key)); });
			if (!entry.Geometry())
				continue;
			const auto& geometry = static_cast<const RE::BSGeometry&>(At(entry.key));
			if (sample)
				read(reads->places, entry.key, [&] {
					BindlessPlacement row{};
					PlacementWrite write;
					sample(geometry, row, write.moving, write.drawnIsWorld);
					std::memcpy(write.transform, &row, sizeof(write.transform));
					return write;
				});
			read(reads->pointers, entry.key, [&] { return ReadPointers(geometry); });
			const auto pointers = reads->pointers.back().value;
			for (const void* key : { pointers.property, pointers.layer })
				if (key && shared.insert(key).second) {
					const auto& property = *static_cast<const RE::BSShaderProperty*>(key);
					read(reads->flags, key, [&] { return ReadFlags(property); });
					read(reads->materials, key, [&] { return ReadMaterialAlpha(property); });
					read(reads->shading, key, [&] { return ReadShadingInputs(property); });
				}
			if (pointers.alpha && shared.insert(pointers.alpha).second)
				read(reads->alphas, pointers.alpha, [&] { return AlphaValues{ static_cast<const RE::NiAlphaProperty*>(pointers.alpha)->alphaFlags }; });
		}
		g_reads.Push(std::move(reads));
	}

	void Check(const Latest& a_latest, const TreeLane::Tree& a_tree, const std::function<const PlacementEntry*(const void*)>& a_placement)
	{
		// A hook that had yet to read when the main thread did has told the lane by the time of the next reads.
		static std::unique_ptr<Reads> last;
		std::unique_ptr<Reads> next;
		(void)g_reads.TakeAll([&](std::unique_ptr<Reads>&& a_reads) { next = std::move(a_reads); });
		if (!next)
			return;
		const auto reads = std::exchange(last, std::move(next));
		if (!reads)
			return;
		g_stats.checks.fetch_add(1, std::memory_order_relaxed);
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
		const auto compare = [&](const auto& a_reads, const char* a_what, auto&& a_same, auto&& a_text) {
			using W = std::remove_cvref_t<decltype(a_reads.front().value)>;
			for (const auto& read : a_reads) {
				g_stats.checked.fetch_add(1, std::memory_order_relaxed);
				bool newer = false;
				const auto* held = [&] {
					if constexpr (std::is_same_v<W, PlacementWrite>)
						return a_latest.Before(read, newer) ? a_placement(read.key) : nullptr;
					else
						return a_latest.Before(read, newer);
				}();
				if (newer || (held && a_same(*held, read.value)))
					continue;
				if constexpr (!std::is_same_v<W, PropertyFlags> && !std::is_same_v<W, MaterialAlpha> && !std::is_same_v<W, LightingShadingInputs> && !std::is_same_v<W, AlphaValues>) {
					// One that left since has none, and what came since may be another object at its address.
					if (const auto* entry = tree.Find(read.key); !held && (!entry || !tree.InWorld(*entry) || a_tree.EnteredWith(read.key).version > reads->version))
						continue;
				} else if (!held)
					continue;  // its geometry left or took another
				(held ? g_stats.unreported : g_stats.missing).fetch_add(1, std::memory_order_relaxed);
				if (auto& of = logged[ValueTypes::kSlot<W>]; of.size() < 60 && of.insert(read.key).second)
					logger::error("[SimPub] value check: {} of {} {:p}: {}", a_what, name(read.key), read.key, held ? a_text(*held, read.value) : std::string("the lane has none"));
			}
		};
		static ankerl::unordered_dense::set<const void*> loggedLinks;
		for (const auto& link : reads->links) {
			g_stats.checked.fetch_add(1, std::memory_order_relaxed);
			const auto* entry = tree.Find(link.key);
			if (entry && (entry->link > reads->linksNumber || !tree.InWorld(*entry)))
				continue;
			const void* parent = entry ? tree.entries[entry->parent].key : nullptr;
			if (parent == link.parent && entry->slot == link.slot)
				continue;
			(entry ? g_stats.unreported : g_stats.missing).fetch_add(1, std::memory_order_relaxed);
			if (loggedLinks.size() < 60 && loggedLinks.insert(link.key).second)
				logger::error("[SimPub] value check: the place of {} {:p} in the scene: has slot {} of {:p}, is slot {} of {:p}", entry ? name(link.key) : std::string("an unknown object"), link.key,
					entry ? entry->slot : 0u, parent, link.slot, link.parent);
		}
		const auto four = [](const float* a_of) { return fmt::format("({:.3f} {:.3f} {:.3f} {:.3f})", a_of[0], a_of[1], a_of[2], a_of[3]); };
		compare(
			reads->nodes, "the bound or fade", [](const NodeValues& a_held, const NodeValues& a_read) { return ValueTypes::Equal(a_held, a_read); },
			[&](const NodeValues& a_held, const NodeValues& a_read) {
				return fmt::format("has {} fade {} {:02X} {}, is {} fade {} {:02X} {}", four(a_held.bound), a_held.currentFade, a_held.lodType, a_held.ignoreFade, four(a_read.bound), a_read.currentFade, a_read.lodType, a_read.ignoreFade);
			});
		// Its world and its bound. The previous world comes to rest without a write that a hook sees.
		compare(
			reads->places, "the placement",
			[](const PlacementEntry& a_held, const PlacementWrite& a_read) {
				const auto* held = a_held.values.transform;
				return !a_held.worldUpdated || (!std::memcmp(held, a_read.transform, 12 * sizeof(float)) && !std::memcmp(held + 24, a_read.transform + 24, 4 * sizeof(float)));
			},
			[&](const PlacementEntry& a_held, const PlacementWrite& a_read) {
				const auto place = [&](const float* a_of) { return fmt::format("at ({:.3f} {:.3f} {:.3f}), bound {}", a_of[3], a_of[7], a_of[11], four(a_of + 24)); };
				return fmt::format("has {}, is {}", place(a_held.values.transform), place(a_read.transform));
			});
		compare(
			reads->pointers, "the properties", [](const GeometryValues& a_held, const GeometryValues& a_read) { return a_held == a_read; },
			[](const GeometryValues& a_held, const GeometryValues& a_read) {
				return fmt::format("has {:p} {:p} {:p}, is {:p} {:p} {:p}", a_held.property, a_held.alpha, a_held.layer, a_read.property, a_read.alpha, a_read.layer);
			});
		compare(
			reads->flags, "the flags", [](const PropertyValues& a_held, const PropertyFlags& a_read) { return ValueTypes::Equal(a_held.flags, a_read); },
			[](const PropertyValues& a_held, const PropertyFlags& a_read) {
				return fmt::format("has {:016X} {:p} {}, is {:016X} {:p} {}", a_held.flags.flags, a_held.flags.fadeNode, a_held.flags.lighting, a_read.flags, a_read.fadeNode, a_read.lighting);
			});
		compare(
			reads->materials, "the material alpha", [](const PropertyValues& a_held, const MaterialAlpha& a_read) { return a_held.material.alpha == a_read.alpha; },
			[](const PropertyValues& a_held, const MaterialAlpha& a_read) { return fmt::format("has {}, is {}", a_held.material.alpha, a_read.alpha); });
		compare(
			reads->shading, "the shading inputs", [](const PropertyValues& a_held, const LightingShadingInputs& a_read) {
				// The colour under a key is the Sky's own value.
				auto held = a_held.shading;
				std::ranges::copy(a_read.emissive, held.emissive);
				return held == a_read; },
			[](const PropertyValues& a_held, const LightingShadingInputs& a_read) {
				const auto text = [](const LightingShadingInputs& a_of) {
					return fmt::format("{:016X} fades {} {} alpha {} {} refraction {} emissive {} {:p}", a_of.flags, a_of.envmapLODFade, a_of.specularLODFade, a_of.alpha, a_of.materialAlpha, a_of.refractionPower, a_of.emissiveMult, a_of.emissiveKey);
				};
				return fmt::format("has {}, is {}", text(a_held.shading), text(a_read));
			});
		compare(
			reads->alphas, "the alpha flags", [](const AlphaValues& a_held, const AlphaValues& a_read) { return a_held.flags == a_read.flags; },
			[](const AlphaValues& a_held, const AlphaValues& a_read) { return fmt::format("has {:04X}, is {:04X}", a_held.flags, a_read.flags); });
	}

	void NoteCounts(const Latest& a_latest)
	{
		const auto keep = [](auto& a_stat, std::uint64_t a_value) { a_stat.store(a_value, std::memory_order_relaxed); };
		const auto& counts = a_latest.counts;
		keep(g_stats.taken, counts.taken), keep(g_stats.same, counts.same), keep(g_stats.older, counts.older), keep(g_stats.waited, counts.waited), keep(g_stats.refused, counts.refused);
		keep(g_stats.keysChecked, counts.keysChecked), keep(g_stats.owed, counts.owed), keep(g_stats.waits, a_latest.Waits()), keep(g_stats.owes, a_latest.Owed());
		[&]<std::size_t... Kind>(std::index_sequence<Kind...>) { (keep(g_stats.held[Kind], a_latest.template Size<Kind>()), ...); }(std::make_index_sequence<std::tuple_size_v<ValueTypes::Values>>{});
	}

	std::string Stats()
	{
		const auto load = [](const auto& a_stat) { return a_stat.load(std::memory_order_relaxed); };
		auto out = fmt::format(
			"; values: {} keys published and {} subtrees ({} with an attach under way), {} nodes and {} placements read ({} skins without readable bones), {} logged, {} attaches asked that the tree might lack; "
			"the lane: {} taken, {} the same, {} older, {} waited for their object and {} of those refused, {} keys looked at again; {} owed, {} read for that and {} gone by then; now {} wait and {} are owed; "
			"{} nodes, {} properties, {} alphas, {} geometries and {} placements held; {} placements attached before their world update",
			load(g_stats.keys), load(g_stats.under), load(g_stats.keysLogged), load(g_stats.nodes), load(g_stats.places), load(g_stats.unreadable), load(g_stats.logged), load(g_stats.own), load(g_stats.taken), load(g_stats.same),
			load(g_stats.older), load(g_stats.waited), load(g_stats.refused), load(g_stats.keysChecked), load(g_stats.owed), load(g_stats.owedRead), load(g_stats.owedGone), load(g_stats.waits), load(g_stats.owes),
			load(g_stats.held[ValueTypes::kNode]), load(g_stats.held[ValueTypes::kProperty]), load(g_stats.held[ValueTypes::kAlpha]), load(g_stats.held[ValueTypes::kPointers]), load(g_stats.held[ValueTypes::kPlace]),
			load(g_stats.beforeUpdate));
		if (const auto checks = load(g_stats.checks))
			out += fmt::format("; value checks: {} ({} values), {} changed with no hook, {} missing", checks, load(g_stats.checked), load(g_stats.unreported), load(g_stats.missing));
		return out;
	}
}
