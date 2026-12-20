#include "AutoDynamicResolutionFix.h"

#include "Globals.h"
#include "Snapshot/EngineReads.h"
#include "RenderGraph/Native/Native.h"
#include "Utils/VersionedRelocation.h"

namespace
{
	// Main::DrawFrame's auto-scale step, as SE 1.5.97 and AE 1.6.1170 encode it. It is found by scanning, so its offset may differ:
	//   CMP byte ptr [bEnableAutoDynamicResolution], 0; JZ skip; LEA RCX, [renderer]; CALL scale; UCOMISS XMM0, XMM6; JZ skip;
	//   MOVAPS XMM1, XMM0; LEA RCX, [state]; CALL apply
	constexpr auto ScaleStep = REL::make_pattern<
		"80 3D ?? ?? ?? ?? 00 74 ?? 48 8D 0D ?? ?? ?? ?? E8 ?? ?? ?? ?? 0F 2E C6 74 ?? 0F 28 C8 48 8D 0D ?? ?? ?? ?? E8 ?? ?? ?? ??">();
	constexpr std::uintptr_t ScaleStepSize = 41;
	constexpr std::uintptr_t ApplyCallOffset = 36;
	// The step sits about 0x5CB (SE) to 0x636 (AE) bytes into the function.
	constexpr std::uintptr_t ScanLength = 0x1000;
}

void AutoDynamicResolutionFix::Install()
{
	const auto drawFrame = REL::RelocationID(35556, 36555).address();

	const auto setDrs = drawFrame + 0x2D;
	if (Util::VersionedRelocation::GetCallTarget(setDrs))
		REL::safe_write(setDrs, REL::NOP5, sizeof(REL::NOP5));
	else
		logger::warn("[Engine Fixes] {}: no call at Main::DrawFrame+0x2D (another mod removed it, or an unverified runtime)", GetName());

	for (std::uintptr_t offset = 0; offset + ScaleStepSize <= ScanLength; ++offset) {
		if (!REL::verify_code(drawFrame + offset, ScaleStep))
			continue;
		REL::safe_write(drawFrame + offset + ApplyCallOffset, REL::NOP5, sizeof(REL::NOP5));
		logger::info("[Engine Fixes] {}: removed the auto-scale step at Main::DrawFrame+{:#x}", GetName(), offset + ApplyCallOffset);
		return;
	}
	logger::warn("[Engine Fixes] {}: Main::DrawFrame's auto-scale step not found; bEnableAutoDynamicResolution is still cleared", GetName());
}

void AutoDynamicResolutionIniFix::Install()
{
	// The setting's storage is the global Main::DrawFrame tests (SE 508794 / AE 380760).
	auto* global = reinterpret_cast<bool*>(REL::RelocationID(508794, 380760).address());
	auto* setting = CS_ENGINE_READ(Ini, Other, RE::GetINISetting("bEnableAutoDynamicResolution:Display"));
	if (!setting)
		logger::warn("[Engine Fixes] {}: bEnableAutoDynamicResolution:Display not found; clearing its global directly", GetName());
	else if (reinterpret_cast<bool*>(&setting->data.b) != global)
		logger::warn("[Engine Fixes] {}: bEnableAutoDynamicResolution:Display is not stored at its known global; clearing both", GetName());
	if (setting) {
		if (setting->data.b)
			logger::info("[Engine Fixes] {}: bEnableAutoDynamicResolution was set in the INI; cleared", GetName());
		setting->data.b = false;
	}
	*global = false;

	LogEngineState("game data loaded");
	if (RenderGraph::Engine::Native::Active()) {
		auto& data = CS_ENGINE_READ(GraphicsState, Other, globals::game::graphicsState)->GetRuntimeData();
		if (data.dynamicResolutionWidthRatio != 1.0f || data.dynamicResolutionHeightRatio != 1.0f ||
			data.dynamicResolutionPreviousWidthRatio != 1.0f || data.dynamicResolutionPreviousHeightRatio != 1.0f) {
			logger::warn("[Engine Fixes] {}: the engine's dynamic resolution ratios are not 1 in native mode; setting them to 1", GetName());
			data.dynamicResolutionWidthRatio = data.dynamicResolutionHeightRatio = 1.0f;
			data.dynamicResolutionPreviousWidthRatio = data.dynamicResolutionPreviousHeightRatio = 1.0f;
		}
	}
}

void AutoDynamicResolutionIniFix::LogEngineState(std::string_view a_when)
{
	const auto* state = CS_ENGINE_READ(GraphicsState, Other, globals::game::graphicsState);
	if (!state)
		return;
	const auto& data = state->GetRuntimeData();
	logger::info("[Engine Fixes] engine dynamic resolution at {}: ratios {}x{}, previous {}x{}, lock {}", a_when, data.dynamicResolutionWidthRatio,
		data.dynamicResolutionHeightRatio, data.dynamicResolutionPreviousWidthRatio, data.dynamicResolutionPreviousHeightRatio,
		static_cast<int>(data.dynamicResolutionLock));
}
