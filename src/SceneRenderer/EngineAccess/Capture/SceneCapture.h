#pragma once

#include <ankerl/unordered_dense.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <d3d11.h>
#include <memory>
#include <variant>
#include <vector>
#include <winrt/base.h>

#include "SceneRenderer/Api/EntryRanges.h"
#include "SceneRenderer/EngineAccess/Capture/NodeKinds.h"
#include "SceneRenderer/EngineAccess/SkinMesh.h"
#include "SceneRenderer/Shading/VertexInput.h"
#include "Utils/WhileHeld.h"

struct ID3D11Buffer;

namespace SceneRenderer::SceneCapture
{
	/**
	 * @brief The engine values the scene work reads instead of engine memory. The hook that changed a value captures it on the writer's
	 * thread, and the event applies it to the mirror in order. The mirror parity captures with the same functions, so a field that differs
	 * without an event names a missed writer. Only what holds still between writer events is a record. FrameValues has the per-frame values.
	 *
	 * An object's address is only a key. Records do hold the buffers, textures, skin mesh and name, which the engine may let go of while a
	 * frame still draws them.
	 */

	struct NodeRecord
	{
		enum Field : std::uint32_t
		{
			kParent = 1u << 0,
			kRtti = 1u << 1,
			kKind = 1u << 2,
			kHidden = 1u << 3,
			kFlags = 1u << 4,  // the still bits
			kUserData = 1u << 5,
			kControllers = 1u << 6,
			kBody = 1u << 7,  // a rigid body whose motion is not fixed
			kChildren = 1u << 8,
			kSwitch = 1u << 9,
			kFadeNear = 1u << 10,
			kFadeFar = 1u << 11,
			kFade109 = 1u << 12,
			kFadeType = 1u << 13,
			kTreeLodSwitch = 1u << 14,
			kName = 1u << 15,  // for logs only, not compared
			kExtra = 1u << 16,
			kFadeCurrent = 1u << 17,  // every frame while it fades
			kFadeLevel = 1u << 18,
			kFadeDoor = 1u << 19,
			kFadeAmount = 1u << 20,
			kCaptured = 1u << 21,  // a contributed node's list
			kFieldCount = 22,
		};
		static constexpr std::array<const char*, kFieldCount> kFieldNames{ "parent", "rtti", "kind", "hidden", "flags", "user data", "controllers",
			"body", "children", "switch", "fade near", "fade far", "fade +0x109", "fade type", "tree LOD switch", "name", "extra", "current fade", "LOD level",
			"screen door", "fade amount", "decals" };

		// Besides kHidden only a geometry's kMeshLOD (12) and kFixedBound (13), which its loader sets. The culls and updates write bits 14, 15,
		// 22, 26 and 27, and on a fade root 11, 12 and 20, every frame.
		static constexpr std::uint32_t RecordFlags(std::uint16_t a_kind) { return (a_kind & kKindGeometry) ? (1u << 12) | (1u << 13) : 0u; }

		const void* key = nullptr;
		const void* parent = nullptr;
		const void* rtti = nullptr;
		std::uint16_t kind = 0;
		std::uint8_t gate = 0;  // by exact class, taken with kind: 0 for none, else 1 + ScenePublish::GateNode::Kind
		std::uint32_t flags = 0;
		const void* userData = nullptr;
		std::uint8_t formType = 0;
		std::uint32_t formID = 0;
		bool actor = false;
		bool controllers = false;
		bool body = false;
		// By engine slot, null slots kept, in the order OnVisible visits them.
		std::vector<const void*> children;
		std::int32_t switchIndex = -1;
		std::uint16_t switchFlags = 0;
		bool switchCurrent = false;
		const void* switchChild = nullptr;  // children[switchIndex]
		// What OnVisible visits in the children's place, in the contribution's order.
		std::vector<const void*> captured;
		// -1 for none. facts has a bit per Api::ReferenceFactId.
		std::int32_t bsx = -1;
		bool emittance = false;
		std::uint32_t facts = ~0u;
		float currentFade = 1.0f;
		// +0xF4 bits 14 (faded in) and 15 (settled), taken with currentFade. Not compared, since the engine's culls write them.
		std::uint32_t fadeFlags = 0;
		std::uint8_t fadeLevel = 0, fadeDoor = 0;
		float fadeAmount = 1.0f;
		float fadeNear = 0.0f, fadeFar = 0.0f;
		std::uint8_t fade109 = 0, fadeType = 0;
		const void* treeLodSwitch = nullptr;
		// Held, since the object may be renamed or freed.
		RE::BSFixedString name;

