// The shadow list, material rows and frame record, mostly kept across builds in ShadowKept. Runs on DCLF's pool.

#include "RenderGraph/Fatal.h"
#include "SceneRenderer/Extensions/ObjectContributors.h"
#include "SceneRenderer/Gpu/TexcoordWrites.h"
#include "SceneRenderer/Observe/DrawEvents.h"
#include "SceneRenderer/Render/Dropped.h"
#include "SceneRenderer/Render/Internal.h"
#include "Snapshot/EngineReads.h"
#include "Utils/Zones.h"

namespace SceneRenderer::Draws
{
	namespace
	{
		/** @brief The mode's views draw only the objects in DCLF's set. */
		bool SetCaster(const SceneTables& a_tables, std::uint32_t a_object, std::uint32_t a_mode)
		{
			return a_object < a_tables.setPhases.size() && (a_tables.setPhases[a_object] & Extensions::ShadowViewsSet().phaseOfMode[a_mode]) != 0;
		}

		/** @brief ~0u if there is none yet. */
		std::uint32_t KeySlotOf(const SceneTables& a_tables, const Lookups& a_lookups, std::uint32_t a_object, std::uint32_t a_technique)
		{
			if (!a_technique)
				return ~0u;
			const auto& object = a_tables.objects[a_object];
			const ShadowPipelineKey key{ a_technique, (object.flags & kObjectTwoSided) ? kRasterTwoSided : 0u,
				VertexLayoutOf(a_tables.geometries[object.geometryIndex].vertexDesc) };
			const auto it = a_lookups.shadowSlots.find(key);
			return it == a_lookups.shadowSlots.end() ? ~0u : it->second;
		}

		/** @brief See DrawInput::sunCasterExclusion. */
		std::uint32_t SunCasterExclusionOf(const SceneTables& a_tables, std::uint32_t a_object)
		{
			return a_object < a_tables.featureBits.size() ? a_tables.featureBits[a_object] & Extensions::SunCasterExclusionBits() : 0u;
		}

		/** @brief a_modes has bit m per mode. */
		DrawInput ShadowEntry(const SceneTables& a_tables, const Lookups& a_lookups, std::uint32_t a_object, std::uint32_t a_record, std::uint8_t a_modes,
			std::uint32_t a_stream)
		{
			const auto& object = a_tables.objects[a_object];
			// It must fit the material field of the input's rows word (BuildDrawsCS.hlsl).
			if (a_record > kRowMaterialMask)
				::RenderGraph::Fatal("Drawcall Limit Fix", fmt::format("shadow material row {} past an input's row fields", a_record));
			std::uint32_t mask = 0;
			bool caster = false;
			for (std::uint32_t m = 0; m < kShadowModeCount; ++m)
				if ((a_modes >> m) & 1) {
					mask |= ModeViewBits(m);
					caster |= !IsOcclusionMode(m);
				}
			const std::uint32_t casterKey = caster ? KeySlotOf(a_tables, a_lookups, a_object, BaseTechnique(a_tables, kSunShadowMode, a_object)) : ~0u;
			std::uint32_t occlusionKey[kOcclusionViews];
			for (std::uint32_t v = 0; v < kOcclusionViews; ++v)
				occlusionKey[v] = ((a_modes >> OcclusionModeOf(v)) & 1) ? KeySlotOf(a_tables, a_lookups, a_object, BaseTechnique(a_tables, OcclusionModeOf(v), a_object)) : ~0u;
			// The focus-only marker shares a bit with kObjectDecal. Views use it to skip the object outside focus shadows.
			const std::uint32_t kept = ObjectFocusOnly(object.flags) ? kObjectFocusOnly : 0u;
			return { casterKey == ~0u ? 0u : casterKey, a_record, object.geometryIndex, (object.flags & ~(kObjectDecal | kObjectForward)) | kept | kInputDrawable,
				{ mask, casterKey, { occlusionKey[0], occlusionKey[1] } }, a_object, 0, DrawnRangesOf(a_tables, a_object), a_stream, FadeRootOf(a_tables, a_object),
				a_record, SunCasterExclusionOf(a_tables, a_object) };
		}

