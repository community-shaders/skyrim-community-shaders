// Interior Sun: identifies window panes by their material's rule code and their reference's mesh class. The rules are Interior Sun's, loaded at
// DataLoaded and read-only after, so the captures read them on any thread.

#include "Features/DrawcallLimitFix/Integrations/InteriorSun/InteriorSun.h"
#include "Features/DrawcallLimitFix/Integrations/InteriorSun/WindowEntries.h"
#include "Features/DrawcallLimitFix/Features/Shadows/Native/SunCamera.h"
#include "SceneRenderer/Extensions/IntegrationStatus.h"
#include "SceneRenderer/Extensions/ObjectContributors.h"

#include "Features/InteriorSun.h"
#include "Features/InteriorSunWindows.h"
#include "Globals.h"
#include "Snapshot/Publication.h"

#include <array>
#include <cstdint>

namespace DCLF::Integrations::InteriorSun
{
	namespace
	{
		static_assert(InteriorSunWindows::kRuleCodes - 1 == (kPaneRule >> kPaneRuleShift), "a rule code does not fit its property bits");

		// The mesh class in the low bits, then whether the base object is a static. Set at install before any capture.
		constexpr std::uint32_t kStaticBase = 1u << InteriorSunWindows::kMeshClassBits;
		Api::ReferenceFactId referenceFact;

		std::uint16_t CaptureRule(const RE::BSShaderProperty& a_property)
		{
			return static_cast<std::uint16_t>(InteriorSunWindows::RuleCode(a_property) << kPaneRuleShift);
		}

		std::uint32_t ReferenceFactOf(const RE::TESObjectREFR& a_reference)
		{
			const auto* base = a_reference.GetBaseObject();
			return InteriorSunWindows::MeshClassOf(a_reference) | (base && base->Is(RE::FormType::Static, RE::FormType::StaticCollection) ? kStaticBase : 0u);
		}

		std::uint32_t MeshClass(const Api::LightingJoinView& a_view) { return a_view.FactValue(referenceFact) & (kStaticBase - 1u); }

		std::uint32_t RuleCodeOf(const Api::LightingJoinView& a_view) { return (a_view.contributorBits & kPaneRule) >> kPaneRuleShift; }

		// Interior Sun's scan takes rigid shapes only.
		bool Pane(const Api::LightingJoinView& a_view)
		{
			const std::uint32_t code = RuleCodeOf(a_view);
			return code != 0 && !a_view.Skinned() && InteriorSunWindows::Passes(code, MeshClass(a_view));
		}

		bool PaneCaster(const Api::LightingJoinView& a_view) { return !InteriorSunWindows::TransmitOnly(RuleCodeOf(a_view)) && Pane(a_view); }

		// Only a window with External Emittance glows from the sky behind it. One without an emissive colour has none to scale.
		bool PaneGlows(const Api::LightingJoinView& a_view)
		{
			const std::uint32_t code = RuleCodeOf(a_view);
			return code != 0 && (a_view.PropertyFlags() & static_cast<std::uint64_t>(RE::BSShaderProperty::EShaderPropertyFlag::kExternalEmittance)) != 0 &&
			       InteriorSunWindows::Passes(code, MeshClass(a_view));
		}

		// As the D3D11 path's scan chooses its shell (InteriorSunWindows.cpp, CollectPanes).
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

		// Game side, once per sun fit.
		bool HoldCascades()
		{
			auto& sun = globals::features::interiorSun;
			sun.sunFitHoldsCascades = true;
			return sun.loaded && sun.settings.StabilizeShadows && sun.isInteriorWithSun.load(std::memory_order_relaxed);
		}

		// Force Double-Sided Rendering. A sunlit interior keeps both sets of pipelines, so the setting changes without a hitch there, and
		// other cells need neither. The load hold waits for them.
		Extensions::CasterCulling CullCasters()
		{
			const auto* block = Snapshot::CurrentBlock<::InteriorSun::Block>();
			const bool sunlit = block && ::InteriorSun::IsInteriorWithSun(block->interior, block->cellHasSun);
			return { .ready = sunlit, .unculled = sunlit && block->unculledCasters };
		}

		void Install(Api::InstallContext& a_context)
		{
			if (globals::features::interiorSun.loaded)
				Extensions::SetCasterCullingRule(&CullCasters);
			WindowEntries::RegisterPasses(a_context);
			if (!InteriorSunWindows::Wanted())
				return;
			::DCLF::Features::Shadows::Native::SetSunCascadeHold(&HoldCascades);
			a_context.RegisterPropertyBits({ .name = "window rule", .bits = kPaneRule, .capture = &CaptureRule, .ports = true });
			// Class 0 for a node without a reference: what a mesh no list names passes, as Interior Sun's glow test reads it.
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
