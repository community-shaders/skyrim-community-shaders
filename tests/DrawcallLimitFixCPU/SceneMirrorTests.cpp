// The scene mirror's order rules: an attach's child edit against its parent's captures, detaches and other attaches, and a field's
// updates against each other and against captures, applied in every order the event stack can give them. Also what the geometries on one
// skin share, and which changes the mirror reports. The scene is made of keys: the mirror never reads an object.

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string_view>
#include <type_traits>
#include <vector>

#include <fmt/format.h>

// The engine names the records and the walkers use. Nothing here is ever an object.
namespace RE
{
	enum class FormType : std::uint8_t
	{
		ActorCharacter = 62
	};
	struct NiRTTI
	{
		const char* name = nullptr;
	};
	class NiRefObject
	{};
	template <class T>
	class NiPointer
	{
	public:
		T* get() const { return object; }
		explicit operator bool() const { return object != nullptr; }

	private:
		T* object = nullptr;
	};
	class NiNode;
	class BSGeometry;
	class NiAVObject : public NiRefObject
	{
	public:
		const NiNode* AsNode() const { return nullptr; }
		NiNode* parent = nullptr;
	};
	class NiNode : public NiAVObject
	{
	public:
		struct Children
		{
			const NiPointer<NiAVObject>* begin() const { return nullptr; }
			std::uint16_t free_idx() const { return 0; }
		};
		const Children& GetChildren() const { return children; }
		Children children;
	};
	class BSGeometry : public NiAVObject
	{};
	class BSShaderMaterial;
	class BSShaderProperty;
	class NiAlphaProperty;
	class BSRenderPass;
}

#include "SceneRenderer/Scene/Model/SceneMirror.cpp"

#include <cassert>
#include <cstdio>
#include <cstdlib>

using namespace SceneRenderer;
using SceneCapture::GeometryRecord;
using SceneCapture::NodeRecord;
using SceneCapture::PropertyRecord;

namespace SceneRenderer::SceneCapture
{
	// Of the fields an update carries, the tests read these.
	void NodeRecord::Assign(const NodeRecord& a_from, std::uint32_t a_fields)
	{
		if (a_fields & kChildren)
			children = a_from.children;
		if (a_fields & kSwitch)
			switchIndex = a_from.switchIndex;
	}
	void GeometryRecord::Assign(const GeometryRecord& a_from, std::uint32_t a_fields)
	{
		if (a_fields & kSkin) {
			skin = a_from.skin;
			skinPartition = a_from.skinPartition;
			mesh = a_from.mesh;
		}
		if (a_fields & (kSkin | kDismember))
			shown = a_from.shown;
	}
	void PropertyRecord::Assign(const PropertyRecord& a_from, std::uint32_t a_fields)
	{
		if (a_fields & kFlags)
			flags = a_from.flags;
	}
	void AlphaRecord::Assign(const AlphaRecord&, std::uint32_t) {}
	std::uint32_t GeometryRecord::Differ(const GeometryRecord& a_other) const
	{
		return (skin != a_other.skin || skinPartition != a_other.skinPartition ? kSkin : 0u) | (shown != a_other.shown ? kDismember : 0u) |
		       (property != a_other.property ? kProperty : 0u);
	}
	std::uint32_t PropertyRecord::Differ(const PropertyRecord& a_other) const { return flags != a_other.flags ? kFlags : 0u; }
	std::uint32_t AlphaRecord::Differ(const AlphaRecord&) const { return 0; }
}

namespace
{
	void Check(bool a_condition, const char* a_what)
	{
		if (a_condition)
			return;
		std::printf("FAILED: %s\n", a_what);
		std::exit(1);
	}

	const void* Object(std::uintptr_t a_index) { return reinterpret_cast<const void*>(0x1000 + a_index * 0x100); }
	const void* const kWorld = Object(0);
	const void* const kCell = Object(1);
	const void* const kOther = Object(2);
	const void* const kA = Object(10);
	const void* const kB = Object(11);
	const void* const kC = Object(12);

	using Children = std::vector<const void*>;

	NodeRecord Node(const void* a_key, const void* a_parent, Children a_children = {})
	{
		NodeRecord record;
		record.key = a_key;
		record.parent = a_parent;
		record.kind = SceneCapture::kKindNode;
		record.children = std::move(a_children);
		return record;
	}

