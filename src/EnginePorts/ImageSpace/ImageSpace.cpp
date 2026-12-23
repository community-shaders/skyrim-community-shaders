// ImageSpace's entry points (ImageSpace.h).

#include "EnginePorts/ImageSpace/ImageSpace.h"
#include "EnginePorts/ImageSpace/StepSource.h"
#include "EnginePorts/ImageSpace/ChainSteps.h"
#include "EnginePorts/ImageSpace/Core.h"
#include "EnginePorts/ImageSpace/Draws.h"
#include "EnginePorts/ImageSpace/Hooks.h"
#include "EnginePorts/ImageSpace/MenuSteps.h"
#include "EnginePorts/ImageSpace/NativePost.h"
#include "EnginePorts/ImageSpace/NativeSteps.h"
#include "EnginePorts/ImageSpace/StartSteps.h"
#include "EnginePorts/ImageSpace/Steps.h"
#include "EnginePorts/ImageSpace/WorldSteps.h"
#include "Features/ViewAtmosphere.h"
#include "Features/VolumetricLighting/ORGVolumetricLighting.h"
#include "Globals.h"
#include "EnginePorts/Engine.h"
#include "EnginePorts/ImageSpace/ImageSpaceBlock.h"
#include "RenderGraph/Native/Native.h"
#include "RenderGraph/Native/WaterEffects.h"
#include "EnginePorts/TonemapAnchor.h"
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
		// Every ImageSpace draw is a CS stage step, so every stage with ImageSpace steps must run.
		const auto epochs = FrameAnchors::SegmentEpochs();
		const auto runs = [&](Frame::SegmentId a_stage) {
			return std::ranges::find(epochs, RenderGraphRuntime::EpochOf(RenderGraphRuntime::StageSegment(static_cast<std::uint32_t>(a_stage)))) != epochs.end();
		};
		if (!runs(Frame::SegmentId::Deferred) || !runs(Frame::SegmentId::PreDepth) || !runs(Frame::SegmentId::Ui))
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
		// Unified Water puts its own flow map in the slot at DataLoaded. No pass writes that one, so it is never published and the
		// water draws read it by its view, as any file texture. It can fail to get one, and publishing ends with the first graph
		// build, so this map is made for it too: with the slot empty the engine would make one that no graph knows.
		if (EffectNamed("ISCopySubRegionCS") >= 0) {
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
			chain.scratchWritten = false;
			chain.taaRouted = false;
			chain.inEndOfFrame = true;
		} else {
			chain.inEndOfFrame = false;
			OpenThrough();
			const auto& frame = Frame::Driver::Current();
			if (frame.kind == Frame::Kind::FrozenWorld && frame.capture)
				Frame::PostChain::MenuBackground().Expect();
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
		} else if (TaaWaterNow() != RaisedShape().taaWater) {
			RaiseShape("ImageSpace at Begin: TAA's water form changed");
		} else if (SaoWanted() != RaisedShape().sao) {
			RaiseShape("ImageSpace at Begin: the SAO was switched");
		}
	}

	void OnTargetsResized()
	{
		// The hooks raise the shape only when RenderSSAO or the HDR effect next runs, after the revision with the new targets started.
		// A build of that revision would pair the new kSAO_CAMERAZ with the old level count and name a mip it no longer has.
		if (Usable())
			RaiseShape("ImageSpace: the engine's targets were resized");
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
		a_out.input = ImportOf(kDisplayMain);
		a_out.output = ImportOf(ImportOfName(chain.final));
		a_out.inputFormat = RtvFormatOf(kDisplayMain, a_out.input);
		a_out.outputFormat = RtvFormatOf(chain.final, a_out.output);
		a_out.chain = true;
		return a_out.input && a_out.output;
	}

	void WorldPostProcess(std::uint32_t a_target)
	{
		CheckOtherPluginsHooksOnce();
		// VL's render comes first: Main::Draw ran it before RenderPostProcess, whose reads take its activity, colour and targets.
		ORGVolumetricLighting::Get().RenderNative();
		NativePost::ReadB();
		NativePost::RunNativeBody(a_target);
	}

	void NativeReflections()
	{
		if (NativePost::HasWorld("the reflections pass"))
			NativePost::RunReflections();
	}

	void NativeWaterBlend()
	{
		if (NativePost::ManagerBase() && NativePost::HasWorld("the water blend"))
			NativePost::RunWaterBlend();
	}

	void StageNativeWater(const Native::WaterEffects::Work& a_work, Native::WaterEffects::Simulation& a_simulation)
	{
		NativeStart::Stage(a_work, a_simulation);
	}

	void WorldEndOfFrame(std::int32_t a_source, std::int32_t a_final)
	{
		NativePost::ReadEndOfFrame();
		if (NativePost::HasFrame("the end-of-frame effects"))
			NativePost::RunEndOfFrame(a_source, a_final);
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
		// ISSAOComposite.hlsl's terms. Its snow term is off (CompositeInputs' row 5), and it adds SSR only where the normals target's z is 0
		// and its w is not: the deferred composite writes both as 0 everywhere, and only the water's mask, with w 0, is drawn after it.
		// Without SAO and fog the engine only copies.
		if (SaoDraws(a_world))
			return true;
		// With the fog in Atmosphere and Fog's composite after the water, the shader leaves it out (SharedData::PostWaterComposite).
		return a_world.saoFog && a_world.portalFog && (a_world.sparkleOnly || !globals::features::viewAtmosphere.CompositeEnabled());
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
