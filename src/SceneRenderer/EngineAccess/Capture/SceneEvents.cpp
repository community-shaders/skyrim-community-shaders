// The scene's event handlers. Each SceneWriterFramework hook pushes the mirror's update and the scene pass's event on the writer's thread.

#include "SceneRenderer/EngineAccess/Capture/SceneEvents.h"
#include "SceneRenderer/EngineAccess/Capture/SkinPartitionWatch.h"
#include "SceneRenderer/EngineAccess/Capture/SceneWriter.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/EngineAccess/HookSites.h"
#include "SceneRenderer/Extensions/EngineEvents.h"
#include "SceneRenderer/Extensions/MaterialPorts.h"
#include "SceneRenderer/Extensions/Registry.h"
#include "SceneRenderer/Gpu/FrameValueMoves.h"
#include "SceneRenderer/Gpu/WriterPublish.h"
#include "SceneRenderer/Gpu/ScenePublish.h"
#include "SceneRenderer/Shading/MaterialPort.h"
#include "SceneRenderer/Shading/MaterialWrites.h"
#include "SceneRenderer/Observe/Hooks.h"
#include "SceneRenderer/Observe/SceneEvents.h"
#include "RenderGraph/Fatal.h"

#include <algorithm>
#include <bit>
#include <utility>
#include <vector>

namespace SceneRenderer::Scene
{
	// Each handler takes the values it compares into scratch on PRE and pushes on POST, on the writer's thread.
	namespace
	{
		using SceneWriter::Arg;
		using SceneWriter::IsPre;

		// Extensions::SwitchEventHold's state. The held switches are referenced so they outlive the hold whatever the engine does meanwhile.
		thread_local std::uint32_t switchHoldDepth = 0;
		thread_local std::vector<RE::NiPointer<RE::NiAVObject>> heldSwitches;

		std::uintptr_t Bits(float a_value) { return std::bit_cast<std::uint32_t>(a_value); }
		float FloatOf(std::uintptr_t a_word) { return std::bit_cast<float>(static_cast<std::uint32_t>(a_word)); }

		// The flags' fade bits (+0xF4: 14 faded in, 15 settled).
		std::uint32_t FadeFlags(const RE::BSFadeNode* a_fade)
		{
			return *reinterpret_cast<const std::uint32_t*>(reinterpret_cast<const std::byte*>(a_fade) + 0xF4) & ((1u << 14) | (1u << 15));
		}

		// BSFadeNode::OnVisible (slot 0x34) and FUN_14147a160, the fade state machine: currentFade, the door state (+0x154) and the
		// fade bits. A first update that snaps a new node in leaves its fade at 1 and only sets bit 14.
		void OnFadeValues(const SWF_EventHeader* a_event, std::uintptr_t* a_scratch, void*)
		{
			auto* fade = Arg<RE::BSFadeNode*>(a_event, 0);
			if (IsPre(a_event)) {
				a_scratch[0] = Bits(CurrentFade(fade));
				a_scratch[1] = fade->GetRuntimeData().unk154;
				a_scratch[2] = FadeFlags(fade);
				return;
			}
			const float before = FloatOf(a_scratch[0]);
			const auto door = static_cast<std::uint8_t>(a_scratch[1]);
			if (CurrentFade(fade) != before || fade->GetRuntimeData().unk154 != door || FadeFlags(fade) != a_scratch[2]) {
				PushNodeUpdate(fade, SceneCapture::NodeRecord::kFadeCurrent | SceneCapture::NodeRecord::kFadeDoor);
				ScenePublish::NoteFade(fade);
			}
		}


		/** @brief FUN_14147a430 (node, level), the only writer of the fade node's LOD level (+0x152 & 0xF). */
		void OnLodLevel(const SWF_EventHeader* a_event, std::uintptr_t* a_scratch, void*)
		{
			auto* fade = Arg<RE::BSFadeNode*>(a_event, 0);
			const std::uint8_t level = fade->GetRuntimeData().unk152 & 0xF;
			if (IsPre(a_event))
				a_scratch[0] = level;
			else if (level != a_scratch[0]) {
				PushNodeUpdate(fade, SceneCapture::NodeRecord::kFadeLevel);
				ScenePublish::NoteFade(fade);
			}
		}

		// Sky::SetColor (0x14040d970) writes a weather-blend colour in place, and external emittance may point at it.
		void OnSkySetColor(const SWF_EventHeader* a_event, std::uintptr_t* a_scratch, void*)
		{
			auto* colour = Arg<RE::NiColor*>(a_event, 1);
			static_assert(sizeof(RE::NiColor) <= 2 * sizeof(std::uintptr_t));
			if (!colour)
				return;
			if (IsPre(a_event))
				std::memcpy(a_scratch, colour, sizeof(RE::NiColor));
			else if (std::memcmp(a_scratch, colour, sizeof(RE::NiColor)) != 0) {
				ScenePublish::PublishEmittance(colour);
				emittanceEvents.Push(colour);
			}
		}

