// The record captures on the capturing thread, the drawn-roots set and the counters.

#include "SceneRenderer/EngineAccess/Capture/SceneCapture.h"
#include "SceneRenderer/EngineAccess/Capture/AlwaysRender.h"
#include "SceneRenderer/EngineAccess/Capture/LoadedCapture.h"
#include "SceneRenderer/EngineAccess/Capture/NumberHolds.h"
#include "SceneRenderer/EngineAccess/Capture/SceneTracker.h"
#include "SceneRenderer/EngineAccess/Capture/SkinPartitionWatch.h"
#include "SceneRenderer/EngineAccess/Lifetime.h"
#include "SceneRenderer/EngineAccess/SceneClock.h"
#include "SceneRenderer/EngineAccess/Walkers.h"
#include "Snapshot/EngineReads.h"

#include "SceneRenderer/Gpu/MeshDetail.h"
#include "SceneRenderer/Gpu/ScenePublish.h"

#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "Snapshot/CopyGroup.h"
#include "SceneRenderer/Extensions/MaterialPorts.h"
#include "SceneRenderer/Extensions/NodeCaptures.h"
#include "SceneRenderer/Extensions/ObjectContributors.h"
#include "SceneRenderer/Settings/Toggles.h"
#include "SceneRenderer/Shading/MaterialPort.h"
#include "SceneRenderer/Scene/Model/Records.h"
#include "Globals.h"
#include "Utils/D3D.h"

#include <atomic>
#include <bit>
#include <mutex>
#include <unordered_map>
#include <chrono>
#include <cstring>

namespace SceneRenderer::SceneCapture
{
	namespace
	{
		using Engine::At;

		constexpr std::uint32_t kMaxDepth = 64;
		// +0x109 bits written every frame: 0x40 by the cull (FUN_140d1c5f0), 0x20 by strip particles and the cell update pass (FUN_1402b41a0).
		constexpr std::uint8_t kFade109FrameBits = 0x60;

		std::atomic<std::uint64_t> attaches{ 0 }, records{ 0 }, ns{ 0 }, mainThreadCaptures{ 0 }, mainThreadNs{ 0 }, outOfWorld{ 0 };
		std::atomic<std::uint64_t> materialsFreed{ 0 }, materialsUncounted{ 0 };  // Counters
		std::atomic<std::uint32_t> mainThread{ 0 };

		bool NonFixedBody(const RE::NiAVObject& a_object)
		{
			auto* collision = a_object.collisionObject.get();
			auto* ni = collision ? collision->AsBhkNiCollisionObject() : nullptr;
			if (!ni || !ni->body || !ni->body->GetRTTI() || !std::strstr(ni->body->GetRTTI()->GetName(), "RigidBody"))
				return false;
			auto* entity = static_cast<RE::hkpEntity*>(static_cast<RE::hkReferencedObject*>(ni->body->referencedObject.get()));
			return entity && entity->motion.type.get() != RE::hkpMotion::MotionType::kFixed;
		}

		// Read on the capturing thread, never the scene work's.
		std::int32_t BsxOf(const RE::NiNode& a_node)
		{
			static const RE::BSFixedString name{ "BSX" };
			const auto* extra = const_cast<RE::NiNode&>(a_node).GetExtraData(name);
			return extra ? static_cast<std::int32_t>(static_cast<const RE::BSXFlags*>(extra)->value) : -1;
		}

		// The names are built at first use, after install.
		std::array<std::int64_t, kGeometryExtraSlots> ExtraValuesOf(const RE::BSGeometry& a_geometry)
		{
			static const auto names = [] {
				std::vector<RE::BSFixedString> made;
				for (const auto& declared : Extensions::GeometryExtraNames())
					made.emplace_back(declared.c_str());
				return made;
			}();
			std::array<std::int64_t, kGeometryExtraSlots> values;
			values.fill(GeometryRecord::kNoExtra);
			for (std::size_t e = 0; e < names.size(); ++e)
				if (const auto* extra = const_cast<RE::BSGeometry&>(a_geometry).GetExtraData(names[e]))
					values[e] = const_cast<RE::NiExtraData*>(extra)->GetRTTI() == globals::rtti::NiIntegerExtraDataRTTI.get() ?
					                static_cast<std::int64_t>(static_cast<std::uint32_t>(static_cast<const RE::NiIntegerExtraData*>(extra)->value)) :
					                GeometryRecord::kWrongExtra;
			return values;
		}

		bool EmittanceOf(const RE::TESObjectREFR& a_reference)
		{
			const auto* source = a_reference.extraList.GetByType<RE::ExtraEmittanceSource>();
			return source && source->source;
		}

		// currentFade (+0x130) with the flags' fade bits (+0xF4), the LOD level (+0x152 & 0xF) and the screen-door byte (+0x154).
		void CaptureFadeState(const RE::NiAVObject& a_node, NodeRecord& a_out)
		{
			a_out.currentFade = At<float>(&a_node, 0x130);
			a_out.fadeFlags = At<std::uint32_t>(&a_node, 0xF4) & ((1u << 14) | (1u << 15));
			a_out.fadeLevel = At<std::uint8_t>(&a_node, 0x152) & 0xF;
			a_out.fadeDoor = At<std::uint8_t>(&a_node, 0x154);
		}

		bool TriShapeType(std::uint8_t a_type)
		{
			using Type = RE::BSGeometry::Type;
			return a_type >= static_cast<std::uint8_t>(Type::kTriShape) && a_type <= static_cast<std::uint8_t>(Type::kParticleShaderDynamicTriShape);
		}

