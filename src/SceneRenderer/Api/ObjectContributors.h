#pragma once

// What a feature adds to the set of objects DCLF draws. No callback runs per object per frame.

#include "SceneRenderer/Api/ClassifyInputs.h"
#include "SceneRenderer/Api/EntryRanges.h"
#include "SceneRenderer/Api/RegistrationId.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <utility>

namespace RE
{
	class BSFadeNode;
	class BSGeometry;
	class BSShaderMaterial;
	class BSShaderProperty;
	class NiNode;
	class TESObjectREFR;
}

namespace SceneRenderer::Api
{
	class LightingJoinView;
	class MaterialPortCapture;
	class MaterialPortDerivation;
	class MaterialPortEvaluation;
	class MaterialPortShading;
	enum class EntryClass : std::uint8_t;
	enum class FrameValueItemClass : std::uint8_t;

	enum class ObjectExtras : std::uint8_t
	{
		None,
		LandBlend,
	};

	struct TechniqueContribution
	{
		std::uint32_t technique = ~0u;
		std::uint32_t objectFlags = 0;
		ObjectExtras extras = ObjectExtras::None;
	};

	using CategoryRootId = RegistrationId<struct CategoryRootTag>;

	/** @brief Bits of a mirrored node's kind, equal to the capture's. LeafAnim is a node SetupGeometry's tree animation reads. */
	inline constexpr std::uint32_t kMirroredKindNode = 1u << 1;
	inline constexpr std::uint32_t kMirroredKindTree = 1u << 8;
	inline constexpr std::uint32_t kMirroredKindCaptured = 1u << 9;
	inline constexpr std::uint32_t kMirroredKindLeafAnim = 1u << 10;

	/**
	 * @brief An engine geometry type whose objects the feature ports.
	 *
	 * - categoryRoot: the type's objects under this root never cast or occlude, whatever their property flags, such as DynDOLOD's tree LOD
	 *   shapes in object LOD blocks.
	 * - itemClass: the FrameValues class of its skinless objects that have a palette block.
	 * - moves: its objects change every frame without events, so they are placed every frame.
	 * - entry: the entry class its objects get under a parent of parentKind. holdsParent keeps that parent alive as the entry's source.
	 * - ranges, copy, paletteUnits: on the capturing thread, once per record capture. They give the index ranges to
	 *   draw, what the feature keeps of the renderer data (GeometryRecord::copy) and the palette units needed. A geometry that outgrows
	 *   its block asks for a new capture with Extensions::PushPaletteUnitsUpdate.
	 */
	struct GeometryTypeContribution
	{
		struct EntryRule
		{
			EntryClass entryClass{};
			std::uint32_t parentKind = 0;  // kMirroredKind* bits
			bool perFrame = false;
			bool holdsParent = false;
		};

		std::uint8_t geometryType = 0xFF;
		CategoryRootId categoryRoot;
		FrameValueItemClass itemClass{};
		bool moves = false;
		EntryRule entry;
		void (*ranges)(const void* a_geometry, std::vector<EntryRange>& a_out) = nullptr;
		std::shared_ptr<const GeometryCopy> (*copy)(const void* a_geometry) = nullptr;
		std::uint32_t (*paletteUnits)(const void* a_geometry) = nullptr;
	};

	class CategoryRootSink
	{
	public:
		/** @brief The engine must keep the root alive while it is listed, as it does a cell's category nodes. */
		virtual void Add(RE::NiNode* a_root) = 0;

	protected:
		~CategoryRootSink() = default;
	};

	/**
	 * @brief The engine roots a feature's objects live under, asked once per game update on the game thread. A root that moves or goes away must
	 * also leave the list.
	 *
	 * - root: one root, or null for none now. A geometry type can name it by the registration's id.
	 * - gather: any number of roots.
	 */
	struct CategoryRootsContribution
	{
		RE::NiNode* (*root)() = nullptr;
		void (*gather)(CategoryRootSink& a_sink) = nullptr;
	};

	class UnheldRootSink
	{
	public:
		/** @brief The root must stay alive until leave is called. */
		virtual void Add(RE::NiNode* a_root) = 0;

	protected:
		~UnheldRootSink() = default;
	};

	/**
	 * @brief Parentless roots owned by an engine array, such as the particle manager's master particle systems. The engine frees them on a
	 * low reference count, so DCLF never holds one, and every removal must arrive as an event. One contribution only.
	 *
	 * - owner: the node whose child edits add or remove roots.
	 * - enter, leave: bracket gather and the mirror pushes, so no removal lands between listing a root and capturing it.
	 */
	struct UnheldRootsContribution
	{
		RE::NiNode* (*owner)() = nullptr;
		void (*enter)() = nullptr;
		void (*leave)() = nullptr;
		void (*gather)(UnheldRootSink& a_sink) = nullptr;
	};

