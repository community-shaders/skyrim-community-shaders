// ImageSpace's entry points (ImageSpace.h).

#include "RenderGraph/Engine/ImageSpace/ImageSpace.h"
#include "RenderGraph/Engine/ImageSpace/StepSource.h"
#include "RenderGraph/Engine/ImageSpace/ChainSteps.h"
#include "RenderGraph/Engine/ImageSpace/Core.h"
#include "RenderGraph/Engine/ImageSpace/Draws.h"
#include "RenderGraph/Engine/ImageSpace/Hooks.h"
#include "RenderGraph/Engine/ImageSpace/MenuSteps.h"
#include "RenderGraph/Engine/ImageSpace/NativePost.h"
#include "RenderGraph/Engine/ImageSpace/NativeSteps.h"
#include "RenderGraph/Engine/ImageSpace/StartSteps.h"
#include "RenderGraph/Engine/ImageSpace/Steps.h"
#include "RenderGraph/Engine/ImageSpace/WorldSteps.h"
#include "Features/UnifiedWater.h"
#include "Features/VolumetricLighting/ORGVolumetricLighting.h"
#include "Globals.h"
#include "RenderGraph/Engine/Engine.h"
#include "RenderGraph/Engine/ImageSpace/ImageSpaceBlock.h"
#include "RenderGraph/Engine/Native/Native.h"
#include "RenderGraph/Engine/Native/WaterEffects.h"
#include "RenderGraph/Engine/TonemapAnchor.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/Frame/PostChain.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "RenderGraph/RunGate.h"
#include "Utils/Logging.h"

#include <Render/LatchBlock.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <functional>
#include <memory>
#include <span>
#include <string_view>
#include <utility>

namespace RenderGraph::Engine::ImageSpace
{
	void Setup()
	{
		auto& state = IS();
		if (!Engine::GraphMode() || state.on)
			return;
		if (!state.installed)
			RenderGraph::Fatal("ImageSpace", "its hooks are not installed");
		auto* host = RenderGraphRuntime::Get().Host();
		if (!host || !RenderGraphRuntime::Get().IsActive())
			RenderGraph::Fatal("ImageSpace", "the render graph is not active");
		// Without this header, older staged shaders compile their D3D11 cbuffers under DXC and every pipeline fails.
		if (std::error_code error; !std::filesystem::exists(std::filesystem::path(RenderGraphRuntime::kShaderDirectory) / "Common/OrgEngineConstants.hlsli", error))
			RenderGraph::Fatal("ImageSpace", "Data/Shaders has no Common/OrgEngineConstants.hlsli: the staged shaders predate the ORG builds of ISHDR, ISBlur and the VL composite");
		state.heldSources.Clear();
		for (std::size_t i = 0; i < kEffects.size(); ++i) {
			state.fallbacks[i] = std::make_unique<Util::ReasonLog>(fmt::format("[ORG] ImageSpace: {} is not taken", kEffects[i].effectName));
		}
		// Hooked here, not at Install. Legacy Graphics Compatibility checks the original vfunc at load, and this wraps its patch.
		InstallSlotHooks();
		// Every ImageSpace draw is a CS stage step, so every stage with ImageSpace steps must run.
		const auto epochs = FrameAnchors::SegmentEpochs();
		const auto runs = [&](Frame::SegmentId a_stage) {
			return std::ranges::find(epochs, RenderGraphRuntime::EpochOf(RenderGraphRuntime::StageSegment(static_cast<std::uint32_t>(a_stage)))) != epochs.end();
		};
		if (!Frame::PostChain::On() || !runs(Frame::SegmentId::Post) || !runs(Frame::SegmentId::Deferred) || !runs(Frame::SegmentId::Start) || !runs(Frame::SegmentId::Ui))
			RenderGraph::Fatal("ImageSpace", "not every CS stage with ImageSpace steps runs in this mode");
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
		// Make the flow map now if the engine has not, so the flow copies' pass can name it at registration.
		// Unified Water puts its own flow map in the slot at DataLoaded, which comes later. Ours would then be a second
		// texture under the published id, which is fatal. So the build publishes Unified Water's when it first sees it.
		if (EffectNamed("ISCopySubRegionCS") >= 0 && !globals::features::unifiedWater.loaded) {
			MakeFlowMap();
			PublishFlowMap();
			RaiseShape("ImageSpace::Setup, the flow map");
		}
		// The first revision registers the clients the engine is ready for, so the build is ready for the main menu.
		DeclareSteps();
	}

