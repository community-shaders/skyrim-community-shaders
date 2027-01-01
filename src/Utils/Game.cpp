#include "Game.h"
#include "Snapshot/CoreFrame.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/FrameCamera.h"

#include <atomic>
#include <cmath>
#include <limits>

#include "Globals.h"
#include "RenderGraph/Frame/Variables.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/Mode.h"
#include "State.h"
#include "Utils/GameThread.h"
#include "Utils/VersionedRelocation.h"

namespace
{
	std::atomic_bool celestialTransitionHandlerAvailable{ false };
	std::atomic_bool timeJumpTransitionRequested{ false };
	std::atomic_bool gameLoadTransitionRequested{ false };
	std::atomic_uint32_t completedCelestialTransitionGeneration{ 0 };

	void ResetModelHandle(RE::ModelDBHandle& a_handle)
	{
		if (!a_handle)
			return;

		if (REL::Module::IsAE()) {
			auto* entry = a_handle.get();
			a_handle = {};
			static REL::Relocation<void (*)(RE::ModelDBHandle::U_Entry*)> release{ REL::ID(15443) };
			release(entry);
		} else {
			using Reset = RE::ModelDBHandle* (*)(RE::ModelDBHandle*, RE::ModelDBHandle::U_Entry*);
			static REL::Relocation<Reset> reset{ REL::ID(25746) };
			reset(&a_handle, nullptr);
		}
	}

	void MarkCelestialTransitionComplete()
	{
		completedCelestialTransitionGeneration.fetch_add(1, std::memory_order_release);
	}

	void RequestCelestialTransition(std::atomic_bool& a_request)
	{
		a_request.store(true, std::memory_order_release);
		if (!celestialTransitionHandlerAvailable.load(std::memory_order_acquire) &&
			a_request.exchange(false, std::memory_order_acq_rel)) {
			MarkCelestialTransitionComplete();
		}
	}
}

namespace Util
{
	void ForceWeather(RE::Sky* a_sky, RE::TESWeather* a_weather, bool a_override)
	{
		if (!a_sky)
			return;
		GameThread::ExpectWritable("ForceWeather");

		a_sky->ForceWeather(a_weather, a_override);
		if (a_sky->auroraRoot) {
			if (a_sky->root)
				a_sky->root->DetachChild(a_sky->auroraRoot.get());
			a_sky->auroraRoot.reset();
		}
		ResetModelHandle(a_sky->auroraModel);

		// Defer cloud-pass rebuilding until accumulation; render queues may still hold the current passes.
		if (a_sky->clouds) {
			for (const auto& cloud : a_sky->clouds->clouds) {
				if (cloud) {
					if (auto* property = skyrim_cast<RE::BSSkyShaderProperty*>(cloud->GetGeometryRuntimeData().shaderProperty.get()))
						property->lastRenderPassState = (std::numeric_limits<std::int32_t>::max)();
				}
			}
		}
	}

	void SetCelestialTransitionHandlerAvailable(bool a_available)
	{
		celestialTransitionHandlerAvailable.store(a_available, std::memory_order_release);
		if (a_available)
			return;

		// Both requests must be drained even when the first one was already pending.
		const bool timeJumped = timeJumpTransitionRequested.exchange(false, std::memory_order_acq_rel);
		const bool gameLoaded = gameLoadTransitionRequested.exchange(false, std::memory_order_acq_rel);
		if (timeJumped || gameLoaded)
			MarkCelestialTransitionComplete();
	}

	void RequestTimeJumpTransition()
	{
		RequestCelestialTransition(timeJumpTransitionRequested);
	}

	void RequestGameLoadTransition()
	{
		RequestCelestialTransition(gameLoadTransitionRequested);
	}

	CelestialTransitionRequest ConsumeCelestialTransitionRequest()
	{
		if (!celestialTransitionHandlerAvailable.load(std::memory_order_acquire))
			return {};

		return {
			.timeJump = timeJumpTransitionRequested.exchange(false, std::memory_order_acq_rel),
			.gameLoad = gameLoadTransitionRequested.exchange(false, std::memory_order_acq_rel),
		};
	}

