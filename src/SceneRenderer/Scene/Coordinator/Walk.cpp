// The scene phase of a pass on the scene lane: the walk's rounds, which evaluate and then merge in order, and the object records.

#include "EnginePorts/Buffers/PluginGeometry.h"
#include "Internal.h"
#include "RenderGraph/Async/Lanes.h"
#include "RenderGraph/BufferRefs.h"
#include "SceneRenderer/EngineAccess/Capture/EffectDataShapes.h"
#include "SceneRenderer/EngineAccess/SkinPalettes.h"
#include "SceneRenderer/Extensions/CoordinatorComponents.h"
#include "SceneRenderer/Extensions/MaterialPorts.h"
#include "SceneRenderer/Extensions/ObjectContributors.h"
#include "SceneRenderer/Extensions/PaletteRows.h"
#include "SceneRenderer/Extensions/ShadowViews.h"
#include "SceneRenderer/Scene/Model/LodEnds.h"
#include "Utils/Zones.h"

#include <atomic>
#include <cassert>
#include <exception>
#include <functional>

namespace SceneRenderer::Scene
{
	static_assert(Api::kMirroredKindNode == SceneCapture::kKindNode, "the Api's mirrored kind bits are the capture's");

	namespace
	{
		Api::EntryClass EntryClassOfLeaf(const SceneCapture::LeafView& a_leaf)
		{
			return a_leaf.parent ? Extensions::EntryClassOf(a_leaf.Type(), a_leaf.parent->kind) : Api::EntryClass::None;
		}

		bool PerFrameEntryClass(Api::EntryClass a_class)
		{
			return a_class != Api::EntryClass::None && Extensions::EntryClassRuleOf(a_class).perFrame;
		}

		/** @brief Why no geometry slot could be made of the record's buffers. */
		const char* UnstableCause(const SceneCapture::GeometryRecord& a_record)
		{
			const std::array<ID3D11Buffer*, 2> buffers{ a_record.mesh ? a_record.mesh->VertexBuffer() : a_record.vertexBuffer,
				a_record.mesh ? nullptr : a_record.indexBuffer };
			if (a_record.particles.palette || (!buffers[0] && !buffers[1]))
				return "it has no buffers to resolve (no renderer data or a particle palette)";
			// The game can write such a buffer at any time, so a draw cannot keep a place in it.
			for (auto* buffer : buffers)
				if (buffer) {
					D3D11_BUFFER_DESC desc{};
					buffer->GetDesc(&desc);
					if (desc.Usage == D3D11_USAGE_DYNAMIC || desc.CPUAccessFlags)
						return "the game can map its buffers";
				}
			return "the render graph has no copy of its buffers";
		}
	}

	/** @brief The records leave the accumulator's half unset. BindObjects patches them by object index, which is fixed from here on. */
	void Coordinator::ClassifyObjects()
	{
		{
			DCLF_ZONE("CS.DCLF.Scene.Prologue");
			// A reader that has not read past the trimmed half reads every slot again.
			tables.changeLog.Trim(1u << 17);
			tables.materialLog.Trim(1u << 16);
			tables.geometryLog.Trim(1u << 16);
			tables.extrasBlockLog.Trim(1u << 16);
		}
		// Nothing may touch tracked geometry during a load screen: the load frees renderer data and buffers while `tracked` keeps only the
		// NiAVObjects alive, and reading them hands the graph dead device addresses (VK_ERROR_DEVICE_LOST a few frames later).
		sceneBuilt = false;
		const auto& globals = FrameGlobals::Current();
		if (globals.loading) {
			ResetSlotTables();
			stats.objects = 0;
			stats.geometries = 0;
			stats.pipelines = 0;
			stats.materials = 0;
			return;
		}
		// For the whole pass, since the render thread may switch them while it runs.
		passClassifyInputs = Extensions::SampleClassifyInputs();
		ShardScope passScope(*this, false);
		{
			DCLF_ZONE("CS.DCLF.Scene.Prologue");
			FollowMovedGeometry();
			frameInterior = globals.interior;
			// A decal's binding is made from its group's bias mode, and no event names the change.
			if (frameDecalBias != globals.decalBias) {
				frameDecalBias = globals.decalBias;
				const auto holdsBias = [&](std::uint32_t a_slot) { return a_slot < tables.objects.size() && (tables.objects[a_slot].flags & kDecalBindings); };
				for (auto& [geometry, entry] : tracked) {
					if (!holdsBias(entry.slot) && !holdsBias(entry.layerSlot))
						continue;
					entry.candidateFrame = 0;
					pendingEvaluation.push_back(geometry);
				}
			}
			geometryIndex.reserve(tracked.size());
		}
		{
			DCLF_ZONE("CS.DCLF.Scene.SweepSlots");
			SweepSlots();
		}

		DeltaWalk();
		{
			DCLF_ZONE("CS.DCLF.Scene.Shading");
			NameShadingEvents();
		}
		PublishPlacementPlan();
		stats.objects = tables.liveObjects;
		sceneBuilt = true;
	}

	namespace
	{
		// A move of the buffers changes only the geometry row, never the templates copied from it. Whoever needs the buffers' place takes it from
		// the row (SetSequenceGeometry).
		DrawSequence DrawTemplateOf(const GeometryBuffers& a_geometry, std::uint32_t a_pipeline)
		{
			DrawSequence draw{};
			draw.pipelineIndex = a_pipeline;
			draw.vertexBufferRef = a_geometry.vertexRef;
			draw.vertexBufferSize = static_cast<std::uint32_t>(std::min<std::uint64_t>(a_geometry.vertexBytes, UINT32_MAX));
			draw.vertexStride = a_geometry.vertexStride;
			// The epochs replace the second stream with a face shape's positions.
			draw.streamBufferRef = draw.vertexBufferRef;
			draw.streamBufferSize = draw.vertexBufferSize;
			draw.streamStride = draw.vertexStride;
			draw.indexBufferAddress = a_geometry.indexAddress;
			draw.indexBufferSize = static_cast<std::uint32_t>(std::min<std::uint64_t>(a_geometry.indexBytes, UINT32_MAX));
			draw.indexFormat = kIndexFormatR16;
			draw.indexCount = a_geometry.indexCount;
			draw.instanceCount = 1;
			draw.firstIndex = a_geometry.firstIndex;
			return draw;
		}
	}

	void Coordinator::EvaluateWrite(RE::BSGeometry* geometry, const Tracked& a_tracked, EvalResult& a_out) const
	{
		// Pure, any thread under a ShardScope. Anything that touches a slot is MergeWrite's.
		auto& d = a_out.delta;
		const auto& entry = a_tracked;
		// Without a record yet it is written when its capture lands.
		const auto leaf = mirror.Leaf(geometry);
		a_out.leaf = leaf;
		if (!leaf) {
			a_out.write = EvalResult::Write::NoLeaf;
			a_out.reason = Ineligible::NoRendererData;
			return;
		}

		Api::EntryClass entryClassOf = entry.entryClass;
		if (!entry.entryClassResolved) {
			d.entryClassSet = true;
			d.entryClass = EntryClassOfLeaf(leaf);
			entryClassOf = d.entryClass;
		}
		const bool entryTaken = entryClassOf != Api::EntryClass::None;
		// Its records follow its component's per-frame state.
		const bool classifiedEveryFrame = PerFrameEntryClass(entryClassOf);
		if (!entry.ownerResolved) {
			d.ownerSet = true;
			d.actorOwned = Extensions::ActorOwned(*leaf.node);
		}
		// A classification stands until an event writes the entry again.
		const bool cached = !classifiedEveryFrame && entry.candidateFrame != 0;
		if (cached) {
			if (!FinishVerdict(entry, leaf, entry.candidateReason, a_out))
				return;
		} else if (!EvaluateStaticVerdict(entry, leaf, a_out)) {
			return;
		}

		a_out.write = EvalResult::Write::Record;
		a_out.entryTaken = entryTaken;
		EvaluateRecordInputs(leaf, a_out);
		a_out.mapHidden = UnderMapNode(entry);
		EvaluateShadowInputs(leaf, RootAdmitted(entry, leaf.Type()), a_out);
	}

	bool Coordinator::FinishVerdict(const Tracked& entry, const SceneCapture::LeafView& leaf, Ineligible reason, EvalResult& a_out) const
	{
		a_out.reason = reason;
		a_out.focusOnly = HiddenFocusCaster(entry, reason, leaf);
		// A caster only the shadow epochs draw (kObjectShadowOnly).
		a_out.shadowOnly = reason != Ineligible::None && !RootAdmitted(entry, leaf.Type()) &&
		                   (Eligibility::ShadowOnlyCaster(reason, leaf) || a_out.focusOnly);
		if (reason != Ineligible::None && !a_out.shadowOnly) {
			a_out.write = EvalResult::Write::Rejected;
			return false;
		}
		return true;
	}