	// A geometry class that draws a parentless node of its own: a mesh particle system's node of meshes. The node joins, leaves and hides with
	// the geometry, which must keep the same node while it is in the world. Features/Particles defines both and reports the node's moves.

	/** @brief The class, as records and GetRTTI have it. */
	const void* GeometryRootClass();
	/** @brief The node a_geometry, which must be of that class, draws. May be null. */
	RE::NiNode* GeometryRootOf(const RE::BSGeometry& a_geometry);

	/**
	 * @brief An engine geometry that no Lighting or Effect entry draws. propertyRtti is null without a property. rootName is its category
	 * root's name, or that of the world scene node's child it is under, and never null.
	 */
	struct GeometryClaimFacts
	{
		const void* propertyRtti = nullptr;
		std::uint8_t geometryType = 0;
		const char* rootName = "";
	};

	/**
	 * @brief A draw family's claim on geometry it draws outside the entries, such as the sky's. claims may run on any thread and must
	 * not read the engine.
	 */
	struct GeometryClaimContribution
	{
		std::string_view family;
		bool (*claims)(const GeometryClaimFacts& a_facts) = nullptr;
	};

	/** @brief Tracked entries whose records wait on the coordinator component that follows the class. */
	enum class EntryClass : std::uint8_t
	{
		None,
		// An NPC's face shape or one under any other node. Its positions come from its dynamic data, not its buffers.
		DynamicShape,
		// An actor's, with its carried items (Extensions::ActorOwned). An entry can be both this and DynamicShape.
		ActorOwned,
		Count,
	};

	/** @brief Size of the feature block in the shading row and object record, as in DCLFObjects.hlsli. */
	inline constexpr std::uint32_t kShadingBlockWords = 8;

	// The per-object values that BSLightingShader::SetupGeometry derives for a tree: its parameters and wind timers. Features/TreeWind defines
	// both.

	/** @brief Whether an object with these property flags has them. */
	bool DerivesShading(std::uint64_t a_propertyFlags);
	/**
	 * @brief Writes them to the zero-filled block, once per sampled property. a_fadeNode is the property's while it is alive
	 * (Lifetime::FadeNodeOf), a copy of it, or null.
	 */
	void DeriveShading(const RE::BSFadeNode* a_fadeNode, std::span<float, kShadingBlockWords> a_block);

	struct FrameGlobalsSlot
	{
		std::uint32_t first = ~0u;
		explicit operator bool() const { return first != ~0u; }
	};

	/** @brief Engine globals the derivations read, captured once per game half so workers never read the engine. a_out is zeroed. */
	struct FrameGlobalsContribution
	{
		std::string_view name;
		std::uint32_t floats = 0;
		void (*capture)(float* a_out) = nullptr;
	};

	/**
	 * @brief A port's constants for one stage, indexed as the engine shader's Setup functions write them.
	 * Each variable is 4 floats except the `sized` ones. `scratch` variables are never read and share one region.
	 * `names` and `places` are the shader's: each variable's name and its first float in its block, by the shader's packoffset. 0 also means
	 * undeclared, except for a group's `first`. A shader that declares no constant blocks has neither.
	 */
	struct MaterialStageSpace
	{
		std::uint32_t variables = 0;
		std::span<const std::pair<std::uint32_t, std::uint32_t>> sized;
		std::span<const std::uint32_t> scratch;
		std::uint64_t groups[3]{};
		std::uint32_t first[3]{};
		std::span<const std::string_view> names;
		std::span<const std::uint8_t> places;
	};

	struct MaterialPortRules
	{
		std::uint32_t passEnumBase = 0;      // Engine pass enum minus the pass descriptor. Gives the order key.
		std::uint32_t deferredPixelBit = 0;  // G-buffer bit in the pixel descriptor, dropped for a forward decal
		std::uint32_t projectedPassBit = 0;  // ProjectedUV bit in the pass descriptor, or 0
		// The pixel slot a ProjectedUV pass reads the projected noise at, when that is the only projected texture it reads.
		std::uint32_t projectedNoiseSlot = ~0u;
		std::uint32_t frameVSVariable = ~0u;  // VS variable a record takes from the frame
		std::uint32_t cubeSlots = 0;          // the pixel texture slots the shader declares as cubes, a bit each
		// Offset of the material's alpha, a float that blends the object below 1. A writer that takes it across 1 reports the material.
		std::uint32_t materialAlpha = ~0u;
		bool techniqueRows = true;          // false: keys read technique row 0
		bool rawPermutation = false;        // permutation is the raw VS and PS bits with no feature bits
		bool emissiveAlwaysListed = false;  // emissive colour is listed whatever the property flags
		bool particleGeometry = false;      // particle geometry leaves with this property belong to this port
		// The port's "material" is the property itself: Core keys and holds the property (materialVtable is the property's vtable), takes no
		// material database lock and lets go of it through Snapshot::Retire.
		bool propertySnapshot = false;
	};