		/** @brief A cleared entry leaves the list at its next pass. */
		void SetMark(std::vector<std::uint32_t>& a_list, std::vector<std::uint8_t>& a_mark, std::uint32_t o, bool a_on)
		{
			if (a_mark.size() <= o)
				a_mark.resize(std::size_t(o) + 1, 0);
			if (a_on && !a_mark[o]) {
				a_mark[o] = 1;
				a_list.push_back(o);
			} else if (!a_on && a_mark[o]) {
				a_mark[o] = 0;
			}
		}

		/** @brief Clears an entry's shadow part, or removes the entry when the main build has no part in it. */
		void DropShadowSide(ResidentRegion& r, std::uint32_t i)
		{
			if (r.sideOf[i] & kSideMain) {
				DrawInput entry = r.inputs.Get()[i];
				ClearShadowPart(entry);
				r.sideOf[i] = kSideMain;
				r.inputs.Set(i, entry);
			} else {
				r.RemoveEntry(r.inputs.Get()[i].objectIndex);
			}
		}

		struct KeptShadowBuild
		{
			const ShadowInputs& in;
			const SceneTables& tables;
			const Lookups& lookups;
			ShadowPayload& out;
			ShadowKept& k;
			ResidentRegion* scene;  // null in the shared half
			std::uint32_t objects;
			std::uint32_t transformBuffer = 0;
			// Rewritten after the modes update.
			std::vector<std::uint32_t> touched;

