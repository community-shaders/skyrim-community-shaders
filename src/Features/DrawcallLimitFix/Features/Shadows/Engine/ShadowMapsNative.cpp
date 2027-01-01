// The shadow lights' maps. DCLF draws every view, so no light's Render runs, but the masks and features read what it leaves: the
// descriptors' targets and slices, the light transforms and the released scene accumulate array.
// Ports of BSShadowDirectionalLight::Render (AE 108489, SE 101495), BSShadowFrustumLight::Render (AE 108616, SE 101613),
// BSShadowParabolicLight::Render (AE 108627, SE 101624) and BSShadowLight::RenderShadowmap (AE 107604, SE 100820).

#include "Features/DrawcallLimitFix/Features/Shadows/Engine/Engine.h"
#include "Features/DrawcallLimitFix/Features/Shadows/Engine/ShadowEngineAddresses.h"
#include "Features/DrawcallLimitFix/Features/Shadows/Native/LightSet.h"
#include "Snapshot/EngineReads.h"

#include "EnginePorts/Skeleton/Skeleton.h"
#include "RenderGraph/Frame/TapErrors.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/Handoff/ShadowView.h"
#include "SceneRenderer/Render/IndirectDraws.h"
#include "SceneRenderer/Render/Shadow/ShadowFrame.h"
#include "SceneRenderer/Scene/FrameView/FrameView.h"
#include "Snapshot/ShadowCameras.h"
#include "Utils/Zones.h"

#include <array>
#include <bit>
#include <cstring>
#include <string>
#include <vector>

namespace DCLF::Features::Shadows::Engine
{
	namespace
	{
		using Descriptor = RE::BSShadowLight::ShadowmapDescriptor;
		using DepthTarget = RE::RENDER_TARGETS_DEPTHSTENCIL;

		using Kind = Native::LightKind;

		struct Draw
		{
			Descriptor* descriptor = nullptr;
			bool copy = false;                // the sun's volumetric lighting copy (flags 0x100), which does not advance the light index
			bool counts = false;              // advances the light index RenderShadowMaps walks with
			std::array<float, 2> parabola{};  // a paraboloid's radius and side, as its Render sets the globals
		};

		using SceneRenderer::Engine::Global;

		std::uint32_t FocusCount() { return Global<std::uint32_t>(SceneRenderer::Engine::Address::kFocusTargetCount); }

		/** @brief The light's RenderShadowmap calls, in its Render's order. */
		void ListDraws(RE::BSShadowLight& a_light, Kind a_kind, std::vector<Draw>& a_draws)
		{
			auto& data = a_light.GetRuntimeData();
			auto* descriptors = data.shadowmapDescriptors.data();
			const std::uint32_t count = a_light.shadowMapCount;
			const float radius = a_light.light ? a_light.light->GetLightRuntimeData().radius.x : 0.0f;
			switch (a_kind) {
			case Kind::Directional:
				if (Global<std::uint32_t>(Address::kVolumetricCopy) == 2)
					for (std::uint32_t d = 0; d < count; ++d)
						a_draws.push_back({ .descriptor = descriptors + d, .copy = true });
				for (std::uint32_t d = 0; d < count; ++d)
					a_draws.push_back({ .descriptor = descriptors + d, .counts = true });
				if (data.drawFocusShadows)
					for (std::uint32_t i = 0; i < FocusCount() && i < std::size(data.focusShadowmapDescriptors); ++i)
						a_draws.push_back({ .descriptor = data.focusShadowmapDescriptors + i });
				break;
			case Kind::Frustum:
				a_draws.push_back({ .descriptor = descriptors, .counts = true });
				if (data.drawFocusShadows)
					for (std::uint32_t i = 0; i < FocusCount() && i < std::size(data.focusShadowmapDescriptors); ++i)
						if (data.focusShadowmapDescriptors[i].shaderAccumulator)
							a_draws.push_back({ .descriptor = data.focusShadowmapDescriptors + i });
				break;
			case Kind::Parabolic:
				for (std::uint32_t d = 0; d < count; ++d)
					a_draws.push_back({ .descriptor = descriptors + d, .counts = true, .parabola = { radius, d == 1 ? -1.0f : 1.0f } });
				break;
			}
		}

		/** @brief What a draw lacks, or null. */
		const char* MissingOf(const std::vector<Draw>& a_draws)
		{
			for (const auto& draw : a_draws) {
				if (!draw.descriptor->shaderAccumulator)
					return "a descriptor has no accumulator";
				if (!draw.descriptor->camera)
					return "a descriptor has no camera";
			}
			return nullptr;
		}

