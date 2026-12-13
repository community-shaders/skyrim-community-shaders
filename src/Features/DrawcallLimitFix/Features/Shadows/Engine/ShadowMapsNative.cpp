// The shadow lights' maps. DCLF draws every view, so no light's Render runs, but the masks and features read what it leaves: the
// descriptors' targets and slices, the light transforms and the released scene accumulate array. PrepareLightMaps does that
// bookkeeping and lists the light's views, then DrawLightMaps captures them for the shadow epoch, clears the slices and leaves the
// globals SubmitAccumulator leaves set. Guest does both on the render thread inside Main::RenderShadowMaps. Native does the first on
// the game side right after the caster selection, into the light set (Native/LightSet.h), and the second on its render side.
// Ports of BSShadowDirectionalLight::Render (AE 0x141511d60, SE 0x141324c30), BSShadowFrustumLight::Render (AE 0x14151aac0,
// SE 0x14132d040), BSShadowParabolicLight::Render (AE 0x14151bd10, SE 0x14132e4e0) and BSShadowLight::RenderShadowmap (AE 0x1414f0cf0,
// SE 0x141305610).

#include "Features/DrawcallLimitFix/Features/Shadows/Engine/Engine.h"
#include "Features/DrawcallLimitFix/Features/Shadows/Engine/ShadowEngineAddresses.h"
#include "Features/DrawcallLimitFix/Features/Shadows/Native/LightSet.h"
#include "Snapshot/EngineReads.h"

#include "Features/DrawcallLimitFix/Core/Engine/EngineAccess.h"
#include "Features/DrawcallLimitFix/Core/Handoff/ShadowViews.h"
#include "Features/DrawcallLimitFix/Core/Render/IndirectDraws.h"
#include "Features/DrawcallLimitFix/Core/Render/Shadow/ShadowCameras.h"
#include "Features/DrawcallLimitFix/Core/Render/Shadow/ShadowFrame.h"
#include "Features/DrawcallLimitFix/Core/Scene/FrameView/FrameView.h"
#include "Features/DrawcallLimitFix/Diagnostics/Zones.h"
#include "RenderGraph/Engine/Native/Native.h"
#include "RenderGraph/Engine/Skeleton/SkeletonSites.h"
#include "RenderGraph/Frame/FrameDriver.h"