	void OnEndOfFrame(bool a_begin, std::int32_t a_source, std::int32_t a_final)
	{
		auto& chain = Chain();
		if (!IS().on || !chain.group.Registered()) {
			chain.inEndOfFrame = false;
			return;
		}
		if (a_begin) {
			// Earlier draws belong to the stage's earlier steps, so their batch runs first.
			if (Usable())
				Flush();
			CheckEndOfFrame(a_source, a_final);
			chain.copyDrawn = false;
			chain.scratchWritten = false;
			chain.taaRouted = false;
			chain.inEndOfFrame = true;
		} else {
			chain.inEndOfFrame = false;
			OpenThrough();
			if (std::exchange(chain.captureFrame, false))
				OpenCapture();
		}
	}

	void OnFrameBegin()
	{
		// After the revision's adoption, so a change is a later revision's.
		NativePost::RenderScreenshots();
		if (!Usable())
			return;
		NoteWorldBegin();
		NativePost::ReadA();
		// The engine makes its ImageSpace manager, effects and blend states after CS's setup, with no hook of ours. Until it has,
		// each Begin raises the shape. Then the hooks raise what changes.
		auto& state = IS();
		if (!state.shapeMade) {
			RaiseShape("ImageSpace at Begin, until the engine has made its ImageSpace");
			const auto shape = RaisedShape();
			state.shapeMade = shape.effects > 0 && shape.states == kShapeBlends.size();
		}
	}

	void OnTargetsResized()
	{
		// The hooks raise the shape only when RenderSSAO or the HDR effect next runs, after the revision with the new targets started.
		// A build of that revision would pair the new kSAO_CAMERAZ with the old level count and name a mip it no longer has.
		if (Usable())
			RaiseShape("ImageSpace: the engine's targets were resized");
	}

	void OnMenuEndOfFrame(bool a_begin, std::int32_t a_source, std::int32_t a_final)
	{
		auto& menu = Menu();
		if (!IS().on) {
			menu.inEndOfFrame = false;
			return;
		}
		menu.inEndOfFrame = a_begin;
		menu.source = a_begin ? a_source : -1;
		menu.final = a_begin ? a_final : -1;
	}

	bool MenuSceneHdr(std::int32_t a_source, std::int32_t a_final)
	{
		if (!IS().on)
			return false;
		return NativePost::RunMenuHdr(a_source, a_final);
	}

	bool LocalMapEffect(float a_texelX, float a_texelY)
	{
		return IS().on && NativePost::RunLocalMap(a_texelX, a_texelY);
	}

	std::string_view AdaptedLuminanceOf(const ID3D11ShaderResourceView* a_view)
	{
		return AdaptedLuminanceIdOf(a_view);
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
		return { .twins = twins, .format = Chain().adapt[0].format, .engineTarget = AdaptedEngineTargetOf(Frame::PostChain::LuminanceParity()) };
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
		a_out = {};
		a_out.input = ImportOf(ImportOfName(RE::RENDER_TARGET::kMAIN));
		a_out.output = ImportOf(ImportOfName(chain.final));
		a_out.inputFormat = RtvFormatOf(RE::RENDER_TARGET::kMAIN, a_out.input);
		a_out.outputFormat = RtvFormatOf(chain.final, a_out.output);
		a_out.chain = true;
		return a_out.input && a_out.output;
	}

	void WorldPostProcess(std::uint32_t a_target, const std::function<void()>& a_engine)
	{
		// Native never enters the engine's body, unless another mod hooks it. Its steps' families decide themselves whether CS draws them.
		// VL's render comes first: Main::Draw ran it before RenderPostProcess, whose reads take its activity, colour and targets.
		if (RenderGraph::Engine::Native::Active() && NativePost::Native(NativePost::Family::kPost)) {
			ORGVolumetricLighting::Get().RenderNative();
			NativePost::ReadB();
			NativePost::RunNativeBody(a_target);
			return;
		}
		NativePost::ReadB();
		const auto& f = NativePost::R().frame;
		if (IS().on && f.readB && Chain().group.Registered() && NativePost::Native(NativePost::Family::kPost)) {
			NativePost::RunBody(a_target);
			return;
		}
		a_engine();
	}