	struct Scene
	{
		SceneMirror mirror;
		std::uint64_t floor = 1, round = 0;

		/** @brief Begins a batch. Everything numbered below a_floor is in it or an earlier one. */
		void Batch(std::uint64_t a_floor)
		{
			floor = a_floor;
			++round;
			mirror.BeginBatch(a_floor);
		}
		void Capture(std::uint64_t a_number, std::vector<NodeRecord> a_nodes)
		{
			SceneCapture::Records records;
			records.nodes = std::move(a_nodes);
			records.sequence = a_number;
			mirror.Apply(records);
		}
		void Edit(std::uint64_t a_number, const void* a_parent, const void* a_child, std::uint32_t a_slot)
		{
			SceneCapture::Update update{ NodeRecord::kChildren, Node(a_parent, nullptr) };
			update.sequence = a_number;
			update.child = a_child;
			update.childSlot = a_slot;
			mirror.UpdateTaking(update);
		}
		/** @brief An attach's event: its capture, then the edit of its parent with the same number. */
		void Attach(std::uint64_t a_number, const void* a_child, const void* a_parent, std::uint32_t a_slot)
		{
			Capture(a_number, { Node(a_child, a_parent) });
			Edit(a_number, a_parent, a_child, a_slot);
		}
		void Detach(std::uint64_t a_number, const void* a_root) { mirror.Detach(a_root, mirror.Below(a_root, a_number), a_number); }
		/** @brief The batch's end: what left with no detach to come. */
		std::size_t Orphans()
		{
			const auto orphans = mirror.TakeOrphans(round);
			for (const auto& [key, number] : orphans)
				Detach(number, key);
			return orphans.size();
		}
		Children Under(const void* a_key) const
		{
			const auto* record = mirror.Node(a_key);
			return record ? record->children : Children{ nullptr };
		}
	};

	/** @brief The world with one empty cell, captured with number 1. */
	Scene World()
	{
		Scene scene;
		scene.Batch(1);
		scene.Capture(1, { Node(kWorld, nullptr, { kCell, kOther }), Node(kCell, kWorld), Node(kOther, kWorld) });
		return scene;
	}

	void AnAttachTakesItsSlot()
	{
		auto scene = World();
		scene.Attach(2, kA, kCell, 2);
		Check(scene.Under(kCell) == Children{ nullptr, nullptr, kA }, "an attach past the list's end");
		scene.Attach(3, kB, kCell, 0);
		Check(scene.Under(kCell) == Children{ kB, nullptr, kA }, "an attach into an empty slot");
		scene.Detach(4, kA);
		Check(scene.Under(kCell) == Children{ kB } && !scene.mirror.Node(kA), "a detach empties its slot");
		scene.Attach(5, kB, kCell, 1);
		Check(scene.Under(kCell) == Children{ nullptr, kB }, "a child is listed once");
	}

	void AParentCapturedLater()
	{
		// The parent's own capture read its list before the attach, and is pushed after it.
		auto scene = World();
		scene.Attach(6, kA, kC, 1);
		Check(!scene.mirror.Node(kC), "a parent no capture brought");
		scene.Capture(5, { Node(kC, kCell, { kB }), Node(kB, kC) });
		Check(scene.Under(kC) == Children{ kB, kA }, "the edit goes onto an older capture of the parent");
		scene.Capture(7, { Node(kC, kCell, { kA, kB }), Node(kA, kC), Node(kB, kC) });
		Check(scene.Under(kC) == Children{ kA, kB }, "a newer capture already has the edit");
	}

	void AParentCapturedBatchesLater()
	{
		// A loader's capture can be open for many batches. The floor stays at its number until it is pushed.
		auto scene = World();
		scene.Batch(5);
		scene.Attach(6, kA, kC, 1);
		for (int i = 0; i < 8; ++i)
			scene.Batch(5);
		scene.Capture(5, { Node(kC, kCell, { kB }), Node(kB, kC) });
		Check(scene.Under(kC) == Children{ kB, kA }, "an edit is kept while an older capture may come");
		for (int i = 0; i < 4; ++i)
			scene.Batch(7);
		Check(scene.mirror.TakeWork().forgotten > 0, "an edit every capture is newer than is let go");
	}

