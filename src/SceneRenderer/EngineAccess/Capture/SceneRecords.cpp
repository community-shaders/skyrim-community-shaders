// The records' fields: which ones differ and the copy of some. No engine reads, so the scene mirror's test builds this file.

#include "SceneRenderer/EngineAccess/Capture/SceneCapture.h"
#include "SceneRenderer/EngineAccess/SceneClock.h"

#include <cstring>

namespace SceneRenderer::SceneCapture
{
	namespace
	{
		/** @brief For floats, where a NaN equals itself and the zeros differ. */
		template <class T>
		bool OtherBits(const T& a_a, const T& a_b)
		{
			return std::memcmp(&a_a, &a_b, sizeof(T)) != 0;
		}

		template <class T>
		void CopyIf(bool a_named, T& a_to, const T& a_from)
		{
			if (a_named)
				a_to = a_from;
		}
	}

	std::uint32_t NodeRecord::Differ(const NodeRecord& a_o) const
	{
		std::uint32_t d = 0;
		d |= parent != a_o.parent ? kParent : 0u;
		d |= rtti != a_o.rtti ? kRtti : 0u;
		d |= (kind != a_o.kind || gate != a_o.gate) ? kKind : 0u;
		d |= ((flags ^ a_o.flags) & 1u) ? kHidden : 0u;
		d |= ((flags ^ a_o.flags) & RecordFlags(kind)) ? kFlags : 0u;
		d |= (userData != a_o.userData || formType != a_o.formType || formID != a_o.formID || actor != a_o.actor) ? kUserData : 0u;
		d |= controllers != a_o.controllers ? kControllers : 0u;
		d |= body != a_o.body ? kBody : 0u;
		d |= children != a_o.children ? kChildren : 0u;
		d |= (switchIndex != a_o.switchIndex || switchFlags != a_o.switchFlags || switchCurrent != a_o.switchCurrent || switchChild != a_o.switchChild) ? kSwitch : 0u;
		d |= (bsx != a_o.bsx || emittance != a_o.emittance || facts != a_o.facts) ? kExtra : 0u;
		d |= OtherBits(currentFade, a_o.currentFade) ? kFadeCurrent : 0u;
		d |= fadeLevel != a_o.fadeLevel ? kFadeLevel : 0u;
		d |= fadeDoor != a_o.fadeDoor ? kFadeDoor : 0u;
		d |= OtherBits(fadeAmount, a_o.fadeAmount) ? kFadeAmount : 0u;
		d |= OtherBits(fadeNear, a_o.fadeNear) ? kFadeNear : 0u;
		d |= OtherBits(fadeFar, a_o.fadeFar) ? kFadeFar : 0u;
		d |= fade109 != a_o.fade109 ? kFade109 : 0u;
		d |= fadeType != a_o.fadeType ? kFadeType : 0u;
		d |= treeLodSwitch != a_o.treeLodSwitch ? kTreeLodSwitch : 0u;
		d |= captured != a_o.captured ? kCaptured : 0u;
		return d;
	}

	std::uint32_t GeometryRecord::Differ(const GeometryRecord& a_o) const
	{
		std::uint32_t d = 0;
		d |= (type != a_o.type || ownBuffers != a_o.ownBuffers) ? kType : 0u;
		d |= (rendererData != a_o.rendererData || vertexBuffer != a_o.vertexBuffer || indexBuffer != a_o.indexBuffer || vertexDesc != a_o.vertexDesc ||
				 shapeVertexDesc != a_o.shapeVertexDesc ||
				 vertexCount != a_o.vertexCount || triangleCount != a_o.triangleCount || levelEnds != a_o.levelEnds || particles != a_o.particles ||
				 (copyTaken && a_o.copyTaken && !Api::SameCopies(copy, a_o.copy))) ?
		         kRenderer :
		         0u;
		d |= (skin != a_o.skin || skinRtti != a_o.skinRtti || skinPartition != a_o.skinPartition || skinData != a_o.skinData || boneCount != a_o.boneCount ||
				 mesh != a_o.mesh) ?
		         kSkin :
		         0u;
		d |= shown != a_o.shown ? kDismember : 0u;
		d |= property != a_o.property ? kProperty : 0u;
		d |= alpha != a_o.alpha ? kAlpha : 0u;
		d |= (layerProperty != a_o.layerProperty || altIndexList != a_o.altIndexList || altIndexBuffer != a_o.altIndexBuffer || altPrimCount != a_o.altPrimCount) ? kLayer : 0u;
		d |= extraValues != a_o.extraValues ? kExtra : 0u;
		d |= OtherBits(multiParams, a_o.multiParams) ? kMultiParams : 0u;
		d |= ranges != a_o.ranges ? kRanges : 0u;
		return d;
	}

