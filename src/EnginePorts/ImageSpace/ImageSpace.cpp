#include "EnginePorts/ImageSpace/ImageSpace.h"
#include "EnginePorts/ImageSpace/ChainSteps.h"
#include "EnginePorts/ImageSpace/Core.h"
#include "EnginePorts/ImageSpace/Draws.h"
#include "EnginePorts/ImageSpace/Hooks.h"
#include "EnginePorts/ImageSpace/ImageSpaceBlock.h"
#include "EnginePorts/ImageSpace/MenuSteps.h"
#include "EnginePorts/ImageSpace/NativePost.h"
#include "EnginePorts/ImageSpace/NativeSteps.h"
#include "EnginePorts/ImageSpace/PostChain.h"
#include "EnginePorts/ImageSpace/Steps.h"
#include "EnginePorts/ImageSpace/WorldSteps.h"
#include "EnginePorts/TonemapAnchor.h"
#include "Features/ViewAtmosphere.h"
#include "Globals.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/Native/Native.h"
#include "RenderGraph/Native/WaterEffects.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "RenderGraph/RunGate.h"
#include "Snapshot/EngineReads.h"
#include "Utils/Logging.h"

#include <Render/LatchBlock.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <utility>

namespace RenderGraph::Engine::ImageSpace
{
	void Setup()
	{
		auto& state = IS();
		if (state.on)
			return;
		auto* host = RenderGraphRuntime::Get().Host();
		if (!host || !RenderGraphRuntime::Get().IsActive())
			RenderGraph::Fatal("ImageSpace", "the render graph is not active");
		// Every ImageSpace shader includes this header, so without it every pipeline fails.
		if (std::error_code error; !std::filesystem::exists(std::filesystem::path(RenderGraphRuntime::kShaderDirectory) / "Common/OrgEngineConstants.hlsli", error))
			RenderGraph::Fatal("ImageSpace", "Data/Shaders has no Common/OrgEngineConstants.hlsli. The installed shaders are incomplete: reinstall Community Shaders");
		state.heldSources.Clear();
		for (std::size_t p = 0; p < state.post.size(); ++p) {
			auto& client = state.post[p];
			client.id = kPostIds[p];
			client.gate = RunGate::Create(client.id, kGateEntries);
			client.latch = org::LatchBlock::Create(fmt::format("{}::ConstantsAt", client.id), kGateEntries * kLatchStride);
		}
		if (!std::ranges::all_of(state.post, [](const PostClient& a_client) { return a_client.gate && a_client.latch; }))
			RenderGraph::Fatal("ImageSpace", "a step client's run gate or latch could not be made");
		state.on = true;
		// Before the declarations, which read it.
		RaiseShape("ImageSpace::Setup");
		logger::info("[ORG] ImageSpace: on; every covered effect; every ImageSpace draw is a CS step's pass");
		// So the build is ready for the main menu.
		DeclareSteps();
	}

	void OnEndOfFrame(bool a_begin, std::int32_t a_final)
	{
		auto& chain = Chain();
		if (!IS().on || !chain.group.Registered()) {
			chain.inEndOfFrame = false;
			return;
		}
		if (a_begin) {
			// Earlier draws belong to earlier steps, so their batch runs first.
			if (Usable())
				Flush();
			// In a frozen world's capture frame the engine's target is kMENUBG. CS's chain still ends in the final target, and its last pass copies
			// that.
			const auto& frame = Frame::Driver::Current();
			chain.captureFrame = frame.kind == Frame::Kind::FrozenWorld && frame.capture && a_final == RE::RENDER_TARGET::kMENUBG;
			chain.scratchWritten = false;
			chain.scratchRead = false;
			chain.inEndOfFrame = true;
		} else {
			chain.inEndOfFrame = false;
			OpenThrough();
			const auto& frame = Frame::Driver::Current();
			if (frame.kind == Frame::Kind::FrozenWorld && frame.capture)
				PostChain::MenuBackground().Expect();
			if (std::exchange(chain.captureFrame, false))
				OpenCapture();
		}
	}

	void OnFrameBegin()
	{
		if (!Usable())
			return;
		NoteWorldBegin();
		NativePost::ReadA();
		// The engine makes its manager, effects and blend states after CS's setup, with no hook of ours.
		auto& state = IS();
		if (!state.shapeMade) {
			RaiseShape("ImageSpace at Begin, until the engine has made its ImageSpace");
			const auto shape = RaisedShape();
			state.shapeMade = shape.effects > 0 && shape.states == kShapeBlends.size();
		} else if (MadeEffects() != RaisedShape().effects) {
			RaiseShape("ImageSpace at Begin: the engine made an effect");
		} else if (TaaWaterNow() != RaisedShape().taaWater) {
			RaiseShape("ImageSpace at Begin: TAA's water form changed");
		} else if (LdrSlotsNow() != RaisedShape().ldrSlots) {
			RaiseShape("ImageSpace at Begin: the blurs moved to the other side of the tonemap");
		} else if (SaoWanted() != RaisedShape().sao) {
			RaiseShape("ImageSpace at Begin: the SAO was switched");
		} else if (SaoHalfNow() != RaisedShape().saoHalf) {
			RaiseShape("ImageSpace at Begin: the SAO's size changed");
		}
	}