	bool Coordinator::EvaluateStaticVerdict(const Tracked& entry, const SceneCapture::LeafView& leaf, EvalResult& a_out) const
	{
		auto& d = a_out.delta;
		Ineligible reason = Eligibility::Static(leaf);
		if (reason == Ineligible::None)
			reason = ClassifyFrame(entry);
		d.candidateSet = true;
		d.candidateFrame = PassStamp();
		d.candidateReason = reason;
		return FinishVerdict(entry, leaf, reason, a_out);
	}

	namespace
	{
		/** @brief Records.h's kRange bits, for a skin of a merged mesh or a shape with levels of its own. 0 for any other shape. */
		std::uint16_t LevelRangesOf(const SceneCapture::LeafView& a_leaf, std::uint32_t a_list = 0)
		{
			const auto& g = *a_leaf.geometry;
			std::array<std::uint32_t, 3> ends{};
			if (g.mesh) {
				const auto meshEnds = g.mesh->EndsOf(g.shown);
				std::ranges::copy(meshEnds, ends.begin());
			} else if (LevelGeometryType(g.type)) {
				ends = { g.levelEnds[a_list][0], g.levelEnds[a_list][1], a_list ? g.altPrimCount : g.triangleCount };
			} else {
				return 0;
			}
			if (!ends.back())
				return static_cast<std::uint16_t>(kRangeChain);
			// Every other shape draws the engine's row 3, its whole list. A kMeshLOD one draws its fade node's level, which the GPU knows.
			if (!(a_leaf.node->flags & static_cast<std::uint32_t>(RE::NiAVObject::Flag::kMeshLOD)) || !a_leaf.property || !a_leaf.property->fadeNode)
				return 0;
			return static_cast<std::uint16_t>(kRangeLod | (ends[0] ? 1u : 0u) | (ends[1] > ends[0] ? 2u : 0u) | (ends[2] > ends[1] ? 4u : 0u));
		}
	}

	void Coordinator::EvaluateRecordInputs(const SceneCapture::LeafView& leaf, EvalResult& a_out) const
	{
		const auto& g = *leaf.geometry;
		// Such as object LOD's segments. A skin's partitions are drawn whole, whatever the shape's type.
		const auto* shapeRanges = Extensions::GeometryTypeRanged(g.type) && !g.mesh ? &g.ranges : nullptr;
		const bool lodChain = shapeRanges && !shapeRanges->empty() && !Api::EntryRangesWhole(g.triangleCount, *shapeRanges);
		if (shapeRanges && shapeRanges->empty())
			a_out.drawnRanges = static_cast<std::uint16_t>(kRangeChain);
		else if (lodChain)
			a_out.drawnRanges = static_cast<std::uint16_t>(kRangeChain | std::min<std::size_t>(shapeRanges->size(), kRangeChainCount));
		else
			a_out.drawnRanges = LevelRangesOf(leaf);
		a_out.lodChain = lodChain;
		if (leaf.Skinned()) {
			const std::uint32_t rows = SkinPalettes::RowsOf(*leaf.geometry);
			if (SkinPalettes::Fits(rows))
				a_out.paletteRows = rows;
		}
		// Such as a particle system's rows, filled by FrameValues every frame.
		if (a_out.reason == Ineligible::None)
			if (const auto itemClass = PaletteItemClassOf(leaf); itemClass != Api::FrameValueItemClass::None)
				if (const std::uint32_t rows = Extensions::PaletteRowsOf(itemClass, leaf.geometry->particles.capacity))
					a_out.paletteRows = rows;
	}

	void Coordinator::EvaluateShadowInputs(const SceneCapture::LeafView& leaf, bool a_rootAdmitted, EvalResult& a_out) const
	{
		using PropertyFlag = RE::BSShaderProperty::EShaderPropertyFlag;
		const auto* shadowProperty = leaf.property;
		// An object LOD shape without the LOD flags is LOD all the same: no shadow cull reaches its root.
		a_out.caster = !a_rootAdmitted && ShadowCasterReject(leaf) == ShadowReject::None;
		auto sampleDiffuse = [&]() {
			if (a_out.shadowMaterial)
				return;
			if (shadowProperty && shadowProperty->material) {
				a_out.shadowMaterial = static_cast<const RE::BSShaderMaterial*>(shadowProperty->material);
				a_out.shadowDiffuse = static_cast<ID3D11ShaderResourceView*>(const_cast<void*>(shadowProperty->diffuseView));
			}
		};
		if (a_out.caster) {
			a_out.shadowTechnique = ShadowUtilityTechnique(leaf);
			if (shadowProperty && !(shadowProperty->flags & static_cast<std::uint64_t>(PropertyFlag::kTwoSided)) &&
				(shadowProperty->flags & (static_cast<std::uint64_t>(PropertyFlag::kAssumeShadowmask) | static_cast<std::uint64_t>(PropertyFlag::kSkinned))))
				a_out.shadowTechnique |= kShadowKeepsCulling;
			if (a_out.shadowTechnique & 0x80)
				sampleDiffuse();
		}
		// Precipitation::SetupMask culls the scene lists, which do not hold the LOD root.
		constexpr std::uint64_t kLodFlags = static_cast<std::uint64_t>(PropertyFlag::kLODLandscape) | static_cast<std::uint64_t>(PropertyFlag::kLODObjects) |
		                                    static_cast<std::uint64_t>(PropertyFlag::kHDLODObjects);
		const bool lod = a_rootAdmitted || (shadowProperty && (shadowProperty->flags & kLodFlags));
		const auto* occluderProperty = SceneCapture::LeafView::Lighting(leaf.property);
		const bool occluderLeaf = occluderProperty && leaf.geometry;
		// The occluder rules take kVertexColors for a mesh that has them.
		const std::uint64_t noColors = leaf.VertexColors() ? 0u : static_cast<std::uint64_t>(PropertyFlag::kVertexColors);
		const Api::OccluderLeaf occluder{ .flags = occluderLeaf ? occluderProperty->flags & ~noColors : 0u,
			.alphaTesting = leaf.AlphaTesting(),
			.referenced = leaf.node && leaf.node->userData,
			.scene = this,
			.records = &leaf,
			.nearestFadeBsx = [](const Api::OccluderLeaf& a_leaf) {
				return static_cast<const Coordinator*>(a_leaf.scene)->NearestFadeNodeBsx(*static_cast<const SceneCapture::LeafView*>(a_leaf.records));
			} };
		for (std::uint32_t v = 0; v < kOcclusionViews; ++v) {
			const auto& map = Extensions::OcclusionMapOf(v);
			const std::uint32_t occlusion = Extensions::OcclusionOn(v) && !lod && occluderLeaf ? map.technique(occluder) : 0u;
			a_out.occlusion[v] = occlusion;
			if (occlusion & 0x80)
				sampleDiffuse();
		}
	}