	void CompleteCelestialTransition()
	{
		MarkCelestialTransitionComplete();
	}

	std::uint32_t GetCompletedCelestialTransitionGeneration()
	{
		return completedCelestialTransitionGeneration.load(std::memory_order_acquire);
	}

	float4 TryGetWaterData(const RE::NiPoint3& a_position)
	{
		{
			if (auto tes = CS_ENGINE_READ(TES, RE::TES::GetSingleton())) {
				if (auto cell = tes->GetCell(a_position)) {
					float4 data = float4(1.0f, 1.0f, 1.0f, -FLT_MAX);

					bool extraCellWater = false;

					if (auto extraCellWaterType = cell->extraList.GetByType<RE::ExtraCellWaterType>()) {
						if (auto water = extraCellWaterType->water) {
							{
								data = float4(float(water->data.deepWaterColor.red) + float(water->data.shallowWaterColor.red),
									float(water->data.deepWaterColor.green) + float(water->data.shallowWaterColor.green),
									float(water->data.deepWaterColor.blue) + float(water->data.shallowWaterColor.blue), 0.0f);

								data.x /= 255.0f;
								data.y /= 255.0f;
								data.z /= 255.0f;

								data.x *= 0.5;
								data.y *= 0.5;
								data.z *= 0.5;
								extraCellWater = true;
							}
						}
					}

					if (!extraCellWater) {
						if (auto worldSpace = tes->GetRuntimeData2().worldSpace) {
							if (auto water = worldSpace->worldWater) {
								data = float4(float(water->data.deepWaterColor.red) + float(water->data.shallowWaterColor.red),
									float(water->data.deepWaterColor.green) + float(water->data.shallowWaterColor.green),
									float(water->data.deepWaterColor.blue) + float(water->data.shallowWaterColor.blue), 0.0f);

								data.x /= 255.0f;
								data.y /= 255.0f;
								data.z /= 255.0f;

								data.x *= 0.5;
								data.y *= 0.5;
								data.z *= 0.5;
							}
						}
					}

					if (auto sky = CS_ENGINE_READ(Sky, globals::game::sky)) {
						const auto& color = sky->skyColor[RE::TESWeather::ColorTypes::kWaterMultiplier];
						data.x *= color.red;
						data.y *= color.green;
						data.z *= color.blue;
					}

					data.w = cell->GetExteriorWaterHeight();

					return data;
				}
			}
		}
		return float4(1.0f, 1.0f, 1.0f, -FLT_MAX);
	}

	RE::NiPoint3 GetEyePosition()
	{
		// The render owner draws with the frame camera, and the engine's renderer state there holds whatever eye the engine
		// last drew with on that thread: the load's camera on the render thread, or the main thread's last menu frame.
		if (FrameAnchors::IsRenderOwner())
			return Snapshot::FrameCamera::DrawnEye();
		auto shadowState = CS_ENGINE_READ(ShadowState, globals::game::shadowState);
		return shadowState->GetRuntimeData().posAdjust.getEye();
	}

	float4 GetCameraData()
	{
		const auto& core = Snapshot::Core();
		return { core.cameraFar, core.cameraNear, core.cameraFar - core.cameraNear, core.cameraFar * core.cameraNear };
	}

	namespace
	{
		/** @brief CS's copy of the TAA shader's flag. Only CS sets it (SetTemporal), so the frame reads it from here. */
		struct TemporalFlag
		{
			bool known = false;
			bool enabled = false;
		};

		TemporalFlag& Temporal()
		{
			static TemporalFlag flag;
			return flag;
		}