			void WriteRow(std::uint32_t a_slot, const ShadowMaterialRow& a_row)
			{
				if (a_slot >= k.rows.Size()) {
					auto& rows = k.rows.Mutable();
					rows.resize(std::size_t(a_slot) + 1);
					rows[a_slot] = a_row;
					k.rows.Mark(a_slot);
				} else {
					(void)k.rows.Set(a_slot, a_row);
				}
			}
			/** @brief False when the row must be written again at the next build. */
			bool MaterialRow(std::uint32_t a_slot)
			{
				using Texcoords = TexcoordRecords;
				auto* diffuse = k.slotDiffuse[a_slot].get();
				const auto textureIt = diffuse ? lookups.shadowTextures.find(diffuse) : lookups.shadowTextures.end();
				ShadowMaterialRow row;
				// A material not captured yet has no texcoord records.
				const auto read = textureIt != lookups.shadowTextures.end() && textureIt->second != Lookups::kNone ?
				                      TexcoordWrites::Records().Follow(Texcoords::Follower::ShadowRows, k.slotMaterial[a_slot], transformBuffer, in.textureFlips, row.texcoord) :
				                      Texcoords::Read::NotHeld;
				const bool ready = read != Texcoords::Read::NotHeld;
				// A shared slot keeps drawing its written row until its changed diffuse resolves, as its owner holds the old texture. With one user
				// the slot was released, so its row waits.
				k.slotReady[a_slot] = ready || k.slotOwner[a_slot] ? 1 : 0;
				if (!ready)
					return false;
				row.diffuse = textureIt->second;
				WriteRow(a_slot, row);
				const auto owner = lookups.shadowTextureOwners.find(diffuse);
				std::shared_ptr<const void> held = owner != lookups.shadowTextureOwners.end() ? owner->second : nullptr;
				if (k.slotOwner[a_slot] != held) {
					k.slotOwner[a_slot] = std::move(held);
					k.ownersChanged = true;
				}
				return read == Texcoords::Read::AtRest;
			}
			void MarkRow(std::uint32_t a_slot) { SetMark(k.rowDirty, k.rowDirtyMark, a_slot, true); }
			// 0 for the plain row, the material's slot (acquired if new), or kNoRecord. When a shared material's texture changed, its slot names
			// the new one and the row is written again.
			std::uint32_t RecordOf(std::uint32_t o)
			{
				const auto& object = tables.objects[o];
				if (object.flags & kObjectFree)
					return ShadowKept::kNoRecord;
				const std::uint32_t occlusion = OcclusionTechniques(tables, in.modeUsed, o);
				if ((object.flags & kObjectNoShadow) && !occlusion)
					return ShadowKept::kNoRecord;
				if (!((BaseTechnique(tables, kSunShadowMode, o) | occlusion) & 0x80))
					return 0;
				const auto* material = o < tables.shadowMaterial.size() ? tables.shadowMaterial[o] : nullptr;
				if (!material)
					return ShadowKept::kNoRecord;
				auto [it, fresh] = k.slotOf.try_emplace(material, 0u);
				if (fresh) {
					std::uint32_t slot;
					if (!k.freeSlots.empty()) {
						slot = *k.freeSlots.begin();
						k.freeSlots.erase(k.freeSlots.begin());
					} else {
						slot = k.AddSlot();
					}
					it->second = slot;
					k.slotMaterial[slot] = material;
					k.slotReady[slot] = 0;
				}
				// The tables may have let the old material go, so the address may name another one. For the same one the rewrite changes nothing.
				if (k.slotDiffuse[it->second].get() != tables.shadowDiffuse[o])
					k.slotDiffuse[it->second].copy_from(tables.shadowDiffuse[o]);
				MarkRow(it->second);
				return it->second;
			}
			void ReleaseRecord(std::uint32_t o)
			{
				const std::uint32_t slot = k.objectRecord[o];
				if (slot != ShadowKept::kNoRecord && slot != 0 && slot < k.slotRefs.size() && k.objectMaterial[o] && --k.slotRefs[slot] == 0) {
					k.slotOf.erase(k.slotMaterial[slot]);
					k.slotMaterial[slot] = nullptr;
					k.slotDiffuse[slot] = nullptr;
					k.slotReady[slot] = 0;
					if (k.slotOwner[slot]) {
						k.slotOwner[slot].reset();
						k.ownersChanged = true;
					}
					k.freeSlots.insert(slot);
				}
				k.objectRecord[o] = ShadowKept::kNoRecord;
				k.objectMaterial[o] = nullptr;
			}
			void TakeRecord(std::uint32_t o)
			{
				ReleaseRecord(o);
				const std::uint32_t slot = RecordOf(o);
				k.objectRecord[o] = slot;
				if (slot != ShadowKept::kNoRecord && slot != 0) {
					++k.slotRefs[slot];
					k.objectMaterial[o] = k.slotMaterial[slot];
				}
			}

			int Evaluate(std::uint32_t m, std::uint32_t o)
			{
				// 0 not held, 1 held in the region, 2 waiting for a pipeline or texture, 3 in the per-frame list.
				const auto& object = tables.objects[o];
				const bool occlusionMode = IsOcclusionMode(m);
				if (object.flags & kObjectFree)
					return 0;
				if (occlusionMode ? !ModeTechnique(tables, m, o) : (object.flags & kObjectNoShadow) != 0)
					return 0;
				// A set member that cannot be drawn is a defect, counted with what waits.
				if (!SetCaster(tables, o, m))
					return 0;
				const std::uint32_t record = k.objectRecord[o];
				if (record == ShadowKept::kNoRecord)
					return 0;
				auto wait = [&](const char* a_why, std::uint32_t a_value) {
					if (out.setWaitingFirst.empty())
						out.setWaitingFirst = fmt::format("object {} mode {}: {} {}", o, m, a_why, a_value);
					return 2;
				};
				// The resync after the growth reads it again.
				if (!ObjectFits(tables, o, in.addresses.fit))
					return wait("scene buffers", o);
				if (record != 0 && !(record < k.slotReady.size() && k.slotReady[record]))
					return wait("material row", record);
				const auto& states = in.modeRasterStates[m];
				if (states.empty())
					return 0;
				const std::uint32_t technique = BaseTechnique(tables, m, o);
				const std::uint32_t slot = KeySlotOf(tables, lookups, o, technique);
				if (slot == ~0u)
					return wait("no key slot for technique", technique);
				for (const std::uint32_t state : states)
					if (lookups.ShadowMapPipeline(m, state, slot) == Lookups::kNone)
						return wait("no pipeline under state", state);
				if (IsStreamObject(tables, o) || PositionInSecondStream(VertexLayoutOf(tables.geometries[object.geometryIndex].vertexDesc)))
					return 3;
				return 1;
			}
			void Touch(std::uint32_t o) { SetMark(touched, k.touchedMark, o, true); }
			void Hold(std::uint32_t m, std::uint32_t o, bool a_held)
			{
				if (o < k.heldModes.size() && k.Holds(m, o) != a_held) {
					k.heldModes[o] ^= static_cast<std::uint8_t>(1u << m);
					k.heldCount[m] += a_held ? 1u : ~0u;
				}
				Touch(o);
			}
			void Take(std::uint32_t m, std::uint32_t o)
			{
				auto& mode = k.modes[m];
				const int result = o < objects ? Evaluate(m, o) : 0;
				SetMark(mode.waiting, mode.waitingMark, o, result == 2);
				SetMark(mode.faces, mode.faceMark, o, result == 3);
				Hold(m, o, result == 1);
			}