	/** @brief The places a material's frame row has after its texture transform. Grow DCLFMaterialFrameRow (Common/DCLFObjects.hlsli) with it. */
	inline constexpr std::size_t kMaxMaterialFrameVariables = 3;

	/** @brief The float at `source`, times the float at `scale` unless it is kNoScale. */
	struct MaterialFrameComponent
	{
		static constexpr std::uint16_t kNoScale = 0xFFFF;
		std::uint16_t source = 0;
		std::uint16_t scale = kNoScale;
	};

	/**
	 * @brief A record variable read from the live material each frame, like TexcoordOffset. Writes that touch only bytes [first, end)
	 * need no record rewrite. `alternate` applies under a pass descriptor with any of alternateBits. A workingColour variable's rgb is
	 * converted by Linear Lighting to its working space, except under a pass descriptor with any of workingColourExceptBits.
	 * The components of one that `wraps` repeat every whole unit, so a scroll's loop back is no jump.
	 */
	struct MaterialFrameVariable
	{
		bool pixel = false;
		std::uint32_t variable = 0;
		std::uint16_t first = 0, end = 0;
		std::array<MaterialFrameComponent, 4> components{};
		std::uint32_t alternateBits = 0;
		std::array<MaterialFrameComponent, 4> alternate{};
		bool workingColour = false;
		std::uint32_t workingColourExceptBits = 0;
		bool wraps = false;

		/**
		 * @brief The value under a pass descriptor. a_read returns the material's float at an offset, and a_toWorking converts an rgb in
		 * place, or leaves it as it is while Linear Lighting is off.
		 */
		template <class Read, class ToWorking>
		std::array<float, 4> Value(std::uint32_t a_passDescriptor, const Read& a_read, const ToWorking& a_toWorking) const
		{
			const auto& from = (a_passDescriptor & alternateBits) ? alternate : components;
			std::array<float, 4> value;
			for (std::size_t c = 0; c < value.size(); ++c)
				value[c] = a_read(from[c].source);
			// Linear Lighting converts the colour before the scale, as its upload hook does.
			if (workingColour && !(a_passDescriptor & workingColourExceptBits))
				a_toWorking(value.data());
			for (std::size_t c = 0; c < value.size(); ++c)
				if (from[c].scale != MaterialFrameComponent::kNoScale)
					value[c] *= a_read(from[c].scale);
			return value;
		}
	};

	/**
	 * @brief Ports an engine shader other than Lighting.
	 *
	 * - kind: MaterialRecord::kind of its materials, below Extensions::kMaterialKinds. No two ports share one, and 0 is Lighting.
	 * - textureFields: offsets of the NiSourceTexture fields in the material.
	 * - vs, ps: at most 64 variables per stage, and 228 floats besides the scratch ones.
	 * - frameVariables: at most kMaxMaterialFrameVariables, in static storage.
	 * - capture: runs on the capturing thread, while something holds the property.
	 * - derive, evaluate, shading: pure. evaluate returns false for a material the port does not cover.
	 * - emissiveOf: the colour the emissive points at after SetExternalEmittance. Any thread. Null if it is never re-pointed.
	 * - colourOf: a colour of the material that a feature follows per property (LightingShadingInputs::portColour). Runs in the write
	 *   hooks, and the port calls NotePropertyShading when a writer moves it. Read a_material, which is held, not the property's pointer.
	 */
	struct MaterialPortContribution
	{
		std::uint8_t kind = 0;
		std::string_view name;
		std::uint8_t shaderType = 0xFF;
		const void* (*propertyRtti)() = nullptr;
		const void* (*materialVtable)() = nullptr;
		std::uint32_t materialBytes = 0;
		std::span<const std::uint16_t> textureFields;
		MaterialStageSpace vs, ps;
		MaterialPortRules rules;
		std::span<const MaterialFrameVariable> frameVariables;
		void (*capture)(const MaterialPortCapture& a_capture) = nullptr;
		void (*derive)(MaterialPortDerivation& a_derivation) = nullptr;
		bool (*evaluate)(MaterialPortEvaluation& a_evaluation) = nullptr;
		void (*shading)(MaterialPortShading& a_shading) = nullptr;
		const void* (*emissiveOf)(const RE::BSShaderProperty& a_property) = nullptr;
		void (*colourOf)(const RE::BSShaderProperty& a_property, const RE::BSShaderMaterial& a_material, float (&a_colour)[4]) = nullptr;
	};

