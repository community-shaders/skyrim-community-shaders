// Still called through the engine: memory allocation, the BSShaderAccumulator and NiCamera constructors (first use only),
// NiAVObject::Update on the light's own cameras and BSPortalGraphEntry::ClearVisibility, which takes the portal graph's lock and releases
// its rooms' visibility records.

#include "Features/DrawcallLimitFix/Features/Shadows/Native/LocalCameras.h"
#include "Features/DrawcallLimitFix/Features/Shadows/Engine/ShadowEngineAddresses.h"
#include "Features/DrawcallLimitFix/Features/Shadows/Native/EngineCameras.h"

#include "Features/LightLimitFix.h"
#include "Globals.h"
#include "RenderGraph/Native/EngineAccess.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "Snapshot/ShadowCameras.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstring>

namespace DCLF::Features::Shadows::Native
{
	namespace LocalCamerasImpl
	{
		namespace
		{
			using ::RenderGraph::Engine::Native::Access::Global;
			using ::RenderGraph::Engine::Native::Access::GlobalAddress;
			using SceneRenderer::Engine::At;
			using Descriptor = RE::BSShadowLight::ShadowmapDescriptor;

			std::uint16_t& ShadowMapSize() { return Global<std::uint16_t>(REL::RelocationID(513206, 390938)); }  // a spot light's
			// ShadowSceneNode* per scene graph index, the main one first.
			RE::ShadowSceneNode** SceneNodes() { return &SceneRenderer::Engine::Global<RE::ShadowSceneNode*>(SceneRenderer::Engine::Address::kShadowSceneNode); }
			std::uint32_t& FocusCount() { return SceneRenderer::Engine::Global<std::uint32_t>(SceneRenderer::Engine::Address::kFocusTargetCount); }
			std::byte*& FocusTargets() { return SceneRenderer::Engine::Global<std::byte*>(SceneRenderer::Engine::Address::kFocusTargets); }  // 16 bytes each, the node at +8
			float& FocusDistance() { return Global<float>(REL::RelocationID(513753, 391721)); }                                              // the focus port's falloff distance (450)
			std::uint32_t& FocusMapSize() { return Global<std::uint32_t>(REL::RelocationID(513751, 391718)); }                               // the focus shadow map size (2048)
			std::uint32_t& ShadowFreeMask() { return SceneRenderer::Engine::Global<std::uint32_t>(Engine::Address::kShadowFreeMask); }
			std::uint32_t& CameraInsideMask() { return SceneRenderer::Engine::Global<std::uint32_t>(SceneRenderer::Engine::Address::kShadowInsideMask); }
			std::uint32_t& ScreenWidth() { return Global<std::uint32_t>(REL::RelocationID(524978, 411459)); }
			std::uint32_t& ScreenHeight() { return Global<std::uint32_t>(REL::RelocationID(524979, 411460)); }

			using ClearVisibility = void (*)(void*);
			ClearVisibility ClearEntryVisibility() { return reinterpret_cast<ClearVisibility>(GlobalAddress(REL::RelocationID(74395, 76119))); }