		/**
		* @brief The ImageSpace manager's TAA shader, never replaced, so read once. Not from globals::game, which kDataLoaded sets: a
		* loading screen can draw its UI before that, and its menu scene must see TAA off too.
		*/
		RE::ImageSpaceManager::UNK_BSImagespaceShaderISTemporalAA* TemporalShader()
		{
			static RE::ImageSpaceManager::UNK_BSImagespaceShaderISTemporalAA* shader = nullptr;
			if (!shader)
				if (auto* imageSpaceManager = CS_ENGINE_READ(ImageSpace, RE::ImageSpaceManager::GetSingleton()))
					shader = imageSpaceManager->GetRuntimeData().BSImagespaceShaderISTemporalAA;
			return shader;
		}
	}

	bool GetTemporal()
	{
		auto& flag = Temporal();
		// Before CS first sets it, the engine's value (from its INI) is the one in force.
		if (!flag.known) {
			const auto* shader = TemporalShader();
			// Without the manager there is no value yet, so the next call asks again.
			if (!shader)
				return false;
			flag = { true, shader->taaEnabled };
		}
		return flag.enabled;
	}

	void SetTemporal(bool enabled)
	{
		auto* shader = TemporalShader();
		if (!shader)
			return;
		Temporal() = { true, enabled };
		shader->taaEnabled = enabled;
	}

	void DisableVanillaTAA()
	{
		if (auto* setting = CS_ENGINE_READ(Ini, RE::GetINISetting("bUseTAA:Display")))
			setting->data.b = false;
	}

	float GetWorldFOVDegrees()
	{
		return Snapshot::Core().fovDegrees;
	}

	float GetGameWorldFOVDegrees()
	{
		// The FOV Main::SetWorldFOV last gave the world scene graph (+0x13C): PlayerCamera::worldFOV plus the camera node's
		// fovOffset, the FOV the world camera's frustum was made from (SE 100409 / AE 107127).
		static const auto worldSceneGraph = REL::RelocationID(528087, 415032).address();
		if (const auto* graph = CS_ENGINE_READ(Camera, *reinterpret_cast<const std::byte* const*>(worldSceneGraph)))
			return *reinterpret_cast<const float*>(graph + 0x13C);
		static const auto* setting = RE::GetINISetting("fDefaultWorldFOV:Display");
		return setting ? setting->GetFloat() : 80.0f;
	}

	float GetVerticalFOVRad()
	{
		const float hFOVRad = GetWorldFOVDegrees() * (3.14159265359f / 180.0f);
		const float unitHalfWidth = tan(hFOVRad / 2);  // This is same as camera frustum RL
		const auto display = DisplaySize();
		const float unitHalfHeight = unitHalfWidth / (display.x / display.y);  // frustum TB
		return 2.0f * atan(unitHalfHeight);
	}

	float2 RenderSize()
	{
		const auto render = RenderGraph::Frame::Vars::Adopted(RenderGraph::Frame::Vars::RenderSize());
		return { static_cast<float>(render.width), static_cast<float>(render.height) };
	}

	float2 DisplaySize()
	{
		const auto display = RenderGraph::Frame::Vars::Adopted(RenderGraph::Frame::Vars::DisplaySize());
		return { static_cast<float>(display.width), static_cast<float>(display.height) };
	}

	DispatchCount RenderDispatchCount()
	{
		const auto size = RenderSize();
		return { static_cast<uint>(std::ceil(size.x / 8.0f)), static_cast<uint>(std::ceil(size.y / 8.0f)) };
	}

	void ScreenRect::Include(const ScreenRect& a_other)
	{
		if (a_other.Empty())
			return;
		if (Empty()) {
			*this = a_other;
			return;
		}
		left = std::min(left, a_other.left);
		top = std::min(top, a_other.top);
		right = std::max(right, a_other.right);
		bottom = std::max(bottom, a_other.bottom);
	}

