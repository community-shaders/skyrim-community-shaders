#pragma once

#include "Features/DrawcallLimitFix/Core/Shading/LightingConstants.h"
#include "Simulation/Publication.h"

#include <ankerl/unordered_dense.h>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace RE
{
	class BSGeometry;
	class BSLight;
	class NiAVObject;
}

/**
* @brief The simulation publication's scene family (family C, snapsim-design.md section 2.4; snapscene.md): the placement rows'
* other half.
*
* A placement row has two halves. The actor and object families publish the transform half (world, previous world, bound). This
* family publishes the rest: the sun entry (the listed root's bound), the LOD fade node (its centre and LOD bits) and the forward
* sort key (the ordered or fading node's centre and the leaf's ordinal). Those depend on the roots' bounds, the fade nodes' state
* and the scene structure, which the lane's writers, the main thread's fade and cull steps and the join's structural edits change.
*
* - **The kept set.** FrameValues' sampling job hands the geometries it keeps (movers and the roots' dependents, with their listed
*   roots and whether they have a layer) to Keep whenever its plans change that set. The set holds engine references, which go
*   through the retire lane when the last step holding it lets go.
* - **The publish points.** The lane's seal (main thread, every writer of the step done and the main thread itself sealing): every
*   kept geometry's other half is read once, in parallel, into the step's table, so a step's other halves pair with the actor and
*   object families' sealed transform halves. The player's and projectiles' geometries, which the main thread writes between seals
*   when the lane is decoupled, are read again at every take, as the actor and object families take their main-thread records. So
*   are the geometries under a fade node whose fade or LOD level changed since the seal (DCLF's fade events: S8's steps, script
*   fades and fade resets).
* - **Read** (CS_SIM_SNAPSHOT=read with scene): FrameValues' sampling takes a kept geometry's other half from the job's step and its
*   roots' sun entries and fade nodes too. A geometry with no record (new since the seal, or another listed root) is read live and
*   counted. A new table makes the rows whose record changed due.
* - **Observe**: the sampling job reads live as before and compares with the job's step, counting by field and naming examples.
*   The lag since the seal (rows the next writers moved, fades the main thread stepped) is what read mode would draw a step late.
* - **Lights** (observe only): the shadow scene node's lights are recorded at the seal too, and Light Limit Fix's capture compares
*   the lights it takes with them.
*/
namespace DCLF::ScenePublish
{
	/** @brief The row's other half: sunEntry, lodFadeNode and forwardSort, in the row's order. */
	inline constexpr std::size_t kHalfFloats = 12;
	static_assert(offsetof(BindlessPlacement, forwardSort) + 16 == sizeof(BindlessPlacement) && offsetof(BindlessPlacement, sunEntry) + kHalfFloats * 4 == sizeof(BindlessPlacement));

	/** @brief One kept geometry's published other half. */
	struct OtherHalf
	{
		float half[kHalfFloats];  // as the row holds it from sunEntry on
		float layerFade[4];       // the layer property's fade node, for a geometry with a layer row (WriteLayer)
	};

	/** @brief A geometry FrameValues keeps: its listed root gives the sun entry. */
	struct Entry
	{
		RE::NiPointer<RE::BSGeometry> geometry;
		RE::NiPointer<RE::NiAVObject> listedRoot;
		bool layer = false;
	};

	/** @brief A kept geometry's key: the geometry and its listed root. A geometry can be kept twice, as a mover and as a root's dependent. */
	using EntryKey = std::pair<const void*, const void*>;
	struct EntryKeyHash
	{
		using is_avalanching = void;
		std::uint64_t operator()(const EntryKey& a_key) const noexcept
		{
			return ankerl::unordered_dense::hash<std::uint64_t>{}(reinterpret_cast<std::uintptr_t>(a_key.first) ^
																	(reinterpret_cast<std::uintptr_t>(a_key.second) * 0x9E3779B97F4A7C15ull));
		}
	};

	/** @brief FrameValues' kept geometries at one plan. Immutable once handed over. */
	struct Kept
	{
		std::vector<Entry> entries;
		ankerl::unordered_dense::map<EntryKey, std::uint32_t, EntryKeyHash> at;  // (geometry, listed root) -> its entry
		std::uint64_t version = 0;
		std::uint32_t duplicates = 0;  // a geometry kept twice under the same listed root: its first entry stands
		std::uint64_t buildNs = 0;     // the sampling job's time to make it
		Kept() = default;
		Kept(const Kept&) = delete;
		Kept& operator=(const Kept&) = delete;
		/** @brief The engine references go to the retire lane's engine side. */
		~Kept();
	};

	/** @brief A scene light's engine values at the seal: what Light Limit Fix and the light cull read of it. */
	struct LightRecord
	{
		float position[3];  // the NiLight's world translation
		float radius;       // NiLight radius.x
		float fade;         // NiLight fade
		float diffuse[3];   // NiLight diffuse
		float lodDimmer;    // BSLight
		bool hidden;        // the NiLight's kHidden
	};