			// Fields CommonLib has no member for.
			constexpr std::size_t kObjectFlags = 0xF4;       // NiAVObject::flags; bit 0 hidden
			constexpr std::size_t kWorldBoundCentre = 0xE4;  // NiAVObject::worldBound centre, then radius at +0xF0
			constexpr std::size_t kWorldBoundRadius = 0xF0;
			constexpr std::size_t kCameraPort = 0x174;         // NiCamera::port, NiRect<float>: left, right, top, bottom
			constexpr std::size_t kDescriptorPortLeft = 0xD0;  // ShadowmapDescriptor::port, NiRect<int32>
			constexpr std::size_t kDescriptorPortRight = 0xD4;
			constexpr std::size_t kDescriptorPortTop = 0xD8;
			constexpr std::size_t kDescriptorPortBottom = 0xDC;
			constexpr std::size_t kLightRectLeft = 0x544;  // BSShadowLight::projectedBoundingBox, NiRect<uint32>
			constexpr std::size_t kLightRectRight = 0x548;
			constexpr std::size_t kLightRectTop = 0x54C;
			constexpr std::size_t kLightRectBottom = 0x550;
			constexpr std::size_t kAccumulatorDrawDecals = 0x12C;  // bool, cleared on creation
			constexpr std::size_t kAccumulatorUnk12D = 0x12D;      // bool, set on creation
			constexpr std::size_t kAccumulatorSceneNode = 0x148;   // ShadowSceneNode* activeShadowSceneNode
			constexpr std::size_t kAccumulatorRenderMode = 0x150;
			constexpr std::uint32_t kSpotRenderMode = 0xD;            // a spot light's shadow map render mode
			constexpr std::size_t kAccumulatorLightIndex = 0x160;     // the shadow light count + 1
			constexpr std::size_t kAccumulatorCascade = 0x168;        // a sun cascade's index
			constexpr std::size_t kAccumulatorShadowFlag = 0x12E;     // set by the sun's Accumulate
			constexpr std::uint32_t kFocusRenderMode = 0xE;           // the focus accumulators' render mode (AE 107603)
			constexpr std::size_t kAccumulatorLightBit = 0x164;       // the light's mask bit
			constexpr std::size_t kProcessPortalEntry = 0x30190;      // BSCullingProcess's BSPortalGraphEntry*
			constexpr std::size_t kProcessBackAccumulator = 0x30200;  // BSParabolicCullingProcess's second accumulator (NiPointer)
			constexpr std::uint32_t kNotCulled = 0;                   // BSLight::frustrumCull
			constexpr std::uint32_t kCulled = 0xFF;
			// ShadowmapDescriptor::unitsPerTexel holds a float's bits; ReturnShadowmaps resets it to 1.
			constexpr std::uint32_t kUnitsPerTexelOne = std::bit_cast<std::uint32_t>(1.0f);

			enum class Kind
			{
				Other,
				Directional,
				Frustum,
				Parabolic,
			};

			// By the exact class: the ports stand in for these classes' own methods, and a plugin's subclass keeps its overrides.
			Kind KindOf(const RE::BSShadowLight& a_light)
			{
				static const std::uintptr_t directional = REL::Relocation<std::uintptr_t>{ RE::VTABLE_BSShadowDirectionalLight[0] }.address();
				static const std::uintptr_t frustum = REL::Relocation<std::uintptr_t>{ RE::VTABLE_BSShadowFrustumLight[0] }.address();
				static const std::uintptr_t parabolic = REL::Relocation<std::uintptr_t>{ RE::VTABLE_BSShadowParabolicLight[0] }.address();
				const auto vtable = *reinterpret_cast<const std::uintptr_t*>(&a_light);
				return vtable == frustum ? Kind::Frustum : vtable == parabolic ? Kind::Parabolic :
				                                       vtable == directional   ? Kind::Directional :
				                                                                 Kind::Other;
			}

			RE::NiCamera::RUNTIME_DATA2& CameraData(const RE::NiCamera& a_camera) { return const_cast<RE::NiCamera&>(a_camera).GetRuntimeData2(); }
			float LightRadius(const RE::NiLight& a_light) { return const_cast<RE::NiLight&>(a_light).GetLightRuntimeData().radius.x; }

			void MakeAccumulator(Descriptor& a_descriptor, std::uint32_t a_renderMode)
			{
				a_descriptor.shaderAccumulator.reset(EngineCameras::NewAccumulator());
				if (auto* made = a_descriptor.shaderAccumulator.get()) {
					At<std::uint32_t>(made, kAccumulatorRenderMode) = a_renderMode;
					At<bool>(made, kAccumulatorDrawDecals) = false;
					At<bool>(made, kAccumulatorUnk12D) = true;
				}
			}

			void UpdateNode(RE::NiAVObject& a_node)
			{
				RE::NiUpdateData data{};
				a_node.Update(data);
			}

			/** @brief Where the light's shadow is drawn from: while Light Limit Fix caches local shadows, a flickering light's rest position. */
			RE::NiPoint3 ShadowOrigin(const RE::NiLight& a_light)
			{
				RE::NiPoint3 origin = a_light.world.translate;
				if (const auto& lightLimitFix = globals::features::lightLimitFix; lightLimitFix.loaded && lightLimitFix.IsLocalShadowCacheActive())
					LightLimitFix::GetShadowRestPosition(const_cast<RE::NiLight&>(a_light), origin);
				return origin;
			}