	ScreenRect ProjectBoxToScreenRect(const float3& a_center, const float3& a_halfExtent, float2 a_size)
	{
		// The frame's camera: native's own, else the engine's cached block (Snapshot::FrameCamera).
		const auto& frameBuffer = Snapshot::FrameCamera::Main();
		const auto camera = frameBuffer.GetCameraPosAdjust();
		const auto matrix = frameBuffer.GetCameraViewProjUnjittered().Transpose();

		// Planes sit one pixel outside the view so jitter cannot move a rejected box on screen.
		const float marginX = 1.f + 2.f / a_size.x, marginY = 1.f + 2.f / a_size.y;
		uint32_t outside = 31u;
		bool crossesEye = false;
		float2 lower{ 1.f, 1.f }, upper{};
		for (uint32_t corner = 0; corner < 8; ++corner) {
			const float4 point{
				a_center.x + (corner & 1u ? a_halfExtent.x : -a_halfExtent.x) - camera.x,
				a_center.y + (corner & 2u ? a_halfExtent.y : -a_halfExtent.y) - camera.y,
				a_center.z + (corner & 4u ? a_halfExtent.z : -a_halfExtent.z) - camera.z, 1.f
			};
			const auto clip = float4::Transform(point, matrix);
			crossesEye |= clip.w <= 0.f;
			if (clip.w > 0.f) {
				const float x = clip.x / clip.w * .5f + .5f, y = .5f - clip.y / clip.w * .5f;
				lower = float2{ std::min(lower.x, x), std::min(lower.y, y) };
				upper = float2{ std::max(upper.x, x), std::max(upper.y, y) };
			}
			// Corner flags by plane; a plane that every corner is beyond rejects the box.
			outside &= (clip.x < -clip.w * marginX ? 1u : 0u) | (clip.x > clip.w * marginX ? 2u : 0u) |
			           (clip.y < -clip.w * marginY ? 4u : 0u) | (clip.y > clip.w * marginY ? 8u : 0u) | (clip.w <= 0.f ? 16u : 0u);
		}
		if (outside)
			return {};
		const float width = std::ceil(a_size.x), height = std::ceil(a_size.y);
		if (crossesEye)
			return { 0, 0, (uint)width, (uint)height };

		// A pixel of slack covers the projection jitter.
		return {
			(uint)std::max(0.f, std::floor(lower.x * a_size.x) - 1.f),
			(uint)std::max(0.f, std::floor(lower.y * a_size.y) - 1.f),
			(uint)std::min(width, std::ceil(upper.x * a_size.x) + 1.f),
			(uint)std::min(height, std::ceil(upper.y * a_size.y) + 1.f)
		};
	}