	Placement Coordinator::MergeWrite(RE::BSGeometry* geometry, Tracked& a_tracked, EvalResult& a_result, Ineligible& a_bucket)
	{
		const auto& r = a_result;
		const auto& d = r.delta;
		a_bucket = r.reason;
		if (r.write == EvalResult::Write::NoLeaf) {
			a_tracked.leafWaiting = true;
			a_tracked.candidateFrame = 0;
			return Placement::Waits("the capture of its leaf");
		}
		// A rewritten member keeps its binding if it stays eligible in the same slot.
		const bool wasMember = a_tracked.slot != kNoObjectSlot && IsResidentSlot(a_tracked.slot);
		if (d.entryClassSet) {
			a_tracked.entryClassResolved = true;
			a_tracked.entryClass = d.entryClass;
		}
		if (a_tracked.entryClass != Api::EntryClass::None)
			ComponentsListed(*geometry, a_tracked, a_tracked.entryClass);
		if (d.ownerSet) {
			a_tracked.ownerResolved = true;
			a_tracked.actorOwned = d.actorOwned;
		}
		if (d.candidateSet) {
			a_tracked.candidateFrame = d.candidateFrame;
			a_tracked.candidateReason = d.candidateReason;
		}
		if (r.write != EvalResult::Write::Record)
			return d.candidateSet ? Refuse(geometry, r.reason, false) : Placement::NotMissed("its refusal was reported with the verdict");
		if (d.candidateSet && r.shadowOnly)
			(void)Refuse(geometry, r.reason, true);

		const auto& leaf = r.leaf;
		const auto& g = *leaf.geometry;
		const bool shadowOnly = r.shadowOnly;
		// A face shape's positions come from its component. Without a snapshot it gets no record and waits for the component's publication.
		Api::EntryWrite face{ *geometry, a_tracked.sourceRef.get() };
		using Resolution = Api::CoordinatorComponent::Resolution;
		const auto resolution = r.entryTaken ? ComponentsResolve(face, a_tracked.entryClass) : Resolution::Ready;
		a_tracked.streamWaiting = resolution != Resolution::Ready;
		a_tracked.streamRefused = resolution == Resolution::Refused;
		// Claimed while it waits. A refused one has no record and is not drawn until an event of its component retries it.
		if (resolution == Resolution::Waiting) {
			if (streamWaiting.insert(geometry).second)
				setPendingDirty = true;
			return Placement::Waits("the component's publication");
		}
		if (streamWaiting.erase(geometry))
			setPendingDirty = true;
		if (resolution == Resolution::Refused)
			return LeaveOut(geometry, "its component has no vertex positions for it, or no room", shadowOnly);
		const std::uint32_t geometrySlot = ResolveWriteGeometry(g, r, a_bucket);
		if (geometrySlot == Tables::kSlotFree)
			return Refuse(geometry, a_bucket, shadowOnly, UnstableCause(g));

		ObjectRecord object = RecordOfWrite(leaf, r, geometrySlot);
		// Past the last early return, so a slot is only taken by a record that is written.
		const std::uint32_t slotBefore = a_tracked.slot;
		const std::uint32_t meshBefore = slotBefore != kNoObjectSlot ? tables.objects[slotBefore].geometryIndex : Tables::kSlotFree;
		const std::uint32_t objectId = AcquireObjectSlot(a_tracked, geometry);
		if (objectId != slotBefore || meshBefore != geometrySlot)
			DCLF::Diagnostics::Notify(DCLF::Diagnostics::MeshSlotWritten{ geometry, objectId, geometrySlot, tables.geometries[geometrySlot], tables.geometryImports[geometrySlot].vertexOwner });
		// Otherwise an entry that is written often would drop and retake its binding each time.
		const bool keepMember = wasMember && objectId == slotBefore && a_bucket == Ineligible::None && !shadowOnly &&
		                        !(tables.objects[objectId].flags & kObjectFree);
		if (wasMember && !keepMember && a_bucket == Ineligible::Hidden)
			HoldHiddenPipeline(geometry, slotBefore);
		if (wasMember && !keepMember)
			DropResidentSlot(slotBefore, false);
		tables.objectSeen[objectId] = walkSerial;
		if (r.paletteRows)
			tables.PlaceBones(objectId, r.paletteRows);
		else
			tables.FreeBones(objectId);
		MergeShadowColumns(objectId, r, object);
		MergeRecordRow(geometry, a_tracked, r, face, objectId, geometrySlot, keepMember, object, a_bucket);
		return Placement::Drawn();
	}

	std::uint32_t Coordinator::ResolveWriteGeometry(const SceneCapture::GeometryRecord& g, const EvalResult& r, Ineligible& a_bucket)
	{
		const std::uint32_t geometrySlot = r.lodChain ? ResolveEntryRangeSlots(g, g.ranges) : ResolveGeometrySlot(g);
		if (geometrySlot == Tables::kSlotFree)
			a_bucket = Ineligible::UnstableBuffer;
		return geometrySlot;
	}

	ObjectRecord Coordinator::RecordOfWrite(const SceneCapture::LeafView& leaf, const EvalResult& r, std::uint32_t geometrySlot)
	{
		const bool shadowOnly = r.shadowOnly;
		ObjectRecord object{};
		object.geometryIndex = geometrySlot;
		// BuildDrawsCS rejects kObjectNoBindings before reading the indices.
		object.materialIndex = 0;
		object.pipelineIndex = 0;
		object.flags = kObjectNoBindings | (shadowOnly ? (r.focusOnly ? kObjectFocusOnly : kObjectShadowOnly) : 0u) |
		               (r.mapHidden ? kObjectMapHidden : 0u);
		// The shadow epochs key pipelines on them and read the alpha reference before the accumulate phase runs.
		using PropertyFlag = RE::BSShaderProperty::EShaderPropertyFlag;
		if (leaf.property && (leaf.property->flags & static_cast<std::uint64_t>(PropertyFlag::kTwoSided)))
			object.flags |= kObjectTwoSided;
		if (leaf.AlphaTesting())
			object.flags |= kObjectAlphaTest | (static_cast<std::uint32_t>(leaf.alpha->threshold) << kObjectAlphaThresholdShift) |
			                (leaf.AlphaBlending() ? kObjectAlphaBlended : 0u);
		// FrameValues runs the engine's palette update itself (AE 77461), which sizes the palette by the bone count.
		if (r.paletteRows)
			object.flags |= kObjectPaletteBlock;
		return object;
	}

	void Coordinator::MergeShadowColumns(std::uint32_t objectId, const EvalResult& r, ObjectRecord& object)
	{
		// Every shadow view renders before the accumulate phase.
		if (!r.caster)
			object.flags |= kObjectNoShadow;
		tables.shadowTechnique[objectId] = r.shadowTechnique;
		// The size test is the view's BuildDraws', so an animated bound crossing it is no classification input.
		for (std::uint32_t v = 0; v < kOcclusionViews; ++v)
			tables.occlusionTechnique[v][objectId] = r.occlusion[v];
	}

	void Coordinator::MergeRecordRow(RE::BSGeometry* geometry, Tracked& a_tracked, const EvalResult& r, Api::EntryWrite& face, std::uint32_t objectId,
		std::uint32_t geometrySlot, bool keepHalf, ObjectRecord& object, Ineligible a_bucket)
	{
		const auto& leaf = r.leaf;
		const bool shadowOnly = r.shadowOnly;
		const std::uint16_t drawnRanges = r.drawnRanges;
		tables.listedRoot[objectId] = a_tracked.entryRoot;
		tables.hasFadeNode[objectId] = leaf.property && leaf.property->fadeNode ? 1 : 0;
		if (face.positions)
			ComponentsStreamed(objectId, face, a_tracked.entryClass);
		else
			tables.ClearStreamRow(objectId);
		tables.shadowDiffuse[objectId] = r.shadowDiffuse;
		tables.shadowMaterial[objectId] = r.shadowMaterial;
		tables.sceneFlags[objectId] = object.flags;
		tables.objectGeometry[objectId] = geometry;
		ComponentsSlotWritten(objectId);
		tables.objectIdentity[objectId] = a_tracked.identity;
		tables.objectGroup[objectId] = a_tracked.groupIdentity;
		const std::uint32_t keptPipeline = tables.draws[objectId].pipelineIndex;
		tables.WriteObject(objectId, object, keepHalf);
		tables.SetClassMembers(objectId, a_tracked.actorOwned ? Api::EntryClass::ActorOwned : Api::EntryClass::None, a_tracked.ownerReference);
		ComponentsRewritten(objectId, true);
		tables.drawnRanges[objectId] = drawnRanges;
		if (a_bucket == Ineligible::None && !shadowOnly)
			bindQueue.push_back(objectId);

		tables.draws[objectId] = DrawTemplateOf(tables.geometries[geometrySlot], keepHalf ? keptPipeline : 0);
		IndexObjectHead(objectId, geometrySlot);
		WriteLayer(geometry, leaf, a_tracked, objectId, a_bucket == Ineligible::None && !shadowOnly, keepHalf);
	}

	void Coordinator::WriteLayer(RE::BSGeometry* a_geometry, const SceneCapture::LeafView& a_leaf, Tracked& a_tracked, std::uint32_t a_base, bool a_member, bool a_keepMember)
	{
		const auto* property = a_member && !Eligibility::EmptyLayer(a_leaf) ? SceneCapture::LeafView::Lighting(a_leaf.layer) : nullptr;
		const std::uint32_t geometrySlot = property ? ResolveLayerGeometrySlot(*a_leaf.geometry) : Tables::kSlotFree;
		if (geometrySlot == Tables::kSlotFree) {
			ReleaseLayerSlot(a_tracked);
			if (property)
				(void)LeaveOut(a_geometry, "its extra layer has no mesh");
			return;
		}
		const std::uint32_t slotBefore = a_tracked.layerSlot;
		const std::uint32_t slot = AcquireLayerSlot(a_tracked, a_geometry, a_base);
		const bool same = slot == slotBefore;
		const Tables::Columns columnsBefore = same ? tables.ColumnsOf(slot) : Tables::Columns{};
		const bool keepMember = same && a_keepMember && IsResidentSlot(slot) && !(tables.objects[slot].flags & kObjectFree);
		if (!keepMember && IsResidentSlot(slot))
			DropResidentSlot(slot, false);
		ObjectRecord object{};
		object.geometryIndex = geometrySlot;
		// The layer's draws apply no alpha property and cast no shadow: shadow modes register only the main property's passes (AE 106576).
		object.flags = kObjectNoBindings | kObjectNoShadow |
		               ((property->flags & static_cast<std::uint64_t>(RE::BSShaderProperty::EShaderPropertyFlag::kTwoSided)) ? kObjectTwoSided : 0u);
		tables.objectSeen[slot] = walkSerial;
		// The shape's own palette poses its layer. The base's write, which can move the block, rewrites the layer.
		tables.BorrowBones(slot, a_base);
		object.flags |= tables.objects[a_base].flags & (kObjectPaletteBlock | kObjectMapHidden);
		tables.shadowTechnique[slot] = 0;
		for (std::uint32_t v = 0; v < kOcclusionViews; ++v)
			tables.occlusionTechnique[v][slot] = 0;
		tables.listedRoot[slot] = tables.listedRoot[a_base];
		tables.hasFadeNode[slot] = property->fadeNode ? 1 : 0;
		tables.ClearStreamRow(slot);
		tables.shadowDiffuse[slot] = nullptr;
		tables.shadowMaterial[slot] = nullptr;
		tables.sceneFlags[slot] = object.flags;
		tables.objectGeometry[slot] = a_geometry;
		ComponentsSlotWritten(slot);
		tables.objectIdentity[slot] = a_tracked.identity;
		tables.objectGroup[slot] = a_tracked.groupIdentity;
		const std::uint16_t ranges = LevelRangesOf(a_leaf, 1);
		ComponentsRewritten(slot, true);
		tables.layerBase[slot] = a_base;
		// Replayed by slot only when noted, and the base's write may note no change.
		if (std::exchange(tables.layerOf[a_base], slot) != slot)
			tables.NotePublished(a_base);
		const std::uint32_t keptPipeline = tables.draws[slot].pipelineIndex;
		tables.WriteObject(slot, object, keepMember);
		tables.SetClassMembers(slot, Api::EntryClass::None, nullptr);
		tables.drawnRanges[slot] = ranges;
		tables.draws[slot] = DrawTemplateOf(tables.geometries[geometrySlot], keepMember ? keptPipeline : 0);
		IndexObjectHead(slot, geometrySlot);
		if (same)
			tables.NoteWrite(slot, columnsBefore);
		else
			tables.NoteChange(slot, kChangeAll);
		shadowDirtySlots.push_back(slot);
		bindQueue.push_back(slot);
	}

