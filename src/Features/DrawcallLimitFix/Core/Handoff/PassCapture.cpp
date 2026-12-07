// The registration hooks, the withholding tests by view, the per-pass record the render thread drains, and the renderer sets.
#include "Features/DrawcallLimitFix/Core/Handoff/PassCapture.h"
#include "Snapshot/EngineReads.h"
#include "Features/DrawcallLimitFix/Core/Engine/Lifetime.h"


#include "Features/DrawcallLimitFix/Core/Settings/Switches.h"
#include "Features/DrawcallLimitFix/Core/Settings/Toggles.h"
#include "Features/DrawcallLimitFix/Core/Engine/EngineAccess.h"
#include "Features/DrawcallLimitFix/Core/Engine/HookSites.h"
#include "Features/DrawcallLimitFix/Core/Extensions/DrawFamilies.h"
#include "Features/DrawcallLimitFix/Core/Render/LoadHold.h"
#include "Features/DrawcallLimitFix/Core/Engine/SceneClock.h"
#include "Features/DrawcallLimitFix/Core/Scene/Model/Publication.h"
#include "Features/DrawcallLimitFix/Diagnostics/Observation.h"

#include <algorithm>
#include <span>
#include "Features/DrawcallLimitFix/Diagnostics/Engine/Events.h"
#include "Features/DrawcallLimitFix/Diagnostics/Hooks.h"
#include "Features/DrawcallLimitFix/Diagnostics/Policy.h"
#include "RenderGraph/Engine/Flush/Flush.h"
#include "RenderGraph/Engine/Native/Native.h"
#include "RenderGraph/Fatal.h"
#include "TextureStreaming/Streamer.h"

namespace DCLF
{
	namespace
	{
		/** @brief The fade node's LOD byte (+0x153), or 0xFF without a live one. */
		std::uint8_t FadeLodByte(const RE::BSGeometry& a_geometry, const RE::BSShaderProperty* a_property)
		{
			const auto* fadeNode = Engine::Lifetime::FadeNodeOf(a_geometry, a_property);
			return fadeNode ? const_cast<RE::BSFadeNode*>(fadeNode)->GetRuntimeData().unk153 : std::uint8_t{ 0xFF };
		}
	}

	namespace
	{
		// BSShaderProperty::EShaderPropertyFlag bits the engine's batch-group classifier reads.
		constexpr std::uint64_t kFlagList4 = 1ull << 54;  // list 4 on its own
		constexpr std::uint64_t kFlagList2 = 1ull << 36;  // adds 2
		constexpr std::uint16_t kAlphaTestingFlag = 1u << 9;

		// A draw family's engine shapes are known by their shader property's vtable. An untaken family's is 0, which matches no property.
		const void* ShaderPropertyOf(const RE::BSGeometry* a_geometry) { return a_geometry->GetGeometryRuntimeData().shaderProperty.get(); }

		/** @brief The draw family whose engine shape a_geometry is, or kDrawFamilies for none. */
		std::size_t EngineShapeFamily(const RE::BSGeometry* a_geometry)
		{
			const void* property = ShaderPropertyOf(a_geometry);
			const auto& families = Extensions::DrawFamilies();
			for (std::size_t f = 0; f < Extensions::kDrawFamilies; ++f)
				if (Engine::VtableIs(property, families[f].engineShapeVtable))
					return f;
			return Extensions::kDrawFamilies;
		}

		// Set while this thread runs the shadow-map registration.
		thread_local bool t_shadowRegistration = false;
		// The accumulator this thread's shadow registration registers into, and its render mode (~0u for none).
		thread_local const void* t_registrationAccumulator = nullptr;
		thread_local std::uint32_t t_registrationMode = ~0u;
		// Inside the engine's focus accumulation of a host whose focus views DCLF covers.
		thread_local bool t_focusAccumulationCovered = false;
		// How many menu scene renders this thread is inside.
		thread_local std::uint32_t t_menuScenes = 0;

		/** @brief Whether a_pass is of DCLF's classes: Lighting (grass included), effect or tree LOD. */
		bool DclfClass(const RE::BSRenderPass* a_pass)
		{
			const auto* property = a_pass->shaderProperty;
			return property && (netimmerse_cast<const RE::BSLightingShaderProperty*>(property) || netimmerse_cast<const RE::BSEffectShaderProperty*>(property) ||
								   netimmerse_cast<const RE::BSDistantTreeShaderProperty*>(property));
		}

		bool LitPass(const RE::BSRenderPass* a_pass) { return a_pass->shaderProperty && netimmerse_cast<const RE::BSLightingShaderProperty*>(a_pass->shaderProperty); }

		// No port takes the engine's lit draws, and in graph mode the engine's context drops them.
		bool EngineLitDrawsVoid() { return RenderGraph::Engine::Flush::EngineDrawsDropped() || RenderGraph::Engine::Native::Active(); }
	}

	PassCapture& PassCapture::Get()
	{
		static PassCapture capture;
		return capture;
	}

	PassCapture::PassCapture() = default;

	std::uint32_t PassCapture::SubPassOf(bool a_alphaTesting, std::uint64_t a_propertyFlags)
	{
		if (a_propertyFlags & kFlagList4)
			return 4;
		return ((a_propertyFlags & kFlagList2) ? 2u : 0u) | (a_alphaTesting ? 1u : 0u);
	}

	std::uint32_t PassCapture::SubPassOf(const RE::BSGeometry* a_geometry, std::uint64_t a_propertyFlags)
	{
		if (a_propertyFlags & kFlagList4)
			return 4;
		std::uint32_t subPass = (a_propertyFlags & kFlagList2) ? 2u : 0u;
		if (a_geometry) {
			const auto* alpha = a_geometry->GetGeometryRuntimeData().alphaProperty.get();
			if (alpha && (alpha->alphaFlags & kAlphaTestingFlag))
				subPass |= 1u;
		}
		return subPass;
	}

	void PassCapture::Record(const RE::BSBatchRenderer* a_batch, const RE::BSRenderPass* a_pass, std::uint32_t a_technique, bool a_withheld)
	{
		if (!a_pass || !a_pass->geometry || !a_pass->shader)
			return;
		if (a_pass->shader->shaderType.get() != RE::BSShader::Type::Lighting)
			return;

		// The classifier takes a mutex and the scene lists build on a job list, so several threads register.
		const auto thread = static_cast<std::uint32_t>(GetCurrentThreadId());
		if (lastThread.exchange(thread, std::memory_order_relaxed) != thread)
			threadCount.fetch_add(1, std::memory_order_relaxed);

		const auto slot = cursor.fetch_add(1, std::memory_order_relaxed);
		if (slot >= kCapacity) {
			overflow.fetch_add(1, std::memory_order_relaxed);
			return;
		}
		auto* property = a_pass->geometry->GetGeometryRuntimeData().shaderProperty.get();
		entries[slot] = Entry{ a_pass->geometry, a_pass, a_batch, a_technique,
			SubPassOf(a_pass->geometry, property ? property->flags.underlying() : 0ull), a_pass->passEnum, a_withheld,
			FadeLodByte(*a_pass->geometry, property), static_cast<std::uint8_t>(a_pass->accumulationHint) };
	}