		/**
		* @brief The cell's emittance update (FUN_1402b4390), which also writes the colour of each light form that objects of the cell take
		* their external emittance from. A form's colour is black until the first such update, which comes after the objects are attached
		* and point at it. Regions' colours go through Sky::SetColor.
		*/
		struct CellEmittanceUpdate
		{
			static void thunk(RE::TESObjectCELL* a_cell)
			{
				// The update repeats with the same colours every frame, so this stays empty after a light's first.
				std::vector<const RE::NiColor*> changed;
				const auto written = [](const RE::Color& a_color) {
					constexpr float kScale = 1.0f / 255.0f;  // multiplied as the engine does it, for the same bits
					return RE::NiColor(a_color.red * kScale, a_color.green * kScale, a_color.blue * kScale);
				};
				if (auto* loaded = a_cell ? a_cell->GetRuntimeData().loadedData : nullptr)
					for (const auto& source : loaded->emittanceSourceRefMap)
						if (const auto* light = source.first ? source.first->As<RE::TESObjectLIGH>() : nullptr)
							if (light->emittanceColor != written(light->data.color))
								changed.push_back(&light->emittanceColor);
				func(a_cell);
				for (const auto* colour : changed) {
					ScenePublish::PublishEmittance(colour);
					emittanceEvents.Push(colour);
				}
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		// FUN_141480fc0 (object, &colour) points external emittance at a colour. The colour is a classification input, so this is a property event.
		void OnSetExternalEmittance(const SWF_EventHeader* a_event, std::uintptr_t* a_scratch, void*)
		{
			if (IsPre(a_event)) {
				auto* object = Arg<RE::NiAVObject*>(a_event, 0);
				auto* geometry = object ? object->AsGeometry() : nullptr;
				auto* shaderProperty = geometry ? geometry->GetGeometryRuntimeData().shaderProperty.get() : nullptr;
				auto* property = shaderProperty ? netimmerse_cast<RE::BSLightingShaderProperty*>(shaderProperty) : nullptr;
				// A port property's emissive re-point is an event too.
				const std::uint8_t port = shaderProperty && !property ? Extensions::PortOfRtti(shaderProperty->GetRTTI()) : std::uint8_t{ 0 };
				const auto emissiveOf = port ? Extensions::MaterialPorts()[port].emissiveOf : nullptr;
				a_scratch[0] = reinterpret_cast<std::uintptr_t>(property);
				a_scratch[1] = reinterpret_cast<std::uintptr_t>(shaderProperty);
				a_scratch[2] = reinterpret_cast<std::uintptr_t>(property ? property->emissiveColor : emissiveOf ? emissiveOf(*shaderProperty) :
																												  nullptr);
				a_scratch[3] = port;
				return;
			}
			auto* property = reinterpret_cast<RE::BSLightingShaderProperty*>(a_scratch[0]);
			auto* shaderProperty = reinterpret_cast<RE::BSShaderProperty*>(a_scratch[1]);
			const void* before = reinterpret_cast<const void*>(a_scratch[2]);
			const auto port = static_cast<std::uint8_t>(a_scratch[3]);
			const auto emissiveOf = port ? Extensions::MaterialPorts()[port].emissiveOf : nullptr;
			if (property && property->emissiveColor != before) {
				ScenePublish::PublishShading(property);
				PushPropertyChange(property, SceneCapture::PropertyRecord::kEmissive);
			} else if (emissiveOf && emissiveOf(*shaderProperty) != before) {
				PushPropertyChange(shaderProperty, SceneCapture::PropertyRecord::kEmissive);
			}
		}

		// FUN_1402d1280 and FUN_1402d5090 place a reference's 3D in its cell. They write the LOD type inline at +0x153 and snap only on
		// one branch, so read the statics after the call.
		void OnCellPlaceReference(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			auto* reference = Arg<RE::TESObjectREFR*>(a_event, 1);
			auto* root = reference ? reference->Get3D() : nullptr;
			if (auto* fade = root ? root->AsFadeNode() : nullptr) {
				PushNodeUpdate(fade, kFadeStatics | kFadeState);
			}
		}

		// FUN_140b44490 rebuilds the rigid body's motion in place. Every motion type path ends here.
		void OnRigidBodyMotionType(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			if (auto* body = Arg<RE::hkpRigidBody*>(a_event, 0))
				PushNodeUpdate(RE::TESHavokUtilities::FindCollidableObject(*body->GetCollidable()), SceneCapture::NodeRecord::kBody);
		}

		// NiObjectNET::RemoveController (0x140d269a0).
		void OnRemoveController(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			auto* target = Arg<RE::NiObjectNET*>(a_event, 0);
			if (!target)
				return;
			if (auto* object = netimmerse_cast<RE::NiAVObject*>(target))
				PushNodeUpdate(object, SceneCapture::NodeRecord::kControllers);
			else
				PushPropertyUpdate(netimmerse_cast<RE::BSShaderProperty*>(target), SceneCapture::PropertyRecord::kControllers);
		}

		// NiObjectNET::PrependController (FUN_140d268d0).
		void OnPrependController(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			auto* target = Arg<RE::NiObjectNET*>(a_event, 0);
			if (!target)
				return;
			if (auto* object = netimmerse_cast<RE::NiAVObject*>(target)) {
				ChangeOrder::Push([&] { PushNodeUpdate(object, SceneCapture::NodeRecord::kControllers); }, [&] { PushNode(object); });
				FrameValueMoves::PushNode(object);
			} else {
				// An alpha property has no controllers in its record, and its entries are classified again all the same.
				ChangeOrder::Push([&] { PushPropertyUpdate(netimmerse_cast<RE::BSShaderProperty*>(target), SceneCapture::PropertyRecord::kControllers); },
					[&] { propertyEvents.Push(target); });
			}
		}

		// FUN_140ea55a0: a node's transform from its rigid body.
		void OnHavokNodeTransform(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			auto* collision = Arg<RE::NiCollisionObject*>(a_event, 0);
			PushNode(collision->sceneObject);
			FrameValueMoves::PushNode(collision->sceneObject);
			WriterPublish::OnHavokNode(collision->sceneObject);
		}

		// BSDismemberSkinInstance::UpdateDismemberPartion (0x14021a530) and the two writers below store visible after a load. The mirror finds the geometry by its skin.
		void PushSkinShown(const RE::BSDismemberSkinInstance* a_skin)
		{
			if (!a_skin)
				return;
			SceneCapture::GeometryRecord record;
			record.skin = a_skin;
			const auto& data = a_skin->GetRuntimeData();
			if (data.partitions)
				for (std::int32_t i = 0; i < data.numPartitions; ++i)
					record.shown.push_back(data.partitions[i].visible ? 1 : 0);
			SceneTracker::Get().PushUpdate(SceneCapture::Update{ SceneCapture::GeometryRecord::kDismember, std::move(record) });
		}

		void OnDismemberPartition(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			PushSkinShown(Arg<RE::BSDismemberSkinInstance*>(a_event, 0));
		}

		// FUN_140218200 stores an armor's shown partitions inline, on a job thread.
		void OnBipedDismemberPartitions(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			PushSkinShown(Arg<RE::BSDismemberSkinInstance*>(a_event, 2));
		}

		// FUN_140d31df0 shows every partition under an object inline, on a loader thread for a head attach. It calls itself for each child, so
		// each geometry has its own event.
		void OnDismemberShowAll(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			auto* object = Arg<RE::NiAVObject*>(a_event, 0);
			if (const auto* geometry = object ? object->AsGeometry() : nullptr)
				PushSkinShown(netimmerse_cast<const RE::BSDismemberSkinInstance*>(geometry->GetGeometryRuntimeData().skinInstance.get()));
		}

		// The four quads' first geometry of a TESObjectLAND's loaded nodes (+0x40).
		template <class F>
		void ForEachLandQuad(const RE::TESObjectLAND* a_land, F&& a_visit)
		{
			const auto* loaded = a_land ? Engine::At<const RE::NiNode* const*>(a_land, 0x40) : nullptr;
			if (!loaded)
				return;
			for (std::uint32_t quad = 0; quad < 4; ++quad) {
				const auto* node = loaded[quad];
				if (!node || node->GetChildren().empty() || !node->GetChildren()[0])
					continue;
				if (auto* geometry = node->GetChildren()[0]->AsGeometry())
					a_visit(*geometry);
			}
		}

		// FUN_1402ad800 stores a land's landscape properties into its four quads (+0x128) after their attach.
		void OnLandSetupProperties(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			ForEachLandQuad(Arg<RE::TESObjectLAND*>(a_event, 0), [](RE::BSGeometry& a_geometry) { PushLeafUpdate(a_geometry); });
		}

		// FUN_1402ad0e0 gives each quad's material its LOD blend textures (+0xF8, +0x100) and landBlendParams (+0x108) after the cell's
		// attach. The record otherwise holds null for t13 and t15.
		void OnLandBlendParams(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			ForEachLandQuad(Arg<RE::TESObjectLAND*>(a_event, 0), [](RE::BSGeometry& a_geometry) {
				const auto* property = a_geometry.GetGeometryRuntimeData().shaderProperty.get();
				if (property)
					MaterialWrites::NoteWritten(property->material);
				PushPropertyUpdate(property, SceneCapture::PropertyRecord::kLandBlend);
			});
		}

		RE::BSGeometry* GeometryArg(const SWF_EventHeader* a_event, std::uint32_t a_index)
		{
			auto* object = Arg<RE::NiAVObject*>(a_event, a_index);
			return object ? object->AsGeometry() : nullptr;
		}

		// FUN_1414abd10 sets projected UV flags and params inline on every Lighting or grass property under the object.
		void OnPropertiesProjectedUV(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			if (auto* geometry = GeometryArg(a_event, 0))
				PushPropertyUpdate(geometry->GetGeometryRuntimeData().shaderProperty.get(),
					SceneCapture::PropertyRecord::kFlags | SceneCapture::PropertyRecord::kProjected);
		}

		// BSGeometry::AttachProperty (0x140267cf0) sets the alpha property (+0x120) after attach, as object LOD blocks do.
		void OnGeometryAttachAlpha(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			if (auto* geometry = Arg<RE::BSGeometry*>(a_event, 0))
				PushLeafUpdate(*geometry);
		}

		// FUN_1414ab770 writes the alpha test threshold (+0x32) inline every frame of a fade, and FUN_1401e95a0 swaps it for harvested flora.
		// A changed threshold is a structural event, since static flora is never rewritten otherwise. Unchanged values push nothing.
		void OnAlphasSetThreshold(const SWF_EventHeader* a_event, std::uintptr_t* a_scratch, void*)
		{
			auto* geometry = GeometryArg(a_event, 0);
			const auto* alpha = geometry ? static_cast<const RE::NiAlphaProperty*>(geometry->GetGeometryRuntimeData().alphaProperty.get()) : nullptr;
			if (!alpha)
				return;
			if (IsPre(a_event)) {
				a_scratch[0] = alpha->alphaThreshold;
				return;
			}
			if (alpha->alphaThreshold == a_scratch[0])
				return;
			PushAlphaChange(alpha, SceneCapture::AlphaRecord::kThreshold);
		}

		// BSNiAlphaPropertyTestRefController::Update (slot 0x27) stores its target's threshold (+0x32) inline, on the thread of the update
		// pass that reaches the geometry. An alpha property with a controller is not per frame, so the change must be an event.
		void OnAlphaTestRefController(const SWF_EventHeader* a_event, std::uintptr_t* a_scratch, void*)
		{
			auto* controller = Arg<RE::NiTimeController*>(a_event, 0);
			auto* alpha = controller ? netimmerse_cast<RE::NiAlphaProperty*>(controller->target) : nullptr;
			if (!alpha)
				return;
			if (IsPre(a_event)) {
				a_scratch[0] = alpha->alphaThreshold;
				return;
			}
			if (alpha->alphaThreshold == a_scratch[0])
				return;
			static std::atomic_flag logged;
			if (!logged.test_and_set(std::memory_order_relaxed))
				logger::info("[DCLF] scene events: first alpha test-ref controller write ({} to {})", a_scratch[0], alpha->alphaThreshold);
			PushAlphaChange(alpha, SceneCapture::AlphaRecord::kThreshold);
		}

		// NiAVObject::SetRefraction (AE 106513, recursive, one call per geometry): kTempRefraction goes through SetFlags, which has its
		// own event, then the power is stored into the Lighting material (+0x84) inline. The shading row holds that power.
		void OnSetRefraction(const SWF_EventHeader* a_event, std::uintptr_t* a_scratch, void*)
		{
			auto* geometry = GeometryArg(a_event, 0);
			auto* shader = geometry ? geometry->GetGeometryRuntimeData().shaderProperty.get() : nullptr;
			auto* property = shader ? netimmerse_cast<RE::BSLightingShaderProperty*>(shader) : nullptr;
			if (IsPre(a_event)) {
				const auto* material = property ? static_cast<const RE::BSLightingShaderMaterialBase*>(property->material) : nullptr;
				a_scratch[0] = reinterpret_cast<std::uintptr_t>(property);
				a_scratch[1] = reinterpret_cast<std::uintptr_t>(material);
				a_scratch[2] = Bits(material ? material->refractionPower : 0.0f);
				return;
			}
			if (!property || reinterpret_cast<std::uintptr_t>(property) != a_scratch[0])
				return;
			const auto* material = static_cast<const RE::BSLightingShaderMaterialBase*>(property->material);
			if (!material || (reinterpret_cast<std::uintptr_t>(material) == a_scratch[1] && Bits(material->refractionPower) == a_scratch[2]))
				return;
			static std::atomic_flag logged;
			if (!logged.test_and_set(std::memory_order_relaxed))
				logger::info("[DCLF] scene events: first refraction power write ('{}', power {})", geometry->name.c_str(), material->refractionPower);
			MaterialWrites::NoteWritten(material);
			MaterialWrites::NoteShading(property);
		}

		// FUN_1414ab580 sets weapon blood: the hidden bit, kWeaponBlood, and alpha blend bits cleared inline (& 0xFE01).
		void OnWeaponBloodGeometry(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			if (auto* geometry = GeometryArg(a_event, 0)) {
				if (const auto* alpha = geometry->GetGeometryRuntimeData().alphaProperty.get()) {
					PushAlphaChange(alpha, SceneCapture::AlphaRecord::kFlags);
				}
				PushNodeUpdate(geometry, SceneCapture::NodeRecord::kHidden);
			}
		}

		// FUN_140e880e0 releases a node's collision object (+0x40) as an equipped item loses physics. The node is at visit +0x10.
		void OnReleaseCollisionObject(const SWF_EventHeader* a_event, std::uintptr_t* a_scratch, void*)
		{
			if (IsPre(a_event)) {
				auto* visit = Arg<std::byte*>(a_event, 0);
				a_scratch[0] = visit ? *reinterpret_cast<std::uintptr_t*>(visit + 0x10) : 0;
			} else
				PushNodeUpdate(reinterpret_cast<RE::NiAVObject*>(a_scratch[0]), SceneCapture::NodeRecord::kBody);
		}

		// bhkWorld::InitHavok (0x140e86ad0) moves a collision object between nodes and clears the source's +0x40 inline.
		void OnHavokInit(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			PushNodeUpdate(Arg<RE::NiAVObject*>(a_event, 1), SceneCapture::NodeRecord::kBody);
			PushNodeUpdate(Arg<RE::NiAVObject*>(a_event, 2), SceneCapture::NodeRecord::kBody);
		}

		// The 3D's LOD type (+0x153 & 0xF) after an inline writer: Papyrus Disable with a fade (FUN_140a3db90, type 9) or Enable (0x14034c9f0).
		void PushReferenceFadeType(RE::TESObjectREFR* a_reference)
		{
			auto* root = a_reference ? a_reference->Get3D() : nullptr;
			if (auto* fade = root ? root->AsFadeNode() : nullptr)
				PushNodeUpdate(fade, SceneCapture::NodeRecord::kFadeType);
		}
		void OnReferenceDisable(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			PushReferenceFadeType(Arg<RE::TESObjectREFR*>(a_event, 0));
		}
		void OnEnableCommand(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			PushReferenceFadeType(Arg<RE::TESObjectREFR*>(a_event, 2));
		}
		// Papyrus Enable (AE 56492) resets a LOD type of 9 inline on the VM thread, as Disable set it.
		void OnReferenceEnable(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			PushReferenceFadeType(Arg<RE::TESObjectREFR*>(a_event, 0));
		}

		// FUN_140e8bd40, NiAVObject::SetCollisionObject (+0x40). A loader's clutter gets its body after the capture.
		void OnSetCollisionObject(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			PushNodeUpdate(Arg<RE::NiAVObject*>(a_event, 0), SceneCapture::NodeRecord::kBody);
		}

		// FUN_14147c1e0 sets one shader flag on every property under the object, inline rather than through SetFlags.
		void OnPropertiesSetFlag(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			if (auto* geometry = GeometryArg(a_event, 0)) {
				ScenePublish::PublishShading(geometry->GetGeometryRuntimeData().shaderProperty.get());
				PushPropertyUpdate(geometry->GetGeometryRuntimeData().shaderProperty.get(),
					SceneCapture::PropertyRecord::kFlags | SceneCapture::PropertyRecord::kMaterialOther);
			}
		}

		// FUN_14147c690 sets the fade node (+0x60) of every shader property under the object.
		void OnPropertiesSetFadeNode(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			// A leaf update, not a property update, because only the leaf carries a reference. Otherwise an entry attached before the fade node was set would leave its root unlisted.
			if (auto* geometry = GeometryArg(a_event, 1))
				PushLeafUpdate(*geometry);
		}

		// FUN_14147a9b0 is the fade range's only writer (+0x128, +0x12C).
		void OnFadeSetRange(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			PushNodeUpdate(Arg<RE::BSFadeNode*>(a_event, 0), SceneCapture::NodeRecord::kFadeNear | SceneCapture::NodeRecord::kFadeFar);
		}

		// FUN_14147aa00 sets the fade node's LOD type (+0x153 & 0xF).
		void OnFadeSetLodType(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			PushNodeUpdate(Arg<RE::BSFadeNode*>(a_event, 0), SceneCapture::NodeRecord::kFadeType);
			ScenePublish::NoteFade(Arg<RE::BSFadeNode*>(a_event, 0));
		}

		// BSLightingShaderProperty::GetRenderPasses (slot 0x2A).
		void OnLodFadeRenderPasses(const SWF_EventHeader* a_event, std::uintptr_t* a_scratch, void*)
		{
			auto* property = Arg<RE::BSLightingShaderProperty*>(a_event, 0);
			if (IsPre(a_event)) {
				a_scratch[0] = Bits(property->specularLODFade);
				a_scratch[1] = Bits(property->envmapLODFade);
				a_scratch[2] = Bits(property->alpha);
				return;
			}
			// The LOD fades and the alpha left on the property, which non-member records shade with.
			if (Bits(property->specularLODFade) != a_scratch[0] || Bits(property->envmapLODFade) != a_scratch[1] || Bits(property->alpha) != a_scratch[2]) {
				ScenePublish::PublishShading(property);
				lodFadeEvents.Push(property);
			}
			if (Bits(property->alpha) != a_scratch[2])
				PushPropertyUpdate(property, SceneCapture::PropertyRecord::kAlphaValue);
		}

		// BSEffectShaderProperty::GetRenderPasses (slot 0x2A) stores the fade alpha inline, as a Lighting property's does.
		void OnEffectRenderPasses(const SWF_EventHeader* a_event, std::uintptr_t* a_scratch, void*)
		{
			auto* property = Arg<RE::BSShaderProperty*>(a_event, 0);
			if (IsPre(a_event)) {
				a_scratch[0] = Bits(property->alpha);
				return;
			}
			if (Bits(property->alpha) == a_scratch[0])
				return;
			ScenePublish::PublishShading(property);
			lodFadeEvents.Push(property);
			PushPropertyUpdate(property, SceneCapture::PropertyRecord::kAlphaValue);
		}

		// BSShaderProperty::SetFlags (0x14147bee0).
		void OnPropertySetFlags(const SWF_EventHeader* a_event, std::uintptr_t* a_scratch, void*)
		{
			auto* property = Arg<RE::BSShaderProperty*>(a_event, 0);
			if (IsPre(a_event))
				a_scratch[0] = property->flags.underlying();
			else if (property->flags.underlying() != a_scratch[0]) {
				ScenePublish::PublishShading(property);
				// The glints follow kVertexLighting.
				PushPropertyChange(property, SceneCapture::PropertyRecord::kFlags | SceneCapture::PropertyRecord::kMaterialOther);
				MaterialWrites::NoteSetterWrite(property, nullptr);
			}
		}

		// BSShaderProperty::SetMaterial (0x14147bff0).
		void OnPropertySetMaterial(const SWF_EventHeader* a_event, std::uintptr_t* a_scratch, void*)
		{
			auto* property = Arg<RE::BSShaderProperty*>(a_event, 0);
			if (IsPre(a_event))
				a_scratch[0] = reinterpret_cast<std::uintptr_t>(property->material);
			else if (reinterpret_cast<std::uintptr_t>(property->material) != a_scratch[0]) {
				// The new material's capture first, so it is drained before the update that names it is applied. The hold keeps it until
				// that update is pushed.
				const SceneCapture::SequenceHold hold;
				if (netimmerse_cast<const RE::BSLightingShaderProperty*>(property) || Extensions::PortOn(Extensions::PortOfRtti(property->GetRTTI())))
					MaterialPort::PushCaptureOf(*property, property->material);
				ScenePublish::PublishShading(property);
				PushPropertyChange(property, SceneCapture::PropertyRecord::kMaterial | SceneCapture::PropertyRecord::kMaterialAlpha |
												 SceneCapture::PropertyRecord::kMaterialOther);
				MaterialWrites::NoteSetterWrite(property, property->material);
			}
		}

		// BSLightingShaderProperty::SetMaterialAlpha (vtable slot 0x31).
		void OnPropertySetMaterialAlpha(const SWF_EventHeader* a_event, std::uintptr_t* a_scratch, void*)
		{
			auto* property = Arg<RE::BSLightingShaderProperty*>(a_event, 0);
			const auto* material = static_cast<const RE::BSLightingShaderMaterialBase*>(property->material);
			if (IsPre(a_event))
				a_scratch[0] = Bits(material ? material->materialAlpha : 0.0f);
			else if (material && Bits(material->materialAlpha) != a_scratch[0]) {
				ScenePublish::PublishShading(property);
				PushPropertyChange(property, SceneCapture::PropertyRecord::kMaterialAlpha);
			}
		}

		// Each move key goes to both the scene pass and FrameValues' producer.
		void PushMoved(const void* a_key)
		{
			PushMove(a_key);
			FrameValueMoves::PushKey(a_key);
		}

		// SceneWriterFramework's movers, counted by writer slot. Slots 2-4 are reserved for Features/Actors.
		void OnMoved(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			const auto& event = *reinterpret_cast<const SWF_MovedEvent*>(a_event);
			static constexpr std::size_t kSlots[] = { 0, 1, 5, 6, 9 };
			PushMoved(event.key);
			WriterPublish::OnMoved(event.key, event.writer, event.keyKind);
			if (event.writer < std::size(kSlots))
				CountMove(kSlots[event.writer]);
		}

		// A plugin's scene write made through SWF: a property swapped on a geometry, or an alpha property's flags.
		void OnSceneWrite(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			const auto& write = *reinterpret_cast<const SWF_SceneWriteEvent*>(a_event);
			if (write.kind == SWF_WRITE_SHADER_PROPERTY || write.kind == SWF_WRITE_ALPHA_PROPERTY) {
				if (auto* geometry = static_cast<RE::NiAVObject*>(write.object)->AsGeometry())
					PushLeafUpdate(*geometry);
			} else if (write.kind == SWF_WRITE_ALPHA_FLAGS) {
				PushAlphaChange(static_cast<const RE::NiAlphaProperty*>(write.object), SceneCapture::AlphaRecord::kFlags);
			}
		}

		// A shader property's reported write: its material captured and its record taken again.
		void PushPropertyWritten(RE::BSShaderProperty* a_property, SWF_Fields a_fields)
		{
			if (!a_property)
				return;
			// The record may be the first to name the material, whose capture is let go unless the hold spans both pushes.
			const SceneCapture::SequenceHold hold;
			if ((a_fields & SWF_FIELD_MATERIAL) && a_property->material) {
				MaterialWrites::NoteWritten(a_property->material);
				MaterialWrites::NoteShading(a_property);
			}
			ScenePublish::PublishShading(a_property);
			PushPropertyChange(a_property, (1u << SceneCapture::PropertyRecord::kFieldCount) - 1);
		}

		// An NiSwitchNode's index changed. Under a hold, the node is pushed once when the hold ends.
		void PushSwitchIndex(RE::NiAVObject* a_switch)
		{
			if (a_switch && switchHoldDepth)
				heldSwitches.emplace_back(a_switch);
			else
				PushSwitch(a_switch);
		}

		// The report's bits something here or elsewhere follows: HiddenStores the hidden bit, FadeEvents the fade, FaceSnapshots the skin too.
		constexpr SWF_Fields kFollowedFields = SWF_FIELD_HIDDEN | SWF_FIELD_TRANSFORM | SWF_FIELD_FADE | SWF_FIELD_SWITCH_INDEX | SWF_FIELD_CHILDREN |
		                                       SWF_FIELD_PROPERTIES | SWF_FIELD_SHADER_FLAGS | SWF_FIELD_MATERIAL | SWF_FIELD_SKIN | SWF_FIELD_MESH;

		// A plugin's report of its own direct store, such as RaceMenu's NiOverride values and body morphs.
		void OnWritten(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			const auto& written = *reinterpret_cast<const SWF_WrittenEvent*>(a_event);
			if (!written.object)
				return;
			const SWF_Fields fields = written.fields;
			if (const SWF_Fields unknown = fields & ~kFollowedFields) {
				static std::atomic_flag logged;
				if (!logged.test_and_set(std::memory_order_relaxed))
					logger::warn("[DCLF] scene events: a plugin reported a write of fields {:#x}, which nothing follows: the scene keeps their old values", unknown);
			}
			// A material is no NiObject, so tell it by its vtable, never by a virtual call.
			const void* vtable = *static_cast<const void* const*>(written.object);
			if (Extensions::MaterialClassOf(vtable) || Extensions::PortOfVtable(vtable)) {
				if (fields & SWF_FIELD_MATERIAL)
					MaterialWrites::NoteWritten(static_cast<const RE::BSShaderMaterial*>(written.object));
				return;
			}
			auto* object = static_cast<RE::NiObject*>(written.object);
			if (fields & (SWF_FIELD_MATERIAL | SWF_FIELD_SHADER_FLAGS))
				if (auto* property = netimmerse_cast<RE::BSShaderProperty*>(object)) {
					PushPropertyWritten(property, fields);
					return;
				}
			auto* node = netimmerse_cast<RE::NiAVObject*>(object);
			if (!node)
				return;
			auto* geometry = node->AsGeometry();
			if (geometry && (fields & (SWF_FIELD_MATERIAL | SWF_FIELD_SHADER_FLAGS)))
				PushPropertyWritten(geometry->GetGeometryRuntimeData().shaderProperty.get(), fields);
			if (geometry && (fields & SWF_FIELD_PROPERTIES))
				PushLeafUpdate(*geometry);
			if (geometry && (fields & SWF_FIELD_SKIN))
				PushGeometryUpdate(geometry, SceneCapture::GeometryRecord::kSkin | SceneCapture::GeometryRecord::kRenderer |
												 SceneCapture::GeometryRecord::kDismember);
			else if (geometry && (fields & SWF_FIELD_MESH))
				PushGeometryUpdate(geometry, SceneCapture::GeometryRecord::kRenderer);
			if (fields & SWF_FIELD_TRANSFORM) {
				PushNode(node);
				FrameValueMoves::PushNode(node);
			}
			if ((fields & SWF_FIELD_SWITCH_INDEX) && netimmerse_cast<RE::NiSwitchNode*>(node))
				PushSwitchIndex(node);
			// A fade node's current fade stored straight, as the engine's fade state machine stores it.
			if (fields & SWF_FIELD_FADE)
				if (auto* fade = node->AsFadeNode()) {
					PushNodeUpdate(fade, SceneCapture::NodeRecord::kFadeCurrent | SceneCapture::NodeRecord::kFadeDoor);
					ScenePublish::NoteFade(fade);
				}
			// A node's child slots rewritten in place, such as a reorder of its children: read again as after the engine closes their gaps.
			if (fields & SWF_FIELD_CHILDREN)
				if (auto* parent = node->AsNode()) {
					LoadedCapture::NoteWrite(parent);
					ScenePublish::NoteSlots(*parent);
				}
		}

		// NiSwitchNode's own child edits (its NiNode slots 0x35, 0x37-0x3C).
		void OnSwitchStructural(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			PushSwitch(static_cast<const RE::NiAVObject*>(reinterpret_cast<const SWF_NodeEvent*>(a_event)->node));
		}

		/**
		 * NiSwitchNode::OnVisible's update of a newly selected child, after it: the engine's cull (guest), or native's catch-up through
		 * SWF_WRITE_SWITCH_CHILD_CURRENT (FrameView::CatchUpSwitch). The child's geometries were placed while it was unselected, before
		 * any world update reached them, and their rows draw from the published placements. No other event says the child is current.
		 */
		void OnSwitchChildUpdate(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			auto* child = SceneWriter::Arg<RE::NiAVObject*>(a_event, 1);
			ScenePublish::PublishPlacementsUnder(child);
			// A mover's row draws from its object record instead.
			WriterPublish::OnSubtreeUpdated(child);
			PushSwitch(SceneWriter::Arg<RE::NiAVObject*>(a_event, 0));
		}

		struct CallSubscription
		{
			std::uint32_t hook;
			SWF_EventFn handler;
			std::uint32_t phases;
		};
		constexpr std::uint32_t kPost = SWF_PHASE_POST;
		constexpr std::uint32_t kBoth = SWF_PHASE_PRE | SWF_PHASE_POST;
		constexpr CallSubscription kCalls[] = {
			{ SWF_HOOK_FADE_ON_VISIBLE, &OnFadeValues, kBoth },
			{ SWF_HOOK_FADE_UPDATE, &OnFadeValues, kBoth },
			{ SWF_HOOK_FADE_LOD_LEVEL, &OnLodLevel, kBoth },
			{ SWF_HOOK_FADE_SET_RANGE, &OnFadeSetRange, kPost },
			{ SWF_HOOK_FADE_SET_LOD_TYPE, &OnFadeSetLodType, kPost },
			{ SWF_HOOK_CELL_PLACE_REFERENCE, &OnCellPlaceReference, kPost },
			{ SWF_HOOK_CELL_PLACE_REFERENCE_AT, &OnCellPlaceReference, kPost },
			{ SWF_HOOK_RIGID_BODY_MOTION_TYPE, &OnRigidBodyMotionType, kPost },
			{ SWF_HOOK_RELEASE_COLLISION_OBJECT, &OnReleaseCollisionObject, kBoth },
			{ SWF_HOOK_SET_COLLISION_OBJECT, &OnSetCollisionObject, kPost },
			{ SWF_HOOK_HAVOK_INIT, &OnHavokInit, kPost },
			{ SWF_HOOK_REFERENCE_DISABLE, &OnReferenceDisable, kPost },
			{ SWF_HOOK_ENABLE_COMMAND, &OnEnableCommand, kPost },
			{ SWF_HOOK_REFERENCE_ENABLE, &OnReferenceEnable, kPost },
			{ SWF_HOOK_PREPEND_CONTROLLER, &OnPrependController, kPost },
			{ SWF_HOOK_REMOVE_CONTROLLER, &OnRemoveController, kPost },
			{ SWF_HOOK_HAVOK_NODE_TRANSFORM, &OnHavokNodeTransform, kPost },
			{ SWF_HOOK_DISMEMBER_PARTITION, &OnDismemberPartition, kPost },
			{ SWF_HOOK_BIPED_DISMEMBER_PARTITIONS, &OnBipedDismemberPartitions, kPost },
			{ SWF_HOOK_PROPERTY_SET_FLAGS, &OnPropertySetFlags, kBoth },
			{ SWF_HOOK_PROPERTY_SET_MATERIAL, &OnPropertySetMaterial, kBoth },
			{ SWF_HOOK_LIGHTING_SET_MATERIAL_ALPHA, &OnPropertySetMaterialAlpha, kBoth },
			{ SWF_HOOK_LIGHTING_GET_RENDER_PASSES, &OnLodFadeRenderPasses, kBoth },
			{ SWF_HOOK_EFFECT_GET_RENDER_PASSES, &OnEffectRenderPasses, kBoth },
			{ SWF_HOOK_PROPERTIES_SET_FLAG, &OnPropertiesSetFlag, kPost },
			{ SWF_HOOK_PROPERTIES_SET_FADE_NODE, &OnPropertiesSetFadeNode, kPost },
			{ SWF_HOOK_PROPERTIES_PROJECTED_UV, &OnPropertiesProjectedUV, kPost },
			{ SWF_HOOK_SET_EXTERNAL_EMITTANCE, &OnSetExternalEmittance, kBoth },
			{ SWF_HOOK_SKY_SET_COLOR, &OnSkySetColor, kBoth },
			{ SWF_HOOK_GEOMETRY_ATTACH_ALPHA, &OnGeometryAttachAlpha, kPost },
			{ SWF_HOOK_ALPHAS_SET_THRESHOLD, &OnAlphasSetThreshold, kBoth },
			{ SWF_HOOK_FLORA_HARVEST_ALPHAS, &OnAlphasSetThreshold, kBoth },
			{ SWF_HOOK_ALPHA_TEST_REF_CONTROLLER_UPDATE, &OnAlphaTestRefController, kBoth },
			{ SWF_HOOK_SET_REFRACTION, &OnSetRefraction, kBoth },
			{ SWF_HOOK_WEAPON_BLOOD_GEOMETRY, &OnWeaponBloodGeometry, kPost },
			{ SWF_HOOK_LAND_SETUP_PROPERTIES, &OnLandSetupProperties, kPost },
			{ SWF_HOOK_LAND_BLEND_PARAMS, &OnLandBlendParams, kPost },
			{ SWF_HOOK_DISMEMBER_SHOW_ALL, &OnDismemberShowAll, kPost },
			{ SWF_HOOK_SWITCH_CHILD_UPDATE, &OnSwitchChildUpdate, kPost },
		};
	}
}

namespace SceneRenderer::Extensions
{
	// A contributed node's list edit, from a feature's own hooks.
	void PushNodeUpdate(const RE::NiAVObject* a_node, std::uint32_t a_fields)
	{
		Scene::PushNodeUpdate(a_node, a_fields);
	}