			void PlaceAtLight(RE::NiCamera& a_camera, const RE::NiLight& a_light, const RE::NiPoint3& a_origin)
			{
				a_camera.local.translate = a_origin;
				a_camera.local.rotate = a_light.world.rotate;
			}

			/**
			 * @brief Culls a light whose lodFade distance is past the cutoff, with a lodDimmer of 0, else 1. Unchanged for a culled light. Each
			 * class sums the squared distance in its own order.
			 */
			void ApplyLodFade(RE::BSShadowLight& a_light, const RE::NiCamera& a_view, const RE::NiLight& a_niLight, const RE::NiPoint3& a_origin, bool a_frustumOrder)
			{
				if (a_light.frustrumCull == kCulled)
					return;
				float dimmer = 1.0f;
				if (a_light.lodFade && DCLF::ShadowCameras::LodFaded(a_view, a_origin, LightRadius(a_niLight), a_frustumOrder)) {
					a_light.frustrumCull = kCulled;
					dimmer = 0.0f;
				}
				a_light.lodDimmer = dimmer;
			}

			/** @brief Clamps a projected axis to [a_low, 1], branching as the engine does. */
			void ClampAxis(float& a_min, float& a_max, float a_low)
			{
				if (!(a_low > a_min)) {
					if (!(1.0f >= a_max)) {
						a_max = 1.0f;
						if (!(1.0f >= a_min))
							a_min = 1.0f;
					}
				} else {
					a_min = a_low;
					if (!(a_max >= a_low))
						a_max = a_low;
					else if (a_max > 1.0f)
						a_max = 1.0f;
				}
			}

			void ProjectSphere(const RE::NiCamera& a_camera, const RE::NiPoint3& a_centre, float a_radius, float (&a_min)[3], float (&a_max)[3], float a_epsilon)
			{
				const auto& data = CameraData(a_camera);
				const auto& f = data.viewFrustum;
				const auto& r = a_camera.world.rotate.entry;
				const auto& eye = a_camera.world.translate;
				const auto& m = const_cast<RE::NiCamera&>(a_camera).GetRuntimeData().worldToCam;
				// The distance past the near plane over the depth range.
				const float inverseRange = 1.0f / (f.fFar - f.fNear);
				const RE::NiPoint3 offset = a_centre - eye;
				const float depth = ((offset.y * r[1][0] + offset.x * r[0][0]) + offset.z * r[2][0]) - f.fNear;
				if (!f.bOrtho) {
					a_min[2] = (depth - a_radius) * inverseRange;
					a_max[2] = (depth + a_radius) * inverseRange;
				} else {
					a_min[2] = 0.0f;
					a_max[2] = 0.0f;
				}
				// x from the points a radius along the right axis (column 2), y along the up axis (column 1). A point behind the epsilon gives the whole
				// range.
				const auto project = [&](std::uint32_t a_row, std::uint32_t a_column, float a_reach, float& a_out) {
					const float x = a_centre.x + a_reach * r[0][a_column];
					const float y = a_centre.y + a_reach * r[1][a_column];
					const float z = a_centre.z + a_reach * r[2][a_column];
					const auto row = [&](std::uint32_t a_index) { return ((y * m[a_index][1] + x * m[a_index][0]) + z * m[a_index][2]) + m[a_index][3]; };
					const float w = row(3);
					if (w <= a_epsilon)
						return false;
					a_out = row(a_row) / w;
					return true;
				};
				if (project(0, 2, -a_radius, a_min[0]) && project(0, 2, a_radius, a_max[0]) && project(1, 1, -a_radius, a_min[1]) && project(1, 1, a_radius, a_max[1])) {
					ClampAxis(a_min[0], a_max[0], -1.0f);
					ClampAxis(a_min[1], a_max[1], -1.0f);
				} else {
					a_min[0] = -1.0f;
					a_min[1] = -1.0f;
					a_max[0] = 1.0f;
					a_max[1] = 1.0f;
				}
				ClampAxis(a_min[2], a_max[2], 0.0f);
			}

