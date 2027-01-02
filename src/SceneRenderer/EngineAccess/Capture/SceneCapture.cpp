#include "SceneRenderer/EngineAccess/Capture/SceneCapture.h"
#include "SceneRenderer/EngineAccess/Capture/AlwaysRender.h"
#include "SceneRenderer/EngineAccess/Capture/GeometryRoots.h"
#include "SceneRenderer/EngineAccess/Capture/LoadedCapture.h"
#include "SceneRenderer/EngineAccess/Capture/NumberHolds.h"
#include "SceneRenderer/EngineAccess/Capture/SceneTracker.h"
#include "SceneRenderer/EngineAccess/Lifetime.h"
#include "SceneRenderer/EngineAccess/SceneClock.h"
#include "SceneRenderer/EngineAccess/Walkers.h"
#include "Snapshot/EngineReads.h"

#include "SceneRenderer/Gpu/SceneTreeQueries.h"

#include "CrashDump.h"
#include "Globals.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/Extensions/MaterialPorts.h"
#include "SceneRenderer/Extensions/NodeCaptures.h"
#include "SceneRenderer/Extensions/ObjectContributors.h"
#include "SceneRenderer/Scene/Model/Records.h"
#include "SceneRenderer/Settings/Toggles.h"
#include "SceneRenderer/Shading/LightingDescriptors.h"
#include "SceneRenderer/Shading/MaterialPort.h"
#include "Utils/D3D.h"
#include "Utils/FileSystem.h"
#include "Utils/Format.h"

#include <atomic>
#include <bit>
#include <cstring>
#include <mutex>
#include <unordered_map>

namespace SceneRenderer::SceneCapture
{
	namespace
	{
		using Engine::At;

		constexpr std::uint32_t kMaxDepth = 64;
		// Bits of +0x109 written every frame: 0x40 by the cull (AE 70270), 0x20 by strip particles and the cell update pass (AE 18894).
		constexpr std::uint8_t kFade109FrameBits = 0x60;

		std::atomic<std::uint64_t> materialsFreed{ 0 };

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

		// currentFade (+0x130) with the flags' fade bits, the LOD level (+0x152 & 0xF) and the screen-door byte (+0x154).
		void CaptureFadeState(const RE::NiAVObject& a_node, NodeRecord& a_out)
		{
			a_out.currentFade = At<float>(&a_node, 0x130);
			a_out.fadeFlags = Engine::FlagsOf(&a_node) & (Engine::kFlagFadedIn | Engine::kFlagFadeSettled);
			a_out.fadeLevel = At<std::uint8_t>(&a_node, 0x152) & 0xF;
			a_out.fadeDoor = At<std::uint8_t>(&a_node, 0x154);
		}

		/** @brief A line list has its own counts in the same place. */
		bool TriShapeType(std::uint8_t a_type)
		{
			using Type = RE::BSGeometry::Type;
			return (a_type >= static_cast<std::uint8_t>(Type::kTriShape) && a_type <= static_cast<std::uint8_t>(Type::kParticleShaderDynamicTriShape)) ||
			       LineGeometryType(a_type);
		}

		// Level l of BSMeshLODTriShape, and level l of index list i of BSLODMultiIndexTriShape (its lists' counts alternate). The base classes have
		// one size on SE and AE.
		constexpr std::size_t kMeshLodCounts = 0x160, kMultiIndexLodCounts = 0x1D8;
		constexpr std::uint32_t kShapeLevels = 3;