			/** @brief The main build owns the rest of the entry. */
			void WriteEntry(std::uint32_t o)
			{
				const std::uint8_t heldNow = o < k.heldModes.size() && o < objects ? k.heldModes[o] : std::uint8_t{ 0 };
				auto& r = *scene;
				r.Cover(objects);
				const std::uint32_t i = r.EntryOf(o);
				if (!heldNow) {
					if (i == kNoRegion || !(r.sideOf[i] & kSideShadow))
						return;
					DropShadowSide(r, i);
					return;
				}
				const DrawInput part = ShadowEntry(tables, lookups, o, k.objectRecord[o], heldNow, ~0u);
				if (i == kNoRegion) {
					DrawInput entry{};
					SetShadowPart(entry, part, false);
					r.AddEntry(o, entry, kSideShadow);
					return;
				}
				DrawInput entry = r.inputs.Get()[i];
				SetShadowPart(entry, part, (r.sideOf[i] & kSideMain) != 0);
				r.sideOf[i] |= kSideShadow;
				(void)r.inputs.Set(i, entry);
			}
		};

		/** @brief Empties ShadowKept and returns true when the log was trimmed or the identity or scene buffers moved. */
		bool BeginKeptBuild(KeptShadowBuild& b)
		{
			const auto& in = b.in;
			auto& k = b.k;
			// The journal keeps what the oldest payload backing lacks.
			k.rows.BeginBuild(in.materialRowsOldestContentEpoch);
			const bool resync = !k.cursor.Continues(b.tables.changeLog, in.tablesGeneration) || k.identity != in.addresses.identity ||
			                    k.objectRecord.size() > b.objects || k.fit != in.addresses.fit;
			if (resync) {
				k.Reset();
				k.cursor.Restart(in.tablesGeneration);
				k.identity = in.addresses.identity;
				k.fit = in.addresses.fit;
			}
			if (k.objectRecord.size() < b.objects) {
				k.objectRecord.resize(b.objects, ShadowKept::kNoRecord);
				k.objectMaterial.resize(b.objects, nullptr);
			}
			return resync;
		}

		/** @brief A resync clears every shadow word in the shared region. */
		void BeginRegion(KeptShadowBuild& b, bool a_resync)
		{
			auto& r = *b.scene;
			r.Begin(b.in.inputsOldestContentEpoch);
			if (!a_resync)
				return;
			for (std::uint32_t i = static_cast<std::uint32_t>(r.sideOf.size()); i-- > 0;) {
				if (r.sideOf[i] & kSideShadow)
					DropShadowSide(r, i);
			}
		}