		/** @brief The descriptor's light transform, once its target is set. */
		std::array<float, 16> TransformOf(RE::BSShadowLight& a_light, const Descriptor& a_descriptor)
		{
			std::uint32_t width = 0, height = 0;
			const auto target = static_cast<std::uint32_t>(a_descriptor.renderTarget);
			if (auto* texture = target < DepthTarget::kTOTAL ? REX::W32::AsReal(CS_ENGINE_READ(Renderer, globals::game::renderer)->GetDepthStencilData().depthStencils[target].texture) : nullptr) {
				D3D11_TEXTURE2D_DESC desc{};
				texture->GetDesc(&desc);
				width = desc.Width;
				height = desc.Height;
			}
			std::array<std::int32_t, 4> port;
			static_assert(sizeof(a_descriptor.port) == sizeof(port));
			std::memcpy(port.data(), &a_descriptor.port, sizeof(port));
			return DCLF::ShadowCameras::LightTransform(*a_descriptor.camera, port, a_light.GetIsParabolicLight(), width, height);
		}

		/** @brief RenderShadowmap's bookkeeping for one draw. With a_record the slice's clear is recorded for the render side instead of made. */
		void Shadowmap(RE::BSShadowLight& a_light, Descriptor& descriptor, SceneRenderer::ShadowView* a_record)
		{
			if (static_cast<std::int32_t>(descriptor.renderTarget) == -1) {
				descriptor.renderTarget = static_cast<RE::RENDER_TARGET_DEPTHSTENCIL>(DepthTarget::kSHADOWMAPS);
				auto& freeMask = Global<std::uint32_t>(Address::kShadowFreeMask);
				std::uint32_t slice = 0;
				if (freeMask) {
					slice = static_cast<std::uint32_t>(std::countr_zero(freeMask));
					freeMask &= ~(1u << slice);
				}
				descriptor.shadowmapIndex = slice;
			}
			if (a_record) {
				a_record->target = static_cast<std::int32_t>(descriptor.renderTarget);
				a_record->slice = descriptor.shadowmapIndex;
				a_record->clear = descriptor.clearRenderTarget;
			} else if (descriptor.clearRenderTarget) {
				RenderGraph::Engine::Skeleton::ClearDepth(static_cast<RE::RENDER_TARGET_DEPTHSTENCIL>(descriptor.renderTarget), D3D11_CLEAR_DEPTH, descriptor.shadowmapIndex);
			}
			const auto transform = TransformOf(a_light, descriptor);
			std::memcpy(&descriptor.lightTransform, transform.data(), sizeof(transform));
		}

		/** @brief The light's Render without drawing and without the camera, accumulator and render mode its last draw leaves, since every later engine draw sets its own. */
		void Render(RE::BSShadowLight& a_light, Kind a_kind, const std::vector<Draw>& a_draws, std::uint32_t& a_index, std::vector<SceneRenderer::ShadowView>* a_record)
		{
			auto& data = a_light.GetRuntimeData();
			auto* descriptors = data.shadowmapDescriptors.data();
			if (!a_draws.empty())
				data.sceneAccumArray.clear();
			const std::uint32_t focusBase = Global<std::uint32_t>(Address::kFocusTargetBase);
			for (const auto& draw : a_draws) {
				auto& descriptor = *draw.descriptor;
				const bool focus = &descriptor >= data.focusShadowmapDescriptors && &descriptor < data.focusShadowmapDescriptors + std::size(data.focusShadowmapDescriptors);
				const auto slot = focus ? static_cast<std::uint32_t>(&descriptor - data.focusShadowmapDescriptors) : static_cast<std::uint32_t>(&descriptor - descriptors);
				if (focus) {
					descriptor.renderTarget = static_cast<RE::RENDER_TARGET_DEPTHSTENCIL>(DepthTarget::kSHADOWMAPS);
					descriptor.clearRenderTarget = true;
					if (a_kind == Kind::Frustum)
						descriptor.isEnabled = true;
					descriptor.shadowmapIndex = focusBase + slot;
				} else if (a_kind == Kind::Directional) {
					descriptor.renderTarget = static_cast<RE::RENDER_TARGET_DEPTHSTENCIL>(draw.copy ? DepthTarget::kVOLUMETRIC_LIGHTING_SHADOWMAPS_ESRAM : DepthTarget::kSHADOWMAPS_ESRAM);
					descriptor.shadowmapIndex = slot;
				} else if (a_kind == Kind::Parabolic) {
					// The second hemisphere takes the first's target. The globals are SetupTechnique's ParabolaParam.
					if (slot == 1)
						descriptor.renderTarget = descriptors[0].renderTarget;
					Global<float>(SceneRenderer::Engine::Address::kParabolaSide) = draw.parabola[1];
				}
				SceneRenderer::ShadowView* record = nullptr;
				if (a_record) {
					record = &a_record->emplace_back();
					record->kind = a_kind;
					record->descriptor = slot;
					record->focus = focus;
					record->mode = static_cast<std::uint32_t>(descriptor.shaderAccumulator->GetRuntimeData().renderMode);
					record->parabola = draw.parabola;
				}
				if (draw.counts)
					++a_index;
				Shadowmap(a_light, descriptor, record);
				// Only a clearing descriptor binds its slice, so the second hemisphere draws into the first's.
				if (record && a_kind == Kind::Parabolic && slot == 1 && !record->clear)
					record->slice = a_record->front().slice;
			}
			// A spot light's focus descriptors without an accumulator still get target 4.
			if (a_kind == Kind::Frustum && data.drawFocusShadows)
				for (std::uint32_t i = 0; i < FocusCount() && i < std::size(data.focusShadowmapDescriptors); ++i)
					data.focusShadowmapDescriptors[i].renderTarget = static_cast<RE::RENDER_TARGET_DEPTHSTENCIL>(DepthTarget::kSHADOWMAPS);
		}
	}

