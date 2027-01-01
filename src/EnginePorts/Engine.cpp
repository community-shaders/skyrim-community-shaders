#include "EnginePorts/Engine.h"

#include "Features/VolumetricLighting/VolumetricLightingPasses.h"

#include "EnginePorts/Bink/Bink.h"
#include "EnginePorts/Bink/BinkGraph.h"
#include "EnginePorts/Buffers/EngineBuffers.h"
#include "EnginePorts/DrawCensus/DrawCensus.h"
#include "EnginePorts/ForeignHooks/ForeignHooks.h"
#include "EnginePorts/ImageSpace/ImageSpace.h"
#include "EnginePorts/ImageSpace/PostChain.h"
#include "EnginePorts/Scaleform/Passes.h"
#include "EnginePorts/Scaleform/Scaleform.h"
#include "EnginePorts/Skeleton/Skeleton.h"
#include "EnginePorts/Targets/EngineTargetSet.h"
#include "EnginePorts/Targets/EngineTargets.h"
#include "EnginePorts/Textures/EngineTextures.h"
#include "RenderGraph/AnchorPasses.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/Frame/Revision.h"
#include "RenderGraph/FrameAnchorsHost.h"
#include "RenderGraph/Native/Native.h"
#include "RenderGraph/ProgramService.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "RenderGraph/SharedConstants.h"

namespace RenderGraph::Engine
{
	void InstallGameHooks()
	{
		DrawCensus::Install();
		Textures::InstallHooks();
		Buffers::InstallGameHooks();
		Bink::InstallHooks();
		// The frame driver detours Renderer::Begin. After the Bink hooks, which mark their own ticks.
		Frame::Driver::Install();
		Targets::Install();
		Skeleton::Install();
		ForeignHooks::Install();
		ImageSpace::Install();
		Scaleform::Install();
		// CS installs it with the feature off too.
		VolumetricLightingPasses::Install();
	}

	void Setup()
	{
		// Before any client that reads them registers. CS sized FeatureData in State::SetupResources.
		if (RenderGraphRuntime::Get().IsActive())
			::SharedConstants::Make();
		// Before any feature reads the targets.
		Targets::DeclareSet();
		// Before any client adds a depth copy. Built with the setup batch.
		AnchorPasses::QueuePrograms();
		// Once its targets are where they stay.
		Skeleton::Setup();
		ImageSpace::Setup();
	}

	void PostSetup()
	{
		Scaleform::Passes::Setup();
		// So HDR's UI texture is in the client from the start, and the startup logo needs no refresh.
		Bink::Graph::Setup();
		(void)VolumetricLightingPasses::Get().Setup();
		if (RenderGraphRuntime::Get().IsActive()) {
			// Before the setup graphs that read the programs.
			Programs::JoinSetup("CS's setup");
			// So every declared client is in the setup build and runs from the first frame.
			Frame::Revision::EvaluateAtSetup("CS's setup");
			(void)FrameAnchors::BuildPending("CS's setup");
			// So the startup logo's first frame draws the UI stage.
			FrameAnchors::PrimeStages("CS's setup");
		}
	}
}