		/** @brief A view-state change rereads every object, since a record depends on whether Skylighting's map is drawn. */
		void TakeChangedRecords(KeptShadowBuild& b, bool a_resync, std::vector<std::uint32_t>& a_changed)
		{
			auto& k = b.k;
			for (std::uint32_t m = 0; m < kShadowModeCount; ++m)
				a_resync |= k.modes[m].active && k.modes[m].rasterStates != (b.in.modeUsed[m] ? b.in.modeRasterStates[m] : ModeRasterStates{});
			if (a_resync) {
				a_changed.reserve(b.objects);
				for (std::uint32_t o = 0; o < b.objects; ++o)
					a_changed.push_back(o);
			} else {
				for (const auto& change : k.cursor.Unread(b.tables.changeLog))
					if ((change.causes & kShadowChangeCauses) && change.slot < b.objects)
						a_changed.push_back(change.slot);
			}
			k.cursor.Advance(b.tables.changeLog);
			for (const std::uint32_t o : a_changed)
				b.TakeRecord(o);
		}

		void UpdateMaterialRows(KeptShadowBuild& b)
		{
			auto& k = b.k;
			if (k.lookupsGeneration != b.lookups.shadowGeneration) {
				k.lookupsGeneration = b.lookups.shadowGeneration;
				for (std::uint32_t slot = 1; slot < k.slotMaterial.size(); ++slot)
					if (k.slotMaterial[slot])
						b.MarkRow(slot);
			}
			TexcoordWrites::Records().TakeWritten(TexcoordRecords::Follower::ShadowRows, [&](const void* a_material) {
				if (const auto it = k.slotOf.find(static_cast<const RE::BSShaderMaterial*>(a_material)); it != k.slotOf.end())
					b.MarkRow(it->second);
			});
			// A slot whose texture is not resolved or whose texcoords still move stays dirty.
			for (std::size_t d = 0; d < k.rowDirty.size();) {
				const std::uint32_t slot = k.rowDirty[d];
				if (slot < k.slotMaterial.size() && k.slotMaterial[slot] && !b.MaterialRow(slot)) {
					++d;
					continue;
				}
				k.rowDirtyMark[slot] = 0;
				k.rowDirty[d] = k.rowDirty.back();
				k.rowDirty.pop_back();
			}
			if (k.ownersChanged) {
				auto owners = std::make_shared<std::vector<std::shared_ptr<const void>>>();
				for (const auto& owner : k.slotOwner)
					if (owner)
						owners->push_back(owner);
				k.owners = std::move(owners);
				k.ownersChanged = false;
			}
			b.out.rowOwners = k.owners;
		}

		/** @brief A mode whose view states changed reads every object again. */
		void UpdateModes(KeptShadowBuild& b, const std::vector<std::uint32_t>& a_changed)
		{
			auto& k = b.k;
			for (std::uint32_t m = 0; m < kShadowModeCount; ++m) {
				auto& mode = k.modes[m];
				const ModeRasterStates states = b.in.modeUsed[m] ? b.in.modeRasterStates[m] : ModeRasterStates{};
				if (!mode.active || mode.rasterStates != states) {
					mode.Reset();
					mode.active = true;
					mode.rasterStates = states;
					for (std::uint32_t o = 0; o < k.heldModes.size(); ++o)
						if (k.Holds(m, o))
							b.Hold(m, o, false);
					if (!states.empty())
						for (std::uint32_t o = 0; o < b.objects; ++o)
							b.Take(m, o);
				} else if (!states.empty()) {
					for (const std::uint32_t o : a_changed)
						b.Take(m, o);
					std::vector<std::uint32_t> waiting;
					waiting.swap(mode.waiting);
					for (const std::uint32_t o : waiting) {
						if (o >= mode.waitingMark.size() || !mode.waitingMark[o])
							continue;
						mode.waitingMark[o] = 0;
						b.Take(m, o);
					}
				}
			}
		}