	/** @brief Returns Tables::kSlotFree when the buffers cannot be made stable for the render graph. */
	std::uint32_t Coordinator::ResolveGeometrySlot(const SceneCapture::GeometryRecord& a_geometry)
	{
		// A palette geometry pulls its vertices from its block and draws its class's slot, for a particle system the renderer's own quads (AE
		// 107637 type 1). One slot per capacity bucket, keyed by a DCLF address.
		const auto itemClass = !a_geometry.mesh && a_geometry.particles.palette ? Extensions::GeometryTypeContributionOf(a_geometry.type).itemClass :
		                                                                          Api::FrameValueItemClass::None;
		if (itemClass != Api::FrameValueItemClass::None) {
			Api::PaletteGeometrySource palette;
			if (!Extensions::PaletteGeometryOf(itemClass, a_geometry.particles.capacity, palette))
				return Tables::kSlotFree;
			GeometrySource source;
			source.key = static_cast<const RE::BSGraphics::TriShape*>(palette.key);
			source.vertexBuffer = palette.vertexBuffer;
			source.indexBuffer = palette.indexBuffer;
			source.vertexDesc = palette.vertexDesc;
			source.vertexCount = palette.vertexCount;
			source.indexCount = palette.indexCount;
			source.layer = true;  // its key is no TriShape, so never read as one
			source.ownsBuffers = true;
			return ResolveGeometrySource(source);
		}
		GeometrySource source;
		source.shape = a_geometry.key;
		if (const auto* mesh = a_geometry.mesh.get()) {
			const auto* list = mesh->ListOf(a_geometry.shown);
			if (!list)
				return Tables::kSlotFree;
			source.key = static_cast<const RE::BSGraphics::TriShape*>(mesh->Key());
			source.vertexBuffer = mesh->VertexBuffer();
			source.indexBuffer = list->indexBuffer.get();
			source.vertexDesc = mesh->VertexDesc();
			source.vertexCount = mesh->VertexCount();
			source.indexCount = list->ends.back();
			source.lodEnds = { list->ends[0], list->ends[1] };
			return ResolveGeometrySource(source);
		}
		if (!a_geometry.rendererData)
			return Tables::kSlotFree;
		source.key = static_cast<const RE::BSGraphics::TriShape*>(a_geometry.rendererData);
		source.vertexBuffer = a_geometry.vertexBuffer;
		source.indexBuffer = a_geometry.indexBuffer;
		source.vertexDesc = a_geometry.vertexDesc;
		source.vertexCount = a_geometry.vertexCount;
		source.indexCount = a_geometry.triangleCount * (LineGeometryType(a_geometry.type) ? 2u : 3u);
		source.lodEnds = { a_geometry.levelEnds[0][0] * 3u, a_geometry.levelEnds[0][1] * 3u };
		return ResolveGeometrySource(source);
	}

	std::uint32_t Coordinator::ResolveEntryRangeSlots(const SceneCapture::GeometryRecord& a_geometry, const std::vector<Api::EntryRange>& a_ranges)
	{
		// As the engine draws it (AE 107637 type 8), DrawIndexed per range.
		if (!a_geometry.rendererData || a_ranges.empty())
			return Tables::kSlotFree;
		std::uint32_t first = Tables::kSlotFree, previous = Tables::kSlotFree;
		for (const auto& range : a_ranges) {
			GeometrySource source;
			source.key = reinterpret_cast<const RE::BSGraphics::TriShape*>(range.key);
			source.shape = a_geometry.key;
			source.vertexBuffer = a_geometry.vertexBuffer;
			source.indexBuffer = a_geometry.indexBuffer;
			source.vertexDesc = a_geometry.vertexDesc;
			source.vertexCount = a_geometry.vertexCount;
			source.indexCount = range.indexCount;
			source.firstIndex = range.firstIndex;
			const std::uint32_t slot = range.key ? ResolveGeometrySource(source) : Tables::kSlotFree;
			if (slot == Tables::kSlotFree)
				return Tables::kSlotFree;
			if (previous == Tables::kSlotFree) {
				first = slot;
			} else {
				if (tables.geometries[previous].nextRange != slot) {
					tables.geometries[previous].nextRange = slot;
					tables.NoteGeometry(previous);
				}
				IndexLink(previous, slot);
			}
			previous = slot;
		}
		if (tables.geometries[previous].nextRange != kNoNextRange) {
			tables.geometries[previous].nextRange = kNoNextRange;
			tables.NoteGeometry(previous);
		}
		return first;
	}

	std::uint32_t Coordinator::ResolveLayerGeometrySlot(const SceneCapture::GeometryRecord& a_geometry)
	{
		// The engine draws every pass of a skinned shape by its skin's partitions (BSBatchRenderer::RenderPassImmediately, AE 107644, and
		// NiSkinPartition::Unk_25), a layer's too, so it covers the whole shape.
		if (a_geometry.mesh)
			return ResolveGeometrySlot(a_geometry);
		// Any other shape as the engine's hint-12 draw (AE 77264): the second index list (altIndexBuffer) as R16, from index 0.
		if (!a_geometry.rendererData || !a_geometry.altIndexBuffer || !a_geometry.altPrimCount)
			return Tables::kSlotFree;
		GeometrySource source;
		source.key = static_cast<const RE::BSGraphics::TriShape*>(a_geometry.altIndexList);
		source.shape = a_geometry.key;
		source.vertexBuffer = a_geometry.vertexBuffer;
		source.indexBuffer = a_geometry.altIndexBuffer;
		source.vertexDesc = a_geometry.vertexDesc;
		source.vertexCount = a_geometry.vertexCount;
		source.indexCount = a_geometry.altPrimCount * 3;
		source.lodEnds = { a_geometry.levelEnds[1][0] * 3u, a_geometry.levelEnds[1][1] * 3u };
		source.layer = true;
		return ResolveGeometrySource(source);
	}

	void Coordinator::NoteClampedIndices(const GeometrySource& a_source, std::uint32_t a_drawn, std::uint64_t a_indexBytes)
	{
		const void* shape = a_source.shape;
		if (!shape || !clampedShapes.insert(shape).second)
			return;
		logger::warn("[DCLF] '{}' under '{}' asks for indices {}+{} of a buffer with {}: {} are drawn, the rest are not in its mesh", NameOf(shape),
			NameOf(mirror.Parent(shape)), a_source.firstIndex, a_source.indexCount, a_indexBytes / sizeof(std::uint16_t), a_drawn);
	}

