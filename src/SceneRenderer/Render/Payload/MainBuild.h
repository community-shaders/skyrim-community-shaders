#pragma once

#include "SceneRenderer/Extensions/ProgramFamilies.h"
#include "SceneRenderer/Extensions/SceneResources.h"
#include "SceneRenderer/Extensions/Views.h"
#include "SceneRenderer/Handoff/ShadowViews.h"
#include "SceneRenderer/Render/Payload/Geometry.h"
#include "SceneRenderer/Render/Payload/MainPayload.h"
#include "SceneRenderer/Render/Resources/GpuLayouts.h"
#include "SceneRenderer/Shading/LightingConstants.h"
#include "Snapshot/Holders.h"

// The main build's types and the scene list. The builds run on DCLF's pool, one at a time.

namespace SceneRenderer::Draws
{
	constexpr std::uint32_t kNoRegion = ~0u;
	// A drawable decal's sequence is its group's slot, not a draw.
	constexpr std::uint16_t kRegionDecal = 0x8000;
	static_assert(kRangeChainCount < kRegionDecal);
	constexpr std::uint16_t RegionDraws(std::uint16_t a_draws) { return a_draws & 0x7FFF; }

	// The scene list has one entry per object: the main build writes its main part, the shadow build its shadow words. A main view bit
	// missing here is dropped when an entry's parts merge, and BuildDraws then skips that view's input entirely.
	constexpr std::uint32_t kMainCoreSideBits = kViewMainCull | kViewMain | kViewDecal | kViewForward | kViewRefraction | kViewWater;
	inline std::uint32_t MainSideBits() { return kMainCoreSideBits | Extensions::Views().viewBits; }
	constexpr std::uint8_t kSideMain = 1;
	constexpr std::uint8_t kSideShadow = 2;
	/** @brief Keeps the entry's shadow words. */
	inline void SetMainPart(DrawInput& a_entry, const DrawInput& a_main)
	{
		const DrawViewWords view = a_entry.view;
		const std::uint32_t shadowRow = a_entry.shadowRow, sunCasterExclusion = a_entry.sunCasterExclusion;
		const std::uint32_t mainSide = MainSideBits();
		a_entry = a_main;
		a_entry.view = view;
		a_entry.view.mask = (a_main.view.mask & mainSide) | (view.mask & ~mainSide);
		a_entry.shadowRow = shadowRow;
		a_entry.sunCasterExclusion = sunCasterExclusion;
	}
	/** @brief The object's fields stay. */
	inline void ClearMainPart(DrawInput& a_entry)
	{
		a_entry.pipelineIndex = a_entry.recordIndex = a_entry.decalOrdinal = 0;
		a_entry.fadeDistance = 0.0f;
		a_entry.flags &= ~kInputDrawable;
		a_entry.view.mask &= ~MainSideBits();
	}
	/** @brief Keeps the entry's main part. Without one, the object fields come from a_shadow too. */
	inline void SetShadowPart(DrawInput& a_entry, const DrawInput& a_shadow, bool a_mainHeld)
	{
		if (!a_mainHeld) {
			a_entry = a_shadow;
			ClearMainPart(a_entry);
			a_entry.view.mask = a_shadow.view.mask & ~MainSideBits();
			return;
		}
		const std::uint32_t mask = a_entry.view.mask;
		const std::uint32_t mainSide = MainSideBits();
		a_entry.view = a_shadow.view;
		a_entry.view.mask = (mask & mainSide) | (a_shadow.view.mask & ~mainSide);
		a_entry.shadowRow = a_shadow.shadowRow;
		a_entry.sunCasterExclusion = a_shadow.sunCasterExclusion;
	}
	inline void ClearShadowPart(DrawInput& a_entry)
	{
		a_entry.view.shadowKey = a_entry.view.occlusionKey[0] = a_entry.view.occlusionKey[1] = ~0u;
		a_entry.shadowRow = a_entry.sunCasterExclusion = 0;
		a_entry.view.mask &= MainSideBits();
	}

	/** @brief Draw inputs kept densely, by object slot. Removing an entry moves the last one into its place. */
	struct KeptRegion
	{
		KeptArray<DrawInput> inputs;
		std::vector<std::uint32_t> indexOf;  // per object slot: its entry, or kNoRegion