	std::span<const PassCapture::Entry> PassCapture::Drain()
	{
		const auto count = std::min(cursor.exchange(0, std::memory_order_relaxed), kCapacity);
		stats.captured = static_cast<std::uint32_t>(count);
		stats.overflowed = overflow.exchange(0, std::memory_order_relaxed);
		stats.threads = threadCount.exchange(0, std::memory_order_relaxed);
		for (std::uint32_t m = 0; m < kShadowModes; ++m)
			stats.shadowWithheld[m] = shadowWithheld[m].exchange(0, std::memory_order_relaxed);
		stats.volumetricWithheld = volumetricWithheld.exchange(0, std::memory_order_relaxed);
		stats.directWithheld = directWithheld.exchange(0, std::memory_order_relaxed);
		stats.mainWithheld = mainWithheld.exchange(0, std::memory_order_relaxed);
		for (std::size_t f = 0; f < Extensions::kDrawFamilies; ++f)
			stats.familyWithheld[f] = familyWithheld[f].exchange(0, std::memory_order_relaxed);
		const auto& views = Extensions::Views();
		for (std::uint32_t i = 0; i < views.ownRendererCount; ++i) {
			const auto v = static_cast<std::size_t>(views.ownRendererViews[i]);
			stats.viewWithheld[v] = viewRenderers[v].ownWithheld.exchange(0, std::memory_order_relaxed);
			for (std::size_t f = 0; f < Extensions::kDrawFamilies; ++f)
				stats.viewFamilyWithheld[v][f] = viewRenderers[v].ownFamilyWithheld[f].exchange(0, std::memory_order_relaxed);
		}
		stats.occlusionWithheld = occlusionWithheld.exchange(0, std::memory_order_relaxed);
		stats.holdWithheld = holdWithheld.exchange(0, std::memory_order_relaxed);
		stats.holdNobody = holdNobody.exchange(0, std::memory_order_relaxed);
		stats.pendingWithheld = pendingWithheld.exchange(0, std::memory_order_relaxed);
		stats.baseMipsWithheld = baseMipsWithheld.exchange(0, std::memory_order_relaxed);
		stats.dclfKept = dclfKept.exchange(0, std::memory_order_relaxed);
		stats.mainNobodyWaiting = mainNobodyWaiting.exchange(0, std::memory_order_relaxed);
		stats.mainNobodyKept = mainNobodyKept.exchange(0, std::memory_order_relaxed);
		stats.mainNobodyFirst = mainNobodyFirst.exchange(nullptr, std::memory_order_relaxed);
		lastDrain = { entries.data(), count };
		return lastDrain;
	}

	namespace
	{
		// An accumulator's batch renderers, its groups' and its alpha group's. The engine makes groups as geometry first uses them,
		// so a set built from these is rebuilt whenever the list changes.
		void CollectRenderers(const void* a_accumulator, std::vector<const RE::BSBatchRenderer*>& a_out)
		{
			const auto* accumulator = static_cast<const RE::BSGraphics::BSShaderAccumulator*>(a_accumulator);
			const auto* batch = accumulator ? accumulator->GetRuntimeData().batchRenderer : nullptr;
			if (!batch)
				return;
			a_out.push_back(batch);
			for (const auto* group : batch->geometryGroups)
				if (group && group->batchRenderer)
					a_out.push_back(group->batchRenderer);
			if (batch->alphaGroup && batch->alphaGroup->batchRenderer)
				a_out.push_back(batch->alphaGroup->batchRenderer);
		}

		/** @brief Whether a_batch is one of a_accumulator's batch renderers now, read live. */
		bool HasRenderer(const void* a_accumulator, const RE::BSBatchRenderer* a_batch)
		{
			const auto* accumulator = static_cast<const RE::BSGraphics::BSShaderAccumulator*>(a_accumulator);
			const auto* batch = accumulator ? accumulator->GetRuntimeData().batchRenderer : nullptr;
			if (!batch)
				return false;
			if (batch == a_batch)
				return true;
			for (const auto* group : batch->geometryGroups)
				if (group && group->batchRenderer == a_batch)
					return true;
			return batch->alphaGroup && batch->alphaGroup->batchRenderer == a_batch;
		}
	}

	void PassCapture::RefreshMainRenderers()
	{
		// The Z-prepass accumulator (render mode 0xC) and the main camera's (render mode 0), as the registration jobs take them.
		static REL::Relocation<RE::BSGraphics::BSShaderAccumulator**> depthAccumulator{ REL::Offset(Engine::Address::kDepthAccumulator) };
		static REL::Relocation<RE::BSGraphics::BSShaderAccumulator**> mainAccumulator{ REL::Offset(Engine::Address::kMainAccumulator) };
		const std::array<const void*, 2> accumulators{ *depthAccumulator, *mainAccumulator };
		// InMainRenderers views register only their own members, so a member's pass there is the view's member's.
		const auto& views = Extensions::Views();
		std::array<Api::ViewAccumulators, Extensions::kEngineViews> viewAccumulators{};
		std::vector<const RE::BSBatchRenderer*> sources;
		for (const void* accumulator : accumulators)
			CollectRenderers(accumulator, sources);
		std::array<std::size_t, Extensions::kEngineViews + 1> viewSourcesAt{};
		for (std::uint32_t i = 0; i < views.mainRendererCount; ++i) {
			const auto v = static_cast<std::size_t>(views.mainRendererViews[i]);
			views.views[v].accumulators(viewAccumulators[v]);
			viewSourcesAt[i] = sources.size();
			for (std::uint32_t a = 0; a < viewAccumulators[v].count; ++a)
				CollectRenderers(viewAccumulators[v].accumulators[a], sources);
		}
		viewSourcesAt[views.mainRendererCount] = sources.size();
		if (sources == mainSources && std::atomic_load(&mainRenderers))
			return;
		mainAccumulators = accumulators;
		mainSources = sources;
		auto renderers = std::make_shared<RendererSet>(sources.begin(), sources.end());
		for (std::uint32_t i = 0; i < views.mainRendererCount; ++i) {
			const auto v = static_cast<std::size_t>(views.mainRendererViews[i]);
			viewRenderers[v].accumulators = viewAccumulators[v];
			auto viewSet = std::make_shared<RendererSet>(sources.begin() + viewSourcesAt[i], sources.begin() + viewSourcesAt[i + 1]);
			std::atomic_store(&viewRenderers[v].renderers, std::shared_ptr<const RendererSet>(std::move(viewSet)));
		}
		logger::info("[DCLF] the main camera's views: {} batch renderers (Z-prepass accumulator {}, main {})", renderers->size(), accumulators[0], accumulators[1]);
		std::atomic_store(&mainRenderers, std::shared_ptr<const RendererSet>(std::move(renderers)));
	}

	PassCapture::MenuSceneScope::MenuSceneScope() { ++t_menuScenes; }
	PassCapture::MenuSceneScope::~MenuSceneScope() { --t_menuScenes; }

	namespace
	{
		/** @brief Whether a_geometry is under the player's first or third person 3D. Main thread, during a registration. */
		bool PlayerGeometry(const RE::NiAVObject* a_geometry)
		{
			auto* player = CS_ENGINE_READ(Player, CapturePoint, RE::PlayerCharacter::GetSingleton());
			if (!player)
				return false;
			const RE::NiAVObject* roots[] = { player->Get3D(false), player->Get3D(true) };
			for (const auto* node = a_geometry; node; node = node->parent)
				if (node == roots[0] || node == roots[1])
					return true;
			return false;
		}

		// Defined with the kept samples' helpers below.
		std::string OwnerOf(const RE::NiAVObject* a_object);
		bool HiddenChain(const RE::NiAVObject* a_object);
	}

	bool PassCapture::HeldByLoad(const RE::BSRenderPass* a_pass)
	{
		// During a load's hold every pass of DCLF's classes into a view DCLF draws is withheld, member or not, so the engine draws none
		// of the load's objects while their claims settle. Menu scenes are not the world's.
		if (!LoadHold::Active() || t_menuScenes || !Policy::WithholdFromEngine() || !DclfClass(a_pass))
			return false;
		holdWithheld.fetch_add(1, std::memory_order_relaxed);
		return true;
	}

	void PassCapture::NotePending(const SetSnapshot& a_set, const RE::BSGeometry* a_geometry, std::uint8_t a_phases)
	{
		if (!a_set.pending.empty() && !(a_set.PhasesOf(a_geometry) & a_phases))
			pendingWithheld.fetch_add(1, std::memory_order_relaxed);
	}