	Native::ShadowLight PrepareLightMaps(RE::BSShadowLight& a_light, std::uint32_t& a_index)
	{
		const auto kind = Native::LightKindOf(a_light);
		thread_local std::vector<Draw> draws;
		draws.clear();
		ListDraws(a_light, kind, draws);
		const char* missing = MissingOf(draws);
		std::vector<SceneRenderer::ShadowView> views;
		if (missing) {
			// The light array's walk still moves past the light.
			for (const auto& draw : draws)
				a_index += draw.counts ? 1u : 0u;
		} else {
			Render(a_light, kind, draws, a_index, &views);
		}
		// Read after the bookkeeping, which writes the descriptors.
		auto light = Native::ReadLight(a_light);
		light.missing = missing;
		light.views = std::move(views);
		return light;
	}

	bool DrawsCasters(const SceneRenderer::ShadowView& a_view)
	{
		return a_view.target != static_cast<std::int32_t>(DepthTarget::kVOLUMETRIC_LIGHTING_SHADOWMAPS_ESRAM);
	}

	bool DrawLightMaps(const Native::ShadowLight& a_light)
	{
		DCLF_ZONE("CS.DCLF.ShadowMaps.Native");
		const auto undrawn = [&](std::string_view a_why) {
			::RenderGraph::Frame::Driver::NoteTapError(::RenderGraph::Frame::Driver::TapError::DrawInputs, ::RenderGraph::Frame::SegmentId::Count,
				fmt::format("DCLF: frame {}: the {} light at ({:.0f} {:.0f} {:.0f}), radius {:.0f}, has no shadow: {}", SceneRenderer::Scene::FrameView::Get().SceneStep(),
					SceneRenderer::ShadowView::KindName(a_light.kind), a_light.position[0], a_light.position[1], a_light.position[2], a_light.radius, a_why));
			return false;
		};
		if (a_light.missing)
			return undrawn(a_light.missing);
		if (a_light.views.empty())
			return false;
		// What keeps DCLF from drawing the views was logged where that was decided.
		bool drawn = SceneRenderer::IndirectDraws::Get().DrawsShadowViews();
		if (drawn)
			for (const auto& view : a_light.views) {
				if (!DrawsCasters(view))
					continue;
				if (const auto why = SceneRenderer::IndirectDraws::Get().CaptureShadowView(view); !why.empty())
					drawn = undrawn(fmt::format("{}map {} (mode {:#x}): {}", view.focus ? "focus " : "", view.descriptor, view.mode, why));
			}
		for (const auto& view : a_light.views)
			if (view.clear && view.target >= 0)
				RenderGraph::Engine::Skeleton::ClearDepth(static_cast<RE::RENDER_TARGET_DEPTHSTENCIL>(view.target), D3D11_CLEAR_DEPTH, view.slice);
		return drawn;
	}

	void RenderMenuLight(RE::BSShadowLight& a_light, std::uint32_t& a_index)
	{
		const auto kind = a_light.GetIsParabolicLight() ? Kind::Parabolic : Kind::Frustum;
		thread_local std::vector<Draw> draws;
		draws.clear();
		ListDraws(a_light, kind, draws);
		Render(a_light, kind, draws, a_index, nullptr);
	}
}