	void ADisplacedChild()
	{
		auto scene = World();
		scene.Attach(2, kA, kCell, 0);
		scene.Attach(3, kB, kCell, 0);
		Check(scene.Under(kCell) == Children{ kB }, "the newer child has the slot");
		Check(scene.Orphans() == 0 && scene.mirror.Node(kA), "the displaced child's detach may still come");
		scene.Batch(4);
		scene.Batch(4);
		Check(scene.Orphans() == 1 && !scene.mirror.Node(kA), "with none to come it leaves");
		Check(scene.Under(kCell) == Children{ kB }, "and takes nothing with it");

		scene = World();
		scene.Attach(2, kA, kCell, 0);
		scene.Attach(4, kB, kCell, 0);
		// A held detach of the old child, pushed after the attach that took its slot.
		scene.Detach(3, kA);
		Check(scene.Under(kCell) == Children{ kB } && !scene.mirror.Node(kA), "a held detach leaves the slot's new child");
		scene.Batch(5);
		scene.Batch(5);
		Check(scene.Orphans() == 0, "its own detach was enough");
	}

	void TwoAttachesPushedInTheOtherOrder()
	{
		auto scene = World();
		scene.Attach(3, kB, kCell, 0);
		scene.Attach(2, kA, kCell, 0);
		Check(scene.Under(kCell) == Children{ kB }, "the newer attach keeps the slot however late the older one is pushed");
	}

	void AMovedChild()
	{
		// Detached from the cell and attached elsewhere, with the detach held past the attach.
		auto scene = World();
		scene.Attach(2, kA, kCell, 0);
		scene.Attach(4, kA, kOther, 0);
		Check(scene.Under(kCell).empty() && scene.Under(kOther) == Children{ kA }, "a moved child leaves the old list at once");
		scene.Detach(3, kA);
		Check(scene.Under(kOther) == Children{ kA } && scene.mirror.Parent(kA) == kOther, "the late detach of the move takes nothing");

		// The older attach pushed last.
		scene = World();
		scene.Attach(4, kA, kOther, 0);
		scene.Attach(2, kA, kCell, 0);
		Check(scene.Under(kCell).empty() && scene.Under(kOther) == Children{ kA }, "an older attach does not take a moved child back");
	}

	void ACaptureOlderThanADetach()
	{
		// One thread captures, another detaches and pushes first.
		auto scene = World();
		scene.Detach(3, kA);
		scene.Attach(2, kA, kCell, 0);
		Check(scene.Orphans() == 1 && !scene.mirror.Node(kA) && scene.Under(kCell).empty(), "what left after the capture leaves again");

		// The same with both in one batch, whose floor has passed both numbers.
		scene = World();
		scene.Batch(5);
		scene.Detach(3, kA);
		scene.Attach(2, kA, kCell, 0);
		Check(scene.Orphans() == 1 && !scene.mirror.Node(kA), "a capture behind its detach in one batch");

		// The detach of a node above takes the attach's parent.
		scene = World();
		scene.Detach(3, kCell);
		scene.Attach(2, kA, kCell, 0);
		const std::vector<const void*> ancestors{ kCell, kWorld };
		Check(scene.mirror.Node(kA) && scene.mirror.LeftAfter(ancestors, 2) == 3 && scene.mirror.LeftAfter(ancestors, 3) == 0, "a detach above is remembered");

		// A new attach after the detach stays.
		scene = World();
		scene.Attach(2, kA, kCell, 0);
		scene.Attach(4, kA, kCell, 1);
		scene.Detach(3, kA);
		scene.Capture(1, { Node(kA, kCell) });
		Check(scene.Orphans() == 1 && scene.mirror.Node(kA) && scene.Under(kCell) == Children{ nullptr, kA }, "a newer attach outranks the detach");
		scene.Batch(5);
		scene.Batch(6);
		Check(scene.mirror.LeftAfter(std::vector<const void*>{ kA }, 0) == 0, "a detach no capture can be older than is forgotten");
	}