		// Not compared: NextSequence at the capture's start, and in the mirror the newest number of a kHidden write or read after it.
		std::uint64_t sequence = 0;
		std::uint64_t hiddenSequence = 0;

		std::uint32_t Differ(const NodeRecord& a_other) const;
		void Assign(const NodeRecord& a_from, std::uint32_t a_fields);
	};

	// See Api::InstallContext::DeclareGeometryExtra.
	inline constexpr std::size_t kGeometryExtraSlots = 3;

	struct GeometryRecord
	{
		enum Field : std::uint32_t
		{
			kType = 1u << 0,
			kRenderer = 1u << 1,
			kSkin = 1u << 2,
			kDismember = 1u << 3,
			kProperty = 1u << 4,
			kAlpha = 1u << 5,
			kLayer = 1u << 6,  // the additional property, the alt index buffer and its count
			kExtra = 1u << 7,
			kMultiParams = 1u << 8,
			kRanges = 1u << 9,  // object LOD's segments
			kFieldCount = 10,
		};
		static constexpr std::array<const char*, kFieldCount> kFieldNames{ "type", "renderer", "skin", "dismember", "property", "alpha", "layer", "extra",
			"multi-index parameters", "segments" };

		const void* key = nullptr;
		std::uint8_t type = 0;
		const void* rendererData = nullptr;
		ID3D11Buffer* vertexBuffer = nullptr;
		ID3D11Buffer* indexBuffer = nullptr;
		// A dynamic shape can replace its renderer data while the scene lane still resolves this capture.
		std::array<winrt::com_ptr<ID3D11Buffer>, 2> buffersHeld;
		std::uint64_t vertexDesc = 0;
		// +0x148. A skinned shape's renderer data is another TriShape, or none.
		std::uint64_t shapeVertexDesc = 0;
		std::uint32_t vertexCount = 0, triangleCount = 0;  // for a line list, its lines
		// For each index list, the triangles where its first two levels end (LevelGeometryType).
		std::array<std::array<std::uint32_t, 2>, 2> levelEnds{};
		const void* skin = nullptr;
		const void* skinRtti = nullptr;
		const void* skinPartition = nullptr;
		const void* skinData = nullptr;
		std::uint32_t boneCount = 0;
		std::shared_ptr<const SkinMesh> mesh;  // shared by every geometry on the skinPartition
		std::vector<std::uint8_t> shown;       // a dismember skin's visible partitions
		// A skinned decal draws its own renderer data with its target's skin, so it has no mesh and no shown flags.
		bool ownBuffers = false;
		const void* property = nullptr;
		const void* alpha = nullptr;
		const void* layerProperty = nullptr;
		const void* altIndexList = nullptr;  // its first qword is the buffer. The layer's slot key
		ID3D11Buffer* altIndexBuffer = nullptr;
		winrt::com_ptr<ID3D11Buffer> altIndexHeld;
		std::uint32_t altPrimCount = 0;
		static constexpr std::int64_t kNoExtra = -1, kWrongExtra = -2;
		std::array<std::int64_t, kGeometryExtraSlots> extraValues = { kNoExtra, kNoExtra, kNoExtra };
		// materialProjection (16), materialParams (4), materialScale, normalDampener.
		std::array<float, 22> multiParams{};
		// Compared by triangles, since object LOD's rebuild moves the runs' starts.
		std::vector<Api::EntryRange> ranges;
		std::shared_ptr<const Api::GeometryCopy> copy;  // made by the type's feature
		bool copyTaken = true;                          // false when the capture skipped it, so it is not compared
		struct Particles
		{
			bool system = false;  // NiParticleSystem or BSStripParticleSystem itself, not NiMeshParticleSystem
			bool worldSpace = false;
			bool data = false;
			// Draws from a palette block: a particle system, or a type whose contribution gives it units.
			bool palette = false;
			std::uint32_t capacity = 0;  // the block's units: a system's most particles or strip points, or the contribution's units
			std::uint32_t subtextures = 0;
			bool operator==(const Particles&) const = default;
		};
		Particles particles;

		std::uint64_t sequence = 0;

		std::uint32_t Differ(const GeometryRecord& a_other) const;
		void Assign(const GeometryRecord& a_from, std::uint32_t a_fields);
		/** @brief The additional property the engine draws, which needs triangles: a skin's own, or an alt index buffer and count. */
		const void* Layer() const { return mesh || (altIndexBuffer && altPrimCount) ? layerProperty : nullptr; }
	};