		/** @brief As the engine draws them: each level is the ones before it and its own triangles. Returns all. */
		std::uint32_t CaptureLevels(const RE::BSGeometry& a_geometry, std::uint8_t a_type, std::uint32_t a_list, std::array<std::uint32_t, 2>& a_ends)
		{
			const bool lists = MultiIndexGeometryType(a_type);
			const auto count = [&](std::uint32_t a_level) {
				return lists ? At<std::uint32_t>(&a_geometry, kMultiIndexLodCounts + (a_level * 2 + a_list) * sizeof(std::uint32_t)) :
				               At<std::uint32_t>(&a_geometry, kMeshLodCounts + a_level * sizeof(std::uint32_t));
			};
			static_assert(kShapeLevels == 3);
			a_ends[0] = count(0);
			a_ends[1] = a_ends[0] + count(1);
			return a_ends[1] + count(2);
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

	namespace
	{
		static_assert(Api::kNodeFieldCaptured == NodeRecord::kCaptured, "the Api's node fields are the capture's");

		/** @brief In place of the children. */
		void CaptureListOf(const RE::NiAVObject& a_node, NodeRecord& r)
		{
			r.captured.clear();
			Api::CaptureOrderedList(a_node, r.captured);
		}

		void CaptureSwitch(const RE::NiNode& a_node, NodeRecord& r)
		{
			// NiSwitchNode (AE 1.6.1170): flags +0x128, index +0x12C, revID +0x134, childRevID's data +0x140 and capacity +0x148.
			r.switchFlags = At<std::uint16_t>(&a_node, 0x128);
			r.switchIndex = At<std::int32_t>(&a_node, 0x12C);
			const auto revID = At<std::uint32_t>(&a_node, 0x134);
			const auto* childRevID = At<const std::uint32_t*>(&a_node, 0x140);
			const auto capacity = At<std::uint16_t>(&a_node, 0x148);
			const bool selects = r.switchIndex >= 0 && static_cast<std::uint32_t>(r.switchIndex) < a_node.GetChildren().capacity();
			r.switchCurrent = selects && childRevID && static_cast<std::uint32_t>(r.switchIndex) < capacity && childRevID[r.switchIndex] == revID;
			r.switchChild = selects ? a_node.GetChildren()[static_cast<std::uint16_t>(r.switchIndex)].get() : nullptr;
		}
	}

	/** @brief A geometry's own root has the geometry's hidden bit, which nothing above the root would carry. */
	static std::uint32_t FlagsOf(const RE::NiAVObject& a_object)
	{
		const auto flags = static_cast<std::uint32_t>(a_object.GetFlags().underlying());
		return GeometryRoots::Hidden(a_object) ? flags | static_cast<std::uint32_t>(RE::NiAVObject::Flag::kHidden) : flags;
	}

	NodeRecord CaptureNodeFields(const RE::NiAVObject& a_object, std::uint32_t a_fields)
	{
		using F = NodeRecord::Field;
		auto& object = const_cast<RE::NiAVObject&>(a_object);
		NodeRecord r;
		r.key = &a_object;
		if (a_fields & (F::kHidden | F::kFlags))
			r.flags = FlagsOf(a_object);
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
			if (Api::HasOrderedList(object.GetRTTI()))
				CaptureListOf(a_object, r);
		return r;
	}

	NodeRecord CaptureNode(const RE::NiAVObject& a_object)
	{
		auto& object = const_cast<RE::NiAVObject&>(a_object);
		NodeRecord r;
		r.key = &a_object;
		r.parent = a_object.parent;
		r.rtti = object.GetRTTI();
		r.flags = FlagsOf(a_object);
		r.name = a_object.name;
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
		if (Api::HasOrderedList(r.rtti)) {
			r.kind |= kKindCaptured;
			CaptureListOf(a_object, r);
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
		// The engine's own test, which every fade writer uses, not the RTTI chain.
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

	GeometryRecord CaptureGeometry(const RE::BSGeometry& a_geometry, bool a_copy)
	{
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
			r.triangleCount = LevelGeometryType(r.type) ? CaptureLevels(a_geometry, r.type, 0, r.levelEnds[0]) : shape.triangleCount;
		}
		// A particle geometry builds its vertices from the particle data at each draw (AE 107637). Its particles are ParticleSnapshots'.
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
			// A skinned decal (BSSkinnedDecalTriShape, the blood on an actor) shares its target's skin instance but draws its own renderer data once
			// with the whole palette: its vfunc 0x1B0 sends SetupAndDrawPass (AE 107644) past the partition loop. So it has no skin mesh and no
			// dismember flags.
			static const REL::Relocation<std::uintptr_t> skinnedDecalVtable{ RE::VTABLE_BSSkinnedDecalTriShape[0] };
			const bool skinnedDecal = *reinterpret_cast<const std::uintptr_t*>(&a_geometry) == skinnedDecalVtable.address();
			r.ownBuffers = skinnedDecal;
			// The mirror gives a captured partition to every geometry of the skin. A decal's capture holds none to give.
			if (!skinnedDecal) {
				if (partition)
					r.mesh = SkinMesh::Capture(a_geometry, *partition);
				r.shown = SkinMesh::ShownOf(*skin);
			}
		}
		r.property = data.shaderProperty.get();
		r.alpha = data.alphaProperty.get();
		if (MultiIndexGeometryType(r.type)) {
			const auto& multi = static_cast<const RE::BSMultiIndexTriShape&>(a_geometry).GetMultiIndexTrishapeRuntimeData();
			r.altIndexList = multi.altIndexBuffer;
			r.altIndexBuffer = multi.altIndexBuffer ? *reinterpret_cast<ID3D11Buffer* const*>(multi.altIndexBuffer) : nullptr;
			r.altIndexHeld.copy_from(r.altIndexBuffer);
			r.altPrimCount = LevelGeometryType(r.type) ? CaptureLevels(a_geometry, r.type, 1, r.levelEnds[1]) : multi.altPrimCount;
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
		return r;
	}

	bool ShowsEmptyOverlay(const RE::BSLightingShaderMaterialBase& a_material)
	{
		static const std::string emptyTexture = [] {
			// RaceMenu reads this setting through SKSE's GetConfigOption, so from skse.ini. The copy in skee64.ini is never read.
			const auto ini = Util::PathHelpers::GetDataPath() / "SKSE" / "skse.ini";
			std::array<wchar_t, MAX_PATH> value{};
			GetPrivateProfileStringW(L"Overlays/Data", L"sDefaultTexture", L"", value.data(), static_cast<DWORD>(value.size()), ini.c_str());
			// RaceMenu's own default when the setting is unset.
			std::string path = value[0] != L'\0' ? Util::WStringToString(value.data()) : std::string("textures\\actors\\character\\overlays\\default.dds");
			logger::info("[DCLF] empty overlays: skinned layers blended by their alpha are not drawn while their diffuse is {}", path);
			return path;
		}();
		const char* path = a_material.textureSet ? a_material.textureSet->GetTexturePath(RE::BSTextureSet::Texture::kDiffuse) : nullptr;
		// RaceMenu's overlay meshes and its setting spell the path in different cases.
		return path && Util::IEquals(path, emptyTexture);
	}

	bool CapturesMaterial(const RE::BSShaderProperty& a_property)
	{
		return netimmerse_cast<const RE::BSLightingShaderProperty*>(&a_property) ||
		       Extensions::PortOfRtti(const_cast<RE::BSShaderProperty&>(a_property).GetRTTI()) != 0;
	}

	PropertyRecord CaptureProperty(const RE::BSShaderProperty& a_property)
	{
		// As TakeMaterial names it: for a port that snapshots its property, the property itself.
		const auto* material = MaterialPort::NamesMaterial(a_property) ? a_property.material : reinterpret_cast<const RE::BSShaderMaterial*>(&a_property);  // lifetime-ok: an address to name, of the caller's live property
		return CaptureProperty(a_property, material);
	}

	PropertyRecord CaptureProperty(const RE::BSShaderProperty& a_property, const RE::BSShaderMaterial* a_material, bool a_readMaterial)
	{
		auto& property = const_cast<RE::BSShaderProperty&>(a_property);
		PropertyRecord r;
		r.key = &a_property;
		r.capturedFrame = SceneClock::Step();
		r.thread = ::GetCurrentThreadId();
		r.rtti = property.GetRTTI();
		r.flags = a_property.flags.underlying();
		r.material = a_material;
		r.fadeNode = Engine::Lifetime::FadeNodeKeyOf(&a_property);
		r.controllers = property.GetControllers() != nullptr;
		// A port that snapshots its property has the property in the material's place (MaterialPort::TakeMaterial).
		const auto* held = a_readMaterial && static_cast<const void*>(a_material) != &a_property ? a_material : nullptr;
		if (const auto* lighting = netimmerse_cast<const RE::BSLightingShaderProperty*>(&a_property)) {
			r.lighting = true;
			r.shadowPasses = lighting->shadowMapOrMaskPasses.head != nullptr;
			// Read once: the main thread may clear it meanwhile.
			const auto* effectData = lighting->effectData.get();
			r.effectData = effectData != nullptr;
			r.alpha = a_property.alpha;
			// The property flag that adds no membrane pass (bit 17) adds no holes either.
			r.blockOut = effectData && effectData->blockOutTexture && !(r.flags & (1ull << 17));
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
				r.contributorBits = Extensions::CapturePropertyBits(a_property, held, false);
				r.emptyOverlay = ShowsEmptyOverlay(*material);
				// Techniques 8 and 19, the landscape materials.
				if (feature == RE::BSShaderMaterial::Feature::kMultiTexLand || feature == RE::BSShaderMaterial::Feature::kMultiTexLandLODBlend) {
					const auto* land = static_cast<const RE::BSLightingShaderMaterialLandscape*>(material);
					// The shaders take the grid's position from the frame, so z holds whether the land has a LOD diffuse to fade to.
					r.landBlend = { land->landBlendParams.red, land->landBlendParams.green, land->terrainOverlayTexture ? 1.0f : 0.0f, 0.0f };
				}
			}
		} else if (const std::uint8_t port = Extensions::PortOfRtti(r.rtti)) {
			r.port = port;
			Extensions::CapturePort(port, a_property, held, r.emissive, r.feature, r.projected, r.sourcePath);
			if (a_readMaterial) {
				r.materialAlpha = Extensions::PortMaterialAlpha(port, reinterpret_cast<const std::byte*>(a_material));
				r.contributorBits = Extensions::CapturePropertyBits(a_property, held, true);
			}
		}
		return r;
	}

	Update CapturePropertyFields(const RE::BSShaderProperty& a_property, std::uint32_t a_fields)
	{
		constexpr std::uint32_t kRead = PropertyRecord::kMaterialAlpha | PropertyRecord::kMaterialOther | PropertyRecord::kLandBlend;
		if (!(a_fields & (kRead | PropertyRecord::kMaterial)))
			return { a_fields, CaptureProperty(a_property, nullptr, false) };
		// Only Lighting properties' materials and the ports' are read (CaptureProperty).
		if (!netimmerse_cast<const RE::BSLightingShaderProperty*>(&a_property) && !Extensions::PortOfRtti(const_cast<RE::BSShaderProperty&>(a_property).GetRTTI()))
			return { a_fields, CaptureProperty(a_property) };
		const auto taken = MaterialPort::TakeMaterial(a_property);
		// Without a reference the record keeps its values of the material, and the hook of the swap brings the new ones.
		if (taken.material && !taken.referenced)
			a_fields &= ~kRead;
		Update update{ a_fields, CaptureProperty(a_property, taken.freed ? nullptr : taken.material, taken.referenced) };
		if (taken.referenced)
			MaterialPort::ReleaseTaken(taken.material);
		return update;
	}

	AlphaRecord CaptureAlpha(const RE::NiAlphaProperty& a_alpha)
	{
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
		// Only a fade node on the geometry's chain is known to be alive.
		if (a_pins && g.property)
			if (auto* fadeNode = Engine::Lifetime::FadeNodeOf(a_geometry, static_cast<const RE::BSShaderProperty*>(g.property)); first(fadeNode))
				a_pins->emplace_back(fadeNode);
		// Another thread may swap the property's material and free the old one meanwhile, such as the loading thread's texture swaps. So a pinning
		// capture takes the material's reference first, under the material database's lock, and reads it only while held.
		auto captureProperty = [&](const void* a_property) {
			const auto& property = *static_cast<const RE::BSShaderProperty*>(a_property);
			if (!a_pins || !CapturesMaterial(property)) {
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
		CaptureLeaf(a_geometry, records);
		const auto& g = records.geometries.back();
		const RE::NiAVObject* parent = a_geometry.parent;
		const auto* property = static_cast<const RE::BSShaderProperty*>(g.property);
		const RE::NiAVObject* fadeNode = Engine::Lifetime::FadeNodeOf(a_geometry, property);
		const auto* layer = static_cast<const RE::BSShaderProperty*>(g.Layer());
		const RE::NiAVObject* layerFadeNode = Engine::Lifetime::FadeNodeOf(a_geometry, layer);
		if (parent)
			records.nodes.push_back(CaptureNode(*parent));
		if (fadeNode)
			records.nodes.push_back(CaptureNode(*fadeNode));
		if (layerFadeNode)
			records.nodes.push_back(CaptureNode(*layerFadeNode));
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
		PublishedSet drawnRoots;
	}

	void SetDrawnRoots(std::vector<const void*> a_roots)
	{
		drawnRoots.Publish(std::move(a_roots));
	}

	const RE::NiAVObject* WorldRoot()
	{
		static std::atomic<const RE::NiAVObject*> made{ nullptr };
		if (const auto* root = made.load(std::memory_order_acquire))
			return root;
		const auto* root = static_cast<const RE::NiAVObject*>(CS_ENGINE_READ(Data, RE::Main::WorldRootNode()));
		made.store(root, std::memory_order_release);
		return root;
	}

	bool InWorld(const RE::NiAVObject* a_object)
	{
		const auto* root = WorldRoot();
		const RE::NiAVObject* top = nullptr;
		for (std::uint32_t depth = 0; root && a_object && depth <= kMaxDepth; ++depth, a_object = a_object->parent) {
			if (a_object == root)
				return true;
			top = a_object;
		}
		// A portal graph's parentless root: listed by the always-render writers' events, or by the category capture.
		if (!top || top->parent)
			return false;
		return AlwaysRender::Listed(top) || GeometryRoots::Listed(top) || drawnRoots.Has(top);
	}

	std::unique_ptr<Records> CaptureAttached(const RE::NiAVObject& a_root, bool a_loaded)
	{
		if (!InWorld(&a_root))
			return nullptr;
		auto out = std::make_unique<Records>();
		out->sequence = NextSequence();
		out->pinning = true;
		if (!a_loaded || !LoadedCapture::TakeOver(a_root, *out))
			Visit(a_root, *out);
		// A geometry's owner and the fade node its property names can be above the root, and the scene work takes their references here.
		for (const auto* ancestor = a_root.parent; ancestor; ancestor = ancestor->parent)
			out->pins.emplace_back(const_cast<RE::NiNode*>(ancestor));
		return out;
	}

	Update CaptureChildEdit(const RE::NiNode& a_parent, const RE::NiAVObject& a_child, std::uint64_t a_sequence)
	{
		// A switch's selected child and an ordered list are read through the children.
		std::uint32_t fields = NodeRecord::kChildren;
		if (const_cast<RE::NiNode&>(a_parent).AsSwitchNode())
			fields |= NodeRecord::kSwitch;
		if (Api::HasOrderedList(const_cast<RE::NiNode&>(a_parent).GetRTTI()))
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

	namespace
	{
		struct SequenceTag;
		using Sequence = NumberHolds<SequenceTag>;
	}

	std::uint64_t NextSequence() { return Sequence::Next(); }
	std::uint64_t SequenceFloor() { return Sequence::Floor(); }
	SequenceHold::SequenceHold() noexcept { Sequence::Open(); }
	SequenceHold::~SequenceHold() { Sequence::Close(); }

	OpenHold LowestHold()
	{
		const auto lowest = Sequence::Lowest();
		return { lowest.number, lowest.thread };
	}

	void NoteAbandoned(const char* a_what, const RE::NiAVObject* a_object)
	{
		if (Sequence::Held())
			return;
		constexpr std::uint32_t kLines = 32;
		static std::atomic<std::uint32_t> lines{ 0 };
		const auto line = lines.fetch_add(1, std::memory_order_relaxed);
		if (line >= kLines)
			return;
		struct Reading
		{
			const RE::NiAVObject* object;
			char name[96];
		} reading{ a_object, {} };
		if (a_object)
			(void)CrashDump::GuardedWalk([](void* a_data) {
				auto& to = *static_cast<Reading*>(a_data);
				const char* from = to.object->name.c_str();  // lifetime-ok: a fault ends the read
				for (std::size_t at = 0; from && at + 1 < sizeof(to.name) && from[at]; ++at)
					to.name[at] = from[at] >= ' ' && from[at] <= '~' ? from[at] : '?';
			},
				&reading);
		logger::error("[DCLF] an exception ended {} on thread {}, and something above caught it: '{}' ({:p}). The scene lacks what it would have brought until the next such write{}", a_what,
			::GetCurrentThreadId(), reading.name, static_cast<const void*>(a_object), line + 1 == kLines ? " (later ones are not logged)" : "");
	}

	std::uint64_t TakeMaterialsFreed()
	{
		return materialsFreed.exchange(0, std::memory_order_relaxed);
	}
}