	void AWholeListStillApplies()
	{
		// A child its parent's array does not hold sends the whole list.
		auto scene = World();
		SceneCapture::Update update{ NodeRecord::kChildren | NodeRecord::kSwitch, Node(kCell, kWorld, { kA, kB }) };
		std::get<NodeRecord>(update.record).switchIndex = 1;
		update.sequence = 2;
		scene.mirror.UpdateTaking(update);
		Check(scene.Under(kCell) == Children{ kA, kB } && scene.mirror.Node(kCell)->switchIndex == 1, "a whole list");
	}

	const void* const kProperty = Object(20);
	const void* const kSkin = Object(30);
	const void* const kOldPartition = Object(31);
	const void* const kNewPartition = Object(32);
	using Shown = std::vector<std::uint8_t>;

	GeometryRecord Skinned(const void* a_key, const void* a_partition, Shown a_shown, bool a_ownBuffers = false)
	{
		GeometryRecord record;
		record.key = a_key;
		record.skin = kSkin;
		record.skinPartition = a_partition;
		// The mirror only passes the mesh on, so the partition's address stands for one.
		if (!a_ownBuffers)
			record.mesh = { std::shared_ptr<const void>(), static_cast<const SkinMesh*>(a_partition) };
		record.shown = std::move(a_shown);
		record.ownBuffers = a_ownBuffers;
		record.property = kProperty;
		return record;
	}
	void CaptureSkinned(Scene& a_scene, std::uint64_t a_number, GeometryRecord a_geometry, std::uint64_t a_flags = 0)
	{
		SceneCapture::Records records;
		records.nodes.push_back(Node(a_geometry.key, kCell));
		PropertyRecord property;
		property.key = a_geometry.property;
		property.flags = a_flags;
		records.properties.push_back(std::move(property));
		records.geometries.push_back(std::move(a_geometry));
		records.sequence = a_number;
		a_scene.mirror.Apply(records);
	}
	void WriteFlags(Scene& a_scene, std::uint64_t a_number, std::uint64_t a_flags)
	{
		PropertyRecord property;
		property.key = kProperty;
		property.flags = a_flags;
		SceneCapture::Update update{ PropertyRecord::kFlags, std::move(property) };
		update.sequence = a_number;
		a_scene.mirror.UpdateTaking(update);
	}
	/** @brief The dismember setter's update, which knows the skin alone. */
	void ShowPartitions(Scene& a_scene, std::uint64_t a_number, Shown a_shown)
	{
		GeometryRecord record;
		record.skin = kSkin;
		record.shown = std::move(a_shown);
		SceneCapture::Update update{ GeometryRecord::kDismember, std::move(record) };
		update.sequence = a_number;
		a_scene.mirror.UpdateTaking(update);
	}
	void WriteSkin(Scene& a_scene, std::uint64_t a_number, GeometryRecord a_record)
	{
		SceneCapture::Update update{ GeometryRecord::kSkin, std::move(a_record) };
		update.sequence = a_number;
		a_scene.mirror.UpdateTaking(update);
	}
	std::uint32_t Changed(SceneMirror::FieldMap& a_changes, const void* a_key, std::uint8_t a_type)
	{
		const auto it = a_changes.find(SceneMirror::Key(a_key, a_type));
		return it != a_changes.end() ? it->second : 0u;
	}

	void TwoWritesPushedInTheOtherOrder()
	{
		auto scene = World();
		CaptureSkinned(scene, 2, Skinned(kA, kOldPartition, { 1 }));
		WriteFlags(scene, 5, 0b100);
		WriteFlags(scene, 4, 0b10);
		Check(scene.mirror.Property(kProperty)->flags == 0b100, "the later write of a field stays however late the older one is pushed");
		CaptureSkinned(scene, 3, Skinned(kB, kOldPartition, { 1 }), 0b1);
		Check(scene.mirror.Property(kProperty)->flags == 0b100, "and over an older capture");
	}

