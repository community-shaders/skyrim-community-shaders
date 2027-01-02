// Identifies window panes by their material's rule code and their reference's mesh class. The rules are loaded at DataLoaded and
// read-only after, so the captures read them on any thread.

#include "Features/DrawcallLimitFix/Features/Shadows/Native/NativeCasters.h"
#include "Features/DrawcallLimitFix/Integrations/IntegrationList.h"
#include "Features/DrawcallLimitFix/Integrations/InteriorSun/InteriorSun.h"
#include "Features/DrawcallLimitFix/Integrations/InteriorSun/WindowEntries.h"
#include "SceneRenderer/Extensions/IntegrationStatus.h"
#include "SceneRenderer/Extensions/ObjectContributors.h"

#include "Features/InteriorSun.h"
#include "Features/InteriorSunWindows.h"
#include "Globals.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/Publication.h"

#include <cstdint>

namespace DCLF::Integrations::InteriorSun
{
	namespace
	{
		static_assert(InteriorSunWindows::kRuleCodes - 1 == (kPaneRule >> kPaneRuleShift), "a rule code does not fit its property bits");

		// The reference fact holds the mesh class in the low bits, then whether the base object is a static.
		constexpr std::uint32_t kStaticBase = 1u << InteriorSunWindows::kMeshClassBits;
		Api::ReferenceFactId referenceFact;
		Api::GeometryExtraId ownEmitExtra;

		std::uint16_t CaptureRule(const RE::BSShaderProperty&, const RE::BSShaderMaterial* a_material)
		{
			return static_cast<std::uint16_t>(InteriorSunWindows::RuleCode(a_material) << kPaneRuleShift);
		}

		std::uint32_t ReferenceFactOf(const RE::TESObjectREFR& a_reference)
		{
			const auto* base = a_reference.GetBaseObject();
			return InteriorSunWindows::MeshClassOf(a_reference) | (base && base->Is(RE::FormType::Static, RE::FormType::StaticCollection) ? kStaticBase : 0u);
		}

		std::uint32_t MeshClass(const Api::LightingJoinView& a_view) { return a_view.FactValue(referenceFact) & (kStaticBase - 1u); }

		std::uint32_t RuleCodeOf(const Api::LightingJoinView& a_view) { return (a_view.contributorBits & kPaneRule) >> kPaneRuleShift; }

		bool Pane(const Api::LightingJoinView& a_view)
		{
			const std::uint32_t code = RuleCodeOf(a_view);
			return code != 0 && !a_view.Skinned() && InteriorSunWindows::Passes(code, MeshClass(a_view));
		}

		bool PaneCaster(const Api::LightingJoinView& a_view) { return !InteriorSunWindows::TransmitOnly(RuleCodeOf(a_view)) && Pane(a_view); }

		// Only windows authored with both External Emittance and Own Emit. Others with External Emittance keep the glow of their mesh.
		bool PaneGlows(const Api::LightingJoinView& a_view)
		{
			using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
			const std::uint32_t code = RuleCodeOf(a_view);
			return code != 0 && (a_view.PropertyFlags() & static_cast<std::uint64_t>(Flag::kExternalEmittance)) != 0 &&
			       ((a_view.PropertyFlags() & static_cast<std::uint64_t>(Flag::kOwnEmit)) != 0 || a_view.Extra(ownEmitExtra) == 1) &&
			       InteriorSunWindows::Passes(code, MeshClass(a_view));
		}

		// The static shapes that close a room to the sun: rigid, casting shadows, and not see-through.
		bool InShell(const Api::LightingJoinView& a_view)
		{
			return (a_view.FactValue(referenceFact) & kStaticBase) != 0 && !a_view.Skinned() &&
			       (a_view.PropertyFlags() & static_cast<std::uint64_t>(RE::BSShaderProperty::EShaderPropertyFlag::kCastShadows)) != 0 &&
			       (!a_view.leaf.AlphaBlending() || a_view.leaf.AlphaTesting());
		}

		float WindowGlow(bool a_interior)
		{
			const auto& sun = globals::features::interiorSun;
			return a_interior && sun.loaded ? sun.settings.WindowGlowMultiplier : 1.0f;
		}

		// Force Double-Sided Rendering. A sunlit interior keeps both sets of pipelines, so the setting changes without a hitch there.
		// Other cells need neither.
		Extensions::CasterCulling CullCasters()
		{
			const auto* block = Snapshot::CurrentBlock<::InteriorSun::Block>();
			const bool sunlit = block && block->cellHasSun;
			return { .ready = sunlit, .unculled = sunlit && block->unculledCasters };
		}

		bool SunlitInterior()
		{
			const auto* tes = CS_ENGINE_READ(TES, RE::TES::GetSingleton());
			return tes && ::InteriorSun::CellHasSun(tes->interiorCell);
		}

		void Install(Api::InstallContext& a_context)
		{
			WindowEntries::RegisterPasses(a_context);
			if (!globals::features::interiorSun.loaded)
				return;
			Extensions::SunCasters().culling = &CullCasters;
			Extensions::SunCasters().sunlitInterior = &SunlitInterior;
			a_context.RegisterPropertyBits({ .name = "window rule", .bits = kPaneRule, .capture = &CaptureRule, .ports = true });
			ownEmitExtra = a_context.DeclareGeometryExtra(InteriorSunWindows::kOwnEmitExtra);
			// Class 0 is a mesh that no list names.
			referenceFact = a_context.RegisterReferenceFact(
				{ .name = "window mesh class and static base", .width = InteriorSunWindows::kMeshClassBits + 1, .noneValue = 0, .value = &ReferenceFactOf });
			a_context.RegisterFeatureObjectBit({ .bit = kFeaturePane, .applies = &Pane, .ports = true });
			a_context.RegisterFeatureObjectBit({ .bit = kFeaturePaneCaster, .applies = &PaneCaster, .excludesSunCasters = true, .ports = true });
			a_context.RegisterFeatureObjectBit({ .bit = kFeaturePaneGlow, .applies = &PaneGlows, .emissiveScale = &WindowGlow });
			a_context.RegisterFeatureObjectBit({ .bit = kFeatureShell, .applies = &InShell });
			WindowEntries::Install(a_context);
		}
	}

	Api::Feature Integration()
	{
		return { .name = "interior sun", .install = &Install, .status = [] { return FeatureStatus(globals::features::interiorSun); } };
	}
}
