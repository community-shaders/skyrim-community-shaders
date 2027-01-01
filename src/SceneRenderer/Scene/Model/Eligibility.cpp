// The eligibility rules that need more than a header. Pure functions of the records passed in, called on the scene lane and the game thread.

#include "SceneRenderer/Scene/Model/Eligibility.h"

#include "SceneRenderer/EngineAccess/SkinPalettes.h"
#include "SceneRenderer/Extensions/CoordinatorComponents.h"
#include "SceneRenderer/Extensions/MaterialPorts.h"
#include "SceneRenderer/Extensions/ObjectContributors.h"
#include "SceneRenderer/Settings/Switches.h"
#include "SceneRenderer/Settings/Toggles.h"

namespace SceneRenderer::Eligibility
{
	namespace
	{
		bool IsDismember(const SceneCapture::GeometryRecord& a_geometry)
		{
			static const REL::Relocation<const RE::NiRTTI*> dismemberSkinInstance{ RE::BSDismemberSkinInstance::Ni_RTTI };
			return a_geometry.skinRtti == dismemberSkinInstance.get();
		}

		/** @brief The verdict of a Lighting property. a_out, when given, gets the descriptors unless it is refused. */
		Ineligible DeriveInto(LightingDescriptors* a_out, const SceneCapture::PropertyRecord& a_property, const SceneCapture::LeafView& a_leaf,
			const AccumulatedPass* a_accumulated, bool a_layer)
		{
			LightingDescriptors descriptors;
			const Ineligible reason = DeriveLightingDescriptors(a_property, a_leaf, a_accumulated, descriptors, a_layer);
			if (a_out && reason == Ineligible::None)
				*a_out = descriptors;
			return reason;
		}

		/** @brief None when the buffers are drawable. */
		Ineligible BufferVerdict(const SceneCapture::GeometryRecord& g)
		{
			if (g.skin) {
				// NiSkinInstance and BSDismemberSkinInstance are the engine's only two.
				static const REL::Relocation<const RE::NiRTTI*> niSkinInstance{ RE::NiSkinInstance::Ni_RTTI };
				if (g.skinRtti != niSkinInstance.get() && !IsDismember(g))
					return Ineligible::SkinShape;
				if (!g.skinPartition || !g.skinData || !SkinPalettes::Fits(g.boneCount * SkinPalettes::kRowsPerBone))
					return Ineligible::SkinShape;
				if (g.ownBuffers)
					return g.rendererData && g.vertexBuffer && g.indexBuffer ? Ineligible::None : Ineligible::NoRendererData;
				if (!g.mesh || g.mesh->Refusal())
					return Ineligible::SkinShape;
			} else if (!g.rendererData || !g.vertexBuffer || !g.indexBuffer) {
				return Ineligible::NoRendererData;
			}
			return Ineligible::None;
		}
	}

	Ineligible Static(const SceneCapture::LeafView& a_leaf, LightingDescriptors* a_descriptors, const AccumulatedPass* a_accumulated)
	{
		if (!a_leaf)
			return Ineligible::NotTriShape;
		const auto& g = *a_leaf.geometry;
		// An entry class's shape, such as a face, gets the same checks. Its positions come from its component, bound as the second stream.
		const bool entryShape = a_leaf.parent && Extensions::EntryClassOf(g.type, a_leaf.parent->kind) != Api::EntryClass::None;
		// A multi-index shape draws every pass as a tri-shape except its main-pass layer (hint 12), which draws from the second index list,
		// or a skin's own partitions (Coordinator::ResolveLayerGeometrySlot), as DCLF's layer object. Shadow modes register only the main property's passes (AE 106576), so it casts as a tri-shape.
		const bool multiIndex = MultiIndexGeometryType(g.type);
		const auto layerVerdict = [&] {
			if (!g.layerProperty || EmptyLayer(a_leaf))
				return Ineligible::None;  // nothing but its own passes: a tri-shape
			return Layer(a_leaf, nullptr, nullptr) == Ineligible::None ? Ineligible::None : Ineligible::MultiIndex;
		};
		const auto portVerdict = [&](const auto& a_port) {
			LightingDescriptors descriptors;
			const Ineligible reason = Extensions::DerivePort(a_port.port, a_port, a_leaf, descriptors);
			if (a_descriptors && reason == Ineligible::None)
				*a_descriptors = descriptors;
			return reason;
		};
		if (!IndexedGeometryType(g.type)) {
			// A particle geometry with a material port's property is that port's to classify. It has no renderer data, its vertices come from
			// its palette block: ParticleSnapshots, or a type that sizes its own block (GeometryTypeContribution::paletteUnits).
			if (ParticleGeometryType(g.type) || Extensions::GeometryTypeContributionOf(g.type).paletteUnits) {
				const auto* port = SceneCapture::LeafView::Port(a_leaf.property);
				if (!port || !Extensions::PortTakesParticles(port->port))
					return Ineligible::NotLightingShader;
				return portVerdict(*port);
			}
			if (!entryShape)
				return Ineligible::NotTriShape;
		}

		if (const Ineligible buffers = BufferVerdict(g); buffers != Ineligible::None)
			return buffers;

		const auto* property = SceneCapture::LeafView::Lighting(a_leaf.property);
		if (!property) {
			const auto* port = SceneCapture::LeafView::Port(a_leaf.property);
			if (!port)
				return Ineligible::NotLightingShader;
			if (g.Layer() && layerVerdict() != Ineligible::None)
				return Ineligible::MultiIndex;
			return portVerdict(*port);
		}

		const Ineligible reason = DeriveInto(a_descriptors, *property, a_leaf, a_accumulated, false);
		return reason == Ineligible::None && multiIndex ? layerVerdict() : reason;
	}

	Ineligible Layer(const SceneCapture::LeafView& a_leaf, LightingDescriptors* a_descriptors, const AccumulatedPass* a_accumulated)
	{
		// The layer's passes are GetRenderPasses of the additional property (AE 106570), with the geometry's alpha and skin.
		const auto* layer = SceneCapture::LeafView::Lighting(a_leaf.layer);
		if (!layer)
			return Ineligible::NotLightingShader;
		return DeriveInto(a_descriptors, *layer, a_leaf, a_accumulated, true);
	}
}
