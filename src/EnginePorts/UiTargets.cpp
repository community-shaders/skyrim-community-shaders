#include "EnginePorts/UiTargets.h"

#include "EnginePorts/Targets/EngineTargetSet.h"
#include "Features/HDRDisplay/HDRDisplayPasses.h"
#include "Globals.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/Frame/Variables.h"

namespace RenderGraph::Engine::UiTargets
{
	Targets With(bool a_hdr)
	{
		Targets targets;
		// In the swap chain's format without sRGB.
		targets.backBuffer = Engine::Targets::FramebufferSlot();
		targets.backBufferFormat = Engine::Targets::FramebufferFormat();
		targets.hdrUi = HDRDisplayPasses::Get().Slot(HDRDisplayPasses::Texture::Ui);
		targets.hdr = a_hdr && static_cast<bool>(targets.hdrUi);
		targets.uiTarget = targets.hdr ? targets.hdrUi : targets.backBuffer;
		targets.sceneTarget = targets.hdr ? HDRDisplayPasses::Get().Slot(HDRDisplayPasses::Texture::Scene) : targets.backBuffer;
		// As the textures' RTVs (HDRDisplay::SetupResources).
		targets.uiFormat = targets.hdr ? DXGI_FORMAT_R8G8B8A8_UNORM : targets.backBufferFormat;
		targets.sceneFormat = targets.hdr ? DXGI_FORMAT_R16G16B16A16_FLOAT : targets.backBufferFormat;
		return targets;
	}

	Targets Current(const Frame::Inputs& a_in)
	{
		return With(a_in.Get(Frame::Vars::HdrEnabled()));
	}

	Targets Current()
	{
		return With(Frame::Vars::Adopted(Frame::Vars::HdrEnabled()));
	}

	bool DrawsIntoHdrUi()
	{
		return Frame::Vars::Adopted(Frame::Vars::HdrEnabled()) && static_cast<bool>(HDRDisplayPasses::Get().Slot(HDRDisplayPasses::Texture::Ui));
	}
}