	std::uint32_t Coordinator::ResolveGeometrySource(const GeometrySource& a_source)
	{
		const GeometryKey slotKey = a_source.SlotKey();
		auto geometryIt = geometryIndex.find(slotKey);
		const bool newGeometry = geometryIt == geometryIndex.end();
		// A slot whose buffers had no view yet, or a palette moved to other buffers. Any other key names its buffers.
		const bool staleGeometry = !newGeometry &&
		                           (tables.geometries[geometryIt->second].vertexAddress == 0 ||
									   tables.geometries[geometryIt->second].firstIndex != a_source.firstIndex ||
									   tables.geometries[geometryIt->second].indexCount != a_source.DrawnIndices(tables.geometries[geometryIt->second].indexBytes) ||
									   !tables.geometryImports[geometryIt->second].vertexOwner || !tables.geometryImports[geometryIt->second].indexOwner ||
									   tables.geometries[geometryIt->second].vertexBuffer != a_source.vertexBuffer ||
									   tables.geometries[geometryIt->second].indexBuffer != a_source.indexBuffer);
		if (newGeometry || staleGeometry) {
			// The graph reads the buffers in place, so the leases keep them there while the slot lives.
			auto vertexLease = GpuResources::Acquire(a_source.vertexBuffer);
			auto indexLease = vertexLease ? GpuResources::Acquire(a_source.indexBuffer) : std::nullopt;
			if (!vertexLease || !indexLease) {
				// Nothing inserted, so the next object sharing this TriShape asks again. The refusal is final except for a plugin's buffer that was
				// never written (ScheduleEventEntries).
				if (staleGeometry) {
					const std::uint32_t slot = geometryIt->second;
					FreeGeometrySlot(slot);
					freedGeometry.push_back(slot);
					slotsFreedThisFrame = true;
				}
				return Tables::kSlotFree;
			}
			GeometryBuffers record;
			record.vertexBuffer = a_source.vertexBuffer;
			record.indexBuffer = a_source.indexBuffer;
			record.vertexDesc = a_source.vertexDesc;
			// The desc's low nibble, in dwords.
			record.vertexStride = static_cast<std::uint32_t>(record.vertexDesc & 0xFu) * 4u;
			record.vertexCount = a_source.vertexCount;
			record.indexCount = a_source.indexCount;
			record.firstIndex = a_source.firstIndex;
			if (!vertexLease->buffer.ref || !indexLease->buffer.ref) {
				static std::atomic<bool> logged{ false };
				if (!logged.exchange(true))
					logger::warn("[DCLF] a geometry's buffers resolved without a buffer view ref (vertex slot {}, index slot {}): its objects are not drawn",
						vertexLease->buffer.ref.viewSlot, indexLease->buffer.ref.viewSlot);
			} else {
				record.vertexAddress = vertexLease->buffer.address;
				record.vertexRef = vertexLease->buffer.ref;
				record.vertexBytes = vertexLease->buffer.size;
				record.indexAddress = indexLease->buffer.address;
				record.indexRef = indexLease->buffer.ref;
				record.indexBytes = indexLease->buffer.size;
				record.indexContents = indexLease->contents;
				record.indexCount = a_source.DrawnIndices(record.indexBytes);
				if (record.indexCount != a_source.indexCount)
					NoteClampedIndices(a_source, record.indexCount, record.indexBytes);
			}
			record.lodEnds = ClampLodEnds(a_source.lodEnds, record.indexCount);
			const std::uint32_t slot = staleGeometry ? geometryIt->second : AllocateGeometrySlot();
			// Other objects' draws copied the old record, so the delta walk re-evaluates the ones it kept.
			if (staleGeometry) {
				refreshedGeometry.push_back(slot);
				bufferSlots.Remove(slot, tables.geometryImports[slot].vertexContents, tables.geometries[slot].indexContents);
			}
			tables.geometries[slot] = record;
			bufferSlots.Add(slot, vertexLease->contents, record.indexContents);
			// Publications still out name the old buffers.
			for (auto* owner : { &tables.geometryImports[slot].vertexOwner, &tables.geometryImports[slot].indexOwner })
				if (*owner)
					retirement.Open().imports.push_back(std::move(*owner));
			tables.geometryImports[slot] = { vertexLease->contents, vertexLease->owner, indexLease->owner };
			tables.NoteGeometry(slot);
			tables.geometrySlotKey[slot] = slotKey;
			tables.geometryLayerKey[slot] = a_source.layer ? 1 : 0;
			if (!staleGeometry)
				geometryIt = geometryIndex.emplace(slotKey, slot).first;
			DCLF::Diagnostics::Notify(DCLF::Diagnostics::MeshSlotWritten{ a_source.shape, ~0u, slot, tables.geometries[slot], tables.geometryImports[slot].vertexOwner });
		}
		return geometryIt->second;
	}

	void Coordinator::IndexObjectHead(std::uint32_t a_object, std::uint32_t a_head)
	{
		if (objectHead.size() <= a_object) {
			objectHead.resize(std::size_t(a_object) + 1, kNoNextRange);
			objectHeadAt.resize(std::size_t(a_object) + 1, 0);
		}
		const std::uint32_t old = objectHead[a_object];
		if (old == a_head)
			return;
		if (old != kNoNextRange)
			if (const auto it = headObjects.find(old); it != headObjects.end()) {
				auto& list = it->second;
				const std::uint32_t at = objectHeadAt[a_object];
				if (at < list.size() && list[at] == a_object) {
					list[at] = list.back();
					objectHeadAt[list[at]] = at;
					list.pop_back();
				}
				if (list.empty())
					headObjects.erase(it);
			}
		auto& list = headObjects[a_head];
		objectHead[a_object] = a_head;
		objectHeadAt[a_object] = static_cast<std::uint32_t>(list.size());
		list.push_back(a_object);
	}

	void Coordinator::IndexLink(std::uint32_t a_from, std::uint32_t a_to)
	{
		if (a_to == kNoNextRange)
			return;
		auto& from = linkedFrom[a_to];
		if (std::find(from.begin(), from.end(), a_from) == from.end())
			from.push_back(a_from);
	}

	void Coordinator::ObjectsUnder(const std::vector<std::uint32_t>& a_slots, bool a_chains, std::vector<std::uint32_t>& a_out) const
	{
		// Back along the links still pointing at a slot. An entry whose link moved on is skipped.
		std::vector<std::uint32_t> heads(a_slots.begin(), a_slots.end());
		if (a_chains) {
			ankerl::unordered_dense::set<std::uint32_t> seen(a_slots.begin(), a_slots.end());
			for (std::size_t i = 0; i < heads.size(); ++i) {
				const std::uint32_t g = heads[i];
				const auto it = linkedFrom.find(g);
				if (it == linkedFrom.end())
					continue;
				for (const std::uint32_t from : it->second)
					if (from < tables.geometries.size() && tables.geometries[from].nextRange == g && seen.insert(from).second)
						heads.push_back(from);
			}
		}
		a_out.clear();
		for (const std::uint32_t head : heads)
			if (const auto it = headObjects.find(head); it != headObjects.end())
				a_out.insert(a_out.end(), it->second.begin(), it->second.end());
		SortUnique(a_out);
	}

	void Coordinator::Schedule(Tracked& a_tracked)
	{
		if (a_tracked.scheduledWalk == walkSerial)
			return;
		a_tracked.scheduledWalk = walkSerial;
		order.push_back(&a_tracked);
	}

	Coordinator::ShadowInputs Coordinator::ShadowInputsOf(std::uint32_t a_slot) const
	{
		const auto& object = tables.objects[a_slot];
		if (object.flags & kObjectFree)
			return {};
		return { tables.shadowDiffuse[a_slot], object.geometryIndex < tables.geometries.size() ? tables.geometries[object.geometryIndex].vertexDesc : 0,
			tables.shadowTechnique[a_slot], object.flags & (kObjectNoShadow | kObjectTwoSided),
			{ tables.occlusionTechnique[kOcclusionSky][a_slot], tables.occlusionTechnique[kOcclusionPrecipitation][a_slot] } };
	}

	bool Coordinator::RootMoves(const RE::NiAVObject* a_root, const bool* a_now)
	{
		// Only a reference's root. A multibound's bound is its shape's, and actors are never tested.
		const auto* record = a_root ? mirror.Node(a_root) : nullptr;
		if (!record || !record->userData)
			return false;
		// Kept until an event under the root or its last dependent leaving forgets it.
		const auto [motion, inserted] = rootMotion.try_emplace(a_root, false);
		if (inserted) {
			motion->second = a_now ? *a_now : RootMovesNow(a_root);
			if (motion->second && movingRoots.try_emplace(a_root, MovingRoot{ static_cast<const RE::TESObjectREFR*>(record->userData), FindCategoryNode(const_cast<RE::NiAVObject*>(a_root), nullptr) }).second)
				placementRootsTouched.push_back(a_root);
		}
		return motion->second;
	}

	bool Coordinator::RootMovesNow(const RE::NiAVObject* a_root) const
	{
		const auto* root = a_root ? mirror.Node(a_root) : nullptr;
		if (!root || !root->userData)
			return false;
		bool moves = false;
		ForEachMirror(mirror, a_root, [&](const void* a_key, const SceneCapture::NodeRecord& a_record) {
			if (a_record.controllers || a_record.body)
				moves = true;
			else if (a_record.kind & SceneCapture::kKindGeometry)
				// A skin's bound follows its bones, which move with no controller or body on the chain.
				if (const auto* geometry = mirror.Geometry(a_key))
					moves = geometry->skin != nullptr;
			return !moves;
		});
		return moves;
	}