	/** @brief The scene family's table in a step. */
	struct SceneTable
	{
		static constexpr auto kFamily = Simulation::Publication::Family::Scene;
		std::shared_ptr<const Kept> kept;
		std::shared_ptr<const std::vector<OtherHalf>> values;  // by entry of kept, as of the seal
		// The move keys of the records that changed since `after` (geometries and listed roots).
		std::shared_ptr<const std::vector<const void*>> changed;
		// Kept geometries the main thread writes between seals (the player's and projectiles'), by entry: read again at every take.
		std::shared_ptr<const std::vector<std::uint32_t>> mainEntries;
		using MainValues = ankerl::unordered_dense::map<std::uint32_t, OtherHalf>;  // by entry
		// The entries under each fade node, as of the seal: a fade node's fade or LOD change between seals reads them again at the take.
		using FadeEntries = ankerl::unordered_dense::map<const void*, std::vector<std::uint32_t>>;
		std::shared_ptr<const FadeEntries> fadeEntries;
		std::shared_ptr<const MainValues> mainValues;  // those that differ from the seal's, as of the last take
		// The shadow scene node's active and shadow lights as of the seal, by BSLight (a key).
		using Lights = ankerl::unordered_dense::map<const void*, LightRecord>;
		std::shared_ptr<const Lights> lights;
		std::uint64_t version = 0;  // one more for every table made
		std::uint64_t after = 0;    // the version this table was compared with

		/** @brief a_geometry's record when it was kept under a_listedRoot, or null. */
		const OtherHalf* Find(const void* a_geometry, const void* a_listedRoot) const;
	};

	/**
	* @brief What a kept geometry's other half needs from the structure above it: kept per entry across seals and read again only after a
	* structural edit at or above its reference (NoteStructure) or a change of its fade node. Only the seal's thread for the entry writes it.
	*/
	struct EntryStructure
	{
		static constexpr std::uint32_t kUnknown = 0xFFFFFFFFu;
		const void* fadeNode = nullptr;           // the property's fade node the walk was made for
		const void* ordered = nullptr;            // the nearest BSOrderedNode above the geometry
		const void* anchor = nullptr;             // the nearest node above with a reference (its structural edits make the walk stale)
		std::uint32_t orderedIndex = kUnknown;    // the geometry's ordinal under `ordered` (kNotFound when absent)
		std::uint32_t fadeIndex = kUnknown;       // its ordinal under the fade node, filled when first needed
		static constexpr std::uint32_t kNotFound = 0xFFFFFFFEu;
		bool fadeOnChain = false;                 // the fade node is above the geometry
		bool mainOwned = false;                   // its reference is the player or a projectile (written on the main thread)
		bool valid = false;
	};

	/**
	* @brief Reads a kept geometry's other half from the engine. FrameValues' (its row helpers). a_structure is the entry's walk: read again
	* when not valid or made for another fade node, else used as it is.
	*/
	using Sampler = void (*)(const Entry& a_entry, OtherHalf& a_out, EntryStructure& a_structure);
	/** @brief Set once, before the first seal. */
	void SetSampler(Sampler a_sampler);

	/** @brief At plugin load, after Simulation::Publication::Install: registers the family when it publishes. */
	void InstallScene();

	/** @brief The family publishes (observe or read with scene). Any thread. */
	bool Publishing() noexcept;

	/** @brief The sampling job: FrameValues' kept set changed. */
	void Keep(std::shared_ptr<const Kept> a_kept);

	/** @brief The step's table when the family reads, else null. */
	const SceneTable* Read(const Simulation::Publication::Step* a_step);
	/** @brief The step's table when the family observes, else null. */
	const SceneTable* Observed(const Simulation::Publication::Step* a_step);

	/** @brief Read mode: a row's other half came from a record (a_record) or was read live (no record). Any thread. */
	void NoteRead(bool a_record) noexcept;

	/** @brief Where an observed row was sampled. */
	enum class Site : std::uint8_t
	{
		Item,  // SampleListed: a mover, written or settling item
		Root   // SampleRoots: a root's dependent (sun entry and fade nodes only)
	};

	/**
	* @brief Observe mode, the sampling job: a row's live other half against its record in a_table. a_half is the row from sunEntry on
	* (for Site::Root only the sun entry and fade node are compared), a_layerFade the layer's fade node or null. a_mainOnly: the job is a
	* main-only pass's.
	*/
	void Observe(const SceneTable* a_table, Site a_site, const RE::BSGeometry& a_geometry, const void* a_listedRoot, const float* a_half,
		const float* a_layerFade, bool a_mainOnly);

	/**
	* @brief Observe mode, main thread: Light Limit Fix's capture took a_light (a BSLight with its NiLight) live. Compares it with the newest
	* step's light record, counting by field and by the light's owner (the player, another actor, another reference, none).
	*/
	void ObserveLight(const RE::BSLight& a_light);

	/**
	* @brief Read mode, main thread: a_light's values from the newest step's record, for Light Limit Fix's capture. False for a light the main
	* thread writes (the player's, a projectile's), which is read live, and for a light the step has no record of (added after the seal).
	*/
	bool ReadLight(const RE::BSLight& a_light, LightRecord& a_out);

	/**
	* @brief Any thread, after the write: a fade node's current fade, door state or LOD level changed (DCLF's fade events). The next take
	* reads the kept geometries under it again, so a fade the main thread steps between seals is not a step late.
	*/
	void NoteFade(const void* a_fadeNode);

	/**
	* @brief Any thread, at a structural edit (DCLF's attach and detach events): a_child was attached under or detached from a_parent. The
	* next seal walks again the entries whose reference is a_child or one of a_parent's references.
	*/
	void NoteStructure(const RE::NiAVObject* a_child, const RE::NiAVObject* a_parent);

	/** @brief Any thread: an in-world attach or detach while an update's copy group ran (the members' live structure reads could see it). */
	void NoteGroupEdit(bool a_mainThread) noexcept;

	/** @brief The [SimPub] scene part. */
	std::string Stats();
}