	struct PropertyRecord
	{
		enum Field : std::uint32_t
		{
			kRtti = 1u << 0,
			kFlags = 1u << 1,
			kMaterial = 1u << 2,
			kMaterialAlpha = 1u << 3,
			kMaterialOther = 1u << 4,
			kFadeNode = 1u << 5,
			kEmissive = 1u << 6,
			kControllers = 1u << 7,
			kProjected = 1u << 8,
			kLandBlend = 1u << 9,
			kShadowPasses = 1u << 10,
			kEffectData = 1u << 11,
			kAlphaValue = 1u << 12,
			kFieldCount = 13,
		};
		static constexpr std::array<const char*, kFieldCount> kFieldNames{ "rtti", "flags", "material", "material alpha", "material other", "fade node",
			"emissive", "controllers", "projected UV", "land blend", "shadow passes", "effect data", "alpha" };

		const void* key = nullptr;
		const void* rtti = nullptr;
		bool lighting = false;
		// Its kind, 0 for none.
		std::uint8_t port = 0;
		std::uint64_t flags = 0;
		const void* material = nullptr;
		float materialAlpha = 1.0f;  // a material port's is 0 or 1 (Extensions::PortMaterialAlpha)
		std::uint32_t feature = 0;
		std::uint16_t contributorBits = 0;
		// The path of a material port's source texture, empty for a port that names none. Held, as a node's name is. Compared as material other
		RE::BSFixedString sourcePath;
		bool emptyOverlay = false;  // ShowsEmptyOverlay. Compared as material other
		const void* diffuseView = nullptr;
		// A texture swap may free the view before the scene work binds it.
		winrt::com_ptr<ID3D11ShaderResourceView> diffuseHeld;
		const void* fadeNode = nullptr;
		const void* emissive = nullptr;
		bool controllers = false;
		std::array<float, 8> projected{};  // a Lighting property's projected UV, or a material port's own values
		std::array<float, 4> landBlend{};
		bool shadowPasses = false;
		bool effectData = false;  // adds a membrane pass (EffectDataShapes.h)
		float alpha = 1.0f;       // a Lighting property's fade alpha, for the translucency model a join chooses. The draws read the published shading
		bool blockOut = false;    // its block-out texture's holes stay out of the shape's own draw (DeriveForward)

		std::uint64_t sequence = 0;
		std::uint32_t capturedFrame = 0, thread = 0, writtenFrame = 0;
		std::uint8_t writer = 0;

		std::uint32_t Differ(const PropertyRecord& a_other) const;
		void Assign(const PropertyRecord& a_from, std::uint32_t a_fields);
	};

	struct AlphaRecord
	{
		enum Field : std::uint32_t
		{
			kFlags = 1u << 0,
			kThreshold = 1u << 1,
			kRtti = 1u << 2,
			kControllers = 1u << 3,
			kFieldCount = 4,
		};
		static constexpr std::array<const char*, kFieldCount> kFieldNames{ "flags", "threshold", "rtti", "controllers" };

		const void* key = nullptr;
		std::uint16_t flags = 0;
		std::uint8_t threshold = 0;
		const void* rtti = nullptr;
		bool controllers = false;

		std::uint64_t sequence = 0;

		std::uint32_t Differ(const AlphaRecord& a_other) const;
		void Assign(const AlphaRecord& a_from, std::uint32_t a_fields);
	};

	/** @brief What one capture took, each object once. */
	struct Records
	{
		std::vector<NodeRecord> nodes;
		std::vector<GeometryRecord> geometries;
		std::vector<PropertyRecord> properties;
		std::vector<AlphaRecord> alphas;
		// Any update numbered after this may be newer than the capture.
		std::uint64_t sequence = 0;
		// Every object of an attach's capture is held, taken while the engine's attach holds it. The scene work's references come only from
		// these, never from a key.
		bool pinning = false;
		std::vector<RE::NiPointer<RE::NiRefObject>> pins;
	};