	void Coordinator::ListDependents(RE::BSGeometry* a_geometry, Tracked& a_tracked)
	{
		const auto leaf = mirror.Leaf(a_geometry);
		std::array<const void*, Tracked::kPropertyListings> keys{};
		if (leaf.geometry) {
			keys[Tracked::kListedProperty] = leaf.geometry->property;
			keys[Tracked::kListedAlpha] = leaf.geometry->alpha;
			keys[Tracked::kListedLayerProperty] = leaf.geometry->Layer();
		}
		// The weather rewrites the shared external emittance colour in place, so it is followed by emittance events.
		const auto* lighting = SceneCapture::LeafView::Lighting(leaf.property);
		const auto* port = SceneCapture::LeafView::Port(leaf.property);
		if (lighting && (lighting->flags & static_cast<std::uint64_t>(RE::BSShaderProperty::EShaderPropertyFlag::kExternalEmittance)))
			keys[Tracked::kListedEmittance] = lighting->emissive;
		else if (port && Extensions::PortRules(port->port).emissiveAlwaysListed)
			keys[Tracked::kListedEmittance] = port->emissive;
		// The fade node crossing 1 changes the synthetic pass.
		const auto* fadeRecord = lighting && lighting->fadeNode ? leaf.FadeNodeOf(lighting) : nullptr;
		if (fadeRecord)
			keys[Tracked::kListedFadeNode] = fadeRecord->key;
		// Every key it no longer reads goes first, since a property can move from the layer to the base.
		auto& listings = a_tracked.propertyListings;
		for (std::size_t i = 0; i < keys.size(); ++i)
			if (listings[i].key != keys[i])
				propertyDependents.Set(listings[i], nullptr, a_geometry);
		for (std::size_t i = 0; i < keys.size(); ++i)
			propertyDependents.Set(listings[i], keys[i], a_geometry);
		ListEffectData(a_geometry, lighting && lighting->effectData);
	}

	void Coordinator::ListEffectData(RE::BSGeometry* a_geometry, bool a_has)
	{
		if (a_has) {
			if (const auto it = tracked.find(a_geometry); it != tracked.end() && effectDataShapes.try_emplace(a_geometry, it->second.geometry).second)
				effectDataShapesChanged = true;
		} else if (const auto it = effectDataShapes.find(a_geometry); it != effectDataShapes.end()) {
			HandBack(std::move(it->second));
			effectDataShapes.erase(it);
			effectDataShapesChanged = true;
		}
	}

	void Coordinator::PublishEffectData()
	{
		if (!std::exchange(effectDataShapesChanged, false))
			return;
		std::shared_ptr<EffectDataShapes::List> list;
		if (!effectDataShapes.empty()) {
			list = std::make_shared<EffectDataShapes::List>();
			list->shapes.reserve(effectDataShapes.size());
			for (const auto& [key, shape] : effectDataShapes)
				list->shapes.push_back(shape);
		}
		EffectDataShapes::Publish(std::move(list));
	}

	void Coordinator::UnlistDependents(RE::BSGeometry* a_geometry, Tracked& a_tracked, bool a_root)
	{
		for (auto& listing : a_tracked.propertyListings)
			propertyDependents.Set(listing, nullptr, a_geometry);
		if (a_root)
			UnlistHiddenChain(a_geometry, a_tracked);
		if (a_root && a_tracked.listedRoot) {
			MarkListedRootDirty(a_tracked.listedRoot);
			TouchPlacedDependent(a_tracked.listedRoot, a_geometry);
			rootDependents.Remove(a_tracked.listedRoot, a_geometry);
			if (rootDependents.Find(a_tracked.listedRoot)) {
				dirtyRoots.push_back(a_tracked.listedRoot);
			} else {
				rootMotion.erase(a_tracked.listedRoot);
				if (movingRoots.erase(a_tracked.listedRoot) + stillRoots.erase(a_tracked.listedRoot))
					placementRootsTouched.push_back(a_tracked.listedRoot);
				if (const auto reference = rootReference.find(a_tracked.listedRoot); reference != rootReference.end()) {
					if (const auto back = referenceRoot.find(reference->second); back != referenceRoot.end() && back->second == a_tracked.listedRoot)
						referenceRoot.erase(back);
					rootReference.erase(reference);
				}
			}
			ReleaseRootOwner(a_tracked.listedRoot);
			a_tracked.listedRoot = nullptr;
		}
	}

	bool Coordinator::OwnRoot(const RE::NiAVObject* a_root)
	{
		// An unheld root is never owned. The engine frees it when its count drops, and an owner would keep it alive for good.
		if (const auto unheld = alwaysRenderRoots.find(a_root); unheld != alwaysRenderRoots.end() && !unheld->second.root)
			return false;
		auto& owner = rootOwners[a_root];
		if (owner)
			return true;
		// Never a reference from a key alone.
		if ((owner = Pinned(a_root)))
			return true;
		rootOwners.erase(a_root);
		return false;
	}

	void Coordinator::ReleaseRootOwner(const RE::NiAVObject* a_root)
	{
		if (!a_root || rootDependents.Find(a_root))
			return;
		if (const auto it = rootOwners.find(a_root); it != rootOwners.end()) {
			HandBack(std::move(it->second));
			rootOwners.erase(it);
		}
	}

	RE::NiPointer<RE::NiAVObject> Coordinator::OwnedRoot(const RE::NiAVObject* a_root)
	{
		if (!a_root)
			return nullptr;
		if (const auto it = rootOwners.find(a_root); it != rootOwners.end())
			return it->second;
		if (!std::exchange(unownedRootLogged, true))
			logger::error("[DCLF] a root no dependents list names was handed out (its reference would be made from a key); left out");
		return nullptr;
	}

	void Coordinator::Reclassify(Tracked& a_tracked)
	{
		a_tracked.candidateFrame = 0;
		Schedule(a_tracked);
	}

	bool Coordinator::PlacementMatters(const Tracked& a_tracked)
	{
		const auto reason = a_tracked.candidateReason;
		return a_tracked.slot != kNoObjectSlot || a_tracked.candidateFrame == 0 || reason == Ineligible::None || reason == Ineligible::Hidden ||
		       reason == Ineligible::Switch;
	}

	void Coordinator::ScheduleRoot(const RE::NiAVObject* a_root, bool a_whole)
	{
		const auto* dependents = rootDependents.Find(a_root);
		if (!a_whole) {
			// Read the root's motion again, and reclassify the dependents only if the verdict changed.
			const auto motion = rootMotion.find(a_root);
			if (motion == rootMotion.end() || RootMovesNow(a_root) == motion->second)
				return;
		}
		rootMotion.erase(a_root);
		if (movingRoots.erase(a_root))
			placementRootsTouched.push_back(a_root);
		if (!dependents)
			return;
		for (auto* geometry : *dependents)
			if (const auto entry = tracked.find(geometry); entry != tracked.end() && PlacementMatters(entry->second))
				Reclassify(entry->second);
	}

	void Coordinator::MoveBucket(Tracked& a_tracked, Ineligible a_bucket)
	{
		const std::uint8_t bucket = a_bucket == Ineligible::Count ? Tracked::kNoBucket : static_cast<std::uint8_t>(a_bucket);
		if (a_tracked.bucket == bucket)
			return;
		if (a_tracked.bucket != Tracked::kNoBucket && buckets[a_tracked.bucket])
			--buckets[a_tracked.bucket];
		if (bucket != Tracked::kNoBucket)
			++buckets[bucket];
		a_tracked.bucket = bucket;
	}

	std::uint32_t Coordinator::MoverTraitsOf(bool a_entryClassTrait, bool a_actorOwned, const RE::NiNode* a_categoryNode, const RE::BSGeometry& a_geometry) const
	{
		// A static reference never moves in place, so what moves is actor-owned, controller-animated or Havok-simulated.
		std::uint32_t traits = 0;
		traits |= a_entryClassTrait ? kTraitEntryClass : 0u;
		traits |= a_actorOwned ? kTraitActor : 0u;
		const auto leaf = mirror.Leaf(&a_geometry);
		traits |= leaf.Skinned() ? kTraitSkin : 0u;
		// A geometry type whose objects change every frame unseen by the walk, such as a particle system, is a mover.
		if (leaf.geometry && Extensions::GeometryTypeMoves(leaf.geometry->type))
			traits |= kTraitMoves;
		// The forward sort reads an ordered node's live bound, which other children move.
		const bool orderedLeaf = Eligibility::OrderedLeaf(leaf);
		const void* key = &a_geometry;
		for (const auto* record = leaf.node; record; key = record->parent, record = record->parent ? mirror.Node(record->parent) : nullptr) {  // lifetime-ok: the mirror's records, keys
			if (record->controllers || record->body || (orderedLeaf && (record->kind & SceneCapture::kKindOrdered))) {
				traits |= kTraitMoves;
				break;
			}
			if (key == a_categoryNode)
				break;
		}
		return traits;
	}