	std::string FormatTESForm(const RE::TESForm* form)
	{
		if (!form) {
			return "nullptr";
		}

		// Get name and editor ID
		const char* rawName = form->GetName();
		const char* rawEditorID = form->GetFormEditorID();

		std::string name;
		std::string editorID = rawEditorID ? rawEditorID : "Unknown";

		// Check if name exists and is not just whitespace
		if (rawName && strlen(rawName) > 0) {
			std::string tempName(rawName);
			// Check if name is only whitespace
			bool isOnlyWhitespace = std::all_of(tempName.begin(), tempName.end(),
				[](unsigned char c) { return std::isspace(c); });

			if (!isOnlyWhitespace) {
				name = tempName;
			}
		}
		// Format the FormID part once
		std::string formIDStr = " - 0x" + std::format("{:08X}", form->GetFormID());

		// If no valid name, use editor ID as name and don't show it twice
		if (name.empty()) {
			return editorID + formIDStr;
		} else {
			return name + " " + editorID + formIDStr;
		}
	}
	std::string FormatWeather(const RE::TESWeather* weather)
	{
		if (!weather) {
			return "nullptr";
		}

		std::string baseFormat = FormatTESForm(weather);

		// Get all flag names for this weather using magic_enum
		std::vector<std::string> flagNames;
		uint32_t flags = weather->data.flags.underlying();

		if (flags == 0) {
			flagNames.push_back("None");
		} else {
			// Use magic_enum to iterate through all weather flags
			for (auto flagValue : magic_enum::enum_values<RE::TESWeather::WeatherDataFlag>()) {
				if (flagValue != RE::TESWeather::WeatherDataFlag::kNone &&
					weather->data.flags.any(flagValue)) {
					// Convert enum name to human-readable format
					std::string flagName = std::string(magic_enum::enum_name(flagValue));

					// Remove 'k' prefix and convert to readable format
					if (flagName.starts_with("k")) {
						flagName = flagName.substr(1);
					}

					// Convert specific cases to more readable names
					if (flagName == "PermAurora") {
						flagName = "Aurora";
					} else if (flagName == "AuroraFollowsSun") {
						flagName = "Aurora Sun";
					}

					flagNames.push_back(flagName);
				}
			}

			// Check for any unknown flags (flags not covered by the enum)
			uint32_t knownFlags = 0;
			for (auto flagValue : magic_enum::enum_values<RE::TESWeather::WeatherDataFlag>()) {
				if (flagValue != RE::TESWeather::WeatherDataFlag::kNone) {
					knownFlags |= static_cast<uint32_t>(flagValue);
				}
			}

			uint32_t unknownFlags = flags & ~knownFlags;
			if (unknownFlags != 0) {
				flagNames.push_back("Unknown(" + std::to_string(unknownFlags) + ")");
			}
		}

		// Join flag names with commas
		std::string flagsStr;
		for (size_t i = 0; i < flagNames.size(); ++i) {
			if (i > 0) {
				flagsStr += ", ";
			}
			flagsStr += flagNames[i];
		}

		return baseFormat + " [" + flagsStr + "]";
	}

	bool FrameChecker::IsNewFrame()
	{
		return IsNewFrame(globals::state->frameCount);
	}

	bool GraphSampleGate::ShouldSample()
	{
		return ShouldSample(globals::state->frameCount);
	}

	RE::BGSTextureSet* GetSeasonalSwap(RE::BGSTextureSet* textureSet)
	{
		if (textureSet == nullptr) {
			return nullptr;
		}

		if (textureSet->pad12C > 0) {
			if (auto* form = RE::TESForm::LookupByID<RE::BGSTextureSet>(textureSet->pad12C)) {
				return form;
			}
		}

		return textureSet;
	}

	RE::BGSTextureSet* ResolveSeasonalSwap(RE::BGSTextureSet* textureSet)
	{
		using GetAsShaderTextureSet = RE::BSTextureSet*(RE::BGSTextureSet*);
		// The call in TESObjectLAND::SetupMaterial that Seasons of Skyrim redirects to its swap lookup.
		static const auto lookUpSwap = []() -> GetAsShaderTextureSet* {
			if (!IsSeasonsOfSkyrimLoaded())
				return nullptr;
			const auto target = Util::VersionedRelocation::GetCallTarget(REL::RelocationID(18368, 18791).address() + REL::Relocate(0x172, 0x174));
			if (!target) {
				logger::warn("Seasons of Skyrim land texture hook not found; LOD land keeps its unswapped textures");
				return nullptr;
			}
			return reinterpret_cast<GetAsShaderTextureSet*>(target);
		}();

		auto* swapped = textureSet && lookUpSwap ? lookUpSwap(textureSet) : nullptr;
		return swapped ? static_cast<RE::BGSTextureSet*>(swapped) : textureSet;
	}

	float GetSunVisibility(const RE::Sun* a_sun)
	{
		if (!a_sun || !a_sun->root || !a_sun->sunBaseNode || !a_sun->sunBase)
			return 0.0f;
		if (a_sun->root->GetFlags().any(RE::NiAVObject::Flag::kHidden) || a_sun->sunBaseNode->GetFlags().any(RE::NiAVObject::Flag::kHidden))
			return 0.0f;

		const auto property = skyrim_cast<RE::BSSkyShaderProperty*>(a_sun->sunBase->GetGeometryRuntimeData().shaderProperty.get());
		return property ? std::clamp(property->kBlendColor.alpha, 0.0f, 1.0f) : 0.0f;
	}

