// The scopes that end in a batch, the shape the steps register for, and the error for a draw without a step.

#include "EnginePorts/ImageSpace/Draws.h"
#include "EnginePorts/ImageSpace/ChainSteps.h"
#include "EnginePorts/ImageSpace/Core.h"
#include "EnginePorts/ImageSpace/MenuSteps.h"
#include "EnginePorts/ImageSpace/NativePost.h"
#include "EnginePorts/ImageSpace/NativeSteps.h"
#include "EnginePorts/ImageSpace/PostChain.h"
#include "EnginePorts/ImageSpace/StartSteps.h"
#include "EnginePorts/ImageSpace/Steps.h"
#include "EnginePorts/ImageSpace/WorldSteps.h"
#include "Globals.h"
#include "RenderGraph/Frame/TapErrors.h"
#include "RenderGraph/Frame/Variables.h"
#include "RenderGraph/FrameAnchors.h"
#include "Snapshot/EngineReads.h"
#include "State.h"
#include "Utils/Logging.h"

#include <array>
#include <cstdint>
#include <string>
#include <string_view>

namespace RenderGraph::Engine::ImageSpace
{
	namespace
	{
		Frame::Vars::ImageSpaceShape EngineShapeNow()
		{
			Frame::Vars::ImageSpaceShape shape;
			shape.effects = MadeEffects();
			// The manager is not made yet.
			if (!shape.effects)
				return shape;
			shape.luminanceLevels = PostChain::LuminanceLevels();
			shape.taaWater = TaaWaterNow();
			shape.ldrSlots = LdrSlotsNow();
			shape.sao = SaoWanted();
			shape.saoHalf = SaoHalfNow();
			WaterShapeNow(shape);
			for (const auto blend : kShapeBlends) {
				D3D11_BLEND_DESC desc{};
				shape.states += BlendDescOf(blend, desc) ? 1u : 0u;
			}
			return shape;
		}
	}

	void WaterShapeNow(Frame::Vars::ImageSpaceShape& a_shape)
	{
		a_shape.displacementSize = 0;
		if (auto* displacement = REX::W32::AsReal(CS_ENGINE_READ(Renderer, globals::game::renderer)->GetRuntimeData().renderTargets[RE::RENDER_TARGET::kWATER_DISPLACEMENT].texture)) {
			D3D11_TEXTURE2D_DESC desc{};
			displacement->GetDesc(&desc);
			a_shape.displacementSize = desc.Width;
		}
	}

	std::uint32_t MadeEffects()
	{
		std::uint32_t made = 0;
		for (std::size_t i = 0; i < kEffects.size(); ++i)
			made += ShaderOf(i) ? 1u : 0u;
		return made;
	}

	bool TaaWaterNow()
	{
		// Without inputs in the snapshot the last raised value stays.
		const auto* inputs = SnapshotInputs();
		return inputs && inputs->read ? inputs->taaWater : RaisedShape().taaWater;
	}

	bool LdrSlotsNow()
	{
		const auto* inputs = SnapshotInputs();
		return inputs && inputs->read ? inputs->usesLdr : RaisedShape().ldrSlots;
	}

	bool SaoWanted()
	{
		// Without world settings, as on a loading screen, the last raised value stays.
		const auto* world = SnapshotWorld();
		return world ? world->saoOn : RaisedShape().sao;
	}

	bool SaoHalfNow()
	{
		const auto* world = SnapshotWorld();
		return world ? world->saoHalf : RaisedShape().saoHalf;
	}

	void RaiseShape(std::string_view a_writer)
	{
		const auto shape = EngineShapeNow();
		if (!Frame::Vars::Set(Frame::Vars::EngineImageSpace(), shape, a_writer))
			return;
		logger::info(
			"[ORG] ImageSpace: the engine's shape changed ({}): luminance {}, displacement {}, effects {}, states {}, "
			"TAA water {}, blurs after the tonemap {}, SAO on {}, at half size {}",
			a_writer, shape.luminanceLevels, shape.displacementSize, shape.effects, shape.states,
			shape.taaWater, shape.ldrSlots, shape.sao, shape.saoHalf);
		// So the composites' programs build before their first revision.
		WantMenuPrograms(shape);
	}

	Frame::Vars::ImageSpaceShape RaisedShape()
	{
		return Frame::Vars::Written(Frame::Vars::EngineImageSpace());
	}

	void DeclareSteps()
	{
		DeclareWorldSteps();
		DeclareChainSteps();
		DeclareStartSteps();
		DeclareMenuSteps();
	}

	void NoPassDraw(const RE::BSImagespaceShader* a_shader, bool a_compute, std::string_view a_why)
	{
		const auto& shadow = CS_ENGINE_READ(ShadowState, RE::BSGraphics::RendererShadowState::GetSingleton())->GetRuntimeData();
		std::string inputs;
		for (std::uint32_t slot = 0; slot < kMaxSlots; ++slot) {
			auto* view = REX::W32::AsReal(a_compute ? shadow.CSTexture[slot] : shadow.PSTexture[slot]);
			if (!view)
				continue;
			const auto input = InputOfView(view);
			inputs += fmt::format("{}t{} {}", inputs.empty() ? "" : ", ", slot, input >= 0 ? NameForLog(input) : std::string("a loaded texture"));
		}
		const char* name = a_shader && a_shader->name ? a_shader->name : "an unnamed ImageSpace shader";
		Frame::Driver::NoteTapError(Frame::Driver::TapError::NoPass, Frame::SegmentId::Count,
			fmt::format("{} {} has no CS pass ({}; {} rt{}, reads {}); it draws nothing", name, a_compute ? "dispatch" : "draw", a_why, a_compute ? "u0 of" : "into",
				a_compute ? TargetOfUav(REX::W32::AsReal(shadow.CSUAV[0])) : static_cast<std::int32_t>(shadow.renderTargets[0]), inputs.empty() ? std::string("nothing") : inputs));
	}

	void EnterScope()
	{
		if (!Usable())
			return;
		BeginFrame();
		++IS().scopeDepth;
	}

	void LeaveScope()
	{
		auto& state = IS();
		if (state.scopeDepth == 0)
			return;
		if (--state.scopeDepth == 0 && FrameAnchors::IsRenderOwner())
			Flush();
	}
}