	bool PassCapture::HeldPhase(const SetSnapshot& a_set, const RE::BSGeometry* a_geometry, std::uint8_t a_phase)
	{
		if (!(a_set.WithheldPhasesOf(a_geometry) & a_phase))
			return false;
		NotePending(a_set, a_geometry, a_phase);
		return true;
	}

	bool PassCapture::WithholdMain(const RE::BSBatchRenderer* a_batch, const RE::BSRenderPass* a_pass)
	{
		if (!a_pass || !a_pass->geometry || !Policy::WithholdFromEngine())
			return false;
		// Include group renderers the engine made during this frame's registrations. A shadow-map registration is never the main views'.
		if (!IsMainRenderer(a_batch) && (t_shadowRegistration || !MainRendererNow(a_batch)))
			return false;
		if (HeldByLoad(a_pass)) {
			// A lit pass the frame's claims do not draw would be drawn by nobody once the hold ends: a load object not tracked yet,
			// or one waiting to join. The hold does not settle while there are any.
			// A member of a view that draws into the main renderers (the first person's) is drawn by that view.
			const auto set = std::atomic_load(&frameSet);
			std::uint8_t drawnPhases = kSetMain;
			const auto& mainViews = Extensions::Views();
			for (std::uint32_t i = 0; i < mainViews.mainRendererCount; ++i)
				drawnPhases |= mainViews.views[static_cast<std::size_t>(mainViews.mainRendererViews[i])].phase;
			// As the report after the hold counts them: an object waiting to join is drawn by nobody, and one outside the set only
			// where the engine's lit draws draw nothing (native); in guest mode the engine draws it.
			const bool drawn = set && (set->PhasesOf(a_pass->geometry) & drawnPhases);
			const bool waiting = set && (set->WithheldPhasesOf(a_pass->geometry) & drawnPhases);
			// The player's own parts are no load content: some stay the engine's (head parts other plugins draw), so they never join.
			if (LitPass(a_pass) && !drawn && (waiting || EngineLitDrawsVoid()) && !PlayerGeometry(a_pass->geometry)) {
				holdNobody.fetch_add(1, std::memory_order_relaxed);
				std::scoped_lock lock(keptLock);
				const auto* geometry = a_pass->geometry;
				if (holdNobodySamples.size() < 8 && holdNobodySeen.insert(geometry).second) {
					const auto p = set ? set->pending.find(geometry) : decltype(set->pending.end()){};
					const bool pending = set && p != set->pending.end();
					holdNobodySamples.push_back(fmt::format("'{}' under {} (shader {} technique {:08X}, {}, {}{})", geometry->name.c_str() ? geometry->name.c_str() : "",
						OwnerOf(geometry), a_pass->shader ? static_cast<std::uint32_t>(a_pass->shader->shaderType.get()) : 99u, a_pass->passEnum,
						!set ? "no claims installed" : pending ? "waiting to join" : "not in the set", geometry->GetGeometryRuntimeData().skinInstance ? "skinned" : "static",
						HiddenChain(geometry) ? ", hidden" : ""));
				}
			}
			return true;
		}
		// For every draw family DCLF draws this frame, or waits to draw, the engine's passes of its shapes are withheld.
		for (std::size_t f = 0; f < Extensions::kDrawFamilies; ++f)
			if (familyHeld[f].load(std::memory_order_acquire) && Engine::VtableIs(ShaderPropertyOf(a_pass->geometry), Extensions::DrawFamilies()[f].engineShapeVtable)) {
				familyWithheld[f].fetch_add(1, std::memory_order_relaxed);
				return true;
			}
		// The engine draws neither a member's phases nor a waiting object's.
		const auto set = std::atomic_load(&frameSet);
		const std::uint8_t phases = set ? set->WithheldPhasesOf(a_pass->geometry) : std::uint8_t{ 0 };
		const auto& views = Extensions::Views();
		for (std::uint32_t i = 0; i < views.mainRendererCount; ++i)
			if (IsViewRenderer(views.mainRendererViews[i], a_batch))
				viewRenderers[static_cast<std::size_t>(views.mainRendererViews[i])].registered.fetch_add(1, std::memory_order_relaxed);
		// An InMainRenderers view's member, such as the first person's. Its passes into the view's accumulators and into the main views'
		// belong to the view's epochs while they draw.
		for (std::uint32_t i = 0; i < views.mainRendererCount; ++i) {
			const auto v = static_cast<std::size_t>(views.mainRendererViews[i]);
			const std::uint8_t phase = views.views[v].phase;
			if (!(phases & phase))
				continue;
			auto& view = viewRenderers[v];
			if (ViewCovered(views.mainRendererViews[i]) && (set->drawn & phase)) {
				view.withheld.fetch_add(1, std::memory_order_relaxed);
				if (set->PhasesOf(a_pass->geometry) & phase)
					NoteDrawn(a_pass->geometry);
				NotePending(*set, a_pass->geometry, phase);
				return true;
			}
			view.memberKept.fetch_add(1, std::memory_order_relaxed);
			return false;
		}
		if (!(phases & kSetMain))
			return false;
		// Every pass of a member, fade and LOD cross-fade copies included. DCLF draws them all.
		mainWithheld.fetch_add(1, std::memory_order_relaxed);
		NotePending(*set, a_pass->geometry, kSetMain);
		if (set->PhasesOf(a_pass->geometry) & kSetMain)
			NoteDrawn(a_pass->geometry);
		else if (LitPass(a_pass))
			NoteUndrawn(a_pass->geometry, true);
		if (!(set->PhasesOf(a_pass->geometry) & kSetMain) && LitPass(a_pass)) {
			mainNobodyWaiting.fetch_add(1, std::memory_order_relaxed);
			const RE::BSGeometry* none = nullptr;
			mainNobodyFirst.compare_exchange_strong(none, a_pass->geometry, std::memory_order_relaxed);
		}
		return true;
	}

	void PassCapture::SetViewRenderers(Api::EngineView a_view, const Api::ViewAccumulators& a_accumulators)
	{
		// Rebuilt whenever any of the view's renderers changes.
		auto& view = viewRenderers[static_cast<std::size_t>(a_view)];
		std::vector<const RE::BSBatchRenderer*> sources;
		for (std::uint32_t a = 0; a < a_accumulators.count; ++a)
			CollectRenderers(a_accumulators.accumulators[a], sources);
		if (a_accumulators == view.accumulators && sources == view.sources && std::atomic_load(&view.renderers))
			return;
		view.accumulators = a_accumulators;
		view.sources = sources;
		auto renderers = std::make_shared<RendererSet>(sources.begin(), sources.end());
		std::string accumulators;
		for (std::uint32_t a = 0; a < a_accumulators.count; ++a)
			accumulators += fmt::format("{}{}", a ? ", " : "", a_accumulators.accumulators[a]);
		std::string batches;
		for (const auto* batch : sources)
			batches += fmt::format("{}{}", batches.empty() ? "" : ", ", static_cast<const void*>(batch));
		logger::info("[DCLF] the {} faces: {} batch renderers (accumulators {}; renderers {})", Extensions::ViewEntryOf(a_view).name, renderers->size(), accumulators, batches);
		std::atomic_store(&view.renderers, std::shared_ptr<const RendererSet>(std::move(renderers)));
	}

	bool PassCapture::OwnViewRendering() const
	{
		const auto& views = Extensions::Views();
		for (std::uint32_t i = 0; i < views.ownRendererCount; ++i)
			if (viewRenderers[static_cast<std::size_t>(views.ownRendererViews[i])].rendering.load(std::memory_order_acquire))
				return true;
		return false;
	}