	std::uint32_t Coordinator::MoverTraitsMerged(const Tracked& a_tracked, const EvalResult& a_result)
	{
		if (!a_result.mayRecord)
			return 0;
		std::uint32_t traits = a_result.traits;
		if (!(traits & kTraitEntryClass) && !a_tracked.actorOwned && a_tracked.entryRoot) {
			const bool* now = a_tracked.entryRoot == a_result.rootCandidate ? &a_result.rootMovesNow : nullptr;
			if (RootMoves(a_tracked.entryRoot, now))
				traits |= kTraitRootMoves;
		}
		// The root pass covers a motion that is the root's alone, and a face shape's component follows its positions.
		return traits == kTraitRootMoves || traits == kTraitEntryClass ? 0u : traits;
	}

	void Coordinator::EvaluateEntry(std::size_t a_index, RootMotion& a_rootMotion, EvalResult& a_out) const
	{
		const Tracked& entry = *order[a_index];
		RE::BSGeometry* geometry = entry.geometry.get();
		EvaluateWrite(geometry, entry, a_out);
		EvaluateClassified(geometry, entry, a_rootMotion, a_out);
	}

	void Coordinator::EvaluateClassified(RE::BSGeometry* geometry, const Tracked& a_tracked, RootMotion& a_rootMotion, EvalResult& a_out) const
	{
		const auto& entry = a_tracked;
		const auto& d = a_out.delta;
		const std::uint32_t candidateFrame = a_out.write == EvalResult::Write::NoLeaf ? 0u :
		                                     d.candidateSet                           ? d.candidateFrame :
		                                                                                entry.candidateFrame;
		const Ineligible reason = d.candidateSet ? d.candidateReason : entry.candidateReason;
		a_out.classified = candidateFrame == PassStamp();
		if (a_out.classified) {
			const Api::EntryClass entryClass = d.entryClassSet ? d.entryClass : entry.entryClass;
			const bool actorOwned = d.ownerSet ? d.actorOwned : entry.actorOwned;
			a_out.traits = MoverTraitsOf(PerFrameEntryClass(entryClass), actorOwned, entry.categoryNode, *geometry);
			// A hidden part the focus shadow draws is written like any other shadow-only caster, so its palette follows its motion.
			a_out.mayRecord = reason == Ineligible::None || Eligibility::ShadowOnlyCaster(reason, a_out.leaf) || a_out.focusOnly;
			if (a_out.mayRecord && !(a_out.traits & kTraitEntryClass) && !actorOwned) {
				a_out.rootCandidate = entry.entryRoot;
				if (a_out.rootCandidate) {
					const auto [motion, inserted] = a_rootMotion.try_emplace(a_out.rootCandidate, false);
					if (inserted)
						motion->second = RootMovesNow(a_out.rootCandidate);
					a_out.rootMovesNow = motion->second;
				}
			}
			a_out.moveKey = MoveKeyOf(*geometry, entry.categoryNode);
		}
	}

	void Coordinator::MergeEntry(std::size_t a_index, EvalResult& a_result)
	{
		Tracked& entry = *order[a_index];
		RE::BSGeometry* geometry = entry.geometry.get();
		auto& r = a_result;
		const std::uint32_t slotBefore = entry.slot;
		const bool hadSlot = slotBefore != kNoObjectSlot;
		const Tables::Columns columnsBefore = hadSlot ? tables.ColumnsOf(slotBefore) : Tables::Columns{};
		const Ineligible reasonBefore = entry.candidateReason;
		Ineligible bucket = Ineligible::Count;
		const bool written = MergeWrite(geometry, entry, r, bucket).IsDrawn();
		MoveBucket(entry, bucket);
		if (written) {
			WalkPlan().written.push_back(PlanItemOf(geometry, entry));
			if (entry.slot == slotBefore)
				tables.NoteWrite(entry.slot, columnsBefore);
			else
				tables.NoteChange(entry.slot, kChangeAll);
		} else if (entry.slot != kNoObjectSlot) {
			if (bucket == Ineligible::Hidden)
				HoldHiddenPipeline(geometry, entry.slot);
			ReleaseObjectSlot(entry);
		}
		if (hadSlot != (entry.slot != kNoObjectSlot) || reasonBefore != entry.candidateReason || written)
			MarkListedRootDirty(entry.entryRoot);
		for (const std::uint32_t slot : { slotBefore, entry.slot })
			if (slot != kNoObjectSlot)
				shadowDirtySlots.push_back(slot);
		ListDependents(geometry, entry);
		if (entry.candidateFrame == PassStamp()) {
			assert(r.classified);
			entry.moverTraits = MoverTraitsMerged(entry, r);
			entry.moveKey = r.moveKey;
			// Statics as well as actors.
			ListHiddenChain(geometry, entry);
		}
		TouchPlacedDependent(entry.listedRoot, geometry);
		NoteMover(geometry, entry);
	}

	void Coordinator::EvaluateRound(std::size_t a_first)
	{
		if (a_first >= order.size())
			return;
		const std::size_t count = order.size() - a_first;
		evalResults.clear();
		evalResults.resize(count);
		// Witnesses that nothing writes the mirror or the tracked set while evaluations read them.
		[[maybe_unused]] const std::uint64_t mirrorWrites = mirror.Writes();
		[[maybe_unused]] const std::uint64_t layout = trackedLayout;
		if (UsePool(count)) {
			EvaluateStreamed(a_first);
		} else {
			{
				DCLF_ZONE("CS.DCLF.Scene.EvaluateFanout");
				RootMotion motion;
				for (std::size_t i = 0; i < count; ++i)
					EvaluateEntry(a_first + i, motion, evalResults[i]);
			}
			DCLF_ZONE("CS.DCLF.Scene.EvaluateMerge");
			for (std::size_t i = 0; i < count; ++i)
				MergeEntry(a_first + i, evalResults[i]);
		}
		assert(mirror.Writes() == mirrorWrites && trackedLayout == layout);
	}

	void Coordinator::EvaluateStreamed(std::size_t a_first)
	{
		// Chunk k merges as soon as it is ready while this thread evaluates or waits. Safe because a merge writes only state no evaluation reads.
		// A late helper finds every chunk claimed and touches only the shared Shards.
		DCLF_ZONE("CS.DCLF.Scene.EvaluateStream");
		struct Shards
		{
			explicit Shards(std::size_t a_chunks) :
				ready(a_chunks), chunks(a_chunks) {}
			std::atomic<std::size_t> next{ 0 };
			std::vector<std::atomic<std::uint8_t>> ready;
			std::size_t chunks = 0;
			std::function<void(std::size_t)> run;
			std::atomic<bool> failed{ false };
			std::exception_ptr error;  // the first chunk's that threw, written before its ready flag
			void RunOne(std::size_t a_chunk)
			{
				try {
					run(a_chunk);
				} catch (...) {
					bool expected = false;
					if (failed.compare_exchange_strong(expected, true, std::memory_order_acq_rel))
						error = std::current_exception();
				}
				ready[a_chunk].store(1, std::memory_order_release);
				ready[a_chunk].notify_all();
			}
			void Work()
			{
				for (std::size_t chunk = next.fetch_add(1, std::memory_order_relaxed); chunk < chunks; chunk = next.fetch_add(1, std::memory_order_relaxed))
					RunOne(chunk);
			}
		};
		const std::size_t count = evalResults.size();
		const std::size_t chunks = (count + kFanoutGrain - 1) / kFanoutGrain;
		auto shards = std::make_shared<Shards>(chunks);
		shards->run = [this, a_first, count, results = evalResults.data()](std::size_t a_chunk) {
			const std::size_t begin = a_chunk * kFanoutGrain;
			const std::size_t end = std::min(count, begin + kFanoutGrain);
			RootMotion motion;
			ShardScope scope(*this, true);
			for (std::size_t i = begin; i < end; ++i)
				EvaluateEntry(a_first + i, motion, results[i]);
		};
		const std::size_t helpers = std::min<std::size_t>(chunks - 1, ::RenderGraph::Frame::SharedExecutor().Workers());
		for (std::size_t h = 0; h < helpers; ++h)
			if (!::RenderGraph::Frame::SharedExecutor().Dispatch(::RenderGraph::Frame::DetachedScope(), ::RenderGraph::Frame::Executor::Preparation, org::async::TaskDispatch::Cpu, "CS.DCLF.Scene.EvaluateShards",
					[shards](const org::async::TaskContext&) { shards->Work(); }))
				break;  // this thread takes what no helper does
		for (std::size_t k = 0; k < chunks; ++k) {
			while (!shards->ready[k].load(std::memory_order_acquire)) {
				if (const std::size_t chunk = shards->next.fetch_add(1, std::memory_order_relaxed); chunk < chunks)
					shards->RunOne(chunk);
				else
					shards->ready[k].wait(0, std::memory_order_acquire);
			}
			// After a chunk threw, claimed chunks still finish and nothing more is merged.
			if (shards->failed.load(std::memory_order_acquire))
				continue;
			const std::size_t end = std::min(count, (k + 1) * kFanoutGrain);
			for (std::size_t i = k * kFanoutGrain; i < end; ++i)
				MergeEntry(a_first + i, evalResults[i]);
		}
		if (shards->failed.load(std::memory_order_acquire))
			std::rethrow_exception(shards->error);
	}