			/** @brief BSShadowDirectionalLight::Accumulate (AE 108488) without its cascade culls. */
			void SunAccumulateBookkeeping(RE::BSShadowLight& a_light, std::uint32_t& a_globalCount)
			{
				auto& descriptors = a_light.GetRuntimeData().shadowmapDescriptors;
				const std::uint32_t maps = std::min<std::uint32_t>(a_light.shadowMapCount, descriptors.size());
				for (std::uint32_t i = 0; i < maps; ++i) {
					const std::uint32_t count = a_globalCount;
					if (auto* accumulator = descriptors[i].shaderAccumulator.get()) {
						At<std::uint32_t>(accumulator, kAccumulatorLightIndex) = count + 1;
						At<std::uint32_t>(accumulator, kAccumulatorLightBit) = count < 0x1F ? 1u << count : 0u;
						At<std::uint32_t>(accumulator, kAccumulatorCascade) = i;
						At<bool>(accumulator, kAccumulatorShadowFlag) = true;
					}
					a_globalCount = count + 1;
				}
			}
		}
	}

	bool UpdateFrustumCamera(RE::BSShadowFrustumLight& a_light, const RE::NiCamera& a_viewCamera, bool* a_inView)
	{
		using namespace LocalCamerasImpl;
		a_light.frustrumCull = kCulled;
		const auto* niLight = a_light.light.get();
		auto& descriptors = a_light.GetRuntimeData().shadowmapDescriptors;
		// The engine would crash on a missing light or descriptor. Here the light stays culled.
		if (!niLight || descriptors.empty() || (At<std::uint8_t>(niLight, kObjectFlags) & 1))
			return false;
		const auto origin = ShadowOrigin(*niLight);
		auto& descriptor = descriptors[0];
		if (a_light.dynamic && descriptor.camera) {
			auto& camera = *descriptor.camera;
			PlaceAtLight(camera, *niLight, origin);
			const auto& spot = a_light.GetShadowFrustumLightRuntimeData();
			RE::NiFrustum frustum = CameraData(camera).viewFrustum;
			frustum.fNear = spot.nearDistance;
			frustum.fFar = spot.farDistance > 0.0f ? spot.farDistance : LightRadius(*niLight);
			EngineCameras::SetViewFrustum(camera, frustum);
			UpdateNode(camera);
		}
		if (!descriptor.shaderAccumulator)
			MakeAccumulator(descriptor, kSpotRenderMode);
		if (auto* accumulator = descriptor.shaderAccumulator.get())
			At<RE::ShadowSceneNode*>(accumulator, kAccumulatorSceneNode) = SceneNodes()[0];
		const std::uint32_t size = ShadowMapSize();
		At<std::uint32_t>(&descriptor, kDescriptorPortRight) = size;
		At<std::uint32_t>(&descriptor, kDescriptorPortTop) = size;
		if (!descriptor.camera)
			return false;
		const bool inView = DCLF::ShadowCameras::FrustaIntersect(a_viewCamera, *descriptor.camera);
		if (a_inView)
			*a_inView = inView;
		a_light.frustrumCull = inView || a_inView ? kNotCulled : kCulled;
		ApplyLodFade(a_light, a_viewCamera, *niLight, origin, true);
		return a_light.frustrumCull != kCulled;
	}