		void Visit(const RE::NiAVObject& a_root, Records& a_out)
		{
			SharedLeaves shared;
			Engine::ForEachLive(&a_root, [&](RE::NiAVObject& a_object, std::uint32_t) {
				if (a_out.pinning)
					a_out.pins.emplace_back(&a_object);
				if (const auto* geometry = a_object.AsGeometry()) {
					CaptureLeaf(*geometry, a_out, a_out.pinning ? &a_out.pins : nullptr, &shared);
					return;
				}
				a_out.nodes.push_back(CaptureNode(a_object));
			});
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
		d |= std::bit_cast<std::uint32_t>(currentFade) != std::bit_cast<std::uint32_t>(a_o.currentFade) ? kFadeCurrent : 0u;
		d |= fadeLevel != a_o.fadeLevel ? kFadeLevel : 0u;
		d |= fadeDoor != a_o.fadeDoor ? kFadeDoor : 0u;
		d |= std::bit_cast<std::uint32_t>(fadeAmount) != std::bit_cast<std::uint32_t>(a_o.fadeAmount) ? kFadeAmount : 0u;
		d |= std::bit_cast<std::uint32_t>(fadeNear) != std::bit_cast<std::uint32_t>(a_o.fadeNear) ? kFadeNear : 0u;
		d |= std::bit_cast<std::uint32_t>(fadeFar) != std::bit_cast<std::uint32_t>(a_o.fadeFar) ? kFadeFar : 0u;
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
				 vertexCount != a_o.vertexCount || triangleCount != a_o.triangleCount || particles != a_o.particles ||
				 (copyTaken && a_o.copyTaken && !Api::SameCopies(copy, a_o.copy))) ?
		         kRenderer :
		         0u;
		d |= (skin != a_o.skin || skinRtti != a_o.skinRtti || skinPartition != a_o.skinPartition || skinData != a_o.skinData || boneCount != a_o.boneCount ||
				 partitions != a_o.partitions) ?
		         kSkin :
		         0u;
		d |= shown != a_o.shown ? kDismember : 0u;
		d |= property != a_o.property ? kProperty : 0u;
		d |= alpha != a_o.alpha ? kAlpha : 0u;
		d |= (layerProperty != a_o.layerProperty || altIndexList != a_o.altIndexList || altIndexBuffer != a_o.altIndexBuffer || altPrimCount != a_o.altPrimCount) ? kLayer : 0u;
		d |= extraValues != a_o.extraValues ? kExtra : 0u;
		d |= std::memcmp(multiParams.data(), a_o.multiParams.data(), sizeof(multiParams)) != 0 ? kMultiParams : 0u;
		d |= ranges != a_o.ranges ? kRanges : 0u;
		return d;
	}

	std::uint32_t PropertyRecord::Differ(const PropertyRecord& a_o) const
	{
		std::uint32_t d = 0;
		d |= rtti != a_o.rtti ? kRtti : 0u;
		d |= flags != a_o.flags ? kFlags : 0u;
		d |= material != a_o.material ? kMaterial : 0u;
		d |= std::bit_cast<std::uint32_t>(materialAlpha) != std::bit_cast<std::uint32_t>(a_o.materialAlpha) ? kMaterialAlpha : 0u;
		d |= (feature != a_o.feature || contributorBits != a_o.contributorBits || diffuseView != a_o.diffuseView) ? kMaterialOther : 0u;
		d |= fadeNode != a_o.fadeNode ? kFadeNode : 0u;
		d |= emissive != a_o.emissive ? kEmissive : 0u;
		d |= controllers != a_o.controllers ? kControllers : 0u;
		d |= std::bit_cast<std::uint32_t>(alpha) != std::bit_cast<std::uint32_t>(a_o.alpha) ? kAlphaValue : 0u;
		d |= std::memcmp(projected.data(), a_o.projected.data(), sizeof(projected)) != 0 ? kProjected : 0u;
		d |= std::memcmp(landBlend.data(), a_o.landBlend.data(), sizeof(landBlend)) != 0 ? kLandBlend : 0u;
		d |= shadowPasses != a_o.shadowPasses ? kShadowPasses : 0u;
		return d;
	}

	std::uint32_t AlphaRecord::Differ(const AlphaRecord& a_o) const
	{
		return (flags != a_o.flags ? kFlags : 0u) | (threshold != a_o.threshold ? kThreshold : 0u) | (rtti != a_o.rtti ? kRtti : 0u) |
		       (controllers != a_o.controllers ? kControllers : 0u);
	}