	struct ReferenceFactId
	{
		std::uint32_t index = ~0u;
		std::uint32_t width = 1;
		explicit operator bool() const { return index != ~0u; }
	};

	using GeometryExtraId = RegistrationId<struct GeometryExtraTag>;

	/**
	 * @brief A per-reference engine fact a join rule reads, captured with the node's record: a bit (sample) or a
	 * small value of width bits. `none` and `noneValue` are for a node without a reference.
	 */
	struct ReferenceFact
	{
		std::string_view name;
		bool none = true;
		bool (*sample)(const RE::TESObjectREFR& a_reference) = nullptr;
		std::uint32_t width = 1;
		std::uint32_t noneValue = 0;
		std::uint32_t (*value)(const RE::TESObjectREFR& a_reference) = nullptr;
	};

	/**
	 * @brief Per-property bits captured with a Lighting property's record. a_material is the property's, held, or null. Never read
	 * a_property.material, which another thread may swap and free.
	 */
	struct PropertyBits
	{
		std::string_view name;
		std::uint16_t bits = 0;
		std::uint16_t (*capture)(const RE::BSShaderProperty& a_property, const RE::BSShaderMaterial* a_material) = nullptr;
		bool ports = false;  // also for the properties a material port draws, such as the Effect shader's
	};

	// What one integration's Lighting hook decides per object. Integrations/SubsurfaceScattering defines both.

	/** @brief Per join. The object flags its hook sets. */
	std::uint32_t LightingObjectFlagsOf(const LightingJoinView& a_view);
	/** @brief The record flags that go with a_objectFlags. */
	std::uint32_t LightingRecordFlagsOf(std::uint32_t a_objectFlags);

	/**
	 * @brief A bit of SceneTables::featureBits, the second per-object word, set by a Lighting join rule. applies runs per join.
	 *
	 * - excludesSunCasters: a sun view whose frame turns the bit on (BuildDrawsLatch::viewExcludedFeatureBits) drops the object.
	 * - emissiveScale: what the emissive colour of the bit's objects is multiplied by. Read once a scene walk.
	 * - recordFlag: the DCLFRecordFlags bit the shaders read it by, or 0. It may share a refraction variant's bit
	 *   (LightingConstants.h, kRecordRefraction*), since a refraction draw's record never carries it.
	 */
	struct FeatureObjectBit
	{
		std::uint32_t bit = 0;
		bool (*applies)(const LightingJoinView& a_view) = nullptr;
		bool excludesSunCasters = false;
		float (*emissiveScale)(bool a_interior) = nullptr;
		std::uint32_t recordFlag = 0;
		bool ports = false;  // also asked of objects a material port draws, whose view holds only the property bits with ports
	};

	// The spare bits of a Lighting key. Integrations/ExtendedTranslucency defines both.

	/** @brief Per join. At most Extensions::kLightingKeySpareBits bits. */
	std::uint32_t LightingKeyBitsOf(const LightingJoinView& a_view);
	/** @brief Per new pipeline key. The bits of the permutation's extraFeatureDescriptor for a_keyBits. */
	std::uint32_t LightingKeyPermutation(std::uint32_t a_keyBits);

	/** @brief Per join. The unused w of a ProjectedUV object's colour row (ProjectedUVParams2). Pure. Integrations/TruePBR defines it. */
	float ProjectedValueOf(const LightingJoinView& a_view);

	/**
	 * @brief What TruePBR's Lighting hooks change in the pass descriptor.
	 *
	 * - pixelKeep: pixel split bits to keep.
	 * - pixelMoveFrom, pixelMoveTo: replaces one bit in the pixel descriptor, for a flag whose pixel bit means something else in a pass.
	 * - rawWhen, rawSet, rawFlip: a raw technique with any rawWhen bit gains rawSet, then flips rawFlip.
	 */
	struct LightingPassRules
	{
		std::uint32_t pixelKeep = 0;
		std::uint32_t pixelMoveFrom = 0, pixelMoveTo = 0;
		std::uint32_t rawWhen = 0, rawSet = 0, rawFlip = 0;
	};

	// Integrations/TruePBR defines both.

	const LightingPassRules& LightingPassRule();
	/** @brief Per derive. Pure. The pass descriptor as TruePBR's GetRenderPasses hook would leave it. */
	std::uint32_t DeriveLightingPass(std::uint32_t a_pass, const LightingJoinView& a_view);
}