		/** @brief The face shapes with this walk's positions, one entry per object for all its modes. */
		void BuildFaceList(KeptShadowBuild& b)
		{
			auto& k = b.k;
			auto& out = b.out;
			std::vector<std::uint32_t> faceObjects;
			ankerl::unordered_dense::map<std::uint32_t, std::uint8_t> faceModes;
			for (std::uint32_t m = 0; m < kShadowModeCount; ++m) {
				auto& mode = k.modes[m];
				if (!b.in.modeUsed[m])
					continue;
				std::size_t keptFaces = 0;
				for (const std::uint32_t o : mode.faces) {
					if (o >= mode.faceMark.size() || !mode.faceMark[o])
						continue;
					mode.faces[keptFaces++] = o;
					auto [it, fresh] = faceModes.try_emplace(o, std::uint8_t{ 0 });
					if (fresh)
						faceObjects.push_back(o);
					it->second |= static_cast<std::uint8_t>(1u << m);
				}
				mode.faces.resize(keptFaces);
				out.deferredPipelines += static_cast<std::uint32_t>(mode.waiting.size());
				for (const std::uint32_t o : mode.waiting) {
					out.setWaiting += o < mode.waitingMark.size() && mode.waitingMark[o] ? 1 : 0;
					const std::uint32_t record = o < k.objectRecord.size() ? k.objectRecord[o] : 0;
					out.skippedTexture += record != 0 && record != ShadowKept::kNoRecord && !(record < k.slotReady.size() && k.slotReady[record]) ? 1 : 0;
				}
			}
			for (const std::uint32_t o : faceObjects) {
				const std::uint32_t streamIndex = StreamGeometry(b.tables, o, b.in.addresses.streamBuffer);
				if (streamIndex == ~0u)
					continue;  // no positions this walk
				out.inputList.push_back(ShadowEntry(b.tables, b.lookups, o, k.objectRecord[o], faceModes[o], streamIndex));
				for (std::uint32_t m = 0; m < kShadowModeCount; ++m)
					out.modeInputs[m] += (faceModes[o] >> m) & 1;
			}
		}
	}

	/** @brief The half that needs no region. Notes the objects for the region half. */
	void BuildKeptShadowShared(const ShadowInputs& a_in, const SceneTables& a_tables, const Lookups& a_lookups, ShadowPayload& a_out, ShadowKept& k,
		const ShadowMaterialRow& a_plain, ShadowBuildSplit& a_split)
	{
		DCLF_ZONE("CS.DCLF.BuildShadow.KeptShared");
		const std::uint32_t objects = static_cast<std::uint32_t>(a_tables.objects.size());
		KeptShadowBuild b{ a_in, a_tables, a_lookups, a_out, k, nullptr, objects };
		// The last build was abandoned before its region half.
		const bool carried = a_split.pending;
		b.touched.swap(a_split.touched);
		if (!carried) {
			b.touched.clear();
			a_split.changed.clear();
		}
		const bool resync = BeginKeptBuild(b);
		if (resync) {
			b.touched.clear();
			a_split.changed.clear();
		}
		if (k.slotMaterial.empty())
			k.slotReady[k.AddSlot()] = 1;  // slot 0 is the plain row
		b.WriteRow(0, a_plain);
		b.transformBuffer = b.in.textureBuffer;

		if (k.heldModes.size() < objects)
			k.heldModes.resize(objects, 0);
		auto& changed = a_split.changed;
		TakeChangedRecords(b, resync, changed);
		UpdateMaterialRows(b);
		for (const std::uint32_t o : changed)
			b.Touch(o);
		a_split.transformBuffer = b.transformBuffer;
		a_split.resync = resync || (carried && a_split.resync);
		b.touched.swap(a_split.touched);
	}