	void NativeReflections()
	{
		if (NativePost::WorldNative(NativePost::Family::kReflections))
			NativePost::RunReflections();
	}

	void NativeWaterBlend()
	{
		// The blend object is ImageSpaceManager +0x200; the engine blends kWATER_1's parity (0x58) into kMAIN.
		const auto base = NativePost::ManagerBase();
		if (base && NativePost::WorldNative(NativePost::Family::kWaterBlend))
			(void)NativePost::RunWaterBlend(NativePost::Field<void*>(base, 0x200), 0x58, 1);
	}

	void StageNativeWater(const Native::WaterEffects::Work& a_work)
	{
		NativeStart::Stage(a_work);
	}

	void WorldEndOfFrame(std::int32_t a_source, std::int32_t a_final, const std::function<void()>& a_engine)
	{
		if (!IS().on) {
			a_engine();
			return;
		}
		EofFamily(a_source, a_final, a_engine);
	}

	bool TaaResetDue()
	{
		return NativePost::TaaResetDue();
	}

	const GameInputs* SnapshotInputs()
	{
		const auto* block = NativePost::NativeBlock();
		return block ? &block->inputs : nullptr;
	}

	bool SaveScreenshotDue()
	{
		const auto* block = NativePost::NativeBlock();
		return block && block->saveShots != NativePost::g_saveShotsDone.load(std::memory_order_relaxed);
	}

	const WorldSettings* SnapshotWorld()
	{
		const auto* block = NativePost::NativeBlock();
		return block ? &block->world : nullptr;
	}

	bool SceneInMain()
	{
		const auto& chain = Chain();
		return IS().on && chain.group.Registered() && chain.inEndOfFrame;
	}

	const char* BuildTintRows(const void* a_param, TintRows& a_out)
	{
		a_out = {};
		// The manager's own lookup, not ShaderOf's cache, which the render thread fills.
		auto* manager = RE::ImageSpaceManager::GetSingleton();
		const std::uint32_t index = RE::ImageSpaceManager::GetCurrentIndex(Effects::ISAlphaBlend);
		if (!manager || index >= manager->effects.free_idx() || index >= manager->effects.capacity())
			return "the ImageSpace manager has no ISAlphaBlend effect yet";
		const auto* shader = static_cast<const RE::BSImagespaceShader*>(manager->effects[static_cast<decltype(manager->effects)::size_type>(index)]);
		if (!shader)
			return "the ImageSpace manager has no ISAlphaBlend effect yet";
		NativeSteps::Rows rows;
		if (const char* why = NativeSteps::BuildRows(*shader, a_param, rows))
			return why;
		std::memcpy(a_out.bytes.data(), rows.bytes.data(), sizeof(a_out.bytes));
		a_out.size = rows.size;
		std::memcpy(a_out.offsets.data(), rows.offsets.data(), sizeof(a_out.offsets));
		a_out.count = rows.count;
		return nullptr;
	}

	bool StageFaceTint(const std::array<ID3D11ShaderResourceView*, 16>& a_masks, const TintRows& a_rows)
	{
		if (!Usable())
			return false;
		const auto effect = EffectIndexOf(Effects::ISAlphaBlend);
		if (effect < 0)
			return false;
		auto& state = IS();
		const auto before = state.taken;
		EnterScope(ScopeKind::Effect);
		NativeSteps::Rows rows;
		std::memcpy(rows.bytes.data(), a_rows.bytes.data(), sizeof(a_rows.bytes));
		rows.size = a_rows.size;
		std::memcpy(rows.offsets.data(), a_rows.offsets.data(), sizeof(a_rows.offsets));
		rows.count = a_rows.count;
		StepSource::SetRows(rows);
		{
			const ArmedStep armed(static_cast<std::size_t>(effect), nullptr);
			NativeSteps::Get().masks = &a_masks;
			(void)TakeMenuStep(static_cast<std::size_t>(effect), false, {});
		}
		LeaveScope();
		return state.taken != before;
	}
}