	void Coordinator::DeltaWalk()
	{
		TracyCZoneN(scheduleZone, "CS.DCLF.Scene.Schedule", true);
		const bool full = fullEvaluation;
		// Before a full evaluation drops the node events, which name movers too.
		DrainMoveEvents();
		DrainHiddenEvents();
		if (full) {
			shadowIndexNeedsRebuild = true;
			shadowDirtySlots.clear();
		}
		++walkSerial;
		ComponentsWalkBegun();
		if (full) {
			ScheduleFullEvaluation();
		} else {
			order.clear();
			ScheduleEventEntries();
		}
		TracyCZoneEnd(scheduleZone);
		{
			DCLF_ZONE("CS.DCLF.Scene.SwitchEvents");
			ApplySwitchesSelected(full);
		}
		{
			DCLF_ZONE("CS.DCLF.Scene.Evaluate");
			EvaluateRound(0);
		}
		FinishDeltaWalk();
		if (full) {
			DCLF_ZONE("CS.DCLF.Scene.ObjectSweep");
			SweepObjectSlots();
		}
		{
			DCLF_ZONE("CS.DCLF.Scene.EntryRoots");
			UpdateEntryRoots(full);
		}
#if !defined(CS_RELEASE_PROFILE)
		if (full)
			AuditRelations();
#endif
		{
			DCLF_ZONE("CS.DCLF.Scene.FaceWalk");
			ComponentsWalkEnded();
		}
		stats.ineligible = buckets;
	}

	void Coordinator::ScheduleFullEvaluation()
	{
		// After a reset, a load or a live toggle nothing kept can be trusted.
		fullEvaluation = false;
		ComponentsScheduling(true);
		pendingEvaluation.clear();
		propertyChanged.clear();
		HandBack(nodeChanged);
		dirtyRoots.clear();
		propertyDependents.Clear();
		rootMotion.clear();
		movingRoots.clear();
		moverSet.clear();
		stillRoots.clear();
		placementDirty = true;
		mirrorMotionNodes.clear();
		mirrorSkinGeometries.clear();
		hiddenDependents.Clear();
		tables.InvalidateChangeLog();
		buckets = {};
		order.clear();
		order.reserve(tracked.size());
		for (auto& [geometry, entry] : tracked) {
			entry.bucket = Tracked::kNoBucket;
			// Only a classification lists the hidden chain and finds the moving root again, both cleared above.
			entry.candidateFrame = 0;
			entry.scheduledWalk = walkSerial;
			order.push_back(&entry);
		}
	}

	void Coordinator::ScheduleEventEntries()
	{
		// A plugin's buffer has no pool copy before the plugin's first write to it, and only the write says when a refused object can be tried again.
		if (const auto writes = ::RenderGraph::Engine::Buffers::PluginGeometry::FirstWrites();
			std::exchange(pluginFirstWrites, writes) != writes && buckets[static_cast<std::size_t>(Ineligible::UnstableBuffer)]) {
			for (auto& [geometry, entry] : tracked)
				if (entry.bucket == static_cast<std::uint8_t>(Ineligible::UnstableBuffer))
					Schedule(entry);
		}
		for (auto* geometry : pendingEvaluation)
			if (const auto it = tracked.find(geometry); it != tracked.end())
				Schedule(it->second);
		pendingEvaluation.clear();
		ComponentsScheduling(false);
		for (const void* key : propertyChanged) {
			const auto* dependents = propertyDependents.Find(key);
			if (!dependents)
				continue;
			for (auto* geometry : *dependents)
				if (const auto it = tracked.find(geometry); it != tracked.end())
					Reclassify(it->second);
		}
		propertyChanged.clear();
		for (const void* node : mirrorMotionNodes)
			ApplyMotionUpdate(node);
		mirrorMotionNodes.clear();
		for (const void* key : mirrorSkinGeometries)
			if (const auto it = tracked.find(static_cast<RE::BSGeometry*>(const_cast<void*>(key))); it != tracked.end())
				Reclassify(it->second);
		mirrorSkinGeometries.clear();
		std::sort(nodeChanged.begin(), nodeChanged.end(), [](const auto& a_left, const auto& a_right) { return a_left.get() < a_right.get(); });
		nodeChanged.erase(std::unique(nodeChanged.begin(), nodeChanged.end()), nodeChanged.end());
		for (auto& node : nodeChanged)
			ApplyNodeEvent(node.get());
		HandBack(nodeChanged);
		SortUnique(dirtyRoots);
		for (const auto* root : dirtyRoots)
			ScheduleRoot(root, false);
		dirtyRoots.clear();
	}

	void Coordinator::FinishDeltaWalk()
	{
		// Writing the kept objects that draw a stale geometry slot again resolves it.
		TracyCZoneN(scanZone, "CS.DCLF.Scene.GeometryScan", true);
		const std::size_t second = order.size();
		ScheduleStaleGeometry();
		TracyCZoneEnd(scanZone);
		TracyCZoneN(roundsZone, "CS.DCLF.Scene.LaterRounds", true);
		EvaluateRound(second);
		// Every kept object drawing a slot re-resolved in place copied the old record.
		if (!refreshedGeometry.empty())
			ScheduleRefreshedGeometry();
		TracyCZoneEnd(roundsZone);

		DCLF_ZONE("CS.DCLF.Scene.ShadowSets");
		tables.liveObjects = tables.CountLive();
		if (shadowIndexNeedsRebuild || !shadowDirtySlots.empty())
			RefreshShadowSets();
	}

	void Coordinator::ScheduleStaleGeometry()
	{
		std::vector<std::uint32_t> stale = std::exchange(freedGeometry, {});
		if (stale.empty())
			return;
		SortUnique(stale);
		const auto drawsStale = [&](std::uint32_t s) {
			if (s >= tables.objects.size())
				return false;
			const auto& object = tables.objects[s];
			if ((object.flags & kObjectFree) || tables.objectSeen[s] == walkSerial)
				return false;
			std::uint32_t g = object.geometryIndex;
			const std::uint32_t links = RangeSlots(tables.drawnRanges[s]);
			for (std::uint32_t link = 0; link < links && g != kNoNextRange; ++link) {
				if (g >= tables.geometries.size() || std::binary_search(stale.begin(), stale.end(), g))
					return true;
				g = tables.geometries[g].nextRange;
			}
			return false;
		};
		std::vector<std::uint32_t> candidates;
		ObjectsUnder(stale, true, candidates);
		for (const std::uint32_t s : candidates) {
			if (!drawsStale(s))
				continue;
			if (const auto it = tracked.find(tables.objectGeometry[s]); it != tracked.end())
				Schedule(it->second);
			else
				FreeObjectSlot(s);
		}
	}

	void Coordinator::FollowMovedGeometry()
	{
		const bool reached = GpuResources::MovedSince(movedGeometry, movedBuffers);
		if (reached && movedBuffers.empty())
			return;
		DCLF_ZONE("CS.DCLF.Scene.FollowMovedGeometry");
		if (reached) {
			bufferSlots.Under(movedBuffers, movedSlots);
		} else {
			movedSlots.clear();
			for (std::uint32_t g = 0; g < tables.geometries.size(); ++g)
				if (tables.geometrySlots.Alive(g))
					movedSlots.push_back(g);
		}
		auto& retired = retirement.Open().imports;
		FollowMovedSlots(GpuResources{}, movedSlots, bufferSlots, tables.geometries, tables.geometryImports, [&](auto&& a_owner) { retired.push_back(std::move(a_owner)); }, [&](std::uint32_t a_slot) { tables.NoteGeometryMoved(a_slot); });
	}

	void Coordinator::ScheduleRefreshedGeometry()
	{
		SortUnique(refreshedGeometry);
		const std::size_t third = order.size();
		std::vector<std::uint32_t> candidates;
		ObjectsUnder(refreshedGeometry, false, candidates);
		for (const std::uint32_t s : candidates) {
			if (s >= tables.objects.size())
				continue;
			const auto& object = tables.objects[s];
			if ((object.flags & kObjectFree) || tables.objectSeen[s] == walkSerial ||
				!std::binary_search(refreshedGeometry.begin(), refreshedGeometry.end(), object.geometryIndex))
				continue;
			if (const auto it = tracked.find(tables.objectGeometry[s]); it != tracked.end())
				Schedule(it->second);
		}
		EvaluateRound(third);
		refreshedGeometry.clear();
	}
}