#include <array>
#include <bit>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace DCLF::Features::Shadows::Engine
{
	namespace
	{
		using Descriptor = RE::BSShadowLight::ShadowmapDescriptor;
		using DepthTarget = RE::RENDER_TARGETS_DEPTHSTENCIL;

		// Render thread: inside Main::RenderShadowMaps, from DCLF's BeforeShadowMaps to its AfterShadowMaps.
		bool shadowMapsOpen = false;

		using Kind = Native::LightKind;
		constexpr std::array<const char*, 3> kKindNames{ "directional", "frustum", "parabolic" };

		/** @brief One RenderShadowmap call of a light's Render, in its order. */
		struct Draw
		{
			Descriptor* descriptor = nullptr;
			bool copy = false;    // the sun's volumetric lighting copy (flags 0x100), which does not advance the light index
			bool counts = false;  // advances the light index RenderShadowMaps walks the light array with
			std::uint32_t view = ~0u;
			std::uint32_t mode = 0;
			std::array<float, 2> parabola{};  // a paraboloid's radius and side, as its Render sets the globals
		};

		template <class T>
		T& Global(const DCLF::Engine::Offset& a_offset)
		{
			return DCLF::Engine::Global<T>(a_offset);
		}

		std::uint32_t FocusCount() { return Global<std::uint32_t>(DCLF::Engine::Address::kFocusTargetCount); }

		/** @brief The light's RenderShadowmap calls, in its Render's order, without its writes. */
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

		/** @brief Fills each draw's view and mode. Returns what a draw lacks for it, or null. */
		const char* FindViews(std::vector<Draw>& a_draws)
		{
			const auto& views = DCLF::ShadowViews::Get();
			for (auto& draw : a_draws) {
				auto* accumulator = draw.descriptor->shaderAccumulator.get();
				const auto* data = accumulator ? accumulator->GetRuntimeData() : nullptr;
				if (!data || !draw.descriptor->camera)
					return data ? "a descriptor has no camera" : "a descriptor has no accumulator";
				draw.view = views.ViewOfAccumulator(accumulator);
				draw.mode = static_cast<std::uint32_t>(data->renderMode);
			}
			return nullptr;
		}

		/** @brief Clears a slice as RenderShadowmap's ApplyState does: depth to 1, through the engine skeleton's clear pass. */
		void ClearSlice(std::uint32_t a_target, std::uint32_t a_slice)
		{
			auto* renderer = CS_ENGINE_READ(Renderer, Other, globals::game::renderer);
			auto* view = a_slice < 8 ? renderer->GetDepthStencilData().depthStencils[a_target].views[a_slice] : nullptr;
			auto* context = reinterpret_cast<ID3D11DeviceContext*>(renderer->GetRuntimeData().context);
			if (!view || !context)
				return;
			if (!RenderGraph::Engine::Skeleton::Sites::TakeDepthClear(context, view, D3D11_CLEAR_DEPTH, 1.0f, 0))
				context->ClearDepthStencilView(view, D3D11_CLEAR_DEPTH, 1.0f, 0);
		}

		/** @brief The descriptor's target size and port, as RenderShadowmap reads them once its target is set. */
		void TargetOf(const Descriptor& a_descriptor, std::uint32_t& a_width, std::uint32_t& a_height, std::array<std::int32_t, 4>& a_port)
		{
			a_width = a_height = 0;
			const auto target = static_cast<std::uint32_t>(a_descriptor.renderTarget);
			if (auto* texture = target < DepthTarget::kTOTAL ? CS_ENGINE_READ(Renderer, RecordTime, globals::game::renderer)->GetDepthStencilData().depthStencils[target].texture : nullptr) {
				D3D11_TEXTURE2D_DESC desc{};
				texture->GetDesc(&desc);
				a_width = desc.Width;
				a_height = desc.Height;
			}
			static_assert(sizeof(a_descriptor.port) == sizeof(a_port));
			std::memcpy(a_port.data(), &a_descriptor.port, sizeof(a_port));
		}

		/** @brief The descriptor's light transform, as RenderShadowmap writes it once its target is set. */
		std::array<float, 16> TransformOf(RE::BSShadowLight& a_light, const Descriptor& a_descriptor)
		{
			std::uint32_t width, height;
			std::array<std::int32_t, 4> port;
			TargetOf(a_descriptor, width, height, port);
			return DCLF::ShadowCameras::LightTransform(*a_descriptor.camera, port, a_light.GetIsParabolicLight(), width, height);
		}

		/**
		 * @brief The state the light's last draw leaves: RenderShadowmap's tail's SetCameraData from the camera's axes and grown frustum,
		 * SubmitAccumulator's accumulator and the render mode.
		 */
		Native::LeftState LeftOf(RE::BSShadowLight& a_light, const Draw& a_last)
		{
			const auto& descriptor = *a_last.descriptor;
			std::uint32_t width, height;
			std::array<std::int32_t, 4> port;
			TargetOf(descriptor, width, height, port);
			const auto& camera = *descriptor.camera;
			bool toTexture = false;
			Native::LeftState left;
			left.frustum = DCLF::ShadowCameras::ShadowmapFrustum(camera, port, a_light.GetIsParabolicLight(), width, height, toTexture);
			const auto& r = camera.world.rotate.entry;
			left.eye = camera.world.translate;
			left.dir = { r[0][0], r[1][0], r[2][0] };
			left.up = { r[0][1], r[1][1], r[2][1] };
			left.right = { r[0][2], r[1][2], r[2][2] };
			left.accumulator = descriptor.shaderAccumulator.get();
			left.mode = a_last.mode;
			// Guest's volumetric lighting render reads the current camera next. Native reads its cameras from the snapshot.
			if (!::RenderGraph::Engine::Native::Active())
				left.camera = descriptor.camera.get();
			return left;
		}

		/**
		 * @brief Leaves a_left as the light's last draw does. The world's EarlyPrepass work reads the camera state before Main::RenderPlayerView
		 * sets the main camera again (depth of field differs without it). A paraboloid's Render resets the radius.
		 */
		void ApplyLeft(const Native::LeftState& a_left, bool a_parabolic)
		{
			const float viewport[4] = { 0.0f, 1.0f, 1.0f, 0.0f };
			using SetCameraVectors = void (*)(void*, const RE::NiPoint3*, const float*, const float*, const float*, const RE::NiFrustum*, const float*);
			const auto base = REL::Module::get().base();
			reinterpret_cast<SetCameraVectors>(base + Address::kSetCameraVectors)(reinterpret_cast<void*>(base + Address::kGraphicsState), &a_left.eye, a_left.dir.data(),
				a_left.up.data(), a_left.right.data(), &a_left.frustum, viewport);
			Global<const RE::BSShaderAccumulator*>(Address::kCurrentAccumulator) = a_left.accumulator;
			if (a_left.camera)
				Global<RE::NiCamera*>(Address::kCurrentCamera) = a_left.camera;
			RE::BSShaderManager::SetRenderMode(static_cast<RE::BSShaderManager::etRenderMode>(a_left.mode));
			if (a_parabolic)
				Global<float>(DCLF::Engine::Address::kParabolaRadius) = -1.0f;
		}

		/**
		 * @brief RenderShadowmap's bookkeeping for one draw, after its Render's writes to the descriptor. With a_record the slice's clear is
		 * recorded for the render side instead of made.
		 */
		void Shadowmap(RE::BSShadowLight& a_light, const Draw& a_draw, std::uint32_t& a_index, bool& a_released, Native::MapDraw* a_record)
		{
			// The scene accumulate array is dropped at the light's first draw. Later draws find it empty.
			if (!a_released) {
				a_light.GetRuntimeData().sceneAccumArray.clear();
				a_released = true;
			}
			if (a_draw.counts)
				++a_index;
			auto& descriptor = *a_draw.descriptor;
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
				ClearSlice(static_cast<std::uint32_t>(descriptor.renderTarget), descriptor.shadowmapIndex);
			}
			const auto transform = TransformOf(a_light, descriptor);
			std::memcpy(&descriptor.lightTransform, transform.data(), sizeof(transform));
		}

		/**
		 * @brief The light's Render in full, without drawing and without the state its last draw leaves. Its writes to the descriptors come
		 * first, as in each Render. With a_record each draw's view and slice clear go there instead of the clear being made.
		 */
		void Render(RE::BSShadowLight& a_light, Kind a_kind, const std::vector<Draw>& a_draws, std::uint32_t& a_index, std::vector<Native::MapDraw>* a_record)
		{
			auto& data = a_light.GetRuntimeData();
			auto* descriptors = data.shadowmapDescriptors.data();
			bool released = false;
			const std::uint32_t focusBase = Global<std::uint32_t>(Address::kFocusTargetBase);
			std::uint32_t local = 0;  // the copy and focus draws' own counter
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
					Global<float>(DCLF::Engine::Address::kParabolaSide) = draw.parabola[1];
				}
				Native::MapDraw* record = nullptr;
				if (a_record) {
					record = &a_record->emplace_back();
					record->view = draw.view;
					record->mode = draw.mode;
					record->parabola = draw.parabola;
				}
				Shadowmap(a_light, draw, draw.counts ? a_index : local, released, record);
			}
			// A spot light's focus descriptors without an accumulator still get target 4.
			if (a_kind == Kind::Frustum && data.drawFocusShadows)
				for (std::uint32_t i = 0; i < FocusCount() && i < std::size(data.focusShadowmapDescriptors); ++i)
					data.focusShadowmapDescriptors[i].renderTarget = static_cast<RE::RENDER_TARGET_DEPTHSTENCIL>(DepthTarget::kSHADOWMAPS);
		}

		/** @brief The shadow lights' Render. Type tells the three lights' hooks apart. */
		template <int Type>
		struct LightRender
		{
			static void thunk(RE::BSShadowLight* a_light, std::uint32_t& a_index)
			{
				// Guest's menu scenes take their shadow draws from the engine's Render, which runs outside the world's shadow maps.
				if (shadowMapsOpen)
					(void)DrawLightMaps(PrepareLightMaps(*a_light, a_index));
				else
					func(a_light, a_index);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	Native::ShadowLight PrepareLightMaps(RE::BSShadowLight& a_light, std::uint32_t& a_index)
	{
		const auto kind = Native::LightKindOf(a_light);
		thread_local std::vector<Draw> draws;
		draws.clear();
		ListDraws(a_light, kind, draws);
		const char* missing = FindViews(draws);
		std::vector<Native::MapDraw> maps;
		if (missing) {
			// The light array's walk still moves past the light, as its Render would.
			for (const auto& draw : draws)
				a_index += draw.counts ? 1u : 0u;
		} else {
			Render(a_light, kind, draws, a_index, &maps);
		}
		// Read after the bookkeeping, which gives the descriptors their targets, slices and light transforms.
		auto light = Native::ReadLight(a_light);
		light.missing = missing;
		if (!maps.empty())
			light.left = LeftOf(a_light, draws.back());
		light.draws = std::move(maps);
		return light;
	}

	bool DrawLightMaps(const Native::ShadowLight& a_light)
	{
		DCLF_ZONE("CS.DCLF.ShadowMaps.Native");
		const auto undrawn = [&](std::string_view a_why) {
			::RenderGraph::Frame::Driver::NoteTapError(::RenderGraph::Frame::Driver::TapError::DrawInputs, ::RenderGraph::Frame::SegmentId::Count,
				fmt::format("DCLF: frame {}: the {} light at ({:.0f} {:.0f} {:.0f}), radius {:.0f}, has no shadow: {}", DCLF::Scene::FrameView::Get().SceneStep(),
					kKindNames[static_cast<std::size_t>(a_light.kind)], a_light.position[0], a_light.position[1], a_light.position[2], a_light.radius, a_why));
			return false;
		};
		if (a_light.missing)
			return undrawn(a_light.missing);
		if (a_light.draws.empty())
			return false;
		const bool parabolic = a_light.kind == Kind::Parabolic;
		// Where the frame's views were decided, what keeps DCLF from drawing them was named already.
		bool drawn = DCLF::ShadowViews::Get().DclfDraws();
		if (drawn)
			for (const auto& draw : a_light.draws)
				if (const auto why = DCLF::IndirectDraws::Get().CaptureShadowView(draw.view, draw.mode, draw.parabola); !why.empty())
					drawn = undrawn(fmt::format("view {} (mode {:#x}): {}", draw.view, draw.mode, why));
		for (const auto& draw : a_light.draws)
			if (draw.clear && draw.target >= 0)
				ClearSlice(static_cast<std::uint32_t>(draw.target), draw.slice);
		ApplyLeft(a_light.left, parabolic);
		return drawn;
	}

	void RenderMenuLight(RE::BSShadowLight& a_light, std::uint32_t& a_index)
	{
		const auto kind = a_light.GetIsParabolicLight() ? Kind::Parabolic : Kind::Frustum;
		thread_local std::vector<Draw> draws;
		draws.clear();
		ListDraws(a_light, kind, draws);
		if (!draws.empty())
			Render(a_light, kind, draws, a_index, nullptr);
	}

	void SetShadowMapsOpen(bool a_open) { shadowMapsOpen = a_open; }

	void InstallShadowMapHooks()
	{
		stl::write_vfunc<0x0A, LightRender<0>>(RE::VTABLE_BSShadowDirectionalLight[0]);
		stl::write_vfunc<0x0A, LightRender<1>>(RE::VTABLE_BSShadowFrustumLight[0]);
		stl::write_vfunc<0x0A, LightRender<2>>(RE::VTABLE_BSShadowParabolicLight[0]);
		logger::info("[DCLF] shadow maps: the shadow lights' Render hooked; DCLF draws their views");
	}
}