	void OnTargetsResized()
	{
		// The hooks would raise the shape only after the revision with the new targets started, whose build would have the old luminance level count.
		if (Usable())
			RaiseShape("ImageSpace: the engine's targets were resized");
	}

	std::optional<MenuOverride> ReadMenuOverride()
	{
		const auto* manager = CS_ENGINE_READ(ImageSpace, RE::ImageSpaceManager::GetSingleton());
		const RE::ImageSpaceBaseData* const data = manager ? manager->GetOverrideBaseData() : nullptr;
		if (!data)
			return std::nullopt;
		MenuOverride values;
		static_assert(sizeof(values) <= sizeof(*data));
		std::memcpy(values.data(), data, sizeof(values));
		return values;
	}

	Compat::LocalMapLook MapMenuLook()
	{
		const auto* block = NativePost::NativeBlock();
		return block ? block->mapLook : Compat::LocalMapLook{};
	}

	std::string_view AdaptedLuminanceId()
	{
		const auto& state = NativePost::R().state;
		return state.adapted ? kAdaptedIds[static_cast<std::size_t>(state.lumParity)] : std::string_view{};
	}

	void NoteAdaptedLuminanceWritten()
	{
		NativePost::R().state.adapted = true;
	}

	std::span<const std::string_view> AdaptedLuminanceIds()
	{
		return kAdaptedIds;
	}

	AdaptedLuminancePair AdaptedLuminanceTargets()
	{
		const auto twins = AdaptedPairOf();
		if (!twins[0] || !twins[1])
			return {};
		return { .twins = twins, .format = Chain().adapt[0].format };
	}

	bool ChainTonemapTargets(TonemapTargets& a_out)
	{
		return Chain().inHdr && ChainSceneTargets(a_out);
	}

	bool ChainSceneTargets(TonemapTargets& a_out)
	{
		const auto& chain = Chain();
		if (!IS().on || !chain.group.Registered() || !chain.inEndOfFrame)
			return false;
		// From the build the frame runs, not the newest one.
		const auto held = chain.group.Held(1);
		if (!held)
			return false;
		const auto final = held->key.Final();
		a_out = {};
		a_out.input = ImportOf(kDisplayMain);
		a_out.output = ImportOf(ImportOfName(final));
		a_out.inputFormat = RtvFormatOf(kDisplayMain, a_out.input);
		a_out.outputFormat = RtvFormatOf(final, a_out.output);
		a_out.chain = true;
		return a_out.input && a_out.output;
	}

	void WorldPostProcess(std::uint32_t a_target)
	{
		NativePost::ReadB();
		NativePost::RunNativeBody(a_target);
	}

	const GameInputs* SnapshotInputs()
	{
		const auto* block = NativePost::NativeBlock();
		return block ? &block->inputs : nullptr;
	}

	bool SaveScreenshotDue()
	{
		const auto* block = NativePost::NativeBlock();
		if (!block)
			return false;
		auto& shot = NativePost::SaveShot();
		shot.RequestUpTo(block->saveShots);
		return shot.Due();
	}

	const WorldSettings* SnapshotWorld()
	{
		const auto* block = NativePost::NativeBlock();
		return block ? &block->world : nullptr;
	}

	bool SaoDraws(const WorldSettings& a_world)
	{
		return a_world.saoOn && Frame::Vars::Adopted(Frame::Vars::EngineImageSpace()).sao;
	}

	bool WorldCompositeDraws(const WorldSettings& a_world)
	{
		// ISSAOComposite.hlsl's terms, without which it only copies. SSR is added only where the normals target's z is 0 and
		// its w is not, which no pixel has: the deferred composite writes both as 0, and the water's mask, drawn after it, has w 0.
		if (SaoDraws(a_world))
			return true;
		// Atmosphere and Fog's composite after the water takes the fog over (SharedData::PostWaterComposite).
		return a_world.saoFog && a_world.portalFog && !globals::features::viewAtmosphere.CompositeEnabled();
	}

	bool SceneInMain()
	{
		const auto& chain = Chain();
		return IS().on && chain.group.Registered() && chain.inEndOfFrame;
	}

	const char* BuildTintRows(const void* a_param, StepRows& a_out)
	{
		a_out = {};
		// Not ShaderOf: the render thread fills its cache.
		const auto* shader = ManagerShader(Effects::ISAlphaBlend);
		if (!shader)
			return "the ImageSpace manager has no ISAlphaBlend effect yet";
		return NativeSteps::BuildRows(*shader, a_param, a_out);
	}

	bool StageFaceTint(const std::array<ID3D11ShaderResourceView*, 16>& a_masks, const StepRows& a_rows)
	{
		if (!Usable())
			return false;
		auto& state = IS();
		const auto before = state.taken;
		EnterScope();
		StageMenuKey({ WorldScope::MenuCopy, Effects::ISAlphaBlend }, { .rows = a_rows, .sources = &a_masks });
		LeaveScope();
		return state.taken != before;
	}
}
