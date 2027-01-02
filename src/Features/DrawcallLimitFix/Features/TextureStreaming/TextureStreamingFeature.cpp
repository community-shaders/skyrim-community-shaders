#include "Features/DrawcallLimitFix/Features/TextureStreaming/TextureStreaming.h"

#include "EnginePorts/Textures/GpuTextures.h"
#include "EnginePorts/Textures/TextureFeedback.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Extensions/Commits.h"
#include "SceneRenderer/Gpu/FrameValues.h"
#include "SceneRenderer/Runtime/SceneGraph.h"
#include "SceneRenderer/Scene/Model/Lookups.h"
#include "SceneRenderer/Scene/Model/Publication.h"
#include "State.h"
#include "TextureStreaming/Streamer.h"

#include <memory>
#include <vector>

namespace DCLF::Features::Streaming
{
	namespace
	{
		void Commit(const Api::CommitContext& a_commit)
		{
			if (a_commit.kind == Api::CommitKind::Colour)
				TextureFeedback::NoteColourCommit();
		}

		/** @brief Null without a window build, else done once it is installed. */
		std::shared_ptr<const org::async::GpuSubmissionSet> Readiness(std::shared_ptr<TextureStreaming::PendingWindow> a_pending)
		{
			if (!a_pending)
				return nullptr;
			auto set = std::make_shared<org::async::GpuSubmissionSet>();
			set->isSubmitted = [] { return true; };
			set->isComplete = [a_pending] { return a_pending->Done(); };
			set->subscribe = [a_pending](std::function<void()> a_wake) { a_pending->Subscribe(std::move(a_wake)); };
			set->describe = [] { return std::string("texture window upload (render graph)"); };
			set->completionNotificationsAreAuthoritative = true;
			return set;
		}

		// To the host, after the colour epoch's draws.
		std::shared_ptr<org::RenderPass> MakeFeedbackReadback(const Api::PassContext&)
		{
			if (!TextureStreaming::Enabled())
				return nullptr;
			TextureFeedback::Ensure();
			return TextureFeedback::MakeReadbackPass();
		}

		void Install(Api::InstallContext& a_context)
		{
			a_context.RegisterPass({ .key = "texture-streaming.feedback-readback", .passName = "cs.dclf.texture-feedback-readback", .kind = Api::PassKind::Copy, .make = &MakeFeedbackReadback, .cpuPipeline = true });
			if (!TextureStreaming::Enabled())
				return;
			a_context.RegisterCommitHook({ .name = "texture-streaming", .commit = &Commit });

			TextureStreaming::SetScheduler({ [](TextureStreaming::TextureId a_id) {
												SceneRenderer::Runtime::SceneGraph::Shared().PostTextureWindow(a_id, [a_id] { return Readiness(TextureStreaming::BuildWindowAsync(a_id)); });
											},
				[](TextureStreaming::TextureId a_id) { SceneRenderer::Runtime::SceneGraph::Shared().RetireTextureWindow(a_id); } });
			TextureStreaming::SetWindowListener([](const ID3D11ShaderResourceView* a_shell) { GpuTextures::Get().NoteViewChanged(a_shell); });
			TextureStreaming::SetDemandSource(&Demand, [] { FrameValues::Get().RequestSpheres(FrameValues::SphereReader::Streaming, &TextureStreaming::DemandReady); });
		}
	}

	Api::Feature Feature()
	{
		return { "texture-streaming", &Install };
	}

}