	void NodeRecord::Assign(const NodeRecord& a_o, std::uint32_t a_f)
	{
		if (a_f & kParent)
			parent = a_o.parent;
		if (a_f & kRtti) {
			rtti = a_o.rtti;
			onVisible = a_o.onVisible;
		}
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
		if (a_f & kControllers)
			controllers = a_o.controllers;
		if (a_f & kBody)
			body = a_o.body;
		if (a_f & kChildren)
			children = a_o.children;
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
		if (a_f & kFadeLevel)
			fadeLevel = a_o.fadeLevel;
		if (a_f & kFadeDoor)
			fadeDoor = a_o.fadeDoor;
		if (a_f & kFadeAmount)
			fadeAmount = a_o.fadeAmount;
		if (a_f & kFadeNear)
			fadeNear = a_o.fadeNear;
		if (a_f & kFadeFar)
			fadeFar = a_o.fadeFar;
		if (a_f & kFade109)
			fade109 = a_o.fade109;
		if (a_f & kFadeType)
			fadeType = a_o.fadeType;
		if (a_f & kTreeLodSwitch)
			treeLodSwitch = a_o.treeLodSwitch;
		if (a_f & kCaptured)
			captured = a_o.captured;
		if (a_f & kName)
			name = a_o.name;
		updatedFrame = SceneClock::Step();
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
			particles = a_o.particles;
			copy = a_o.copy;
			detail = a_o.detail;
		}
		if (a_f & kSkin) {
			skin = a_o.skin;
			skinRtti = a_o.skinRtti;
			skinPartition = a_o.skinPartition;
			skinData = a_o.skinData;
			boneCount = a_o.boneCount;
			partitions = a_o.partitions;
		}
		// The shown flags belong to the skin instance. RaceMenu relinks an overlay onto a new skin instance after an armor change, and
		// the old flags drew only the partitions the armor had left shown.
		if (a_f & (kSkin | kDismember))
			shown = a_o.shown;
		if (a_f & kProperty)
			property = a_o.property;
		if (a_f & kAlpha)
			alpha = a_o.alpha;
		if (a_f & kLayer) {
			layerProperty = a_o.layerProperty;
			altIndexList = a_o.altIndexList;
			altIndexBuffer = a_o.altIndexBuffer;
			altIndexHeld = a_o.altIndexHeld;
			altPrimCount = a_o.altPrimCount;
		}
		if (a_f & kExtra)
			extraValues = a_o.extraValues;
		if (a_f & kMultiParams)
			multiParams = a_o.multiParams;
		if (a_f & kRanges)
			ranges = a_o.ranges;
	}

	void PropertyRecord::Assign(const PropertyRecord& a_o, std::uint32_t a_f)
	{
		if (a_f & kRtti) {
			rtti = a_o.rtti;
			lighting = a_o.lighting;
			port = a_o.port;
		}
		if (a_f & kFlags)
			flags = a_o.flags;
		if (a_f & kMaterial)
			material = a_o.material;
		if (a_f & kMaterialAlpha)
			materialAlpha = a_o.materialAlpha;
		if (a_f & kMaterialOther) {
			feature = a_o.feature;
			contributorBits = a_o.contributorBits;
			diffuseView = a_o.diffuseView;
			diffuseHeld = a_o.diffuseHeld;
		}
		if (a_f & kFadeNode)
			fadeNode = a_o.fadeNode;
		if (a_f & kEmissive)
			emissive = a_o.emissive;
		if (a_f & kControllers)
			controllers = a_o.controllers;
		if (a_f & kAlphaValue)
			alpha = a_o.alpha;
		if (a_f & kProjected)
			projected = a_o.projected;
		if (a_f & kLandBlend)
			landBlend = a_o.landBlend;
		if (a_f & kShadowPasses)
			shadowPasses = a_o.shadowPasses;
		writer = 2;
		writtenFrame = SceneClock::Step();
	}

	void AlphaRecord::Assign(const AlphaRecord& a_o, std::uint32_t a_f)
	{
		if (a_f & kFlags)
			flags = a_o.flags;
		if (a_f & kThreshold)
			threshold = a_o.threshold;
		if (a_f & kRtti)
			rtti = a_o.rtti;
		if (a_f & kControllers)
			controllers = a_o.controllers;
	}

	namespace
	{
		static_assert(Api::kNodeFieldCaptured == NodeRecord::kCaptured, "the Api's node fields are the capture's");

		/** @brief A contributed node's list, captured in place of the children. */
		void CaptureContributed(const Extensions::NodeCaptureEntry& a_capture, const RE::NiAVObject& a_node, NodeRecord& r)
		{
			r.captured.clear();
			a_capture.capture(&a_node, r.captured);
		}

		void CaptureSwitch(const RE::NiNode& a_node, NodeRecord& r)
		{
			// NiSwitchNode (AE 1.6.1170): flags +0x128, index +0x12C, revID +0x134, childRevID's data +0x140 and capacity +0x148.
			r.switchFlags = At<std::uint16_t>(&a_node, 0x128);
			r.switchIndex = At<std::int32_t>(&a_node, 0x12C);
			const auto revID = At<std::uint32_t>(&a_node, 0x134);
			const auto* childRevID = At<const std::uint32_t*>(&a_node, 0x140);
			const auto capacity = At<std::uint16_t>(&a_node, 0x148);
			r.switchCurrent = r.switchIndex >= 0 && childRevID && static_cast<std::uint32_t>(r.switchIndex) < capacity &&
			                  static_cast<std::uint32_t>(r.switchIndex) < a_node.GetChildren().capacity() && childRevID[r.switchIndex] == revID;
			r.switchChild = nullptr;
			if (r.switchIndex >= 0 && static_cast<std::uint32_t>(r.switchIndex) < a_node.GetChildren().capacity())
				r.switchChild = a_node.GetChildren()[static_cast<std::uint16_t>(r.switchIndex)].get();
		}
	}

	NodeRecord CaptureNodeFields(const RE::NiAVObject& a_object, std::uint32_t a_fields)
	{
		Snapshot::CopyGroup::Touch("SceneCapture::CaptureNodeFields");
		using F = NodeRecord::Field;
		auto& object = const_cast<RE::NiAVObject&>(a_object);
		NodeRecord r;
		r.key = &a_object;
		if (a_fields & (F::kHidden | F::kFlags))
			r.flags = a_object.GetFlags().underlying();
		if (a_fields & F::kControllers)
			r.controllers = object.GetControllers() != nullptr;
		if (a_fields & F::kBody)
			r.body = NonFixedBody(a_object);
		if (a_fields & (F::kFadeNear | F::kFadeFar | F::kFade109 | F::kFadeType)) {
			r.fadeNear = At<float>(&a_object, 0x128);
			r.fadeFar = At<float>(&a_object, 0x12C);
			r.fade109 = At<std::uint8_t>(&a_object, 0x109) & ~kFade109FrameBits;
			r.fadeType = At<std::uint8_t>(&a_object, 0x153) & 0xF;
		}
		if (a_fields & (F::kFadeCurrent | F::kFadeLevel | F::kFadeDoor))
			CaptureFadeState(a_object, r);
		if (a_fields & F::kFadeAmount)
			r.fadeAmount = At<float>(&a_object, 0x100);
		if (a_fields & F::kSwitch)
			if (const auto* node = object.AsNode())
				CaptureSwitch(*node, r);
		if (a_fields & F::kCaptured)
			if (const auto* capture = Extensions::NodeCaptureOf(object.GetRTTI()))
				CaptureContributed(*capture, a_object, r);
		return r;
	}

	NodeRecord CaptureNode(const RE::NiAVObject& a_object)
	{
		Snapshot::CopyGroup::Touch("SceneCapture::CaptureNode");
		auto& object = const_cast<RE::NiAVObject&>(a_object);
		NodeRecord r;
		r.key = &a_object;
		r.capturedFrame = SceneClock::Step();
		r.thread = ::GetCurrentThreadId();
		r.parent = a_object.parent;
		r.rtti = object.GetRTTI();
		r.onVisible = (*reinterpret_cast<const std::uintptr_t* const*>(&a_object))[0x34];
		r.flags = a_object.GetFlags().underlying();
		r.name = a_object.name.c_str();
		r.controllers = object.GetControllers() != nullptr;
		r.body = NonFixedBody(a_object);
		if (const auto* reference = a_object.GetUserData()) {
			r.userData = reference;
			r.formType = static_cast<std::uint8_t>(reference->GetFormType());
			r.formID = reference->GetFormID();
			r.actor = const_cast<RE::TESObjectREFR*>(reference)->IsActor();
			r.emittance = EmittanceOf(*reference);
		}
		r.facts = Extensions::ReferenceFactsOf(a_object.GetUserData());  // without a reference, each fact is none
		if (object.AsGeometry()) {
			r.kind |= kKindGeometry;
			return r;
		}
		auto* node = object.AsNode();
		if (!node)
			return r;
		r.kind |= kKindNode;
		if (const auto gate = ScenePublish::GateKindOf(a_object))
			r.gate = static_cast<std::uint8_t>(1 + static_cast<std::uint8_t>(*gate));
		const auto& children = node->GetChildren();
		for (std::uint16_t i = 0; i < children.free_idx(); ++i)
			r.children.push_back(children[i].get());
		while (!r.children.empty() && !r.children.back())
			r.children.pop_back();
		if (const auto* capture = Extensions::NodeCaptureOf(r.rtti)) {
			r.kind |= kKindCaptured;
			CaptureContributed(*capture, a_object, r);
		}
		if (node->AsSwitchNode()) {
			r.kind |= kKindSwitch;
			CaptureSwitch(*node, r);
		}
		if (netimmerse_cast<RE::NiBillboardNode*>(node))
			r.kind |= kKindBillboard;
		static const REL::Relocation<const RE::NiRTTI*> orderedRtti{ RE::BSOrderedNode::Ni_RTTI };
		r.kind |= r.rtti == orderedRtti.get() ? kKindOrdered : 0u;
		r.kind |= netimmerse_cast<RE::BSMultiBoundNode*>(node) ? kKindMultiBound : 0u;
		// Use the engine's own test, the AsFadeNode vtable call every fade writer uses, not the RTTI chain.
		if (node->AsFadeNode()) {
			r.kind |= kKindFadeNode;
			r.kind |= netimmerse_cast<RE::BSTreeNode*>(node) ? kKindTree : 0u;
			r.kind |= netimmerse_cast<RE::BSLeafAnimNode*>(node) ? kKindLeafAnim : 0u;
			r.fadeNear = At<float>(node, 0x128);
			r.fadeFar = At<float>(node, 0x12C);
			r.fade109 = At<std::uint8_t>(node, 0x109) & ~kFade109FrameBits;
			r.fadeType = At<std::uint8_t>(node, 0x153) & 0xF;
			r.treeLodSwitch = Engine::TreeLodSwitch(*node);
			r.bsx = BsxOf(*node);
			CaptureFadeState(*node, r);
			r.fadeAmount = At<float>(node, 0x100);
		}
		return r;
	}

	namespace
	{
		/**
		 * @brief MorphedPartitionCopy's copies. A key names addresses, so it is good only while its partition lives: ForgetPartition takes
		 * the partition's copies out at its end, and whoever draws one holds it.
		 */
		struct MorphedCopies
		{
			struct Key
			{
				const void* partition;
				std::uint32_t index;
				const void* engine;
				const void* raw;
				bool operator==(const Key&) const = default;
			};
			struct KeyHash
			{
				std::size_t operator()(const Key& a_key) const
				{
					return std::hash<const void*>{}(a_key.partition) ^ (std::hash<const void*>{}(a_key.raw) << 1) ^ a_key.index;
				}
			};
			std::mutex lock;
			std::unordered_map<Key, winrt::com_ptr<ID3D11Buffer>, KeyHash> copies;
			std::atomic<std::uint32_t> count{ 0 };  // copies.size(), so a partition's end usually takes no lock

			static MorphedCopies& Get()
			{
				static auto* made = new MorphedCopies;  // never destroyed: partitions go during the exit too
				return *made;
			}
		};

		/**
		 * @brief DCLF's DEFAULT-usage copy of a RaceMenu-morphed skin partition's vertices, or null.
		 * RaceMenu's body morphs leave a partition on a DYNAMIC vertex buffer, which DXVK cannot import. Each morph writes a new partition
		 * with its vertices in CPU data and tags the shape with "SHAPEDATA", so the vertices are fixed once stored and can be copied. Its
		 * overlays share that partition untagged and draw from the same copy. A partition is taken as morphed when its own shape carries
		 * the tag or when it is a live deep copy (SkinPartitionWatch::IsCopy), which is how RaceMenu makes every morphed partition. The
		 * capture reads only its own geometry and partition, never the rest of the actor's 3D, which other threads may be changing.
		 */
		ID3D11Buffer* MorphedPartitionCopy(const RE::BSGeometry& a_geometry, const RE::NiSkinPartition& a_partition, std::uint32_t a_index,
			ID3D11Buffer* a_engine)
		{
			const auto* shape = a_partition.partitions[a_index].buffData;
			if (!a_engine || !shape || !shape->rawVertexData)
				return nullptr;
			D3D11_BUFFER_DESC desc{};
			a_engine->GetDesc(&desc);
			if (desc.Usage != D3D11_USAGE_DYNAMIC && !desc.CPUAccessFlags)
				return nullptr;
			const std::uint32_t stride = (std::bit_cast<std::uint64_t>(shape->vertexDesc) & 0xFu) * 4u;
			const std::uint64_t bytes = std::uint64_t(a_partition.vertexCount) * stride;
			if (!stride || !bytes || bytes > desc.ByteWidth)
				return nullptr;

			auto& cache = MorphedCopies::Get();
			auto& copies = cache.copies;
			const MorphedCopies::Key key{ &a_partition, a_index, a_engine, shape->rawVertexData };
			std::scoped_lock guard(cache.lock);
			if (const auto it = copies.find(key); it != copies.end())
				return it->second.get();
			// A partition already copied was a morphed one, so its overlays reuse the copy.
			static const RE::BSFixedString marker{ "SHAPEDATA" };
			if (!SkinPartitionWatch::IsCopy(&a_partition) && !const_cast<RE::BSGeometry&>(a_geometry).GetExtraData(marker))
				return nullptr;
			// Drop copies only the cache still holds before making a new one.
			std::erase_if(copies, [](auto& a_entry) {
				a_entry.second->AddRef();
				return a_entry.second->Release() == 1;
			});
			D3D11_BUFFER_DESC copyDesc = desc;
			copyDesc.Usage = D3D11_USAGE_DEFAULT;
			copyDesc.CPUAccessFlags = 0;
			std::vector<std::uint8_t> data(desc.ByteWidth, 0);
			std::memcpy(data.data(), shape->rawVertexData, bytes);
			D3D11_SUBRESOURCE_DATA initial{ data.data(), desc.ByteWidth, 0 };
			winrt::com_ptr<ID3D11Buffer> copy;
			if (!globals::d3d::device || FAILED(globals::d3d::device->CreateBuffer(&copyDesc, &initial, copy.put())))
				return nullptr;
			Util::SetResourceName(copy.get(), "DCLF::MorphedSkinPartition");
			// A RaceMenu slider drag makes one per step, so log only the first few.
			static std::uint32_t logged = 0;
			if (logged++ < 4)
				logger::info("[DCLF] {}: a RaceMenu-morphed skin partition ({} bytes) draws from DCLF's copy of its vertices ({} copies kept)",
					a_geometry.name.c_str(), desc.ByteWidth, copies.size() + 1);
			auto* const made = copies.emplace(key, std::move(copy)).first->second.get();
			cache.count.store(static_cast<std::uint32_t>(copies.size()), std::memory_order_relaxed);
			return made;
		}
	}

	void ForgetPartition(const void* a_partition)
	{
		auto& cache = MorphedCopies::Get();
		if (!cache.count.load(std::memory_order_relaxed))
			return;
		std::vector<winrt::com_ptr<ID3D11Buffer>> gone;  // released without the lock
		std::scoped_lock guard(cache.lock);
		std::erase_if(cache.copies, [&](auto& a_entry) {
			if (a_entry.first.partition != a_partition)
				return false;
			gone.push_back(std::move(a_entry.second));
			return true;
		});
		cache.count.store(static_cast<std::uint32_t>(cache.copies.size()), std::memory_order_relaxed);
	}

	GeometryRecord CaptureGeometry(const RE::BSGeometry& a_geometry, bool a_copy)
	{
		Snapshot::CopyGroup::Touch("SceneCapture::CaptureGeometry");
		auto& geometry = const_cast<RE::BSGeometry&>(a_geometry);
		const auto& data = a_geometry.GetGeometryRuntimeData();
		GeometryRecord r;
		r.key = &a_geometry;
		r.copyTaken = a_copy;
		r.type = static_cast<std::uint8_t>(geometry.GetType().get());
		r.shapeVertexDesc = std::bit_cast<std::uint64_t>(data.vertexDesc);
		if (const auto* triShape = data.rendererData) {
			r.rendererData = triShape;
			r.vertexBuffer = reinterpret_cast<ID3D11Buffer*>(triShape->vertexBuffer);
			r.indexBuffer = reinterpret_cast<ID3D11Buffer*>(triShape->indexBuffer);
			r.buffersHeld[0].copy_from(r.vertexBuffer);
			r.buffersHeld[1].copy_from(r.indexBuffer);
			r.vertexDesc = std::bit_cast<std::uint64_t>(triShape->vertexDesc);
		}
		if (TriShapeType(r.type)) {
			const auto& shape = static_cast<const RE::BSTriShape&>(a_geometry).GetTrishapeRuntimeData();
			r.vertexCount = shape.vertexCount;
			r.triangleCount = shape.triangleCount;
		}
		// A particle geometry builds its vertices from the particle data at each draw (FUN_1414f2ad0). Its particles are ParticleSnapshots'.
		if (r.type == static_cast<std::uint8_t>(RE::BSGeometry::Type::kParticles) || r.type == static_cast<std::uint8_t>(RE::BSGeometry::Type::kStripParticles)) {
			static const REL::Relocation<const RE::NiRTTI*> systemRtti{ RE::NiParticleSystem::Ni_RTTI };
			static const REL::Relocation<const RE::NiRTTI*> stripRtti{ RE::BSStripParticleSystem::Ni_RTTI };
			const bool strips = geometry.GetRTTI() == stripRtti.get();
			r.vertexDesc = std::bit_cast<std::uint64_t>(data.vertexDesc);
			auto& p = r.particles;
			p.system = strips || geometry.GetRTTI() == systemRtti.get();
			p.palette = p.system;
			if (p.system)
				p.worldSpace = static_cast<const RE::NiParticleSystem&>(a_geometry).GetParticleSystemRuntimeData().isWorldspace;
			if (const auto* particleData = static_cast<const RE::NiParticles&>(a_geometry).GetParticlesRuntimeData().particleData.get()) {
				const auto& d = static_cast<const RE::NiParticlesData*>(particleData)->GetParticlesRuntimeData();
				p.data = true;
				p.aligned = !strips && (d.unk88 || d.unk89);
				// FUN_140e51320 reads NiPSysData's particle info (+0x90) for aligned quads' velocities.
				p.velocities = netimmerse_cast<RE::NiPSysData*>(const_cast<RE::NiObject*>(static_cast<const RE::NiObject*>(particleData))) &&
				               static_cast<const RE::NiPSysData*>(particleData)->GetPSysRuntimeData().particleInfo;
				p.capacity = static_cast<const RE::NiParticlesData*>(particleData)->maxNumVertices;
				if (strips)
					p.capacity *= At<std::uint16_t>(particleData, Engine::kStripDataMaxPoints);
				p.subtextures = d.subtextureOffsets ? d.subTextureOffsetsCount : 0u;
			}
		}
		// A type whose contribution sizes its own palette block, such as particle shader geometry.
		if (const auto units = Extensions::GeometryTypeContributionOf(r.type).paletteUnits) {
			r.particles.capacity = units(&a_geometry);
			r.particles.palette = r.particles.capacity > 0;
		}
		if (const auto* skin = data.skinInstance.get()) {
			r.skin = skin;
			r.skinRtti = const_cast<RE::NiSkinInstance*>(skin)->GetRTTI();
			const auto* partition = skin->skinPartition.get();
			r.skinPartition = partition;
			r.skinData = skin->skinData.get();
			r.boneCount = skin->skinData ? skin->skinData->GetBoneCount() : 0u;
			if (partition) {
				r.partitions.reserve(partition->numPartitions);
				for (std::uint32_t i = 0; i < partition->numPartitions; ++i) {
					const auto& p = partition->partitions[i];
					GeometryRecord::Partition out;
					if (p.buffData) {
						out.rendererData = p.buffData;
						out.vertexBuffer = reinterpret_cast<ID3D11Buffer*>(p.buffData->vertexBuffer);
						if (auto* copy = MorphedPartitionCopy(a_geometry, *partition, i, out.vertexBuffer))
							out.vertexBuffer = copy;
						out.indexBuffer = reinterpret_cast<ID3D11Buffer*>(p.buffData->indexBuffer);
						out.buffersHeld[0].copy_from(out.vertexBuffer);
						out.buffersHeld[1].copy_from(out.indexBuffer);
						out.vertexDesc = std::bit_cast<std::uint64_t>(p.buffData->vertexDesc);
					}
					out.vertices = p.vertices;
					out.triangles = p.triangles;
					out.lodByte = p.lodCategory;
					r.partitions.push_back(out);
				}
			}
			// A skinned decal (BSSkinnedDecalTriShape, the blood on an actor) shares its target's skin instance, partitions and all, but
			// draws its own renderer data once with the whole palette: its vfunc 0x1B0 sends SetupAndDrawPass (0x1414f3dc0) past the
			// partition loop. So it is one partition of its own buffers, with no dismember flags.
			static const REL::Relocation<std::uintptr_t> skinnedDecalVtable{ RE::VTABLE_BSSkinnedDecalTriShape[0] };
			const bool skinnedDecal = *reinterpret_cast<const std::uintptr_t*>(&a_geometry) == skinnedDecalVtable.address();
			r.ownBuffers = skinnedDecal;
			// The mirror gives a captured partition to every geometry of the skin. A decal's capture holds none to give.
			if (!skinnedDecal)
				SkinPartitionWatch::Captured(partition);
			if (skinnedDecal) {
				r.partitions.clear();
				if (r.rendererData) {
					GeometryRecord::Partition own;
					own.rendererData = r.rendererData;
					own.vertexBuffer = r.vertexBuffer;
					own.indexBuffer = r.indexBuffer;
					own.buffersHeld = r.buffersHeld;
					own.vertexDesc = r.vertexDesc;
					own.vertices = static_cast<std::uint16_t>(r.vertexCount);
					own.triangles = static_cast<std::uint16_t>(r.triangleCount);
					r.partitions.push_back(own);
				}
			}
			static const REL::Relocation<const RE::NiRTTI*> dismember{ RE::BSDismemberSkinInstance::Ni_RTTI };
			if (r.skinRtti == dismember.get() && !skinnedDecal) {
				const auto& flags = static_cast<const RE::BSDismemberSkinInstance*>(skin)->GetRuntimeData();
				if (flags.partitions)
					for (std::int32_t i = 0; i < flags.numPartitions; ++i)
						r.shown.push_back(flags.partitions[i].visible ? 1 : 0);
			}
		}
		r.property = data.shaderProperty.get();
		r.alpha = data.alphaProperty.get();
		if (r.type == static_cast<std::uint8_t>(RE::BSGeometry::Type::kMultiIndexTriShape)) {
			const auto& multi = static_cast<const RE::BSMultiIndexTriShape&>(a_geometry).GetMultiIndexTrishapeRuntimeData();
			r.altIndexList = multi.altIndexBuffer;
			r.altIndexBuffer = multi.altIndexBuffer ? *reinterpret_cast<ID3D11Buffer* const*>(multi.altIndexBuffer) : nullptr;
			r.altIndexHeld.copy_from(r.altIndexBuffer);
			r.altPrimCount = multi.altPrimCount;
			const auto& material = static_cast<const RE::BSMultiIndexTriShape&>(a_geometry).GetMultiIndexTrishapeMaterialData();
			r.layerProperty = material.additionalShaderProperty.get();
			std::memcpy(r.multiParams.data(), &multi.materialProjection, 16 * sizeof(float));
			r.multiParams[16] = material.materialParams.red;
			r.multiParams[17] = material.materialParams.green;
			r.multiParams[18] = material.materialParams.blue;
			r.multiParams[19] = material.materialParams.alpha;
			r.multiParams[20] = material.materialScale;
			r.multiParams[21] = material.normalDampener;
		}
		r.extraValues = ExtraValuesOf(a_geometry);
		if (const auto ranges = Extensions::GeometryRangesOf(r.type))
			ranges(&a_geometry, r.ranges);
		if (const auto copy = a_copy ? Extensions::GeometryTypeContributionOf(r.type).copy : nullptr)
			r.copy = copy(&a_geometry);
		if (a_copy)
			r.detail = MeshDetail::Capture(a_geometry);
		return r;
	}

	PropertyRecord CaptureProperty(const RE::BSShaderProperty& a_property)
	{
		return CaptureProperty(a_property, a_property.material);
	}

	PropertyRecord CaptureProperty(const RE::BSShaderProperty& a_property, const RE::BSShaderMaterial* a_material, bool a_readMaterial)
	{
		Snapshot::CopyGroup::Touch("SceneCapture::CaptureProperty");
		auto& property = const_cast<RE::BSShaderProperty&>(a_property);
		PropertyRecord r;
		r.key = &a_property;
		r.capturedFrame = SceneClock::Step();
		r.thread = ::GetCurrentThreadId();
		r.rtti = property.GetRTTI();
		r.flags = a_property.flags.underlying();
		r.material = a_material;
		r.fadeNode = Engine::Lifetime::FadeNodeKeyOf(&a_property).Raw();
		r.controllers = property.GetControllers() != nullptr;
		if (const auto* lighting = netimmerse_cast<const RE::BSLightingShaderProperty*>(&a_property)) {
			r.lighting = true;
			r.shadowPasses = lighting->shadowMapOrMaskPasses.head != nullptr;
			r.alpha = a_property.alpha;  // GetRenderPasses' update carries it
			r.emissive = lighting->emissiveColor;
			const auto& params = lighting->projectedUVParams;
			const auto& colour = lighting->projectedUVColor;
			r.projected = { params.red, params.green, params.blue, params.alpha, colour.red, colour.green, colour.blue, colour.alpha };
			if (const auto* material = a_readMaterial ? static_cast<const RE::BSLightingShaderMaterialBase*>(a_material) : nullptr) {
				r.materialAlpha = material->materialAlpha;
				const auto* texture = material->diffuseTexture ? material->diffuseTexture->rendererTexture : nullptr;
				r.diffuseView = texture ? texture->resourceView : nullptr;
				r.diffuseHeld.copy_from(static_cast<ID3D11ShaderResourceView*>(const_cast<void*>(r.diffuseView)));
				const auto feature = const_cast<RE::BSLightingShaderMaterialBase*>(material)->GetFeature();
				r.feature = static_cast<std::uint32_t>(feature);
				r.contributorBits = Extensions::CapturePropertyBits(a_property, false);
				// Techniques 8 and 19, the landscape materials.
				if (feature == RE::BSShaderMaterial::Feature::kMultiTexLand || feature == RE::BSShaderMaterial::Feature::kMultiTexLandLODBlend) {
					const auto& blend = static_cast<const RE::BSLightingShaderMaterialLandscape*>(material)->landBlendParams;
					r.landBlend = { blend.red, blend.green, blend.blue, blend.alpha };
				}
			}
		} else if (const std::uint8_t port = Extensions::PortOfRtti(r.rtti)) {
			// Taken here, where the property holds the material.
			r.port = port;
			Extensions::CapturePort(port, a_property, r.emissive, r.feature, r.projected);
			if (a_readMaterial)
				r.contributorBits = Extensions::CapturePropertyBits(a_property, true);
		}
		return r;
	}

	AlphaRecord CaptureAlpha(const RE::NiAlphaProperty& a_alpha)
	{
		Snapshot::CopyGroup::Touch("SceneCapture::CaptureAlpha");
		AlphaRecord r;
		r.key = &a_alpha;
		r.flags = a_alpha.alphaFlags;
		r.threshold = a_alpha.alphaThreshold;
		r.rtti = const_cast<RE::NiAlphaProperty&>(a_alpha).GetRTTI();
		r.controllers = const_cast<RE::NiAlphaProperty&>(a_alpha).GetControllers() != nullptr;
		return r;
	}

	bool SharedLeaves::Keys::Contains(const void* a_key) const
	{
		const auto end = listed.begin() + count;
		return hashed ? hashed->contains(a_key) : std::find(listed.begin(), end, a_key) != end;
	}

	bool SharedLeaves::Keys::Insert(const void* a_key)
	{
		if (hashed)
			return hashed->insert(a_key).second;
		if (Contains(a_key))
			return false;
		if (count < listed.size()) {
			listed[count++] = a_key;
			return true;
		}
		hashed = std::make_unique<ankerl::unordered_dense::set<const void*>>(listed.begin(), listed.end());
		hashed->insert(a_key);
		return true;
	}

	void SharedLeaves::Hold(RE::BSShaderMaterial* a_material)
	{
		if (!held.Insert(a_material))
			MaterialPort::PushHeldCapture(a_material);
	}

	SharedLeaves::~SharedLeaves()
	{
		held.ForEach([](const void* a_material) { MaterialPort::PushHeldCapture(static_cast<RE::BSShaderMaterial*>(const_cast<void*>(a_material))); });  // lifetime-ok: held
	}

	void CaptureLeaf(const RE::BSGeometry& a_geometry, Records& a_out, std::vector<RE::NiPointer<RE::NiRefObject>>* a_pins, SharedLeaves* a_shared, bool a_copy)
	{
		const auto first = [&](const void* a_object) { return a_object && (!a_shared || a_shared->First(a_object)); };
		a_out.nodes.push_back(CaptureNode(a_geometry));
		a_out.geometries.push_back(CaptureGeometry(a_geometry, a_copy));
		const auto& g = a_out.geometries.back();
		const bool takesProperty = first(g.property), takesLayer = first(g.layerProperty), takesAlpha = first(g.alpha);
		if (a_pins)
			for (const void* property : { takesProperty ? g.property : nullptr, takesLayer ? g.layerProperty : nullptr, takesAlpha ? g.alpha : nullptr })
				if (property)
					a_pins->emplace_back(static_cast<RE::NiRefObject*>(const_cast<void*>(property)));
		// Pin the property's fade node too, but only when it is on the geometry's chain. One off the chain is not known to be alive.
		if (a_pins && g.property)
			if (auto* fadeNode = Engine::Lifetime::FadeNodeOf(a_geometry, static_cast<const RE::BSShaderProperty*>(g.property)); first(fadeNode))
				a_pins->emplace_back(fadeNode);
		// Another thread may swap the property's material and free the old one meanwhile, such as the loading thread's texture swaps.
		// So a pinning capture takes the material's reference first, under the material database's lock, and reads it only while held.
		auto captureProperty = [&](const void* a_property) {
			const auto& property = *static_cast<const RE::BSShaderProperty*>(a_property);
			const bool pushed = a_pins && (netimmerse_cast<const RE::BSLightingShaderProperty*>(&property) ||
											  Extensions::PortOn(Extensions::PortOfRtti(const_cast<RE::BSShaderProperty&>(property).GetRTTI())));
			if (!pushed) {
				a_out.properties.push_back(CaptureProperty(property));
				return;
			}
			if (a_shared && MaterialPort::NamesMaterial(property))
				if (const auto* material = property.material; a_shared->Holds(material)) {
					a_out.properties.push_back(CaptureProperty(property, material));
					return;
				}
			// Only a referenced material is read. A freed one is not recorded at all; one with count zero is recorded as a key.
			const auto taken = MaterialPort::TakeMaterial(property);
			if (taken.freed)
				materialsFreed.fetch_add(1, std::memory_order_relaxed);
			else if (taken.material && !taken.referenced)
				materialsUncounted.fetch_add(1, std::memory_order_relaxed);
			a_out.properties.push_back(CaptureProperty(property, taken.freed ? nullptr : taken.material, taken.referenced));
			if (!taken.referenced)
				return;
			if (a_shared)
				a_shared->Hold(taken.material);
			else
				MaterialPort::PushHeldCapture(taken.material);
		};
		if (takesProperty)
			captureProperty(g.property);
		if (takesLayer)
			captureProperty(g.layerProperty);
		if (takesAlpha)
			a_out.alphas.push_back(CaptureAlpha(*static_cast<const RE::NiAlphaProperty*>(g.alpha)));
	}

	LiveLeaf::LiveLeaf(const RE::BSGeometry& a_geometry)
	{
		Snapshot::CopyGroup::Touch("SceneCapture::LiveLeaf");
		CaptureLeaf(a_geometry, records);
		const auto& g = records.geometries.back();
		const RE::NiAVObject* parent = a_geometry.parent;
		const auto* property = static_cast<const RE::BSShaderProperty*>(g.property);
		// Only a fade node on the geometry's chain is read: one off it may be freed.
		const RE::NiAVObject* fadeNode = Engine::Lifetime::FadeNodeOf(a_geometry, property);
		const auto* layer = static_cast<const RE::BSShaderProperty*>(g.Layer());
		const RE::NiAVObject* layerFadeNode = Engine::Lifetime::FadeNodeOf(a_geometry, layer);
		if (parent)
			records.nodes.push_back(CaptureNode(*parent));
		if (fadeNode)
			records.nodes.push_back(CaptureNode(*fadeNode));
		if (layerFadeNode)
			records.nodes.push_back(CaptureNode(*layerFadeNode));
		// The view, once the records hold still.
		view.node = &records.nodes[0];
		view.parent = parent ? &records.nodes[1] : nullptr;
		view.fadeNode = fadeNode ? &records.nodes[parent ? 2 : 1] : nullptr;
		view.layerFadeNode = layerFadeNode ? &records.nodes.back() : nullptr;
		view.geometry = &g;
		for (const auto& p : records.properties) {
			view.property = !view.property && p.key == g.property ? &p : view.property;
			view.layer = p.key == g.Layer() ? &p : view.layer;
		}
		view.alpha = records.alphas.empty() ? nullptr : &records.alphas.front();
	}

	namespace
	{
		// An immutable sorted set InWorld reads lock-free inside a SetRead, retired through SceneTracker::RetireSet.
		std::atomic<const std::vector<const void*>*> drawnRoots{ nullptr };
		std::unique_ptr<const std::vector<const void*>> drawnRootsCurrent;  // render thread
	}

	void SetDrawnRoots(std::vector<const void*> a_roots)
	{
		std::ranges::sort(a_roots);
		if (drawnRootsCurrent ? *drawnRootsCurrent == a_roots : a_roots.empty())
			return;
		auto set = std::make_unique<const std::vector<const void*>>(std::move(a_roots));
		drawnRoots.store(set.get(), std::memory_order_seq_cst);
		SceneTracker::RetireSet(std::move(drawnRootsCurrent));
		drawnRootsCurrent = std::move(set);
	}

	const RE::NiAVObject* WorldRoot()
	{
		static std::atomic<const RE::NiAVObject*> made{ nullptr };
		if (const auto* root = made.load(std::memory_order_acquire))
			return root;
		const auto* root = static_cast<const RE::NiAVObject*>(CS_ENGINE_READ(Data, CapturePoint, RE::Main::WorldRootNode()));
		made.store(root, std::memory_order_release);
		return root;
	}

	bool InWorld(const RE::NiAVObject* a_object)
	{
		Snapshot::CopyGroup::Touch("SceneCapture::InWorld");
		const auto* root = WorldRoot();
		const RE::NiAVObject* top = nullptr;
		for (std::uint32_t depth = 0; root && a_object && depth <= kMaxDepth; ++depth, a_object = a_object->parent) {
			if (a_object == root)
				return true;
			top = a_object;
		}
		// A portal graph's parentless root: listed by the always-render writers' events, or by the render thread's capture.
		if (!top || top->parent)
			return false;
		if (AlwaysRender::Listed(top))
			return true;
		const SceneTracker::SetRead read;
		const auto* roots = drawnRoots.load(std::memory_order_seq_cst);
		return roots && std::ranges::binary_search(*roots, static_cast<const void*>(top));
	}

	std::unique_ptr<Records> CaptureAttached(const RE::NiAVObject& a_root, bool a_loaded)
	{
		if (!InWorld(&a_root)) {
			outOfWorld.fetch_add(1, std::memory_order_relaxed);
			return nullptr;
		}
		const auto start = std::chrono::steady_clock::now();
		auto out = std::make_unique<Records>();
		out->sequence = NextSequence();
		out->pinning = true;
		if (!a_loaded || !LoadedCapture::TakeOver(a_root, *out))
			Visit(a_root, *out);
		// A geometry's owner and the fade node its property names can be above the root, and the scene work takes their references here.
		for (const auto* ancestor = a_root.parent; ancestor; ancestor = ancestor->parent)
			out->pins.emplace_back(const_cast<RE::NiNode*>(ancestor));
		NoteCapture(out->nodes.size() + out->geometries.size() + out->properties.size() + out->alphas.size(),
			static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count()));
		return out;
	}

	Update CaptureChildEdit(const RE::NiNode& a_parent, const RE::NiAVObject& a_child, std::uint64_t a_sequence)
	{
		// A switch's selected child and a contributed node's list are read through the children.
		std::uint32_t fields = NodeRecord::kChildren;
		if (const_cast<RE::NiNode&>(a_parent).AsSwitchNode())
			fields |= NodeRecord::kSwitch;
		if (Extensions::NodeCaptureOf(const_cast<RE::NiNode&>(a_parent).GetRTTI()))
			fields |= NodeRecord::kCaptured;
		Update update{ fields, CaptureNodeFields(a_parent, fields & ~NodeRecord::kChildren) };
		update.sequence = a_sequence;
		const auto children = Engine::Children(a_parent);
		const auto at = std::ranges::find(children, &a_child, [](const auto& a_slot) { return static_cast<const RE::NiAVObject*>(a_slot.get()); });
		if (at != children.end()) {
			update.child = &a_child;
			update.childSlot = static_cast<std::uint32_t>(at - children.begin());
		} else {
			std::get<NodeRecord>(update.record).children = CaptureNode(a_parent).children;
		}
		return update;
	}

	void NoteCapture(std::uint64_t a_records, std::uint64_t a_ns)
	{
		attaches.fetch_add(1, std::memory_order_relaxed);
		records.fetch_add(a_records, std::memory_order_relaxed);
		ns.fetch_add(a_ns, std::memory_order_relaxed);
		if (::GetCurrentThreadId() == mainThread.load(std::memory_order_relaxed)) {
			mainThreadCaptures.fetch_add(1, std::memory_order_relaxed);
			mainThreadNs.fetch_add(a_ns, std::memory_order_relaxed);
		}
	}

	namespace
	{
		struct SequenceTag;
		using Sequence = NumberHolds<SequenceTag>;
	}

	std::uint64_t NextSequence() { return Sequence::Next(); }
	std::uint64_t SequenceFloor() { return Sequence::Floor(); }
	SequenceHold::SequenceHold() noexcept { Sequence::Open(); }
	SequenceHold::~SequenceHold() { Sequence::Close(); }

	void SetMainThread(std::uint32_t a_thread)
	{
		mainThread.store(a_thread, std::memory_order_relaxed);
	}

	Counters TakeCounters()
	{
		Counters c;
		c.attaches = attaches.exchange(0, std::memory_order_relaxed);
		c.records = records.exchange(0, std::memory_order_relaxed);
		c.ns = ns.exchange(0, std::memory_order_relaxed);
		c.mainThread = mainThreadCaptures.exchange(0, std::memory_order_relaxed);
		c.mainThreadNs = mainThreadNs.exchange(0, std::memory_order_relaxed);
		c.outOfWorld = outOfWorld.exchange(0, std::memory_order_relaxed);
		c.materialsFreed = materialsFreed.exchange(0, std::memory_order_relaxed);
		c.materialsUncounted = materialsUncounted.exchange(0, std::memory_order_relaxed);
		return c;
	}

	std::uint32_t LodRowOf(const LeafView& a_leaf, const PropertyRecord* a_property)
	{
		const auto* fadeNode = a_property && a_property->fadeNode ? a_leaf.FadeNodeOf(a_property) : nullptr;
		if (!a_leaf.node || !(a_leaf.node->flags & static_cast<std::uint32_t>(RE::NiAVObject::Flag::kMeshLOD)) || !fadeNode)
			return 3;
		return fadeNode->fadeLevel;
	}

	std::uint32_t LodRowOf(const RE::BSRenderPass& a_pass)
	{
		return a_pass.LODMode.index + (a_pass.LODMode.singleLevel ? 4u : 0u);
	}
}