	bool UpdateParabolicCamera(RE::BSShadowParabolicLight& a_light, const RE::NiCamera& a_viewCamera, bool* a_inView)
	{
		using namespace LocalCamerasImpl;
		a_light.frustrumCull = kCulled;
		const auto* niLight = a_light.light.get();
		auto& data = a_light.GetRuntimeData();
		auto& descriptors = data.shadowmapDescriptors;
		if (!niLight || descriptors.empty() || (At<std::uint8_t>(niLight, kObjectFlags) & 1))
			return false;
		const auto origin = ShadowOrigin(*niLight);
		const bool twoSided = a_light.shadowMapCount == 2 && descriptors.size() >= 2;
		if (a_light.dynamic) {
			if (auto* front = descriptors[0].camera.get()) {
				PlaceAtLight(*front, *niLight, origin);
				UpdateNode(*front);
			}
			if (twoSided && descriptors[1].camera) {
				// The back hemisphere looks the same way with its up axis (rotation column 1) flipped.
				auto& back = *descriptors[1].camera;
				back.local.translate = origin;
				const auto& m = niLight->world.rotate.entry;
				auto& r = back.local.rotate.entry;
				for (std::uint32_t row = 0; row < 3; ++row) {
					r[row][0] = m[row][0];
					r[row][1] = -m[row][1];
					r[row][2] = m[row][2];
				}
				UpdateNode(back);
			}
		}
		auto* sceneNode = SceneNodes()[data.sceneGraphIndex];
		if (auto* accumulator = descriptors[0].shaderAccumulator.get())
			At<RE::ShadowSceneNode*>(accumulator, kAccumulatorSceneNode) = sceneNode;
		if (twoSided)
			if (auto* accumulator = descriptors[1].shaderAccumulator.get())
				At<RE::ShadowSceneNode*>(accumulator, kAccumulatorSceneNode) = sceneNode;
		// A BSMultiBoundSphere at the light, tested against the planes NiCullingProcess::SetFrustum builds from the view camera.
		DCLF::ShadowCameras::Planes planes;
		DCLF::ShadowCameras::FrustumPlanes(CameraData(a_viewCamera).viewFrustum, a_viewCamera.world, planes);
		const float centre[3] = { origin.x, origin.y, origin.z };
		const bool inView = DCLF::ShadowCameras::SphereInside(centre, LightRadius(*niLight), planes);
		if (a_inView)
			*a_inView = inView;
		a_light.frustrumCull = inView || a_inView ? kNotCulled : kCulled;
		ApplyLodFade(a_light, a_viewCamera, *niLight, origin, false);
		return a_light.frustrumCull != kCulled;
	}

	void UpdateFocusCameras(RE::BSShadowLight& a_light, const RE::NiCamera& a_worldCamera)
	{
		using namespace LocalCamerasImpl;
		auto& data = a_light.GetRuntimeData();
		const std::uint32_t count = FocusCount();
		if (!count || data.shadowmapDescriptors.empty() || !data.shadowmapDescriptors[0].camera)
			return;
		// The engine does not bound the count by the four descriptors.
		const std::uint32_t focusCount = std::min(count, static_cast<std::uint32_t>(std::size(data.focusShadowmapDescriptors)));
		for (std::uint32_t i = 0; i < focusCount; ++i) {
			// View direction (column 0) and up (column 1), read again for each target.
			const auto& m = data.shadowmapDescriptors[0].camera->local.rotate.entry;
			const RE::NiPoint3 view{ m[0][0], m[1][0], m[2][0] };
			const RE::NiPoint3 up{ m[0][1], m[1][1], m[2][1] };
			const RE::NiPoint3 right = view.Cross(up);
			auto& descriptor = data.focusShadowmapDescriptors[i];
			if (!descriptor.camera)
				descriptor.camera.reset(EngineCameras::NewCamera());  // the engine sets no context around this one
			auto* camera = descriptor.camera.get();
			const auto* target = *reinterpret_cast<const RE::NiAVObject* const*>(FocusTargets() + static_cast<std::size_t>(i) * 16 + 8);
			if (!camera || !target)
				continue;
			const float radius = At<float>(target, kWorldBoundRadius);
			camera->local.translate = At<RE::NiPoint3>(target, kWorldBoundCentre) - view * radius * 1.1f;
			for (std::uint32_t row = 0; row < 3; ++row) {
				auto& r = camera->local.rotate.entry[row];
				r[0] = view[row];
				r[1] = up[row];
				r[2] = right[row];
			}
			RE::NiFrustum frustum = CameraData(*camera).viewFrustum;
			frustum.bOrtho = true;
			frustum.fNear = radius * 0.1f;
			frustum.fFar = radius * 2.2f;
			frustum.fLeft = -radius;
			frustum.fRight = radius;
			frustum.fBottom = -radius;
			frustum.fTop = radius;
			EngineCameras::SetViewFrustum(*camera, frustum);
			// The port shrinks with the target's distance from the world camera: 50 * 2^t texels, t falling from 4 to 0 over the falloff distance.
			const RE::NiPoint3 offset = target->world.translate - a_worldCamera.world.translate;
			const float falloff = FocusDistance();
			float t = (falloff * 4.0f - std::sqrt((offset.y * offset.y + offset.x * offset.x) + offset.z * offset.z)) / falloff;
			if (!(t >= 0.0f))
				t = 0.0f;
			const float texels = std::pow(2.0f, t) * 50.0f;
			const std::uint32_t mapSize = FocusMapSize();
			const std::uint32_t size = std::min(static_cast<std::uint32_t>(static_cast<std::int64_t>(texels)), mapSize);
			At<std::uint32_t>(&descriptor, kDescriptorPortLeft) = 0;
			At<std::uint32_t>(&descriptor, kDescriptorPortRight) = size;
			At<std::uint32_t>(&descriptor, kDescriptorPortBottom) = 0;
			At<std::uint32_t>(&descriptor, kDescriptorPortTop) = size;
			const float fraction = std::min(texels / static_cast<float>(mapSize), 1.0f);
			const float port[4] = { 0.0f, fraction, fraction, 0.0f };  // left, right, top, bottom
			std::memcpy(&At<float>(camera, kCameraPort), port, sizeof(port));
			UpdateNode(*camera);
		}
	}