	SwitchEventHold::SwitchEventHold()
	{
		++Scene::switchHoldDepth;
	}

	SwitchEventHold::~SwitchEventHold()
	{
		if (--Scene::switchHoldDepth)
			return;
		auto held = std::exchange(Scene::heldSwitches, {});
		std::ranges::sort(held, {}, [](const auto& a_node) { return a_node.get(); });
		const auto [first, last] = std::ranges::unique(held, {}, [](const auto& a_node) { return a_node.get(); });
		held.erase(first, last);
		// Each push captures the index as the hold leaves it, and the wakes fold into one.
		ScenePassWakeBatch wakes;
		for (const auto& node : held)
			Scene::PushSwitch(node.get());
	}
}

namespace SceneRenderer::Scene
{
	/**
	 * @brief Fade resets, after SWF made the store: currentFade (+0x130) stored inline as 0 or 1, then frame bit 14 set or cleared.
	 * Covers cell placements, the sky cell, Explosion::Load3D and every other such site.
	 */
	void OnFadeReset(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
	{
		const auto& event = *reinterpret_cast<const SWF_FadeResetEvent*>(a_event);
		const auto* node = static_cast<const RE::NiAVObject*>(event.node);
		if (node) {
			// The event comes before the store of bit 14 (faded in), so the record takes the bit the store will leave.
			auto record = SceneCapture::CaptureNodeFields(*node, SceneCapture::NodeRecord::kFadeCurrent);
			record.fadeFlags = (record.fadeFlags & ~(1u << 14)) | (event.value >= 1.0f ? 1u << 14 : 0u);
			SceneTracker::Get().PushUpdate(SceneCapture::Update{ SceneCapture::NodeRecord::kFadeCurrent, std::move(record) });
		}
		ScenePublish::NoteFade(event.node);
	}

	/** @brief An engine store changed an NiSwitchNode's index. */
	void OnSwitchIndex(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
	{
		PushSwitchIndex(static_cast<RE::NiAVObject*>(const_cast<void*>(reinterpret_cast<const SWF_SwitchIndexEvent*>(a_event)->node)));
	}

	void PushHiddenUpdate(const void* a_object, std::uint32_t a_site)
	{
		// The mirror's bit and the hidden event in one update, so both land in the same batch.
		SceneCapture::Update update{ SceneCapture::NodeRecord::kHidden, SceneCapture::CaptureNodeFields(*static_cast<const RE::NiAVObject*>(a_object), SceneCapture::NodeRecord::kHidden) };
		update.hiddenSite = a_site;
		SceneTracker::Get().PushUpdate(std::move(update));
	}

	void InstallSceneEvents()
	{
		static bool installed = false;
		if (installed)
			return;
		installed = true;
		// PostPostLoad required these families before any hook was written.
		for (const auto& call : kCalls)
			SceneWriter::FollowCall(call.hook, call.handler, call.phases);
		// Switch selections are followed by event alone, and currentFade takes the inline resets through SWF's stores.
		SceneWriter::Follow(SWF_EVENT_SWITCH_INDEX, &OnSwitchIndex);
		SceneWriter::Follow(SWF_EVENT_FADE_RESET, &OnFadeReset);
		SceneWriter::Follow(SWF_EVENT_SWITCH_STRUCTURAL, &OnSwitchStructural);
		SceneWriter::Follow(SWF_EVENT_SCENE_WRITE, &OnSceneWrite);
		SceneWriter::Follow(SWF_EVENT_WRITTEN, &OnWritten);
		// The movers: animation, 3D positions, ragdolls, the cells' update passes and projectiles.
		SceneWriter::Follow(SWF_EVENT_MOVED, &OnMoved);
		logger::info("[DCLF] scene events subscribed to SceneWriterFramework ({} engine calls: fades, property flags, materials and material alpha, LOD fades, emittance, Havok node transforms, controllers) and its moves",
			std::size(kCalls));
		stl::detour_thunk<CellEmittanceUpdate>(REL::RelocationID(18464, 18895));
		HookSites::NoteDetour("cell emittance update (external emittance from lights)", CellEmittanceUpdate::func.address());
		// The simulation publication's object family: the material controllers and Animated cell object update.
		WriterPublish::SubscribeObjectWriters();
		ScenePublish::SubscribeWriters();
		// RaceMenu's skin partition swaps, which no writer reports.
		SkinPartitionWatch::Install();
	}
}

namespace SceneRenderer::Extensions
{
	// Pushes for the features' engine hooks, onto the scene's stack and Core's channels.

	void PushStacked(Api::EngineChannelId a_channel, std::uint64_t a_token, std::span<RE::NiAVObject* const> a_pinned, std::span<RE::NiAVObject* const> a_named)
	{
		const auto channels = RegisteredEngineChannels();
		const bool wakes = a_channel.index < channels.size() && channels[a_channel.index].wake == Api::WakeSource::Pass;
		SceneTracker::Get().PushStacked(a_channel.index, a_token, a_pinned, a_named, wakes);
	}

	void WakeChannel(Api::EngineChannelId a_channel)
	{
		const auto channels = RegisteredEngineChannels();
		if (a_channel.index < channels.size() && channels[a_channel.index].wake == Api::WakeSource::Pass)
			WakeScenePass(SceneWake::Channel);
	}

	void PushReservedHidden(const RE::NiAVObject* a_object, std::uint32_t a_site)
	{
		// A feature's own stores as events, on its reserved site.
		if (a_object)
			Scene::PushHiddenUpdate(a_object, a_site);
	}

	void PushRangesUpdate(const RE::BSGeometry* a_geometry)
	{
		Scene::PushGeometryUpdate(a_geometry, SceneCapture::GeometryRecord::kRanges);
	}

	void PushPaletteUnitsUpdate(const RE::BSGeometry* a_geometry)
	{
		// The units are in the renderer field's particle inputs.
		Scene::PushGeometryUpdate(a_geometry, SceneCapture::GeometryRecord::kRenderer);
	}

	namespace
	{
		// Copied, because Scene::moveWriterNames views them. Written on the main thread at PostPostLoad.
		std::array<std::string, kMoveWriterSlots> reservedMoveWriterNames;
	}

	Api::MoveWriterId ReserveMoveWriter(std::string_view a_name)
	{
		if (a_name.empty())
			::RenderGraph::Fatal("Drawcall Limit Fix", "a move writer was reserved without a name");
		for (std::uint32_t slot = 0; slot < kMoveWriterSlots; ++slot) {
			if (!Scene::moveWriterNames[slot].empty())
				continue;
			reservedMoveWriterNames[slot] = a_name;
			Scene::moveWriterNames[slot] = reservedMoveWriterNames[slot];
			return { slot };
		}
		::RenderGraph::Fatal("Drawcall Limit Fix", fmt::format("the move writer {} is past Extensions::kMoveWriterSlots", a_name));
	}

	void PushReservedMove(Api::MoveWriterId a_writer, const void* a_key, Api::MoveReach a_reach)
	{
		if (a_reach != Api::MoveReach::Placements)
			Scene::PushMove(a_key);
		if (a_reach != Api::MoveReach::ScenePass) {
			FrameValueMoves::PushKey(a_key);
			// A feature's writer reports its move after the write: the object family publishes the movers it names.
			WriterPublish::OnReservedMove(a_key);
		}
		Scene::CountMove(a_writer.index);
	}
}