	float GetBillboardHalfTan(const RE::NiAVObject* a_billboard, const RE::NiPoint3& a_viewer, float a_fallback)
	{
		if (!a_billboard)
			return a_fallback;

		const auto& bound = a_billboard->worldBound;
		const float distance = bound.center.GetDistance(a_viewer);
		if (!std::isfinite(bound.radius) || !std::isfinite(distance) || bound.radius <= 0.0f || distance <= 0.0f)
			return a_fallback;

		// The bound sphere encloses the square billboard, so its half-width is radius / sqrt(2)
		return bound.radius * 0.70710678f / distance;
	}

	bool IsInterior()
	{
		return Snapshot::Core().noSky;
	}

	bool IsGameInterior()
	{
		auto tes = CS_ENGINE_READ(TES, RE::TES::GetSingleton());
		if (tes && !ShowsInterior(tes->interiorCell)) {
			if (auto worldSpace = tes->GetRuntimeData2().worldSpace) {
				if (!worldSpace->flags.any(RE::TESWorldSpace::Flag::kNoSky, RE::TESWorldSpace::Flag::kFixedDimensions)) {
					return false;
				}
			}
		}
		return true;
	}

	bool ShowsInterior(const RE::TESObjectCELL* a_cell)
	{
		// The world map opened in an interior draws a worldspace while the cell stays loaded. The engine clears its flag for that time.
		const auto* shaderState = CS_ENGINE_READ(ShaderManagerState, globals::game::smState);
		return a_cell && a_cell->IsInteriorCell() && (!shaderState || shaderState->interior);
	}

	RE::TESWorldSpace* GetLandDataWorldspace(RE::TESWorldSpace* worldSpace)
	{
		while (worldSpace && worldSpace->parentWorld && worldSpace->parentUseFlags.any(RE::TESWorldSpace::ParentUseFlag::kUseLandData))
			worldSpace = worldSpace->parentWorld;
		return worldSpace;
	}

	void ForEachGridCell(const std::function<void(RE::TESObjectCELL& cell, int32_t x, int32_t y)>& visit)
	{
		const auto tes = globals::game::tes;
		if (!tes || !tes->gridCells)
			return;
		const auto& gridCells = tes->gridCells;
		const int32_t length = static_cast<int32_t>(gridCells->length);
		const int32_t offsetX = tes->currentGridX - (length >> 1);
		const int32_t offsetY = tes->currentGridY - (length >> 1);
		for (int32_t y = 0; y < length; ++y) {
			for (int32_t x = 0; x < length; ++x) {
				RE::TESObjectCELL* cell = nullptr;
				if (REL::Module::IsAE() && REL::Module::IsAtLeast(SKSE::RUNTIME_SSE_1_7_99)) {
					// Skyrim 1.7 added a shared lock around the terrain-cell map lookup, as in UnifiedWater.
					static REL::Relocation<RE::BSReadWriteLock*> terrainCellMapLock{ REL::ID(564236) };
					const RE::BSReadLockGuard lock(*terrainCellMapLock);
					cell = gridCells->GetCell(x, y);
				} else {
					cell = gridCells->GetCell(x, y);
				}
				if (cell)
					visit(*cell, x + offsetX, y + offsetY);
			}
		}
	}

	void WorldToCell(const RE::NiPoint2& worldPos, int32_t& x, int32_t& y)
	{
		x = static_cast<int32_t>(floor(worldPos.x / 4096.0f));
		y = static_cast<int32_t>(floor(worldPos.y / 4096.0f));
	}

	void WorldToCell(const RE::NiPoint3& worldPos, int32_t& x, int32_t& y)
	{
		WorldToCell(RE::NiPoint2(worldPos.x, worldPos.y), x, y);
	}