	void ProjectLightRect(RE::BSShadowLight& a_light, const RE::NiCamera& a_worldCamera, std::uint32_t a_shadowLightCount)
	{
		using namespace LocalCamerasImpl;
		const auto* niLight = a_light.light.get();
		if (!niLight)
			return;
		const auto& position = niLight->world.translate;
		const float radius = LightRadius(*niLight);
		const RE::NiPoint3 offset = position - a_worldCamera.world.translate;
		const float distance = std::sqrt((offset.x * offset.x + offset.y * offset.y) + offset.z * offset.z);
		float boundsMin[3]{}, boundsMax[3]{};
		if (distance >= radius + CameraData(a_worldCamera).viewFrustum.fNear) {
			// The sphere moved toward the camera by its radius, so its silhouette projects whole.
			const float inverse = 1.0f / distance;
			ProjectSphere(a_worldCamera, position - offset * radius * inverse, radius, boundsMin, boundsMax, 1e-5f);
		} else {
			// Inside the sphere: the whole screen.
			CameraInsideMask() |= 1u << (a_shadowLightCount & 0x1F);
			boundsMin[0] = boundsMin[1] = -1.0f;
			boundsMax[0] = boundsMax[1] = 1.0f;
		}
		const float height = static_cast<float>(ScreenHeight());
		const float width = static_cast<float>(ScreenWidth());
		// y is flipped into screen rows. SE and AE write the same rows with different arithmetic.
		std::int32_t bottom, top;
		if (REL::Module::IsAE()) {
			bottom = static_cast<std::int32_t>((0.5f - boundsMax[1] * 0.5f) * height);
			top = static_cast<std::int32_t>((0.5f - boundsMin[1] * 0.5f) * height);
		} else {
			bottom = static_cast<std::int32_t>((1.0f - (boundsMax[1] + 1.0f) * 0.5f) * height);
			top = static_cast<std::int32_t>((1.0f - (boundsMin[1] + 1.0f) * 0.5f) * height);
		}
		At<std::int32_t>(&a_light, kLightRectBottom) = bottom;
		At<std::int32_t>(&a_light, kLightRectTop) = top;
		At<std::int32_t>(&a_light, kLightRectLeft) = static_cast<std::int32_t>((boundsMin[0] + 1.0f) * 0.5f * width);
		At<std::int32_t>(&a_light, kLightRectRight) = static_cast<std::int32_t>((boundsMax[0] + 1.0f) * 0.5f * width);
	}