	void ChangedFieldsAreReported()
	{
		auto scene = World();
		CaptureSkinned(scene, 2, Skinned(kA, kOldPartition, { 1 }), 1);
		Check(scene.mirror.TakeChanges().empty(), "a new record is no change");
		WriteFlags(scene, 3, 1);
		CaptureSkinned(scene, 4, Skinned(kA, kOldPartition, { 1 }), 1);
		Check(scene.mirror.TakeChanges().empty(), "nor is a write of the value it had");
		WriteFlags(scene, 5, 2);
		auto changes = scene.mirror.TakeChanges();
		Check(changes.size() == 1 && Changed(changes, kProperty, 2) == PropertyRecord::kFlags, "an update's change");
		CaptureSkinned(scene, 6, Skinned(kA, kOldPartition, { 0 }), 3);
		changes = scene.mirror.TakeChanges();
		Check(Changed(changes, kProperty, 2) == PropertyRecord::kFlags && Changed(changes, kA, 1) == GeometryRecord::kDismember, "a capture's changes");
		const auto [type, key] = SceneMirror::TypeOfKey(SceneMirror::Key(kA, 1));
		Check(type == 1 && key == kA, "a change's key names its record");
	}

	void ASkinsShownPartitions()
	{
		auto scene = World();
		CaptureSkinned(scene, 2, Skinned(kA, kOldPartition, { 1, 1 }));
		CaptureSkinned(scene, 3, Skinned(kB, kOldPartition, { 1, 1 }));
		CaptureSkinned(scene, 4, Skinned(kC, kOldPartition, {}, true));
		ShowPartitions(scene, 7, { 1, 0 });
		Check(scene.mirror.Geometry(kA)->shown == Shown{ 1, 0 } && scene.mirror.Geometry(kB)->shown == Shown{ 1, 0 }, "every geometry on the skin takes its flags");
		Check(scene.mirror.Geometry(kC)->shown.empty(), "but one that draws its own buffers");
		ShowPartitions(scene, 6, { 0, 0 });
		Check(scene.mirror.Geometry(kA)->shown == Shown{ 1, 0 } && scene.mirror.Geometry(kB)->shown == Shown{ 1, 0 }, "an older write of them pushed later");

		// The geometry's capture read the flags before the write, and is applied after it.
		scene = World();
		ShowPartitions(scene, 6, { 1, 0 });
		CaptureSkinned(scene, 5, Skinned(kA, kOldPartition, { 1, 1 }));
		Check(scene.mirror.Geometry(kA)->shown == Shown{ 1, 0 }, "flags written before any capture of the skin's geometries is applied");
		CaptureSkinned(scene, 8, Skinned(kB, kOldPartition, { 0, 1 }));
		Check(scene.mirror.Geometry(kB)->shown == Shown{ 0, 1 }, "a newer capture already has them");
	}

	void ASkinsNewPartition()
	{
		auto scene = World();
		CaptureSkinned(scene, 2, Skinned(kA, kOldPartition, { 1 }));
		CaptureSkinned(scene, 3, Skinned(kB, kOldPartition, { 1 }));
		CaptureSkinned(scene, 4, Skinned(kC, kOldPartition, {}, true));
		scene.mirror.TakeChanges();
		WriteSkin(scene, 6, Skinned(kA, kNewPartition, { 1 }));
		const auto drawn = [&](const void* a_key) { return static_cast<const void*>(scene.mirror.Geometry(a_key)->mesh.get()); };
		Check(drawn(kA) == kNewPartition && drawn(kB) == kNewPartition, "a partition captured through one geometry is the skin's");
		Check(!drawn(kC), "a geometry with its own buffers keeps them");
		auto changes = scene.mirror.TakeChanges();
		Check((Changed(changes, kB, 1) & GeometryRecord::kSkin) != 0, "the other geometry's change is reported");
		CaptureSkinned(scene, 5, Skinned(Object(13), kOldPartition, { 1 }));
		Check(drawn(Object(13)) == kNewPartition, "an older capture on the skin takes the newest partition");
	}
}

int main()
{
	AnAttachTakesItsSlot();
	AParentCapturedLater();
	AParentCapturedBatchesLater();
	ADisplacedChild();
	TwoAttachesPushedInTheOtherOrder();
	AMovedChild();
	ACaptureOlderThanADetach();
	AWholeListStillApplies();
	TwoWritesPushedInTheOtherOrder();
	ChangedFieldsAreReported();
	ASkinsShownPartitions();
	ASkinsNewPartition();
	std::puts("scene mirror tests passed");
	return 0;
}