	void ComputeFrustumPlanes(RE::NiFrustumPlanes& out, const RE::NiFrustum& viewFrustum, const RE::NiTransform& transform, float edgePadding)
	{
		const __m128 forward = _mm_set_ps(0.0f, transform.rotate.entry[2][0], transform.rotate.entry[1][0], transform.rotate.entry[0][0]);
		const __m128 up = _mm_set_ps(0.0f, transform.rotate.entry[2][1], transform.rotate.entry[1][1], transform.rotate.entry[0][1]);
		const __m128 right = _mm_set_ps(0.0f, transform.rotate.entry[2][2], transform.rotate.entry[1][2], transform.rotate.entry[0][2]);
		const __m128 translation = _mm_set_ps(0.0f, transform.translate.z, transform.translate.y, transform.translate.x);

		const __m128 nearPoint = _mm_add_ps(translation, _mm_mul_ps(forward, _mm_set1_ps(viewFrustum.fNear)));
		const __m128 farPoint = _mm_add_ps(translation, _mm_mul_ps(forward, _mm_set1_ps(viewFrustum.fFar)));

		auto setPlane = [&](int planeIndex, __m128 normal, __m128 point) {
			alignas(16) float components[4];
			_mm_store_ps(components, normal);
			out.cullingPlanes[planeIndex].normal = { components[0], components[1], components[2] };
			out.cullingPlanes[planeIndex].constant = _mm_cvtss_f32(_mm_dp_ps(normal, point, 0x71));
		};

		setPlane(0, forward, nearPoint);
		const __m128 backward = _mm_xor_ps(forward, _mm_set1_ps(-0.0f));
		setPlane(1, backward, farPoint);

		if (viewFrustum.bOrtho) {
			setPlane(2, right, _mm_add_ps(translation, _mm_mul_ps(right, _mm_set1_ps(viewFrustum.fLeft))));
			setPlane(3, _mm_xor_ps(right, _mm_set1_ps(-0.0f)), _mm_add_ps(translation, _mm_mul_ps(right, _mm_set1_ps(viewFrustum.fRight))));
			setPlane(4, _mm_xor_ps(up, _mm_set1_ps(-0.0f)), _mm_add_ps(translation, _mm_mul_ps(up, _mm_set1_ps(viewFrustum.fTop))));
			setPlane(5, up, _mm_add_ps(translation, _mm_mul_ps(up, _mm_set1_ps(viewFrustum.fBottom))));
		} else {
			// Normalize each side plane from the camera axis and frustum slope.
			auto setSidePlane = [&](int planeIndex, __m128 axis, float slope, float forwardSign, float axisSign) {
				const float inverseLength = 1.0f / std::sqrt(slope * slope + 1.0f);
				const __m128 normal = _mm_add_ps(
					_mm_mul_ps(forward, _mm_set1_ps(forwardSign * slope * inverseLength)),
					_mm_mul_ps(axis, _mm_set1_ps(axisSign * inverseLength)));
				setPlane(planeIndex, normal, translation);
			};

			setSidePlane(2, right, viewFrustum.fLeft, -1.0f, +1.0f);
			setSidePlane(3, right, viewFrustum.fRight, +1.0f, -1.0f);
			setSidePlane(4, up, viewFrustum.fTop, +1.0f, -1.0f);
			setSidePlane(5, up, viewFrustum.fBottom, -1.0f, +1.0f);
		}

		out.activePlanes = RE::NiFrustumPlanes::ActivePlane(0x3F);

		for (int planeIndex = RE::NiFrustumPlanes::Planes::kLeft; planeIndex <= RE::NiFrustumPlanes::Planes::kBottom; planeIndex++)
			out.cullingPlanes[planeIndex].constant -= edgePadding;
	}

	bool IsSphereInFrustum(const RE::NiFrustumPlanes& frustum, const RE::NiPoint3& center, float radius)
	{
		return std::ranges::all_of(frustum.cullingPlanes, [&](const RE::NiPlane& plane) {
			return plane.normal.Dot(center) - plane.constant >= -radius;
		});
	}
}  // namespace Util