	bool PassCapture::WithholdOwn(const RE::BSBatchRenderer* a_batch, const RE::BSRenderPass* a_pass)
	{
		if (!a_pass || !a_pass->geometry || !Policy::WithholdFromEngine())
			return false;
		const auto& views = Extensions::Views();
		for (std::uint32_t i = 0; i < views.ownRendererCount; ++i) {
			const auto v = static_cast<std::size_t>(views.ownRendererViews[i]);
			auto& view = viewRenderers[v];
			// The view's own gates, or a load's hold, before its renderers are read.
			const bool withholding = view.withholdActive.load(std::memory_order_acquire) && ViewCovered(views.ownRendererViews[i]);
			if (!withholding && !LoadHold::Active())
				continue;
			const auto renderers = std::atomic_load(&view.renderers);
			if (!renderers || !renderers->contains(a_batch))
				continue;
			if (HeldByLoad(a_pass))
				return true;
			if (!withholding)
				continue;
			// A draw family's engine shape is withheld while the view's faces draw the family. Families without faces are never a view's.
			const std::size_t family = EngineShapeFamily(a_pass->geometry);
			if (family < Extensions::kDrawFamilies && !Extensions::DrawFamilyHasFaces(static_cast<Api::DrawFamily>(family)))
				return false;
			if (family < Extensions::kDrawFamilies && (view.familyOwned.load(std::memory_order_acquire) & (1u << family))) {
				view.ownFamilyWithheld[family].fetch_add(1, std::memory_order_relaxed);
				return true;
			}
			const auto set = std::atomic_load(&frameSet);
			const std::uint8_t phase = views.views[v].phase;
			if (!set || !(set->drawn & phase) || !HeldPhase(*set, a_pass->geometry, phase))
				return false;
			view.ownWithheld.fetch_add(1, std::memory_order_relaxed);
			return true;
		}
		return false;
	}

	bool PassCapture::ShadowWithholdingEnabled()
	{
		return !!Policy::WithholdFromEngine();
	}

	void PassCapture::SetShadowBatchRenderers(std::shared_ptr<const ShadowRendererMap> a_renderers)
	{
		std::atomic_store(&shadowRenderers, std::move(a_renderers));
	}

	void PassCapture::SetShadowAccumulators(std::shared_ptr<const ShadowAccumulatorMap> a_accumulators)
	{
		std::atomic_store(&shadowAccumulators, std::move(a_accumulators));
	}

	void PassCapture::SetFocusAccumulation(bool a_covered) { t_focusAccumulationCovered = a_covered; }

	bool PassCapture::ShadowModeOfBatch(const RE::BSBatchRenderer* a_batch, std::uint32_t& a_mode) const
	{
		const auto renderers = std::atomic_load(&shadowRenderers);
		if (!renderers)
			return false;
		if (const auto it = renderers->find(a_batch); it != renderers->end()) {
			if (it->second >= kShadowModes)
				return false;
			a_mode = it->second;
			return true;
		}
		// A renderer in no published set during the shadow registration is a group the engine just made, so it is the registering accumulator's view's.
		if (!t_shadowRegistration || !t_registrationAccumulator)
			return false;
		const auto accumulators = std::atomic_load(&shadowAccumulators);
		const auto it = accumulators ? accumulators->find(t_registrationAccumulator) : ShadowAccumulatorMap::const_iterator{};
		if (accumulators && it != accumulators->end() && it->second < kShadowModes) {
			a_mode = it->second;
			return true;
		}
		// Inside a covered host's focus accumulation, even through an accumulator made inside it.
		if (t_focusAccumulationCovered && t_registrationMode >= kFirstShadowMode && t_registrationMode < kFirstShadowMode + kShadowModes) {
			a_mode = t_registrationMode - kFirstShadowMode;
			return true;
		}
		return false;
	}

	bool PassCapture::CastersWithheld(std::uint8_t a_phase) const
	{
		const auto set = std::atomic_load(&frameSet);
		return set && (set->drawn & a_phase) && ShadowWithholdingEnabled();
	}

	std::shared_ptr<const SetSnapshot> PassCapture::CastersForBatch(const RE::BSBatchRenderer* a_batch, std::uint8_t* a_phase) const
	{
		std::uint32_t mode = 0;
		if (!ShadowModeOfBatch(a_batch, mode) || !ShadowWithholdingEnabled())
			return nullptr;
		const std::uint8_t phase = SetPhaseOfMode(mode);
		if (a_phase)
			*a_phase = phase;
		auto set = std::atomic_load(&frameSet);
		return set && (set->drawn & phase) ? set : nullptr;
	}

	bool PassCapture::Withhold(const RE::BSBatchRenderer* a_batch, const RE::BSRenderPass* a_pass)
	{
		if (!a_pass || !a_pass->geometry)
			return false;
		// Passes into other renderers, such as reflections, are never withheld here.
		std::uint32_t mode = 0;
		// Any shadow-map caster pass during a load's hold, whatever renderer it goes to.
		if ((t_shadowRegistration || ShadowModeOfBatch(a_batch, mode)) && HeldByLoad(a_pass))
			return true;
		std::uint8_t phase = 0;
		if (const auto set = CastersForBatch(a_batch, &phase); set && ShadowModeOfBatch(a_batch, mode) && HeldPhase(*set, a_pass->geometry, phase)) {
			shadowWithheld[mode].fetch_add(1, std::memory_order_relaxed);
			return true;
		}
		return false;
	}