	void BuildKeptShadowRegion(const ShadowInputs& a_in, const SceneTables& a_tables, const Lookups& a_lookups, ShadowPayload& a_out, ShadowKept& k,
		ResidentRegion& a_scene, ShadowBuildSplit& a_split)
	{
		DCLF_ZONE("CS.DCLF.BuildShadow.Kept");
		const std::uint32_t objects = static_cast<std::uint32_t>(a_tables.objects.size());
		KeptShadowBuild b{ a_in, a_tables, a_lookups, a_out, k, &a_scene, objects };
		b.transformBuffer = a_split.transformBuffer;
		b.touched.swap(a_split.touched);
		BeginRegion(b, a_split.resync);
		// The main build's resync emptied the region.
		if (k.sceneResets != a_scene.resets) {
			k.sceneResets = a_scene.resets;
			for (std::uint32_t o = 0; o < k.heldModes.size() && o < objects; ++o)
				if (k.heldModes[o])
					b.Touch(o);
		}
		UpdateModes(b, a_split.changed);
		for (const std::uint32_t o : b.touched) {
			b.WriteEntry(o);
			k.touchedMark[o] = 0;
		}
		b.touched.clear();
		a_out.regionInputs = a_scene.inputs.View();
		a_out.modeInputs = k.heldCount;
		BuildFaceList(b);
		a_out.materialRows = k.rows.View();
		b.touched.swap(a_split.touched);
	}

	namespace
	{
		/** @brief Returns row 0, which serves every caster without alpha testing. */
		ShadowMaterialRow WriteShared(const ShadowInputs& a_in, const SceneTables& a_tables, const Lookups& a_lookups, ShadowPayload& a_out,
			std::shared_ptr<const StreamViews>& a_streams)
		{
			a_out.Reset();
			a_out.inputs = a_in;
			for (std::uint32_t m = 0; m < kShadowModeCount; ++m)
				a_out.modeBits[m] = ModeViewBits(m);
			a_out.geometries.slots = a_streams->geometries;
			a_out.streams = std::move(a_streams);
			AppendStreamRows(a_tables, a_in.addresses.streamBuffer, a_out.geometries);
			if (a_in.addresses.streamBuffer)
				a_out.streamRows = a_tables.streamRows;  // a view, since the published tables outlive the payload
			// All but the diffuse, which comes from the material row.
			auto& frameRecord = a_out.frameRecord;
			const std::uint32_t nullIndex = a_lookups.nullTexture == Lookups::kNone ? 0u : a_lookups.nullTexture;
			// The commit writes the frame's buffers and fills the registers still empty, since only the render thread can ask for a null descriptor.
			for (std::uint32_t t = 0; t < kTextureRegisters; ++t)
				frameRecord.textures[t] = t < kPixelTextureSlots ? nullIndex : kInvalidIndex;
			Extensions::WriteFrameBindings(a_in.addresses.frameBindings, frameRecord.textures);
			const std::uint32_t alphaSampler = a_lookups.ShadowAlphaSampler();
			for (auto& index : frameRecord.samplers)
				index = alphaSampler == Lookups::kNone ? 0u : alphaSampler;
			ShadowMaterialRow plain;
			plain.diffuse = nullIndex;
			return plain;
		}

	}

	void BuildShadowPayloadShared(const ShadowInputs& a_in, const SceneTables& a_tables, const Lookups& a_lookups, ShadowPayload& a_out,
		std::shared_ptr<const StreamViews> a_streams, ShadowKept& a_kept, ShadowBuildSplit& a_split)
	{
		DCLF_ZONE("CS.DCLF.BuildShadowPayload.Shared");
		BuildKeptShadowShared(a_in, a_tables, a_lookups, a_out, a_kept, WriteShared(a_in, a_tables, a_lookups, a_out, a_streams), a_split);
		a_split.pending = true;
	}

	void BuildShadowPayloadRegion(const ShadowInputs& a_in, const SceneTables& a_tables, const Lookups& a_lookups, ShadowPayload& a_out, ShadowKept& a_kept,
		ResidentRegion& a_scene, ShadowBuildSplit& a_split)
	{
		DCLF_ZONE("CS.DCLF.BuildShadowPayload.Region");
		a_split.pending = false;
		BuildKeptShadowRegion(a_in, a_tables, a_lookups, a_out, a_kept, a_scene, a_split);
	}

}
