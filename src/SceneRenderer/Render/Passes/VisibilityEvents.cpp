// The visibility events, for the owned roots' write-back.

#include "SceneRenderer/Render/Internal.h"
#include "SceneRenderer/Render/Passes/PassesInternal.h"

#include <ORGModuleServices/Passes/DispatchPass.h>
#include <Render/PassBuilders.h>

namespace SceneRenderer::Draws
{
	/** @brief At the depth segment's end, once both phases' verdicts are final, from the roots' InView and the frustum stamps. */
	std::shared_ptr<org::RenderPass> MakeVisibilityEventsPass(std::shared_ptr<Resources> a_resources)
	{
		using Constants = VisibilityEventsConstants;
		org::services::DispatchPassDesc<Constants> desc;
		desc.declare = [resources = a_resources](org::PassBuilder& a_builder, auto& a_views) {
			const auto& scene = *resources->scene;
			a_views.Bind(&Constants::rootsIndex, a_builder.ShaderResource(*Extensions::CullBindingBuffer(Api::CullBindingSlot::RootRows, scene)).View());
			a_views.Bind(&Constants::statesIndex, a_builder.ShaderResource(*Extensions::CullBindingBuffer(Api::CullBindingSlot::RootStepStates, scene)).View());
			a_views.Bind(&Constants::frameIndex, a_builder.ShaderResource(*Extensions::SelectCullBinding(Api::CullBindingSlot::RootFrame, scene).buffer).View());
			a_views.Bind(&Constants::frustumIndex, a_builder.ShaderResource(*resources->frustum).View());
			a_views.Bind(&Constants::rootReportedIndex, a_builder.UnorderedAccess(*scene.visibilityRootReported).View());
			a_views.Bind(&Constants::objectReportedIndex, a_builder.UnorderedAccess(*scene.visibilityObjectReported).View());
			a_views.Bind(&Constants::eventsIndex, a_builder.UnorderedAccess(*scene.visibilityEvents).View());
		};
		desc.prepare = [resources = std::move(a_resources)](const org::PassPrepareContext& a_preparation) {
			org::services::Dispatch<Constants> dispatch;
			const auto& scene = *resources->scene;
			const auto events = static_cast<std::uint32_t>(NamedUnitsOf(a_preparation, scene.visibilityEvents));
			// The staging set must hold the whole list.
			if (!scene.visibilityEventsProgram || !scene.visibilityReadback || !events || !scene.visibilityReadback->list->SetFor(events))
				return dispatch;
			dispatch.kernel = scene.visibilityEventsProgram;
			auto& constants = dispatch.constants;
			constants.eventCapacity = events;
			// Object slots only while the segment builds, since without depth phase 1 no stamp is this frame's.
			constants.rootSlots = static_cast<std::uint32_t>(std::min({ NamedUnitsOf(a_preparation, Extensions::CullBindingBuffer(Api::CullBindingSlot::RootRows, scene)),
				NamedUnitsOf(a_preparation, Extensions::CullBindingBuffer(Api::CullBindingSlot::RootStepStates, scene)), NamedUnitsOf(a_preparation, scene.visibilityRootReported) }));
			constants.objectSlots = BuildsDraws(a_preparation, *resources, RenderGraphRuntime::Segment::ZPrepass) ?
			                            static_cast<std::uint32_t>(std::min(NamedUnitsOf(a_preparation, resources->frustum), NamedUnitsOf(a_preparation, scene.visibilityObjectReported))) :
			                            0u;
			dispatch.x = (constants.rootSlots + constants.objectSlots + kVisibilityEventsGroup - 1) / kVisibilityEventsGroup;
			return dispatch;
		};
		return org::services::MakeDispatchPass(std::move(desc));
	}
}