	/** @brief A geometry's records from the mirror or a live capture. Null where none. */
	struct LeafView
	{
		const NodeRecord* node = nullptr;
		const NodeRecord* parent = nullptr;
		const GeometryRecord* geometry = nullptr;
		const PropertyRecord* property = nullptr;
		const PropertyRecord* layer = nullptr;
		const AlphaRecord* alpha = nullptr;
		const NodeRecord* fadeNode = nullptr;
		const NodeRecord* layerFadeNode = nullptr;
		explicit operator bool() const { return node && geometry; }
		/** @brief Of the leaf's property or layer. */
		const NodeRecord* FadeNodeOf(const PropertyRecord* a_property) const { return a_property == property ? fadeNode : a_property == layer ? layerFadeNode :
		                                                                                                                                        nullptr; }
		std::uint8_t Type() const { return geometry ? geometry->type : 0; }
		bool Skinned() const { return geometry && geometry->skin; }
		/**
		 * @brief The property's kVertexColors alone does not say so: a plugin can set it with an unreported mesh swap, and a pipeline that loads
		 * colours is refused for a mesh without them.
		 */
		bool VertexColors() const
		{
			if (!geometry)
				return false;
			const auto& g = *geometry;
			constexpr std::uint32_t kColor = 1u << 5;  // VA_COLOR
			return VertexLayoutAttributes(g.mesh ? g.mesh->VertexDesc() : g.vertexDesc) & kColor;
		}
		bool AlphaBlending() const { return alpha && (alpha->flags & 1u); }
		bool AlphaTesting() const { return alpha && (alpha->flags & (1u << 9)); }
		/** @brief The flags and threshold in one word, 0 without an alpha property. */
		std::uint32_t AlphaState() const { return alpha ? (static_cast<std::uint32_t>(alpha->flags) << 8) | alpha->threshold : 0u; }
		static const PropertyRecord* Lighting(const PropertyRecord* a_property) { return a_property && a_property->lighting ? a_property : nullptr; }
		static const PropertyRecord* Port(const PropertyRecord* a_property) { return a_property && a_property->port ? a_property : nullptr; }
	};

	struct LiveLeaf
	{
		explicit LiveLeaf(const RE::BSGeometry& a_geometry);
		LiveLeaf(const LiveLeaf&) = delete;
		LiveLeaf& operator=(const LiveLeaf&) = delete;
		Records records;
		LeafView view;
	};

	/** @brief A hook's values after the write, applied to the mirror's record in push order. */
	struct Update
	{
		std::uint32_t fields = 0;
		// An update may name a geometry by its skin, which is all the dismember setter knows.
		std::variant<NodeRecord, PropertyRecord, AlphaRecord, GeometryRecord> record;
		// A property or alpha swap carries the whole leaf.
		std::shared_ptr<const Records> leaf;
		// Taken after the write and before the values were read, so a capture that started later has this update in it.
		std::uint64_t sequence = 0;
		bool hiddenEvent = false;  // a store to the hidden bit, by a hook or the sweep
		// With kChildren, the child an attach put into childSlot. Null when the record has the whole list.
		const void* child = nullptr;
		std::uint32_t childSlot = 0;
		// The key of a mesh another plugin released, with no fields or record (MeshReleaseWatch).
		const void* releasedMesh = nullptr;
	};

	/**
	 * @brief Orders captures and updates, since a loader thread's capture can take milliseconds while another writer pushes first. The mirror
	 * applies a capture and then the updates numbered after its start, and skips earlier ones.
	 */
	std::uint64_t NextSequence();

	/**
	 * @brief Open from before a hook takes its numbers until after it pushes its event, which keeps SequenceFloor at or below them. Nests on
	 * a thread. A body that reads engine memory goes through HoldSequence instead: a hold that a caught fault leaves open keeps the
	 * floor down for good.
	 */
	class SequenceHold
	{
	public:
		SequenceHold() noexcept;
		~SequenceHold();
		SequenceHold(const SequenceHold&) = delete;
		SequenceHold& operator=(const SequenceHold&) = delete;
	};

	/**
	 * @brief Any thread. Every capture or event numbered below it was pushed before this call, except a detach that waits for its attach
	 * (SceneTracker::PushDetached), which only takes out records older than its own number.
	 */
	std::uint64_t SequenceFloor();
	/** @brief For reports: the lowest number held open, 0 for none, and its thread. */
	struct OpenHold
	{
		std::uint64_t number = 0;
		std::uint32_t thread = 0;
	};
	OpenHold LowestHold();
	/** @brief Logs the outermost body that an exception ended, once its hold is closed. a_object may be null or freed. */
	void NoteAbandoned(const char* a_what, const RE::NiAVObject* a_object);
	/** @brief Closes the hold on every way out, a structured exception's too. The exception goes on. */
	template <class Body>
	void HoldSequence(const char* a_what, const RE::NiAVObject* a_object, Body&& a_body)
	{
		Util::WhileHeld([] { return SequenceHold(); }, [&](const SequenceHold&) { a_body(); }, [&] { NoteAbandoned(a_what, a_object); });
	}