		std::uint32_t EntryOf(std::size_t a_object) const { return a_object < indexOf.size() ? indexOf[a_object] : kNoRegion; }
		bool Holds(std::size_t a_object) const { return EntryOf(a_object) != kNoRegion; }
		void Cover(std::size_t a_objects)
		{
			if (indexOf.size() < a_objects)
				indexOf.resize(a_objects, kNoRegion);
		}
		/** @brief Adds a marked entry for a_object at the end and returns its index. */
		std::uint32_t Add(std::uint32_t a_object, const DrawInput& a_input = {})
		{
			Cover(std::size_t(a_object) + 1);
			auto& list = inputs.Mutable();
			const auto i = static_cast<std::uint32_t>(list.size());
			list.push_back(a_input);
			indexOf[a_object] = i;
			inputs.Mark(i);
			return i;
		}
		/** @brief The removed entry's index and that of the last one, which moved there. kNoRegion when a_object had none. */
		struct Removal
		{
			std::uint32_t at = kNoRegion, from = kNoRegion;
		};
		Removal Remove(std::uint32_t a_object)
		{
			const std::uint32_t i = EntryOf(a_object);
			if (i == kNoRegion)
				return {};
			auto& list = inputs.Mutable();
			const auto tail = static_cast<std::uint32_t>(list.size() - 1);
			if (i != tail) {
				list[i] = list[tail];
				indexOf[list[i].objectIndex] = i;
				inputs.Mark(i);
			}
			list.pop_back();
			indexOf[a_object] = kNoRegion;
			return { i, tail };
		}
	};

	/** @brief The scene's resident draws for both segments, written from the tables' change feed. Payloads share the inputs copy-on-write. */
	struct ResidentRegion : KeptRegion
	{
		LogCursor cursor;  // the change log, and the tables generation it was read from
		// Per entry, its sequences: 0 when it cannot draw this frame, kRegionDecal for a drawable decal.
		std::vector<std::uint16_t> drawsOf;
		std::vector<std::uint32_t> setIndexOf;  // per pipeline slot: the place in the pipeline set its entries name, or Lookups::kNone
		std::size_t draws = 0;
		std::size_t decals = 0;      // drawable decal entries
		std::size_t undrawable = 0;  // entries with no draw this frame
		// Stream indices are relative to the geometry slot count. When it or the stream buffer changes, every stream object is redone.
		std::size_t streamBase = ~std::size_t(0);
		SceneFit fit;                                          // what the scene's buffers held at its last build. Growth reads every slot again
		std::array<std::uint32_t, kDecalGroups> decalCount{};  // what it was built for

		// Which builds' parts each entry holds. An entry stays while either holds it.
		std::vector<std::uint8_t> sideOf;
		std::uint64_t resets = 0;  // the shadow build writes its parts again after a Reset
		bool begun = false;        // Begin ran for this publication. The builds ahead clear it
		bool MainHolds(std::size_t a_object) const
		{
			const std::uint32_t i = EntryOf(a_object);
			return i != kNoRegion && (sideOf[i] & kSideMain);
		}
		/** @brief Begins this publication's journal build, from whichever build writes first. */
		void Begin(std::uint64_t a_oldestContentEpoch)
		{
			if (!begun)
				inputs.BeginBuild(a_oldestContentEpoch);
			begun = true;
		}
		std::uint32_t AddEntry(std::uint32_t a_object, const DrawInput& a_input, std::uint8_t a_side)
		{
			const std::uint32_t i = Add(a_object, a_input);
			drawsOf.push_back(0);
			sideOf.push_back(a_side);
			return i;
		}
		void RemoveEntry(std::uint32_t a_object)
		{
			const auto removal = Remove(a_object);
			if (removal.at == kNoRegion)
				return;
			drawsOf[removal.at] = drawsOf[removal.from];
			sideOf[removal.at] = sideOf[removal.from];
			drawsOf.pop_back();
			sideOf.pop_back();
		}
		/** @brief Empties the region so every slot is read again. The inputs' journal keeps counting. */
		void Reset()
		{
			auto kept = std::move(inputs);
			const std::uint64_t resetsBefore = resets;
			const bool begunBefore = begun;
			*this = ResidentRegion{};
			inputs = std::move(kept);
			inputs.Clear();
			resets = resetsBefore + 1;
			begun = begunBefore;
		}
	};