	std::uint32_t PropertyRecord::Differ(const PropertyRecord& a_o) const
	{
		std::uint32_t d = 0;
		d |= rtti != a_o.rtti ? kRtti : 0u;
		d |= flags != a_o.flags ? kFlags : 0u;
		d |= material != a_o.material ? kMaterial : 0u;
		d |= OtherBits(materialAlpha, a_o.materialAlpha) ? kMaterialAlpha : 0u;
		d |= (feature != a_o.feature || contributorBits != a_o.contributorBits || emptyOverlay != a_o.emptyOverlay || diffuseView != a_o.diffuseView ||
				 sourcePath != a_o.sourcePath) ?
		         kMaterialOther :
		         0u;
		d |= fadeNode != a_o.fadeNode ? kFadeNode : 0u;
		d |= emissive != a_o.emissive ? kEmissive : 0u;
		d |= controllers != a_o.controllers ? kControllers : 0u;
		d |= OtherBits(projected, a_o.projected) ? kProjected : 0u;
		d |= OtherBits(landBlend, a_o.landBlend) ? kLandBlend : 0u;
		d |= shadowPasses != a_o.shadowPasses ? kShadowPasses : 0u;
		d |= (effectData != a_o.effectData || blockOut != a_o.blockOut) ? kEffectData : 0u;
		d |= OtherBits(alpha, a_o.alpha) ? kAlphaValue : 0u;
		return d;
	}

	std::uint32_t AlphaRecord::Differ(const AlphaRecord& a_o) const
	{
		return (flags != a_o.flags ? kFlags : 0u) | (threshold != a_o.threshold ? kThreshold : 0u) | (rtti != a_o.rtti ? kRtti : 0u) |
		       (controllers != a_o.controllers ? kControllers : 0u);
	}

	void NodeRecord::Assign(const NodeRecord& a_o, std::uint32_t a_f)
	{
		CopyIf(a_f & kParent, parent, a_o.parent);
		CopyIf(a_f & kRtti, rtti, a_o.rtti);
		if (a_f & kKind) {
			kind = a_o.kind;
			gate = a_o.gate;
		}
		if (a_f & kHidden)
			flags = (flags & ~1u) | (a_o.flags & 1u);
		if (a_f & kFlags)
			flags = (flags & ~RecordFlags(kind)) | (a_o.flags & RecordFlags(kind));
		if (a_f & kUserData) {
			userData = a_o.userData;
			formType = a_o.formType;
			formID = a_o.formID;
			actor = a_o.actor;
		}
		CopyIf(a_f & kControllers, controllers, a_o.controllers);
		CopyIf(a_f & kBody, body, a_o.body);
		CopyIf(a_f & kChildren, children, a_o.children);
		if (a_f & kSwitch) {
			switchIndex = a_o.switchIndex;
			switchFlags = a_o.switchFlags;
			switchCurrent = a_o.switchCurrent;
			switchChild = a_o.switchChild;
		}
		if (a_f & kExtra) {
			bsx = a_o.bsx;
			emittance = a_o.emittance;
			facts = a_o.facts;
		}
		if (a_f & kFadeCurrent) {
			currentFade = a_o.currentFade;
			fadeFlags = a_o.fadeFlags;
		}
		CopyIf(a_f & kFadeLevel, fadeLevel, a_o.fadeLevel);
		CopyIf(a_f & kFadeDoor, fadeDoor, a_o.fadeDoor);
		CopyIf(a_f & kFadeAmount, fadeAmount, a_o.fadeAmount);
		CopyIf(a_f & kFadeNear, fadeNear, a_o.fadeNear);
		CopyIf(a_f & kFadeFar, fadeFar, a_o.fadeFar);
		CopyIf(a_f & kFade109, fade109, a_o.fade109);
		CopyIf(a_f & kFadeType, fadeType, a_o.fadeType);
		CopyIf(a_f & kTreeLodSwitch, treeLodSwitch, a_o.treeLodSwitch);
		CopyIf(a_f & kCaptured, captured, a_o.captured);
		CopyIf(a_f & kName, name, a_o.name);
	}

