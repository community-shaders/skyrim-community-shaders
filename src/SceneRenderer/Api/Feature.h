#pragma once

// DCLF's extension API: a feature is a name and an install function that registers extension points. Most Community Shaders features
// need none of it (docs/new-feature-template). Use it to add a kind of object, a view or a per-object value to the scene.

#include "SceneRenderer/Api/ClassifyInputs.h"
#include "SceneRenderer/Api/Commits.h"
#include "SceneRenderer/Api/CoordinatorComponents.h"
#include "SceneRenderer/Api/CullInputs.h"
#include "SceneRenderer/Api/DeferredRanges.h"
#include "SceneRenderer/Api/DrawFamilies.h"
#include "SceneRenderer/Api/EngineEvents.h"
#include "SceneRenderer/Api/Epochs.h"
#include "SceneRenderer/Api/FrameBindings.h"
#include "SceneRenderer/Api/FrameValues.h"
#include "SceneRenderer/Api/MainRanges.h"
#include "SceneRenderer/Api/Materials.h"
#include "SceneRenderer/Api/ObjectContributors.h"
#include "SceneRenderer/Api/Passes.h"
#include "SceneRenderer/Api/Payload.h"
#include "SceneRenderer/Api/Reports.h"
#include "SceneRenderer/Api/SceneResources.h"
#include "SceneRenderer/Api/ShadingFields.h"
#include "SceneRenderer/Api/ShadowViews.h"
#include "SceneRenderer/Api/TableFamilies.h"
#include "SceneRenderer/Api/Views.h"

#include <string>
#include <string_view>

namespace SceneRenderer::Api
{
	/**
	 * @brief What a feature registers with. Valid only during install, which runs once on the main thread before DCLF's threads start.
	 * Registrations are copied and their callbacks run in registration order. Their strings and spans are not copied, so they must be
	 * static. A clash with Core or another registration is fatal.
	 */
	class InstallContext
	{
	public:
		virtual FrameRowSetId RegisterFrameRowSet(const FrameRowSet& a_pool) = 0;
		virtual void RegisterPass(const PassDef& a_pass) = 0;
		virtual void RegisterPayloadProduct(const PayloadProduct& a_product) = 0;
		virtual SceneResourcesId RegisterSceneResources(const SceneResources& a_resources) = 0;
		virtual void RegisterCommitHook(const CommitHook& a_hook) = 0;
		virtual void RegisterFrameBinding(const FrameBinding& a_binding) = 0;
		virtual void RegisterClassifyInput(const ClassifyInputContribution& a_input) = 0;
		virtual void RegisterReportLines(const ReportLines& a_lines) = 0;
		/** @brief Returns false, and never calls the observer, when the update entry's hooks are missing. */
		virtual bool RegisterOwnedRootsObserver(const OwnedRootsObserver& a_observer) = 0;
		virtual EngineChannelId RegisterEngineChannel(const EngineChannel& a_channel) = 0;
		virtual TableFamilyId RegisterTableFamily(const TableFamily& a_family) = 0;
		virtual CoordinatorComponentId RegisterCoordinatorComponent(const CoordinatorComponent& a_component) = 0;
		virtual void RegisterTechnique(const TechniqueContribution& a_technique) = 0;
		virtual void RegisterGeometryType(const GeometryTypeContribution& a_type) = 0;
		virtual CategoryRootId RegisterCategoryRoots(const CategoryRootsContribution& a_roots) = 0;
		virtual void RegisterUnheldRoots(const UnheldRootsContribution& a_roots) = 0;
		virtual void RegisterGeometryClaim(const GeometryClaimContribution& a_claim) = 0;
		/** @brief All registrations share Extensions::kFrameGlobalsFloats floats. */
		virtual FrameGlobalsSlot RegisterFrameGlobals(const FrameGlobalsContribution& a_globals) = 0;
		virtual ViewSetId RegisterView(const ViewContribution& a_view) = 0;
		virtual void RegisterViewWork(const ViewWork& a_work) = 0;
		virtual void RegisterViewRoot(const ViewRootContribution& a_root) = 0;
		virtual void RegisterCullHiddenSource(const CullHiddenSource& a_source) = 0;
		virtual void RegisterOcclusionMap(const OcclusionMapContribution& a_map) = 0;
		virtual void RegisterDrawFamily(const DrawFamilyContribution& a_family) = 0;
		/** @brief An appended slot has no depth prepass. */
		virtual void RegisterMainRange(const MainRangeContribution& a_range) = 0;
		/** @brief Also registers the group's main range. The slot must be an appended one. */
		virtual void RegisterHeldGroup(const HeldGroupContribution& a_group) = 0;
		virtual void RegisterDeferredRange(const DeferredRangeContribution& a_range) = 0;
		virtual void RegisterPaletteRows(const PaletteRowsContribution& a_rows) = 0;
		/** @brief a_port.kind is the port's material kind. Lighting is kind 0. */
		virtual void RegisterMaterialPort(const MaterialPortContribution& a_port) = 0;
		/** @brief The family's shader type must belong to a material port. */
		virtual void RegisterProgramFamily(const ProgramFamilyContribution& a_family) = 0;
		virtual void RegisterFrameConstantRow(const FrameConstantRow& a_row) = 0;
		/** @brief Frame textures, graph buffers and frame data take free registers from t16 to t127. */
		virtual void RegisterFrameTexture(const FrameTexture& a_texture) = 0;
		virtual void RegisterFrameData(const FrameData& a_data) = 0;
		virtual void RegisterShadingField(const ShadingFieldContribution& a_field) = 0;
		virtual void RegisterCullBinding(const CullBinding& a_binding) = 0;
		virtual void RegisterMaterialContributor(const MaterialContributor& a_contributor) = 0;
		virtual ReferenceFactId RegisterReferenceFact(const ReferenceFact& a_fact) = 0;
		/** @brief Declares an integer extra data whose value the geometry record keeps, read with LightingJoinView::Extra. */
		virtual GeometryExtraId DeclareGeometryExtra(std::string_view a_extraName) = 0;
		virtual void RegisterPropertyBits(const PropertyBits& a_bits) = 0;
		virtual void RegisterFeatureObjectBit(const FeatureObjectBit& a_bit) = 0;
		virtual void DeclarePerDrawBuffer(const PerDrawBuffer& a_buffer) = 0;

	protected:
		~InstallContext() = default;
	};

	/**
	 * @brief A feature DCLF installs, listed in Features/FeatureList.cpp.
	 *
	 * - earlyHooks: engine hooks that must be in before Core's engine side reads what they change. Registers nothing.
	 * - preflight: checks every engine site the feature will hook, before any hook is written. A conflict stops the game with a message.
	 */
	struct Feature
	{
		std::string_view name;
		void (*install)(InstallContext& a_context) = nullptr;
		void (*earlyHooks)() = nullptr;
		void (*preflight)() = nullptr;
		/** @brief Optional, render thread. One short line on whether the integration's feature is in use now. */
		std::string (*status)() = nullptr;
	};
}