	/**
	 * @brief Builds the main payload, whose one list both segments draw, so a member draws in both or neither. The scene coordinator decides what
	 * can draw, so a member's pipeline, material and textures are there. The commit patches the frame's own textures. Call Run, then Finish,
	 * which alone reads the stream views, so they can be made while Run runs.
	 */
	class MainBuild final
	{
	public:
		MainBuild(const MainInputs& a_in, const SceneTables& a_tables, const Lookups& a_lookups, MainPayload& a_out, MainRows& a_rows, ResidentRegion& a_region) :
			in(a_in), tables(a_tables), lookups(a_lookups), out(a_out), rows(a_rows), region(a_region)
		{}
		MainBuild(const MainBuild&) = delete;
		MainBuild& operator=(const MainBuild&) = delete;

		/** @brief Everything except the part that reads the stream views. */
		void Run();
		/** @brief The stream views' part. */
		void Finish(std::shared_ptr<const StreamViews> a_streams);

	private:
		const MainInputs& in;
		const SceneTables& tables;
		const std::span<const std::uint32_t> objectRoots = ObjectRootsOf(tables);
		const Lookups& lookups;
		MainPayload& out;
		MainRows& rows;
		ResidentRegion& region;
		const std::uint8_t rootPhases = Extensions::Views().rootPhases;

		decltype(MainPayload::decalCount)& decalCount = out.decalCount;

		std::vector<std::uint32_t> setIndexOf;  // per pipeline slot, its place in the pipeline set, or Lookups::kNone while it cannot draw

		void BeginRows();
		void PackPipelines();
		void WritePipelineRow(std::uint32_t p);
		/** @brief Bit 15 is ProjectedUV on a Lighting key but Membrane on an effect key, so the family names it. */
		static bool Projected(const Extensions::ProgramFamilyRules& a_family, std::uint32_t a_pass) { return (a_pass & a_family.projectedPassBit) != 0; }
		/** @brief The rows of the materials whose record or textures moved. */
		void UpdateMaterialRows();
		struct MaterialWrite
		{
			bool changed = false;     // its kept state
			std::uint64_t parts = 0;  // of its row, whose bytes moved
		};
		/** @brief Any thread. */
		MaterialWrite WriteMaterialRow(std::uint32_t m);
		void PackMaterialBlocks(std::uint32_t m, MaterialRow& a_row) const;
		void PackMaterialTextures(std::uint32_t m, MaterialRowHeader& a_header) const;
		void PackMaterialSamplers(std::uint32_t m, MaterialRowHeader& a_header) const;

		void BuildResidentRegion();
		// A CategoryRoot view's members are drawn through the view's phase alone.
		bool InSet(std::uint32_t o) const
		{
			return o < tables.objects.size() && ((tables.objects[o].flags & kObjectMember) || (o < tables.setPhases.size() && (tables.setPhases[o] & rootPhases)));
		}
		static bool Bound(const ObjectRecord& a_object) { return !(a_object.flags & (kObjectNoBindings | kObjectShadowOnly)); }
		bool RegionEligible(std::uint32_t o) const;
		/** @brief Whether a bound object's vertices are there to read. */
		bool Readable(std::uint32_t o) const;
		std::uint16_t RegionEntry(std::uint32_t o, DrawInput& a_input) const;
		/** @brief Fills the region after its Reset, on the pool. */
		void ResyncRegion();
		void RegionSetDraws(std::uint32_t i, std::uint16_t a_draws);
		void RegionRemove(std::uint32_t o);
		/** @brief A decal's zero-count input, which names no row past the scene's buffers. */
		DrawInput DecalBlank(std::uint32_t o) const;
		void RegionUpsert(std::uint32_t o);
		/** @brief Writes the main part of entry i, which is object o's. */
		void RegionWrite(std::uint32_t i, std::uint32_t o);
		/** @brief The entries the change log named, or every slot on a resync. */
		void UpdateRegionEntries();
		/** @brief The entries whose pipeline entered, left or moved in the pipeline set. */
		void FollowPipelineSet();
		void PublishRegion();
	};

	// The spot lights' mode 0xD clips casters in front of the near plane. The sun's and the focus shadows' 0xE clamps them.
	constexpr std::uint32_t kPlainShadowMode = 0xD - kFirstShadowMode;
	constexpr std::uint32_t kSunShadowMode = 0xE - kFirstShadowMode;
	constexpr std::uint32_t kParabolicShadowMode = 0xF - kFirstShadowMode;
}