	void ReturnShadowmaps(RE::BSShadowLight& a_light)
	{
		using namespace LocalCamerasImpl;
		auto& descriptors = a_light.GetRuntimeData().shadowmapDescriptors;
		const std::uint32_t count = std::min<std::uint32_t>(a_light.shadowMapCount, descriptors.size());
		const auto kind = KindOf(a_light);
		// The paraboloid's back hemisphere shares the front's slice, and the cascades after the first have none from the free mask, so those only
		// drop their target.
		if (kind == Kind::Parabolic && a_light.shadowMapCount == 2 && descriptors.size() >= 2)
			descriptors[1].renderTarget = RE::RENDER_TARGETS_DEPTHSTENCIL::kNONE;
		if (kind == Kind::Directional)
			for (std::uint32_t i = 1; i < count; ++i) {
				descriptors[i].renderTarget = RE::RENDER_TARGETS_DEPTHSTENCIL::kNONE;
				descriptors[i].unitsPerTexel = kUnitsPerTexelOne;
			}
		for (std::uint32_t i = 0; i < count; ++i) {
			auto& descriptor = descriptors[i];
			if (descriptor.renderTarget == RE::RENDER_TARGETS_DEPTHSTENCIL::kNONE)
				continue;
			ShadowFreeMask() |= 1u << (descriptor.shadowmapIndex & 0x1F);
			descriptor.renderTarget = RE::RENDER_TARGETS_DEPTHSTENCIL::kNONE;
			descriptor.unitsPerTexel = kUnitsPerTexelOne;
		}
	}

	void ReleaseLight(RE::BSShadowLight& a_light)
	{
		using namespace LocalCamerasImpl;
		// The engine reads the process and its entry without a check.
		if (auto* process = a_light.cullingProcess)
			if (void* entry = At<void*>(process, kProcessPortalEntry))
				ClearEntryVisibility()(entry);
		ReturnShadowmaps(a_light);
	}

	void PrepareFocusAccumulators(RE::BSShadowLight& a_light)
	{
		using namespace LocalCamerasImpl;
		auto& focus = a_light.GetRuntimeData().focusShadowmapDescriptors;
		const std::uint32_t targets = std::min<std::uint32_t>(FocusCount(), static_cast<std::uint32_t>(std::size(focus)));
		for (std::uint32_t i = 0; i < targets; ++i) {
			auto& descriptor = focus[i];
			descriptor.isEnabled = true;
			if (!descriptor.shaderAccumulator)
				MakeAccumulator(descriptor, kFocusRenderMode);
			if (auto* accumulator = descriptor.shaderAccumulator.get())
				At<RE::ShadowSceneNode*>(accumulator, kAccumulatorSceneNode) = SceneNodes()[0];
		}
	}

	void AccumulateBookkeeping(RE::BSShadowLight& a_light, std::uint32_t& a_globalCount)
	{
		using namespace LocalCamerasImpl;
		const auto kind = KindOf(a_light);
		if (kind == Kind::Directional) {
			SunAccumulateBookkeeping(a_light, a_globalCount);
			return;
		}
		if (kind != Kind::Frustum && kind != Kind::Parabolic)
			return;
		auto& descriptors = a_light.GetRuntimeData().shadowmapDescriptors;
		const std::uint32_t count = a_globalCount;
		if (auto* accumulator = descriptors.empty() ? nullptr : descriptors[0].shaderAccumulator.get()) {
			At<std::uint32_t>(accumulator, kAccumulatorLightIndex) = count + 1;
			At<std::uint32_t>(accumulator, kAccumulatorLightBit) = count < 0x1F ? 1u << count : 0u;
		}
		if (kind == Kind::Frustum) {
			a_globalCount = count + 1;
			return;
		}
		// A two-sided paraboloid's process culls the back hemisphere into the second accumulator (AE 108603, SE 101600).
		const bool twoSided = a_light.shadowMapCount == 2;
		if (twoSided && descriptors.size() >= 2)
			if (auto* process = a_light.cullingProcess)
				At<RE::NiPointer<RE::BSShaderAccumulator>>(process, kProcessBackAccumulator) = descriptors[1].shaderAccumulator;
		a_globalCount = count + (twoSided ? 2 : 1);
	}
}
