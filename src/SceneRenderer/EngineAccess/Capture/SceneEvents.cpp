// Each SceneWriterFramework hook pushes the mirror's update and the scene pass's event on the writer's thread. AE numbers in comments are
// Address Library ids.

#include "SceneRenderer/EngineAccess/Capture/SceneEvents.h"
#include "RenderGraph/Fatal.h"
#include "SceneRenderer/EngineAccess/Capture/EffectDataShapes.h"
#include "SceneRenderer/EngineAccess/Capture/GeometryRoots.h"
#include "SceneRenderer/EngineAccess/Capture/HiddenSweep.h"
#include "SceneRenderer/EngineAccess/Capture/MapScene.h"
#include "SceneRenderer/EngineAccess/Capture/MeshReleaseWatch.h"
#include "SceneRenderer/EngineAccess/Capture/SceneWriter.h"
#include "SceneRenderer/EngineAccess/Capture/SkinPartitionWatch.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/Extensions/EngineEvents.h"
#include "SceneRenderer/Extensions/MaterialPorts.h"
#include "SceneRenderer/Extensions/Registry.h"
#include "SceneRenderer/Gpu/ScenePublish.h"
#include "SceneRenderer/Gpu/SceneValueLane.h"
#include "SceneRenderer/Gpu/TexcoordWrites.h"
#include "SceneRenderer/Gpu/WriterPublish.h"
#include "SceneRenderer/Observe/Hooks.h"
#include "SceneRenderer/Observe/SceneEvents.h"
#include "SceneRenderer/Shading/MaterialPort.h"
#include "SceneRenderer/Shading/MaterialWrites.h"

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

		std::uint32_t FadeFlags(const RE::BSFadeNode* a_fade)
		{
			return Engine::FlagsOf(a_fade) & (Engine::kFlagFadedIn | Engine::kFlagFadeSettled);
		}

		// BSFadeNode::OnVisible (slot 0x34) and AE 105486, the fade state machine: currentFade, the door state (+0x154) and the fade bits. A
		// first update that snaps a new node in leaves its fade at 1 and only sets the faded-in bit.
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
			if (CurrentFade(fade) != before || fade->GetRuntimeData().unk154 != door || FadeFlags(fade) != a_scratch[2])
				PushNodeUpdate(fade, SceneCapture::NodeRecord::kFadeCurrent | SceneCapture::NodeRecord::kFadeDoor);
		}

		/** @brief AE 105487, the only writer of the fade node's LOD level (+0x152 & 0xF). */
		void OnLodLevel(const SWF_EventHeader* a_event, std::uintptr_t* a_scratch, void*)
		{
			auto* fade = Arg<RE::BSFadeNode*>(a_event, 0);
			const std::uint8_t level = fade->GetRuntimeData().unk152 & 0xF;
			if (IsPre(a_event))
				a_scratch[0] = level;
			else if (level != a_scratch[0])
				PushNodeUpdate(fade, SceneCapture::NodeRecord::kFadeLevel);
		}

		// Sky::SetColor (AE 26238) writes a weather-blend colour in place, and external emittance may point at it.
		void OnSkySetColor(const SWF_EventHeader* a_event, std::uintptr_t* a_scratch, void*)
		{
			auto* colour = Arg<RE::NiColor*>(a_event, 1);
			static_assert(sizeof(RE::NiColor) <= 2 * sizeof(std::uintptr_t));
			if (!colour)
				return;
			if (IsPre(a_event))
				std::memcpy(a_scratch, colour, sizeof(RE::NiColor));
			else if (std::memcmp(a_scratch, colour, sizeof(RE::NiColor)) != 0) {
				ScenePublish::ValueLane::PublishEmittance(colour);
				emittanceEvents.Push(colour);
			}
		}

		/**
		 * @brief The cell's emittance update (AE 18895), which also writes the light forms' colours that external emittance points at. A form's
		 * colour is black until the first such update, after the objects are attached. Regions' colours go through Sky::SetColor.
		 */
		void OnCellLightColors(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			// PRE and POST of one call, on one thread. The update repeats the same colours every frame, so this stays empty after the first.
			thread_local std::vector<const RE::NiColor*> changed;
			if (!IsPre(a_event)) {
				for (const auto* colour : changed) {
					ScenePublish::ValueLane::PublishEmittance(colour);
					emittanceEvents.Push(colour);
				}
				changed.clear();
				return;
			}
			changed.clear();
			const auto written = [](const RE::Color& a_color) {
				constexpr float kScale = 1.0f / 255.0f;  // multiplied as the engine does it, for the same bits
				return RE::NiColor(a_color.red * kScale, a_color.green * kScale, a_color.blue * kScale);
			};
			auto* cell = Arg<RE::TESObjectCELL*>(a_event, 0);
			if (auto* loaded = cell ? cell->GetRuntimeData().loadedData : nullptr)
				for (const auto& source : loaded->emittanceSourceRefMap)
					if (const auto* light = source.first ? source.first->As<RE::TESObjectLIGH>() : nullptr)
						if (light->emittanceColor != written(light->data.color))
							changed.push_back(&light->emittanceColor);
		}

		// AE 105659 points external emittance at a colour, which is a classification input, so this is a property event.
		void OnSetExternalEmittance(const SWF_EventHeader* a_event, std::uintptr_t* a_scratch, void*)
		{
			if (IsPre(a_event)) {
				auto* object = Arg<RE::NiAVObject*>(a_event, 0);
				auto* geometry = object ? object->AsGeometry() : nullptr;
				auto* shaderProperty = geometry ? geometry->GetGeometryRuntimeData().shaderProperty.get() : nullptr;
				auto* property = shaderProperty ? netimmerse_cast<RE::BSLightingShaderProperty*>(shaderProperty) : nullptr;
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
				ScenePublish::ValueLane::PublishShading(property);
				PushPropertyChange(property, SceneCapture::PropertyRecord::kEmissive);
			} else if (emissiveOf && emissiveOf(*shaderProperty) != before) {
				PushPropertyChange(shaderProperty, SceneCapture::PropertyRecord::kEmissive);
			}
		}

		// AE 19413 and AE 19450 place a reference's 3D in its cell. They write the LOD type inline at +0x153 and snap only on one branch, so
		// read the statics after the call.
		void OnCellPlaceReference(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			auto* reference = Arg<RE::TESObjectREFR*>(a_event, 1);
			auto* root = reference ? reference->Get3D() : nullptr;
			if (auto* fade = root ? root->AsFadeNode() : nullptr) {
				PushNodeUpdate(fade, kFadeStatics | kFadeState);
			}
		}

		// AE 61518 rebuilds the rigid body's motion in place. Every motion type path ends here.
		void OnRigidBodyMotionType(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			if (auto* body = Arg<RE::hkpRigidBody*>(a_event, 0))
				PushNodeUpdate(RE::TESHavokUtilities::FindCollidableObject(*body->GetCollidable()), SceneCapture::NodeRecord::kBody);
		}

		// NiObjectNET::RemoveController (AE 70517).
		void OnRemoveController(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			auto* target = Arg<RE::NiObjectNET*>(a_event, 0);
			if (!target)
				return;
			if (auto* object = netimmerse_cast<RE::NiAVObject*>(target))
				PushNodeUpdate(object, SceneCapture::NodeRecord::kControllers);
			else if (const auto* alpha = netimmerse_cast<RE::NiAlphaProperty*>(target))
				PushAlphaUpdate(alpha, SceneCapture::AlphaRecord::kControllers);
			else
				PushPropertyUpdate(netimmerse_cast<RE::BSShaderProperty*>(target), SceneCapture::PropertyRecord::kControllers);
		}

		// NiObjectNET::PrependController (AE 70515).
		void OnPrependController(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			auto* target = Arg<RE::NiObjectNET*>(a_event, 0);
			if (!target)
				return;
			if (auto* object = netimmerse_cast<RE::NiAVObject*>(target)) {
				ChangeOrder::Push([&] { PushNodeUpdate(object, SceneCapture::NodeRecord::kControllers); }, [&] { PushNodeStructure(object); });
			} else if (const auto* alpha = netimmerse_cast<RE::NiAlphaProperty*>(target)) {
				PushAlphaChange(alpha, SceneCapture::AlphaRecord::kControllers);
			} else {
				ChangeOrder::Push([&] { PushPropertyUpdate(netimmerse_cast<RE::BSShaderProperty*>(target), SceneCapture::PropertyRecord::kControllers); },
					[&] { propertyEvents.Push(target); });
			}
		}

		// AE 78382: a node's transform from its rigid body.
		void OnHavokNodeTransform(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			auto* collision = Arg<RE::NiCollisionObject*>(a_event, 0);
			PushNodeStructure(collision->sceneObject);
			WriterPublish::OnHavokNode(collision->sceneObject);
		}

		// BSDismemberSkinInstance::UpdateDismemberPartion (AE 15753) and the two writers below store visible after a load.
		void PushSkinShown(const RE::BSDismemberSkinInstance* a_skin)
		{
			if (!a_skin)
				return;
			SceneTracker::Get().PushWritten(a_skin, [&] {
				SceneCapture::GeometryRecord record;
				record.skin = a_skin;
				record.shown = SkinMesh::ShownOf(*a_skin);
				return SceneCapture::Update{ SceneCapture::GeometryRecord::kDismember, std::move(record) };
			});
		}

		void OnDismemberPartition(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			PushSkinShown(Arg<RE::BSDismemberSkinInstance*>(a_event, 0));
		}

		// AE 15715 stores an armor's shown partitions inline, on a job thread.
		void OnBipedDismemberPartitions(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			PushSkinShown(Arg<RE::BSDismemberSkinInstance*>(a_event, 2));
		}

		// AE 70775 shows every partition under an object inline, on a loader thread for a head attach. It calls itself for each child.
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

		// AE 18791 stores a land's landscape properties into its four quads (+0x128) after their attach.
		void OnLandSetupProperties(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			ForEachLandQuad(Arg<RE::TESObjectLAND*>(a_event, 0), [](RE::BSGeometry& a_geometry) { PushLeafUpdate(a_geometry); });
		}

		// AE 18789 gives each quad's material its LOD blend textures (+0xF8, +0x100) and landBlendParams (+0x108) after the cell's attach. The
		// record otherwise holds null for t13 and t15.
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

		// AE 106480 sets projected UV flags and params inline on every Lighting or grass property under the object.
		void OnPropertiesProjectedUV(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			if (auto* geometry = GeometryArg(a_event, 0))
				PushPropertyUpdate(geometry->GetGeometryRuntimeData().shaderProperty.get(),
					SceneCapture::PropertyRecord::kFlags | SceneCapture::PropertyRecord::kProjected);
		}

		// BSGeometry::AttachProperty (AE 17348) sets the alpha property (+0x120) after attach, as object LOD blocks do.
		void OnGeometryAttachAlpha(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			if (auto* geometry = Arg<RE::BSGeometry*>(a_event, 0))
				PushLeafUpdate(*geometry);
		}

		/** @brief PRE: takes the threshold. POST: whether the call changed it. */
		bool ThresholdChanged(const SWF_EventHeader* a_event, std::uintptr_t* a_scratch, const RE::NiAlphaProperty* a_alpha)
		{
			if (a_alpha && IsPre(a_event))
				a_scratch[0] = a_alpha->alphaThreshold;
			return a_alpha && !IsPre(a_event) && a_alpha->alphaThreshold != a_scratch[0];
		}

		// AE 106474 writes the alpha test threshold (+0x32) inline every frame of a fade, and AE 14867 swaps it for harvested flora. Static flora
		// is never rewritten otherwise, so a changed value is an event.
		void OnAlphasSetThreshold(const SWF_EventHeader* a_event, std::uintptr_t* a_scratch, void*)
		{
			auto* geometry = GeometryArg(a_event, 0);
			const auto* alpha = geometry ? static_cast<const RE::NiAlphaProperty*>(geometry->GetGeometryRuntimeData().alphaProperty.get()) : nullptr;
			if (ThresholdChanged(a_event, a_scratch, alpha))
				PushAlphaChange(alpha, SceneCapture::AlphaRecord::kThreshold);
		}

		// BSNiAlphaPropertyTestRefController::Update (slot 0x27) stores its target's threshold (+0x32) inline, on the thread of the update pass
		// that reaches the geometry. An alpha property with a controller is not per frame, so the change must be an event.
		void OnAlphaTestRefController(const SWF_EventHeader* a_event, std::uintptr_t* a_scratch, void*)
		{
			auto* controller = Arg<RE::NiTimeController*>(a_event, 0);
			auto* alpha = controller ? netimmerse_cast<RE::NiAlphaProperty*>(controller->target) : nullptr;
			if (!ThresholdChanged(a_event, a_scratch, alpha))
				return;
			static std::atomic_flag logged;
			if (!logged.test_and_set(std::memory_order_relaxed))
				logger::info("[DCLF] scene events: first alpha test-ref controller write ({} to {})", a_scratch[0], alpha->alphaThreshold);
			PushAlphaChange(alpha, SceneCapture::AlphaRecord::kThreshold);
		}

		// NiAVObject::SetRefraction (AE 106513, recursive, one call per geometry): kTempRefraction goes through SetFlags, which has its own
		// event, then the power is stored into the Lighting material (+0x84) inline.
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

		// AE 106472 sets weapon blood: the hidden bit, kWeaponBlood, and alpha blend bits cleared inline (& 0xFE01).
		void OnWeaponBloodGeometry(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			if (auto* geometry = GeometryArg(a_event, 0)) {
				if (const auto* alpha = geometry->GetGeometryRuntimeData().alphaProperty.get()) {
					PushAlphaChange(alpha, SceneCapture::AlphaRecord::kFlags);
				}
				PushNodeUpdate(geometry, SceneCapture::NodeRecord::kHidden);
			}
		}

		// AE 77888 releases a node's collision object (+0x40) as an equipped item loses physics. The node is at visit +0x10.
		void OnReleaseCollisionObject(const SWF_EventHeader* a_event, std::uintptr_t* a_scratch, void*)
		{
			if (IsPre(a_event)) {
				auto* visit = Arg<std::byte*>(a_event, 0);
				a_scratch[0] = visit ? *reinterpret_cast<std::uintptr_t*>(visit + 0x10) : 0;
			} else
				PushNodeUpdate(reinterpret_cast<RE::NiAVObject*>(a_scratch[0]), SceneCapture::NodeRecord::kBody);
		}

		// bhkWorld::InitHavok (AE 77863) moves a collision object between nodes and clears the source's +0x40 inline.
		void OnHavokInit(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			PushNodeUpdate(Arg<RE::NiAVObject*>(a_event, 1), SceneCapture::NodeRecord::kBody);
			PushNodeUpdate(Arg<RE::NiAVObject*>(a_event, 2), SceneCapture::NodeRecord::kBody);
		}

		// The 3D's LOD type (+0x153 & 0xF) after an inline writer: Papyrus Disable with a fade (AE 56491, type 9) or Enable (AE 22095).
		void PushReferenceFadeType(RE::TESObjectREFR* a_reference)
		{
			auto* root = a_reference ? a_reference->Get3D() : nullptr;
			if (auto* fade = root ? root->AsFadeNode() : nullptr)
				PushNodeUpdate(fade, SceneCapture::NodeRecord::kFadeType);
		}
		// Papyrus Disable, and Enable (AE 56492), which resets a LOD type of 9 inline on the VM thread, as Disable set it.
		void OnReferenceFade(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			PushReferenceFadeType(Arg<RE::TESObjectREFR*>(a_event, 0));
		}
		void OnFadeCommand(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			PushReferenceFadeType(Arg<RE::TESObjectREFR*>(a_event, 2));
		}

		// AE 77979, NiAVObject::SetCollisionObject (+0x40). A loader's clutter gets its body after the capture.
		void OnSetCollisionObject(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			PushNodeUpdate(Arg<RE::NiAVObject*>(a_event, 0), SceneCapture::NodeRecord::kBody);
		}

		// AE 105548 sets one shader flag on every property under the object, inline rather than through SetFlags.
		void OnPropertiesSetFlag(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			if (auto* geometry = GeometryArg(a_event, 0)) {
				ScenePublish::ValueLane::PublishShading(geometry->GetGeometryRuntimeData().shaderProperty.get());
				PushPropertyUpdate(geometry->GetGeometryRuntimeData().shaderProperty.get(),
					SceneCapture::PropertyRecord::kFlags | SceneCapture::PropertyRecord::kMaterialOther);
			}
		}

		// AE 105575 sets the fade node (+0x60) of every shader property under the object.
		void OnPropertiesSetFadeNode(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			// Only a leaf update carries a reference. Without one, an entry attached before the fade node was set would leave its root unlisted.
			if (auto* geometry = GeometryArg(a_event, 1))
				PushLeafUpdate(*geometry);
		}

		// AE 105491 is the fade range's only writer (+0x128, +0x12C).
		void OnFadeSetRange(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			PushNodeUpdate(Arg<RE::BSFadeNode*>(a_event, 0), SceneCapture::NodeRecord::kFadeNear | SceneCapture::NodeRecord::kFadeFar);
		}

		// AE 105492 sets the fade node's LOD type (+0x153 & 0xF).
		void OnFadeSetLodType(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			PushNodeUpdate(Arg<RE::BSFadeNode*>(a_event, 0), SceneCapture::NodeRecord::kFadeType);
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
			// Non-member records shade with these.
			if (Bits(property->specularLODFade) != a_scratch[0] || Bits(property->envmapLODFade) != a_scratch[1] || Bits(property->alpha) != a_scratch[2]) {
				ScenePublish::ValueLane::PublishShading(property);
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
			ScenePublish::ValueLane::PublishShading(property);
			lodFadeEvents.Push(property);
		}

		// BSShaderProperty::SetFlags (AE 105540).
		void OnPropertySetFlags(const SWF_EventHeader* a_event, std::uintptr_t* a_scratch, void*)
		{
			auto* property = Arg<RE::BSShaderProperty*>(a_event, 0);
			if (IsPre(a_event))
				a_scratch[0] = property->flags.underlying();
			else if (property->flags.underlying() != a_scratch[0]) {
				ScenePublish::ValueLane::PublishShading(property);
				// The glints follow kVertexLighting.
				PushPropertyChange(property, SceneCapture::PropertyRecord::kFlags | SceneCapture::PropertyRecord::kMaterialOther);
				MaterialWrites::NoteSetterWrite(property, nullptr);
			}
		}

		// BSShaderProperty::SetMaterial (AE 105544).
		void OnPropertySetMaterial(const SWF_EventHeader* a_event, std::uintptr_t* a_scratch, void*)
		{
			auto* property = Arg<RE::BSShaderProperty*>(a_event, 0);
			if (IsPre(a_event)) {
				a_scratch[0] = reinterpret_cast<std::uintptr_t>(property->material);
				return;
			}
			if (reinterpret_cast<std::uintptr_t>(property->material) != a_scratch[0]) {
				// The new material's capture first, so it is drained before the update that names it is applied. The hold keeps it until then.
				SceneCapture::HoldSequence("a material swap's capture", nullptr, [&] {
					if (SceneCapture::CapturesMaterial(*property))
						MaterialPort::PushCaptureOf(*property, property->material);
					ScenePublish::ValueLane::PublishShading(property);
					PushPropertyChange(property, SceneCapture::PropertyRecord::kMaterial | SceneCapture::PropertyRecord::kMaterialAlpha |
													 SceneCapture::PropertyRecord::kMaterialOther);
				});
			}
			// The engine keeps a material that equals the new one, and its caller may still store into it.
			MaterialWrites::NoteSetterWrite(property, property->material);
		}

		// BSLightingShaderProperty::SetMaterialAlpha (vtable slot 0x31).
		void OnPropertySetMaterialAlpha(const SWF_EventHeader* a_event, std::uintptr_t* a_scratch, void*)
		{
			auto* property = Arg<RE::BSLightingShaderProperty*>(a_event, 0);
			const auto* material = static_cast<const RE::BSLightingShaderMaterialBase*>(property->material);
			if (IsPre(a_event))
				a_scratch[0] = Bits(material ? material->materialAlpha : 0.0f);
			else if (material && Bits(material->materialAlpha) != a_scratch[0]) {
				ScenePublish::ValueLane::PublishShading(property);
				PushPropertyChange(property, SceneCapture::PropertyRecord::kMaterialAlpha);
			}
		}

		// The engine's effect data setter (AE 17356).
		void OnEffectDataSet(const SWF_EventHeader* a_event, std::uintptr_t* a_scratch, void*)
		{
			const auto* property = Arg<RE::BSShaderProperty*>(a_event, 0);
			const bool has = property->effectData != nullptr;
			if (IsPre(a_event))
				a_scratch[0] = has;
			else if (has != (a_scratch[0] != 0))
				PushPropertyUpdate(property, SceneCapture::PropertyRecord::kEffectData);
		}

		// BSLightingShaderProperty::AcceptsEffectData (vtable slot 0x39), asked right before a store of effect data. Data that is there already
		// has an event, or the main thread's read, to say so.
		void OnAcceptsEffectData(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			auto* property = Arg<RE::BSShaderProperty*>(a_event, 0);
			if (reinterpret_cast<const SWF_CallEvent*>(a_event)->result && !property->effectData)
				EffectDataShapes::NoteAsked(*property);
		}

		void OnMoved(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			const auto& event = *reinterpret_cast<const SWF_MovedEvent*>(a_event);
			PushMove(event.key);
			WriterPublish::OnMoved(event.key, event.writer, event.keyKind);
		}

		void OnHidden(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			PushHiddenUpdate(reinterpret_cast<const SWF_HiddenEvent*>(a_event)->object);
		}

		// A plugin's scene write made through SWF: a property swapped on a geometry, an alpha property's flags, or a hidden bit.
		void OnSceneWrite(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			const auto& write = *reinterpret_cast<const SWF_SceneWriteEvent*>(a_event);
			if (write.kind == SWF_WRITE_SHADER_PROPERTY || write.kind == SWF_WRITE_ALPHA_PROPERTY) {
				if (auto* geometry = static_cast<RE::NiAVObject*>(write.object)->AsGeometry())
					PushLeafUpdate(*geometry);
			} else if (write.kind == SWF_WRITE_ALPHA_FLAGS) {
				PushAlphaChange(static_cast<const RE::NiAlphaProperty*>(write.object), SceneCapture::AlphaRecord::kFlags);
			} else if (write.kind == SWF_WRITE_HIDDEN) {
				PushHiddenUpdate(write.object);
			}
		}

		void PushPropertyWritten(RE::BSShaderProperty* a_property, SWF_Fields a_fields)
		{
			if (!a_property)
				return;
			// The record may be the first to name the material, whose capture is let go unless the hold spans both pushes.
			SceneCapture::HoldSequence("a reported property's capture", nullptr, [&] {
				if ((a_fields & SWF_FIELD_MATERIAL) && a_property->material) {
					MaterialWrites::NoteWritten(a_property->material);
					MaterialWrites::NoteShading(a_property);
				}
				ScenePublish::ValueLane::PublishShading(a_property);
				PushPropertyChange(a_property, (1u << SceneCapture::PropertyRecord::kFieldCount) - 1);
			});
		}

		// Under a hold, the node is pushed once when the hold ends.
		void PushSwitchIndex(RE::NiAVObject* a_switch)
		{
			if (a_switch && switchHoldDepth)
				heldSwitches.emplace_back(a_switch);
			else
				PushSwitch(a_switch);
		}

		// The report's bits something follows, here or in FadeEvents and FaceSnapshots.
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
				PushNodeStructure(node);
				WriterPublish::OnWritten(*node);
			}
			if ((fields & SWF_FIELD_SWITCH_INDEX) && netimmerse_cast<RE::NiSwitchNode*>(node))
				PushSwitchIndex(node);
			if (fields & SWF_FIELD_FADE)
				if (auto* fade = node->AsFadeNode())
					PushNodeUpdate(fade, SceneCapture::NodeRecord::kFadeCurrent | SceneCapture::NodeRecord::kFadeDoor);
			// Rewritten in place, such as a reorder: read again as after the engine closes their gaps.
			if (fields & SWF_FIELD_CHILDREN)
				if (auto* parent = node->AsNode()) {
					LoadedCapture::NoteWrite(parent);
					ScenePublish::NoteSlots(*parent);
				}
			// Write sends no event for a bit the object already holds.
			if (fields & SWF_FIELD_HIDDEN)
				PushHiddenUpdate(node);
		}

		// NiSwitchNode's own child edits (its NiNode slots 0x35, 0x37-0x3C).
		void OnSwitchStructural(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			PushSwitch(static_cast<const RE::NiAVObject*>(reinterpret_cast<const SWF_NodeEvent*>(a_event)->node));
		}

		/**
		 * NiSwitchNode::OnVisible's update of a newly selected child, after it (FrameView::CatchUpSwitch). The child's geometries were placed
		 * before any world update reached them, their rows draw from the published placements, and no other event says the child is current.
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
			{ SWF_HOOK_REFERENCE_DISABLE, &OnReferenceFade, kPost },
			{ SWF_HOOK_ENABLE_COMMAND, &OnFadeCommand, kPost },
			{ SWF_HOOK_DISABLE_COMMAND, &OnFadeCommand, kPost },
			{ SWF_HOOK_REFERENCE_ENABLE, &OnReferenceFade, kPost },
			{ SWF_HOOK_PREPEND_CONTROLLER, &OnPrependController, kPost },
			{ SWF_HOOK_REMOVE_CONTROLLER, &OnRemoveController, kPost },
			{ SWF_HOOK_HAVOK_NODE_TRANSFORM, &OnHavokNodeTransform, kPost },
			{ SWF_HOOK_DISMEMBER_PARTITION, &OnDismemberPartition, kPost },
			{ SWF_HOOK_BIPED_DISMEMBER_PARTITIONS, &OnBipedDismemberPartitions, kPost },
			{ SWF_HOOK_PROPERTY_SET_FLAGS, &OnPropertySetFlags, kBoth },
			{ SWF_HOOK_PROPERTY_SET_MATERIAL, &OnPropertySetMaterial, kBoth },
			{ SWF_HOOK_LIGHTING_SET_MATERIAL_ALPHA, &OnPropertySetMaterialAlpha, kBoth },
			{ SWF_HOOK_LIGHTING_ACCEPTS_EFFECT_DATA, &OnAcceptsEffectData, kPost },
			{ SWF_HOOK_EFFECT_DATA_SET, &OnEffectDataSet, kBoth },
			{ SWF_HOOK_LIGHTING_GET_RENDER_PASSES, &OnLodFadeRenderPasses, kBoth },
			{ SWF_HOOK_EFFECT_GET_RENDER_PASSES, &OnEffectRenderPasses, kBoth },
			{ SWF_HOOK_PROPERTIES_SET_FLAG, &OnPropertiesSetFlag, kPost },
			{ SWF_HOOK_PROPERTIES_SET_FADE_NODE, &OnPropertiesSetFadeNode, kPost },
			{ SWF_HOOK_PROPERTIES_PROJECTED_UV, &OnPropertiesProjectedUV, kPost },
			{ SWF_HOOK_SET_EXTERNAL_EMITTANCE, &OnSetExternalEmittance, kBoth },
			{ SWF_HOOK_SKY_SET_COLOR, &OnSkySetColor, kBoth },
			{ SWF_HOOK_CELL_LIGHT_COLORS, &OnCellLightColors, kBoth },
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
		constexpr auto addressOf = [](const auto& a_node) { return a_node.get(); };
		std::ranges::sort(held, {}, addressOf);
		held.erase(std::ranges::unique(held, {}, addressOf).begin(), held.end());
		// Each push captures the index as the hold leaves it, and the wakes fold into one.
		ScenePassWakeBatch wakes;
		for (const auto& node : held)
			Scene::PushSwitch(node.get());
	}
}

namespace SceneRenderer::Scene
{
	/**
	 * @brief After SWF stored currentFade (+0x130) inline as 0 or 1, and before it sets or clears frame bit 14. Covers cell placements, the
	 * sky cell, Explosion::Load3D and every other such site.
	 */
	void OnFadeReset(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
	{
		const auto& event = *reinterpret_cast<const SWF_FadeResetEvent*>(a_event);
		const auto* node = static_cast<const RE::NiAVObject*>(event.node);
		if (node) {
			SceneTracker::Get().PushWritten(node, [&] {
				// The record takes the faded-in bit the store will leave.
				auto record = SceneCapture::CaptureNodeFields(*node, SceneCapture::NodeRecord::kFadeCurrent);
				record.fadeFlags = (record.fadeFlags & ~Engine::kFlagFadedIn) | (event.value >= 1.0f ? Engine::kFlagFadedIn : 0u);
				return SceneCapture::Update{ SceneCapture::NodeRecord::kFadeCurrent, std::move(record) };
			});
		}
	}

	void OnSwitchIndex(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
	{
		PushSwitchIndex(static_cast<RE::NiAVObject*>(const_cast<void*>(reinterpret_cast<const SWF_SwitchIndexEvent*>(a_event)->node)));
	}

	void PushHiddenUpdate(const void* a_object)
	{
		// The mirror's bit and the hidden event in one update, so both land in the same batch.
		SceneTracker::Get().PushWritten(a_object, [&] {
			SceneCapture::Update update{ SceneCapture::NodeRecord::kHidden, SceneCapture::CaptureNodeFields(*static_cast<const RE::NiAVObject*>(a_object), SceneCapture::NodeRecord::kHidden) };
			update.hiddenEvent = true;
			return update;
		});
		if (a_object)
			GeometryRoots::NoteHidden(*static_cast<const RE::NiAVObject*>(a_object));  // lifetime-ok: the hook's object
	}

	void InstallSceneEvents()
	{
		// PostPostLoad required these families before any hook was written.
		for (const auto& call : kCalls)
			SceneWriter::FollowCall(call.hook, call.handler, call.phases);
		SceneWriter::Follow(SWF_EVENT_HIDDEN, &OnHidden);
		SceneWriter::Follow(SWF_EVENT_SWITCH_INDEX, &OnSwitchIndex);
		SceneWriter::Follow(SWF_EVENT_FADE_RESET, &OnFadeReset);
		SceneWriter::Follow(SWF_EVENT_SWITCH_STRUCTURAL, &OnSwitchStructural);
		SceneWriter::Follow(SWF_EVENT_SCENE_WRITE, &OnSceneWrite);
		SceneWriter::Follow(SWF_EVENT_WRITTEN, &OnWritten);
		// Animation, 3D positions, ragdolls, the cells' update passes and projectiles.
		SceneWriter::Follow(SWF_EVENT_MOVED, &OnMoved);
		HiddenSweep::Install();
		logger::info("[DCLF] scene events subscribed to SceneWriterFramework ({} engine calls: fades, property flags, materials and material alpha, LOD fades, emittance, Havok node transforms, controllers) and its moves",
			std::size(kCalls));
		// The texture transform controllers, then Animated cell object update.
		TexcoordWrites::SubscribeWriters();
		WriterPublish::SubscribeObjectWriters();
		ScenePublish::SubscribeWriters();
		// RaceMenu's skin partition swaps and XPMF's mesh swaps, which no writer reports.
		SkinPartitionWatch::Install();
		MeshReleaseWatch::Install();
		MapScene::Install();
	}
}

namespace SceneRenderer::Extensions
{

	void PushStacked(Api::EngineChannelId a_channel, std::uint64_t a_token, std::span<RE::NiAVObject* const> a_pinned, std::span<RE::NiAVObject* const> a_named)
	{
		SceneTracker::Get().PushStacked(a_channel.index, a_token, a_pinned, a_named);
	}

	void WakeComponents()
	{
		WakeScenePass(SceneWake::Channel);
	}

	void PushReservedHidden(const RE::NiAVObject* a_object)
	{
		if (a_object)
			Scene::PushHiddenUpdate(a_object);
	}

	void PushRangesUpdate(const RE::BSGeometry* a_geometry)
	{
		Scene::PushGeometryUpdate(a_geometry, SceneCapture::GeometryRecord::kRanges);
	}

	void PushPaletteUnitsUpdate(const RE::BSGeometry* a_geometry)
	{
		Scene::PushGeometryUpdate(a_geometry, SceneCapture::GeometryRecord::kRenderer);
	}

	void PushReservedMove(const void* a_key, Api::MoveReach a_reach)
	{
		if (a_reach != Api::MoveReach::Placements)
			Scene::PushMove(a_key);
		// The object family publishes the movers it names.
		WriterPublish::OnReservedMove(a_key);
	}
}