	void GeometryRecord::Assign(const GeometryRecord& a_o, std::uint32_t a_f)
	{
		if (a_f & kType) {
			type = a_o.type;
			ownBuffers = a_o.ownBuffers;
		}
		if (a_f & kRenderer) {
			rendererData = a_o.rendererData;
			vertexBuffer = a_o.vertexBuffer;
			indexBuffer = a_o.indexBuffer;
			buffersHeld = a_o.buffersHeld;
			vertexDesc = a_o.vertexDesc;
			shapeVertexDesc = a_o.shapeVertexDesc;
			vertexCount = a_o.vertexCount;
			triangleCount = a_o.triangleCount;
			levelEnds = a_o.levelEnds;
			particles = a_o.particles;
			copy = a_o.copy;
		}
		if (a_f & kSkin) {
			skin = a_o.skin;
			skinRtti = a_o.skinRtti;
			skinPartition = a_o.skinPartition;
			skinData = a_o.skinData;
			boneCount = a_o.boneCount;
			mesh = a_o.mesh;
		}
		// The shown flags belong to the skin instance. RaceMenu relinks an overlay onto a new skin instance after an armor change, and
		// the old flags drew only the partitions the armor had left shown.
		CopyIf(a_f & (kSkin | kDismember), shown, a_o.shown);
		CopyIf(a_f & kProperty, property, a_o.property);
		CopyIf(a_f & kAlpha, alpha, a_o.alpha);
		if (a_f & kLayer) {
			layerProperty = a_o.layerProperty;
			altIndexList = a_o.altIndexList;
			altIndexBuffer = a_o.altIndexBuffer;
			altIndexHeld = a_o.altIndexHeld;
			altPrimCount = a_o.altPrimCount;
		}
		CopyIf(a_f & kExtra, extraValues, a_o.extraValues);
		CopyIf(a_f & kMultiParams, multiParams, a_o.multiParams);
		CopyIf(a_f & kRanges, ranges, a_o.ranges);
	}

	void PropertyRecord::Assign(const PropertyRecord& a_o, std::uint32_t a_f)
	{
		if (a_f & kRtti) {
			rtti = a_o.rtti;
			lighting = a_o.lighting;
			port = a_o.port;
		}
		CopyIf(a_f & kFlags, flags, a_o.flags);
		CopyIf(a_f & kMaterial, material, a_o.material);
		CopyIf(a_f & kMaterialAlpha, materialAlpha, a_o.materialAlpha);
		if (a_f & kMaterialOther) {
			feature = a_o.feature;
			contributorBits = a_o.contributorBits;
			sourcePath = a_o.sourcePath;
			emptyOverlay = a_o.emptyOverlay;
			diffuseView = a_o.diffuseView;
			diffuseHeld = a_o.diffuseHeld;
		}
		CopyIf(a_f & kFadeNode, fadeNode, a_o.fadeNode);  // lifetime-ok: a record's own key
		CopyIf(a_f & kEmissive, emissive, a_o.emissive);
		CopyIf(a_f & kControllers, controllers, a_o.controllers);
		CopyIf(a_f & kProjected, projected, a_o.projected);
		CopyIf(a_f & kLandBlend, landBlend, a_o.landBlend);
		CopyIf(a_f & kShadowPasses, shadowPasses, a_o.shadowPasses);
		if (a_f & kEffectData) {
			effectData = a_o.effectData;
			blockOut = a_o.blockOut;
		}
		CopyIf(a_f & kAlphaValue, alpha, a_o.alpha);
		writer = 2;
		writtenFrame = SceneClock::Step();
	}

	void AlphaRecord::Assign(const AlphaRecord& a_o, std::uint32_t a_f)
	{
		CopyIf(a_f & kFlags, flags, a_o.flags);
		CopyIf(a_f & kThreshold, threshold, a_o.threshold);
		CopyIf(a_f & kRtti, rtti, a_o.rtti);
		CopyIf(a_f & kControllers, controllers, a_o.controllers);
	}
}