	NodeRecord CaptureNode(const RE::NiAVObject& a_object);
	/** @brief A fade field needs a BSFadeNode. */
	NodeRecord CaptureNodeFields(const RE::NiAVObject& a_object, std::uint32_t a_fields);
	GeometryRecord CaptureGeometry(const RE::BSGeometry& a_geometry, bool a_copy = true);
	/**
	 * @brief Whether the diffuse is the transparent texture RaceMenu gives an unused overlay layer. Compares the texture set's path, since a
	 * loaded texture may have no name.
	 */
	bool ShowsEmptyOverlay(const RE::BSLightingShaderMaterialBase& a_material);
	/** @brief Whether its material has captures of its own: a Lighting property's, or a port's that is on. */
	bool CapturesMaterial(const RE::BSShaderProperty& a_property);
	PropertyRecord CaptureProperty(const RE::BSShaderProperty& a_property);
	/**
	 * @brief The caller keeps a_material alive (MaterialPort::TakeMaterial). Without a_readMaterial it is only a key, for a material no
	 * reference was taken on.
	 */
	PropertyRecord CaptureProperty(const RE::BSShaderProperty& a_property, const RE::BSShaderMaterial* a_material, bool a_readMaterial = true);
	/**
	 * @brief For a hook's push. Another thread may swap and free the property's material meanwhile, so the fields that come from it are read
	 * under a reference. An update without them takes no lock.
	 */
	Update CapturePropertyFields(const RE::BSShaderProperty& a_property, std::uint32_t a_fields);
	AlphaRecord CaptureAlpha(const RE::NiAlphaProperty& a_alpha);
	/**
	 * @brief The objects a capture's leaves share, each read, pinned and copied once. One thread, inside one SequenceHold: the materials'
	 * captures are pushed at its end.
	 */
	class SharedLeaves
	{
	public:
		SharedLeaves() = default;
		~SharedLeaves();
		SharedLeaves(const SharedLeaves&) = delete;
		SharedLeaves& operator=(const SharedLeaves&) = delete;
		bool First(const void* a_object) { return objects.Insert(a_object); }
		bool Holds(const void* a_material) const { return a_material && held.Contains(a_material); }
		/** @brief Takes over the caller's reference. */
		void Hold(RE::BSShaderMaterial* a_material);

	private:
		/** @brief Most captures have a leaf or two, so the first keys need no allocation and no hash. */
		class Keys
		{
		public:
			bool Contains(const void* a_key) const;
			bool Insert(const void* a_key);
			template <class Visit>
			void ForEach(Visit&& a_visit) const
			{
				if (hashed)
					std::ranges::for_each(*hashed, a_visit);
				else
					std::ranges::for_each(listed.begin(), listed.begin() + count, a_visit);
			}

		private:
			std::array<const void*, 16> listed;
			std::size_t count = 0;
			std::unique_ptr<ankerl::unordered_dense::set<const void*>> hashed;
		};
		Keys objects;
		Keys held;
	};
	/**
	 * @brief a_pins holds the properties. a_shared skips objects an earlier leaf took. Without a_copy the type's feature copies nothing,
	 * which for an object LOD shape is every vertex.
	 */
	void CaptureLeaf(const RE::BSGeometry& a_geometry, Records& a_out, std::vector<RE::NiPointer<RE::NiRefObject>>* a_pins = nullptr,
		SharedLeaves* a_shared = nullptr, bool a_copy = true);

	/** @brief Main::WorldRootNode, which lives from the engine's start to its end. Null before. Any thread. */
	const RE::NiAVObject* WorldRoot();
	/** @brief Under Main::WorldRootNode, or under a root in a portal graph's always-render list. */
	bool InWorld(const RE::NiAVObject* a_object);
	/** @brief The parentless roots InWorld also counts. Game thread. */
	void SetDrawnRoots(std::vector<const void*> a_roots);
	/**
	 * @brief An attach's capture. The ancestors are held but not recorded: the mirror has them, and CaptureChildEdit says where the subtree
	 * hangs. Null outside the world. a_loaded takes over the subtree's capture from its load when that holds (LoadedCapture::TakeOver).
	 */
	std::unique_ptr<Records> CaptureAttached(const RE::NiAVObject& a_root, bool a_loaded = false);
	/** @brief a_child in its slot of a_parent's list, and the fields that follow from the list. */
	Update CaptureChildEdit(const RE::NiNode& a_parent, const RE::NiAVObject& a_child, std::uint64_t a_sequence);

	/** @brief Pinning captures since the last call that met a freed material, whose vtable lies outside every module. */
	std::uint64_t TakeMaterialsFreed();
}