	namespace
	{
		/**
		 * @brief The shadow modes' registration (FUN_1414b2a60, SE 99932 / AE 106576), the one function that builds a caster's shadow-map passes.
		 * Every hook it reaches runs inside it on this thread, so the accumulator's render mode marks the pass as a shadow view's.
		 */
		struct ShadowRegistration
		{
			static std::uint64_t thunk(RE::BSShaderAccumulator* a_accumulator, RE::BSGeometry* a_geometry, RE::BSShaderProperty* a_property)
			{
				const auto* data = a_accumulator ? a_accumulator->GetRuntimeData() : nullptr;
				const auto mode = data ? static_cast<std::uint32_t>(data->renderMode) : 0u;
				const bool previous = std::exchange(t_shadowRegistration,
					mode >= PassCapture::kFirstShadowMode && mode < PassCapture::kFirstShadowMode + PassCapture::kShadowModes);
				const auto previousAccumulator = std::exchange(t_registrationAccumulator, static_cast<const void*>(a_accumulator));
				const auto previousMode = std::exchange(t_registrationMode, data ? mode : ~0u);
				const auto result = func(a_accumulator, a_geometry, a_property);
				t_shadowRegistration = previous;
				t_registrationAccumulator = previousAccumulator;
				t_registrationMode = previousMode;
				return result;
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	bool PassCapture::MainRendererNow(const RE::BSBatchRenderer* a_batch) const
	{
		static REL::Relocation<RE::BSGraphics::BSShaderAccumulator**> depthAccumulator{ REL::Offset(Engine::Address::kDepthAccumulator) };
		static REL::Relocation<RE::BSGraphics::BSShaderAccumulator**> mainAccumulator{ REL::Offset(Engine::Address::kMainAccumulator) };
		if (HasRenderer(*depthAccumulator, a_batch) || HasRenderer(*mainAccumulator, a_batch))
			return true;
		// The InMainRenderers accumulators are engine globals kept for the session. An OwnRenderers view's may not outlive its set, so it is not read here.
		const auto& views = Extensions::Views();
		for (std::uint32_t i = 0; i < views.mainRendererCount; ++i) {
			const auto& accumulators = viewRenderers[static_cast<std::size_t>(views.mainRendererViews[i])].accumulators;
			for (std::uint32_t a = 0; a < accumulators.count; ++a)
				if (HasRenderer(accumulators.accumulators[a], a_batch))
					return true;
		}
		return false;
	}

	namespace
	{
		/** @brief The nearest ancestor with a reference: its form ID and base object's name, or empty. */
		std::string OwnerOf(const RE::NiAVObject* a_object)
		{
			std::uint32_t depth = 0;
			for (const auto* node = a_object; node && depth < 64; node = node->parent, ++depth)
				if (const auto* ref = node->GetUserData()) {
					const auto* base = ref->GetBaseObject();
					const char* name = base ? base->GetName() : nullptr;
					return fmt::format("{:08X} '{}'", ref->GetFormID(), name ? name : "");
				}
			return {};
		}

		/** @brief Whether a_object or an ancestor is app-culled. */
		bool HiddenChain(const RE::NiAVObject* a_object)
		{
			std::uint32_t depth = 0;
			for (const auto* node = a_object; node && depth < 64; node = node->parent, ++depth)
				if (node->GetFlags().any(RE::NiAVObject::Flag::kHidden))
					return true;
			return false;
		}
	}

	std::vector<PassCapture::KeptSample> PassCapture::TakeKeptSamples(std::size_t a_max)
	{
		std::vector<KeptSample> samples;
		{
			std::scoped_lock lock(keptLock);
			samples.reserve(keptSamples.size());
			for (auto& [geometry, sample] : keptSamples)
				samples.push_back(std::move(sample));
			keptSamples.clear();
		}
		std::ranges::sort(samples, [](const KeptSample& a_left, const KeptSample& a_right) { return a_left.passes > a_right.passes; });
		if (samples.size() > a_max)
			samples.resize(a_max);
		return samples;
	}

	void PassCapture::NoteMapPass(const RE::BSBatchRenderer* a_batch, const RE::BSRenderPass* a_pass, bool a_withheld) const
	{
		if (!mapCensus.load(std::memory_order_acquire) || !a_pass || !a_pass->geometry || t_menuScenes)
			return;
		const auto* shader = a_pass->shader;
		const std::uint64_t type = shader ? static_cast<std::uint64_t>(shader->shaderType.get()) : 99u;
		const std::uint64_t key = (type << 48) | (static_cast<std::uint64_t>(a_pass->accumulationHint) << 32) | a_pass->passEnum;
		const bool main = !t_shadowRegistration && (IsMainRenderer(a_batch) || MainRendererNow(a_batch));
		std::scoped_lock lock(mapLock);
		auto [it, added] = mapClasses.try_emplace(key);
		auto& entry = it->second;
		if (added) {
			entry.shader = fmt::format("shader {} technique {:08X} hint {}", type, a_pass->passEnum, static_cast<std::uint32_t>(a_pass->accumulationHint));
			entry.sample = a_pass->geometry->name.c_str() ? a_pass->geometry->name.c_str() : "";
			entry.dclf = DclfClass(a_pass);
		}
		++(main ? (a_withheld ? entry.withheld : entry.kept) : (a_withheld ? entry.otherWithheld : entry.otherKept));
		if (a_withheld || !entry.dclf)
			return;
		const auto set = std::atomic_load(&frameSet);
		const std::uint8_t phases = set ? set->PhasesOf(a_pass->geometry) : std::uint8_t{ 0 };
		++(!set ? entry.noSet : !phases ? entry.notMember : !(phases & kSetMain) ? entry.notMain : entry.mainNotDrawn);
		const auto* tes = CS_ENGINE_READ(TES, CapturePoint, RE::TES::GetSingleton());
		const RE::NiAVObject* root = tes ? tes->lodLandRoot : nullptr;
		std::uint32_t depth = 0;
		for (const RE::NiAVObject* node = a_pass->geometry; root && node && depth < 64; node = node->parent, ++depth)
			if (node == root) {
				++entry.underLodRoot;
				if (mapKept.size() < 4096)
					mapKept.insert(a_pass->geometry);
				break;
			}
	}

	void PassCapture::SetMapCensus(bool a_on)
	{
		if (a_on) {
			std::scoped_lock lock(mapLock);
			mapClasses.clear();
			mapKept.clear();
		}
		mapCensus.store(a_on, std::memory_order_release);
	}

	std::size_t PassCapture::MapKeptMembersNow(std::size_t& a_kept, std::size_t& a_waiting) const
	{
		const auto set = std::atomic_load(&frameSet);
		std::scoped_lock lock(mapLock);
		a_kept = mapKept.size();
		a_waiting = 0;
		std::size_t members = 0;
		if (set)
			for (const auto* geometry : mapKept) {
				members += (set->PhasesOf(geometry) & kSetMain) ? 1u : 0u;
				a_waiting += set->pending.contains(geometry) ? 1u : 0u;
			}
		return members;
	}

	std::vector<PassCapture::MapClass> PassCapture::TakeMapCensus()
	{
		std::vector<MapClass> classes;
		{
			std::scoped_lock lock(mapLock);
			classes.reserve(mapClasses.size());
			for (auto& [key, entry] : mapClasses)
				classes.push_back(std::move(entry));
			mapClasses.clear();
		}
		const auto total = [](const MapClass& a_class) { return a_class.withheld + a_class.kept + a_class.otherWithheld + a_class.otherKept; };
		std::ranges::sort(classes, [&](const MapClass& a_left, const MapClass& a_right) { return total(a_left) > total(a_right); });
		return classes;
	}

	namespace
	{
		// An object undrawn this long is dropped from the admission count: it went away or never joins.
		constexpr std::uint32_t kAdmissionAbandonSteps = 900;
		constexpr std::size_t kAdmissionNotPending = 15;

		/** @brief The reasons an admission waited on, most frames first, such as "pipeline 120 frames, not pending 3". */
		std::string AdmissionWaits(const std::array<std::uint16_t, 16>& a_frames)
		{
			std::array<std::size_t, 16> order{};
			for (std::size_t i = 0; i < order.size(); ++i)
				order[i] = i;
			std::stable_sort(order.begin(), order.end(), [&](std::size_t a_left, std::size_t a_right) { return a_frames[a_left] > a_frames[a_right]; });
			std::string out;
			for (const std::size_t why : order) {
				if (!a_frames[why])
					break;
				const char* name = why < kSetWaitReasons ? kSetWaitReasonNames[why] :
				                   why == kPendingComponentWhy ? "the head's positions" :
				                   why == kAdmissionNotPending ? "not pending" : "?";
				out += fmt::format("{}{} {}", out.empty() ? "" : ", ", name, a_frames[why]);
			}
			return out;
		}
	}

	void PassCapture::PublishSet(std::shared_ptr<const SetSnapshot> a_set)
	{
		// The engine stops registering a member's passes once DCLF stands in for it, so an undrawn object is admitted when the
		// claims DCLF draws from first hold it.
		if (a_set && admissionAny.load(std::memory_order_acquire)) {
			std::uint8_t drawnPhases = kSetMain;
			const auto& views = Extensions::Views();
			for (std::uint32_t i = 0; i < views.mainRendererCount; ++i)
				drawnPhases |= views.views[static_cast<std::size_t>(views.mainRendererViews[i])].phase;
			std::scoped_lock lock(admissionLock);
			const std::uint32_t now = SceneClock::Step();
			for (auto it = admissionOpen.begin(); it != admissionOpen.end();) {
				if (a_set->PhasesOf(it->first) & drawnPhases) {
					const std::uint32_t steps = now > it->second.first ? now - it->second.first : 0u;
					(it->second.waiting ? admittedWaiting : admittedUntracked).push_back(steps);
					if (steps > 4) {
						const std::string waits = AdmissionWaits(it->second.frames);
						admittedSlow.emplace_back(steps, fmt::format("{}{}{}{}", it->second.waiting ? "waiting " : "untracked ", it->second.what,
															 waits.empty() ? "" : "; frames on: ", waits));
					}
					it = admissionOpen.erase(it);
				} else {
					// Not drawn yet: one more frame on what it waits for.
					const auto why = a_set->pendingWhy.find(it->first);
					const std::size_t reason = why != a_set->pendingWhy.end() ? (std::min<std::size_t>)(why->second, kAdmissionNotPending - 1) : kAdmissionNotPending;
					auto& frames = it->second.frames[reason];
					frames = static_cast<std::uint16_t>((std::min)(frames + 1, 0xFFFF));
					++it;
				}
			}
			if (admissionOpen.empty())
				admissionAny.store(false, std::memory_order_release);
		}
		std::atomic_store(&frameSet, std::move(a_set));
	}

	void PassCapture::NoteUndrawn(const RE::BSGeometry* a_geometry, bool a_waiting) const
	{
		if (!Diagnostics::Observe().stats)
			return;
		std::scoped_lock lock(admissionLock);
		if (admissionOpen.contains(a_geometry))
			return;
		admissionOpen.emplace(a_geometry, Admission{ SceneClock::Step(), a_waiting,
			fmt::format("'{}' under {}{}", a_geometry->name.c_str() ? a_geometry->name.c_str() : "", OwnerOf(a_geometry),
				a_geometry->GetGeometryRuntimeData().skinInstance ? ", skinned" : "") });
		admissionAny.store(true, std::memory_order_release);
	}

	void PassCapture::NoteDrawn(const RE::BSGeometry* a_geometry) const
	{
		if (!admissionAny.load(std::memory_order_acquire))
			return;
		std::scoped_lock lock(admissionLock);
		const auto it = admissionOpen.find(a_geometry);
		if (it == admissionOpen.end())
			return;
		const std::uint32_t now = SceneClock::Step();
		(it->second.waiting ? admittedWaiting : admittedUntracked).push_back(now > it->second.first ? now - it->second.first : 0u);
		admissionOpen.erase(it);
		if (admissionOpen.empty())
			admissionAny.store(false, std::memory_order_release);
	}

	PassCapture::AdmissionStats PassCapture::TakeAdmissionStats()
	{
		std::scoped_lock lock(admissionLock);
		const std::uint32_t now = SceneClock::Step();
		for (auto it = admissionOpen.begin(); it != admissionOpen.end();) {
			if (now - it->second.first >= kAdmissionAbandonSteps) {
				++admissionAbandoned;
				it = admissionOpen.erase(it);
			} else {
				++it;
			}
		}
		if (admissionOpen.empty())
			admissionAny.store(false, std::memory_order_release);
		AdmissionStats out;
		out.untracked = std::exchange(admittedUntracked, {});
		out.waiting = std::exchange(admittedWaiting, {});
		out.open = static_cast<std::uint32_t>(admissionOpen.size());
		out.abandoned = std::exchange(admissionAbandoned, 0u);
		std::sort(admittedSlow.begin(), admittedSlow.end(), [](const auto& a_left, const auto& a_right) { return a_left.first > a_right.first; });
		if (admittedSlow.size() > 8)
			admittedSlow.resize(8);
		out.slowest = std::exchange(admittedSlow, {});
		return out;
	}

	std::vector<std::string> PassCapture::TakeHoldNobodySamples()
	{
		std::scoped_lock lock(keptLock);
		holdNobodySeen.clear();
		return std::exchange(holdNobodySamples, {});
	}

	void PassCapture::ResetShadowKept()
	{
		std::scoped_lock lock(shadowKeptLock);
		shadowKept.clear();
		anyShadowKept.store(false, std::memory_order_release);
		shadowKeptGeneration.fetch_add(1, std::memory_order_acq_rel);
	}

	bool PassCapture::ShadowKept(const void* a_accumulator) const
	{
		if (!anyShadowKept.load(std::memory_order_acquire))
			return false;
		std::scoped_lock lock(shadowKeptLock);
		return std::find(shadowKept.begin(), shadowKept.end(), a_accumulator) != shadowKept.end();
	}

	std::vector<PassCapture::UncoveredAccumulator> PassCapture::TakeUncoveredAccumulators()
	{
		std::scoped_lock lock(keptLock);
		std::vector<UncoveredAccumulator> out;
		out.reserve(uncoveredAccumulators.size());
		for (const auto& [accumulator, record] : uncoveredAccumulators)
			out.push_back(record);
		uncoveredAccumulators.clear();
		return out;
	}

	void PassCapture::KeepForEngine(const RE::BSBatchRenderer* a_batch, const RE::BSRenderPass* a_pass) const
	{
		// A shadow view that kept a pass must be drawn by the engine, so its Render draws the pass and takes it out of the batch renderer.
		// That holds for a view covered only later in the frame too (a focus accumulator the engine made during its registration).
		if (t_shadowRegistration && t_registrationAccumulator) {
			thread_local const void* t_lastKept = nullptr;
			thread_local std::uint32_t t_lastKeptGeneration = ~0u;
			const auto generation = shadowKeptGeneration.load(std::memory_order_acquire);
			if (t_lastKept != t_registrationAccumulator || t_lastKeptGeneration != generation) {
				std::scoped_lock lock(shadowKeptLock);
				if (std::find(shadowKept.begin(), shadowKept.end(), t_registrationAccumulator) == shadowKept.end())
					shadowKept.push_back(t_registrationAccumulator);
				anyShadowKept.store(true, std::memory_order_release);
				t_lastKept = t_registrationAccumulator;
				t_lastKeptGeneration = generation;
			}
		}
		// Counted outside loads, with a sample by geometry read while the engine registers it.
		if (a_pass && a_pass->geometry && !t_menuScenes && DclfClass(a_pass)) {
			dclfKept.fetch_add(1, std::memory_order_relaxed);
			if (LitPass(a_pass) && (IsMainRenderer(a_batch) || (!t_shadowRegistration && MainRendererNow(a_batch))) && EngineLitDrawsVoid()) {
				mainNobodyKept.fetch_add(1, std::memory_order_relaxed);
				NoteUndrawn(a_pass->geometry, false);
				const RE::BSGeometry* none = nullptr;
				mainNobodyFirst.compare_exchange_strong(none, a_pass->geometry, std::memory_order_relaxed);
			}
			std::scoped_lock lock(keptLock);
			// A registration into a shadow view not covered at the time: what it was then, since the log describes the light later.
			if (std::uint32_t mode = 0; t_shadowRegistration && t_registrationAccumulator && !ShadowModeOfBatch(a_batch, mode)) {
				const auto found = uncoveredAccumulators.find(t_registrationAccumulator);
				if (found != uncoveredAccumulators.end() || uncoveredAccumulators.size() < kKeptSamples) {
					const std::uint32_t now = SceneClock::Step();
					auto& record = found != uncoveredAccumulators.end() ? found->second : uncoveredAccumulators[t_registrationAccumulator];
					if (!record.passes) {
						record.accumulator = t_registrationAccumulator;
						record.renderMode = t_registrationMode;
						record.firstFrame = now;
					}
					record.lastFrame = now;
					++record.passes;
				}
			}
			auto it = keptSamples.find(a_pass->geometry);
			if (it == keptSamples.end() && keptSamples.size() < kKeptSamples) {
				KeptSample sample;
				const auto* geometry = a_pass->geometry;
				sample.name = geometry->name.c_str() ? geometry->name.c_str() : "";
				sample.owner = OwnerOf(geometry);
				std::uint32_t mode = 0;
				sample.renderMode = t_registrationMode;
				sample.where = ShadowModeOfBatch(a_batch, mode)                         ? fmt::format("a covered shadow view (mode {})", mode) :
				               t_shadowRegistration                                       ? std::string("a shadow view DCLF did not cover when it registered") :
				               IsMainRenderer(a_batch) || MainRendererNow(a_batch)        ? std::string("the main views") :
				                                                                            std::string("another view");
				if (sample.where == "another view") {
					const auto& views = Extensions::Views();
					for (std::uint32_t i = 0; i < views.ownRendererCount; ++i) {
						const auto v = static_cast<std::size_t>(views.ownRendererViews[i]);
						const auto renderers = std::atomic_load(&viewRenderers[v].renderers);
						if (renderers && renderers->contains(a_batch)) {
							sample.where = fmt::format("the {} view's renderers ({}withholding, {}covered)", views.views[v].name,
								viewRenderers[v].withholdActive.load(std::memory_order_acquire) ? "" : "not ",
								ViewCovered(views.ownRendererViews[i]) ? "" : "not ");
							break;
						}
					}
					if (sample.where == "another view")
						sample.where = "a renderer of no view DCLF knows (not the main, shadow or own-renderer views)";
				}
				const auto* shader = a_pass->shader;
				sample.shader = fmt::format("{} technique {:08X} hint {}", shader ? static_cast<std::uint32_t>(shader->shaderType.get()) : 99u, a_pass->passEnum,
					static_cast<std::uint32_t>(a_pass->accumulationHint));
				if (const auto set = std::atomic_load(&frameSet)) {
					sample.phases = set->PhasesOf(geometry);
					const auto p = set->pending.find(geometry);
					sample.pending = p != set->pending.end() ? p->second : std::uint8_t{ 0 };
				}
				sample.hidden = HiddenChain(geometry);
				sample.skinned = geometry->GetGeometryRuntimeData().skinInstance.get() != nullptr;
				it = keptSamples.emplace(geometry, std::move(sample)).first;
			}
			if (it != keptSamples.end())
				++it->second.passes;
		}
		// Nothing is vouched for here. Members, waiting objects and everything during a load's hold are withheld elsewhere.
	}

	namespace
	{
		bool ViewWaits(const RE::NiPointer<RE::NiSourceTexture>& a_texture)
		{
			const auto* renderer = a_texture ? a_texture->rendererTexture : nullptr;
			const auto* view = renderer ? renderer->resourceView : nullptr;
			if (TextureStreaming::BaseReady(view))
				return false;
			TextureStreaming::RequestBase(view);
			return true;
		}

		/**
		 * @brief Texture streaming. A lit object's passes stay off the engine's lists until its diffuse or normal map has a base window,
		 * depth and shadow passes included, or its depth would show an empty G-buffer.
		 */
		bool WaitsForBaseMips(const RE::BSRenderPass* a_pass)
		{
			if (!TextureStreaming::Enabled() || TextureStreaming::FullMode() || !a_pass->shaderProperty || !netimmerse_cast<const RE::BSLightingShaderProperty*>(a_pass->shaderProperty))
				return false;
			const auto* material = static_cast<const RE::BSLightingShaderMaterialBase*>(a_pass->shaderProperty->material);
			if (!material)
				return false;
			const bool diffuse = ViewWaits(material->diffuseTexture), normal = ViewWaits(material->normalTexture);
			return diffuse || normal;
		}
	}

	struct PassCapture::Hook
	{
		static void thunk(RE::BSBatchRenderer* a_this, RE::BSRenderPass* a_pass, std::uint32_t a_techniqueID)
		{
			auto& capture = PassCapture::Get();
			// Withholding is the whole of ownership. The pass is built as the engine would, but the batch renderer never receives it.
			bool withheld = capture.WithholdMain(a_this, a_pass) || capture.WithholdOwn(a_this, a_pass) || capture.Withhold(a_this, a_pass);
			if (!withheld && WaitsForBaseMips(a_pass)) {
				capture.baseMipsWithheld.fetch_add(1, std::memory_order_relaxed);
				withheld = true;
			}
			capture.Record(a_this, a_pass, a_techniqueID, withheld);
			capture.NoteMapPass(a_this, a_pass, withheld);
			if (withheld)
				return;
			capture.KeepForEngine(a_this, a_pass);
			func(a_this, a_pass, a_techniqueID);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	/**
	 * @brief The shadow registration's direct insertion of a volumetric-only caster (hint 8) into batch group 15 (FUN_1414b2a60 +0xFF).
	 * Withheld when the renderer is a shadow view's and the geometry has that view's phase in the frame's set.
	 */
	bool PassCapture::WithholdAtGroup(const RE::BSBatchRenderer* a_batch, const RE::BSRenderPass* a_pass, std::atomic<std::uint32_t>& a_counter)
	{
		if (!a_pass || !a_pass->geometry)
			return false;
		std::uint32_t mode = 0;
		if ((t_shadowRegistration || ShadowModeOfBatch(a_batch, mode)) && HeldByLoad(a_pass))
			return true;
		std::uint8_t phase = 0;
		const auto set = CastersForBatch(a_batch, &phase);
		const bool member = set && HeldPhase(*set, a_pass->geometry, phase);
		if (member)
			a_counter.fetch_add(1, std::memory_order_relaxed);
		return member;
	}

	struct PassCapture::VolumetricGroupHook
	{
		static void thunk(RE::BSBatchRenderer* a_batch, RE::BSRenderPass* a_pass, std::uint32_t a_group, std::uint32_t a_arg)
		{
			auto& capture = PassCapture::Get();
			const bool withheld = capture.WithholdMain(a_batch, a_pass) ||
			                      capture.WithholdAtGroup(a_batch, a_pass, capture.volumetricWithheld);
			if (withheld)
				return;
			capture.KeepForEngine(a_batch, a_pass);
			func(a_batch, a_pass, a_group, a_arg);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	/**
	 * @brief The same function's other direct insertions: hint 11 into group 9, hint 7 into group 1, and hint 3 into group 4.
	 * None reaches RegisterPass, so members with these hints are withheld here.
	 */
	template <std::uint32_t Hint>
	struct PassCapture::DirectGroupHook
	{
		static void thunk(RE::BSBatchRenderer* a_batch, RE::BSRenderPass* a_pass, std::uint32_t a_group, std::uint32_t a_arg)
		{
			auto& capture = PassCapture::Get();
			const bool withheld = capture.WithholdMain(a_batch, a_pass) ||
			                      capture.WithholdAtGroup(a_batch, a_pass, capture.directWithheld);
			if (withheld)
				return;
			capture.KeepForEngine(a_batch, a_pass);
			func(a_batch, a_pass, a_group, a_arg);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	/**
	 * @brief The main modes' registration (FUN_1414b2330) inserting straight into a geometry group by hint. None reaches RegisterPass,
	 * so members with these hints are withheld here. The Z-prepass registers through FUN_1414b2a60 instead.
	 */
	template <std::uint32_t Group>
	struct PassCapture::MainGroupHook
	{
		static void thunk(RE::BSBatchRenderer* a_batch, RE::BSRenderPass* a_pass, std::uint32_t a_group, std::uint32_t a_arg)
		{
			auto& capture = PassCapture::Get();
			if (capture.WithholdMain(a_batch, a_pass)) {
				capture.NoteMapPass(a_batch, a_pass, true);
				if constexpr (Group == 5)
					Diagnostics::Notify(Diagnostics::MemberGroup5PassWithheld{ a_pass });
				return;
			}
			if (capture.WithholdOwn(a_batch, a_pass)) {
				capture.NoteMapPass(a_batch, a_pass, true);
				return;
			}
			capture.NoteMapPass(a_batch, a_pass, false);
			capture.KeepForEngine(a_batch, a_pass);
			func(a_batch, a_pass, a_group, a_arg);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	/** @brief The same registration's hint 1, into a pass list (FUN_1414f50b0). */
	struct PassCapture::MainListHook
	{
		static void thunk(RE::BSBatchRenderer* a_batch, RE::BSRenderPass* a_pass, void* a_list)
		{
			auto& capture = PassCapture::Get();
			if (capture.WithholdMain(a_batch, a_pass)) {
				capture.NoteMapPass(a_batch, a_pass, true);
				Diagnostics::Notify(Diagnostics::MemberListPassWithheld{ a_pass });
				return;
			}
			if (capture.WithholdOwn(a_batch, a_pass)) {
				capture.NoteMapPass(a_batch, a_pass, true);
				return;
			}
			capture.NoteMapPass(a_batch, a_pass, false);
			capture.KeepForEngine(a_batch, a_pass);
			func(a_batch, a_pass, a_list);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	/**
	 * @brief The occlusion maps' registration (FUN_1414b2c20, render mode 0x1C) inserting into group 14. A member of the map's
	 * occluder phase is withheld, since DCLF draws it into the map.
	 */
	struct PassCapture::OcclusionGroupHook
	{
		static void thunk(RE::BSBatchRenderer* a_batch, RE::BSRenderPass* a_pass, std::uint32_t a_group, std::uint32_t a_arg)
		{
			auto& capture = PassCapture::Get();
			const std::uint8_t phase = capture.occlusionPhase.load(std::memory_order_acquire);
			const bool live = a_pass && a_pass->geometry;
			if (live && capture.HeldByLoad(a_pass))
				return;
			if (phase && live && !!Policy::WithholdFromEngine())
				if (const auto set = std::atomic_load(&capture.frameSet); set && (set->drawn & phase) && capture.HeldPhase(*set, a_pass->geometry, phase)) {
					capture.occlusionWithheld.fetch_add(1, std::memory_order_relaxed);
					return;
				}
			// The engine draws every other occluder, and all of them when the map is not DCLF's.
			capture.KeepForEngine(a_batch, a_pass);
			func(a_batch, a_pass, a_group, a_arg);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	namespace
	{
		// The main modes' registration's insertions, by call site. SE FUN_1412ca300 is the same code.
		constexpr Engine::Offset kInsertGroup{ { 107668 }, { 100872 } }, kInsertList{ { 107669 }, { 100873 } };
		constexpr std::array<std::pair<Engine::Offset, Engine::Offset>, 16> kMainGroupSites{ {
			{ Engine::Offset{ { 106570, 0x172 }, { 99926, 0x172 } }, kInsertGroup }, { Engine::Offset{ { 106570, 0x18d }, { 99926, 0x18d } }, kInsertGroup },
			{ Engine::Offset{ { 106570, 0x1a8 }, { 99926, 0x1a8 } }, kInsertGroup }, { Engine::Offset{ { 106570, 0x1c3 }, { 99926, 0x1c3 } }, kInsertGroup },
			{ Engine::Offset{ { 106570, 0x1dd }, { 99926, 0x1dd } }, kInsertGroup }, { Engine::Offset{ { 106570, 0x1f8 }, { 99926, 0x1f8 } }, kInsertGroup },
			{ Engine::Offset{ { 106570, 0x213 }, { 99926, 0x213 } }, kInsertGroup }, { Engine::Offset{ { 106570, 0x22e }, { 99926, 0x22e } }, kInsertGroup },
			{ Engine::Offset{ { 106570, 0x249 }, { 99926, 0x249 } }, kInsertGroup }, { Engine::Offset{ { 106570, 0x261 }, { 99926, 0x261 } }, kInsertGroup },
			{ Engine::Offset{ { 106570, 0x279 }, { 99926, 0x279 } }, kInsertGroup }, { Engine::Offset{ { 106570, 0x291 }, { 99926, 0x291 } }, kInsertGroup },
			{ Engine::Offset{ { 106570, 0x2ab }, { 99926, 0x2ab } }, kInsertGroup }, { Engine::Offset{ { 106570, 0x337 }, { 99926, 0x337 } }, kInsertGroup },
			{ Engine::Offset{ { 106570, 0x148 }, { 99926, 0x148 } }, kInsertList }, { Engine::Offset{ { 106578, 0x51 }, { 99934, 0x44 } }, kInsertGroup },
		} };

		template <class Hook>
		void InstallMainGroup(std::size_t a_site)
		{
			stl::write_thunk_call<Hook>(REL::Offset(kMainGroupSites[a_site].first).address());
		}

		// FUN_1414b2a60's group insertions. SE FUN_1412ca9c0 is the same code.
		constexpr Engine::Offset kVolumetricGroupCall{ { 106576, 0xff }, { 99932, 0xff } };
		constexpr Engine::Offset kDirectGroupCalls[3] = { { { 106576, 0xc9 }, { 99932, 0xc9 } }, { { 106576, 0xdb }, { 99932, 0xdb } }, { { 106576, 0xed }, { 99932, 0xed } } };
	}

	void PassCapture::Preflight()
	{
		// A withheld pass skips what the call or slot holds, and another plugin's hook there with it (logged once per site).
		constexpr std::string_view kWithheld = "for passes DCLF withholds";
		HookSites::RequireSkippingSlot("BSBatchRenderer::RegisterPass", REL::Relocation<std::uintptr_t>{ RE::VTABLE_BSBatchRenderer[0] }.address(), 0x2, kWithheld);
		const auto group = REL::Offset(kInsertGroup).address();
		HookSites::RequireSkippingCall("the shadow registration's volumetric group insertion", REL::Offset(kVolumetricGroupCall).address(), kWithheld, group);
		for (const auto& site : kDirectGroupCalls)
			HookSites::RequireSkippingCall("the shadow registration's direct group insertions", REL::Offset(site).address(), kWithheld, group);
		for (const auto& [site, callee] : kMainGroupSites)
			HookSites::RequireSkippingCall("the main registration's group insertions", REL::Offset(site).address(), kWithheld, REL::Offset(callee).address());
	}

	void PassCapture::Install()
	{
		if (installed)
			return;
		stl::write_vfunc<0x2, Hook>(RE::VTABLE_BSBatchRenderer[0]);
		stl::write_thunk_call<VolumetricGroupHook>(REL::Offset(kVolumetricGroupCall).address());
		stl::write_thunk_call<DirectGroupHook<11>>(REL::Offset(kDirectGroupCalls[0]).address());
		stl::write_thunk_call<DirectGroupHook<7>>(REL::Offset(kDirectGroupCalls[1]).address());
		stl::write_thunk_call<DirectGroupHook<3>>(REL::Offset(kDirectGroupCalls[2]).address());
		InstallMainGroup<MainGroupHook<3>>(0);
		InstallMainGroup<MainGroupHook<4>>(1);
		InstallMainGroup<MainGroupHook<5>>(2);
		InstallMainGroup<MainGroupHook<6>>(3);
		InstallMainGroup<MainGroupHook<0>>(4);
		InstallMainGroup<MainGroupHook<1>>(5);
		InstallMainGroup<MainGroupHook<7>>(6);
		InstallMainGroup<MainGroupHook<9>>(7);
		InstallMainGroup<MainGroupHook<10>>(8);
		InstallMainGroup<MainGroupHook<11>>(9);
		InstallMainGroup<MainGroupHook<8>>(10);
		InstallMainGroup<MainGroupHook<12>>(11);
		InstallMainGroup<MainGroupHook<13>>(12);
		InstallMainGroup<MainGroupHook<2>>(13);
		InstallMainGroup<MainListHook>(14);
		InstallMainGroup<OcclusionGroupHook>(15);
		// The shadow registration's scope, which a load's hold withholds by.
		stl::detour_thunk<ShadowRegistration>(REL::RelocationID(99932, 106576));
		if (!ShadowRegistration::func.address())
			logger::warn("[DCLF] pass capture: the shadow registration's detour did not attach; a load's hold withholds only the shadow views DCLF published");
		installed = true;
		logger::info("[DCLF] pass capture installed on BSBatchRenderer::RegisterPass");
	}
}
