#include "Menu/ImGuiRenderer.h"

#include "Menu/TextureViewer.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/ImGuiBasicRHI.h"

#include "EnginePorts/Textures/GpuTextures.h"
#include "EnginePorts/Tripwire/ForeignDraws.h"
#include "EnginePorts/UiTargets.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/KeptBindings.h"
#include "RenderGraph/RenderGraphRuntime.h"

#include <rhi_helpers.h>

#include <optional>

namespace ImGuiRenderer
{
	namespace
	{
		/** @brief What the client's registration is made for. */
		struct TargetKey
		{
			FrameAnchors::Texture target;
			std::uint32_t format = 0;  // rhi::Format, as its value
			bool hdr = false;          // the target is HDR Display's UI texture
			std::shared_ptr<const RasterProgram> program;
			bool operator==(const TargetKey&) const = default;
		};

		struct State
		{
			RenderGraph::Frame::DeclaredClient declared;
			// What the registration the adopted revision holds draws onto. Set by the adopted call.
			std::optional<TargetKey> held;
			ImDrawData* pending = nullptr;  // the frame RenderDrawData is drawing, for the commit
			// Of the draws' D3D11 views, kept while the same views are drawn.
			RenderGraph::KeptBindings bindings;
		};

		State& Renderer()
		{
			static State s_state;
			return s_state;
		}

		constexpr const char* kClientId = "cs.imgui";
		/** @brief A draw's D3D11 view as a descriptor: its image imported (DCLF::GpuTextures). */
		ImGuiBasicRHI::Binding Resolve(std::uint64_t a_texture)
		{
			if (TextureViewer::IsOutput(a_texture))
				return { .input = 0 };
			auto* view = reinterpret_cast<ID3D11ShaderResourceView*>(static_cast<std::uintptr_t>(a_texture));
			if (!view)
				return {};
			// The overlay of other plugins: a texture of the side device, not one of the engine's.
			if (ImGuiBasicRHI::Binding overlay{ .premultiplied = true }; RenderGraph::Engine::Tripwire::ForeignDraws::ResolvePicture(view, overlay.index, overlay.owner))
				return overlay;
			const RenderGraph::KeptBindings::Kept* kept = nullptr;
			if (!Renderer().bindings.Resolve(view, DCLF::GpuTextures::Tag(DCLF::GpuTextures::Source::ImGui)).Take(kept).Ready())
				return {};
			return { kept->index, kept->owner };
		}

		/** @brief Whether a frame draws anything or asks for a texture change. */
		bool HasWork(const ImDrawData& a_drawData)
		{
			if (a_drawData.TotalVtxCount > 0)
				return true;
			if (a_drawData.Textures)
				for (const ImTextureData* texture : *a_drawData.Textures)
					if (texture->Status != ImTextureStatus_OK)
						return true;
			return false;
		}

		/**
		 * @brief HDR's UI texture while HDR is on, else kFRAMEBUFFER. Both are slots that follow the display size, so a resize changes no
		 * key. The revision starts once its format's pipeline is built, so the key holds it.
		 */
		TargetKey CurrentTarget(const RenderGraph::Frame::Inputs& a_in)
		{
			const auto targets = RenderGraph::Engine::UiTargets::Current(a_in);
			TargetKey key{ targets.uiTarget, static_cast<std::uint32_t>(rhi::helpers::ToRHI(targets.uiFormat)), targets.hdr, ImGuiBasicRHI::ProgramFor(a_in) };
			if (!key.target || targets.uiFormat == DXGI_FORMAT_UNKNOWN)
				RenderGraph::Fatal("ImGui", fmt::format("the overlay's target ({}, DXGI format {}) has no graph slot", targets.hdr ? "HDR's UI texture" : "kFRAMEBUFFER",
												static_cast<int>(targets.uiFormat)));
			return key;
		}

		/** @brief The registration for a_key. False is fatal (Declare.h). */
		bool MakeRegistration(const TargetKey& a_key, FrameAnchors::ClientDesc& a_out)
		{
			if (!a_key.program) {
				logger::error("[ORG] ImGui: the overlay's target (RHI format {}) has no pipeline", a_key.format);
				return false;
			}
			a_out.id = kClientId;
			// The texture copies, then the draws. Last in the anchor: over anything else an overlay client draws.
			a_out.passes.push_back({ .name = "cs.imgui.upload",
				.anchor = FrameAnchors::Anchor::Overlay,
				.order = 999,
				.kind = FrameAnchors::PassKind::Copy,
				.make = [] { return ImGuiBasicRHI::MakeUploadPass(); },
				// It reads the run's slot, which the commit stores: recorded then, without a ticket prepared again.
				.atExecution = true });
			a_out.passes.push_back({ .name = "cs.imgui.draw",
				.anchor = FrameAnchors::Anchor::Overlay,
				.order = 1000,
				.kind = FrameAnchors::PassKind::Render,
				.make = [target = a_key.target] { return ImGuiBasicRHI::MakePass(target, TextureViewer::Output()); },
				.atExecution = true });
			a_out.commit = [](const FrameAnchors::Point&) {
				auto& state = Renderer();
				if (!state.pending)
					return;
				// The bound version's size: a resize is a new version of the same slot.
				const ImGuiBasicRHI::Target target{ state.held->target.Width(), state.held->target.Height(), state.held->format, state.held->program };
				if (!ImGuiBasicRHI::Commit(state.pending, target, Resolve))
					RenderGraph::Fatal("ImGui", "the overlay's frame could not be committed");
			};
			a_out.active = [] { return Renderer().pending && HasWork(*Renderer().pending); };
			logger::info("[ORG] ImGui: the client is made for {} (RHI format {}); it draws from the revision that carries it",
				a_key.hdr ? "HDR's UI texture" : "kFRAMEBUFFER", a_key.format);
			return true;
		}

		/** @brief Declares the pipeline and the client for the session, keyed on the interface's target, which only HDR switches. */
		void Declare(State& a_state)
		{
			namespace RF = ::RenderGraph::Frame;
			ImGuiBasicRHI::DeclareProgram();
			TextureViewer::Setup();
			a_state.declared = RF::DeclareClient<TargetKey>(
				kClientId, RF::DependsOn(RF::Vars::HdrEnabled()), CurrentTarget, MakeRegistration,
				[](const TargetKey& a_key) { Renderer().held = a_key; });
			if (!a_state.declared)
				RenderGraph::Fatal("ImGui", "the overlay's client could not be declared");
		}
	}

	void Init()
	{
		ImGuiBasicRHI::Init();
	}

	void Shutdown()
	{
		auto& state = Renderer();
		if (state.declared) {
			state.declared = {};
			FrameAnchors::Unregister(kClientId);
		}
		state.held.reset();
		state.bindings.Clear();
		ImGuiBasicRHI::Shutdown();
	}

	void NewFrame()
	{
		auto& state = Renderer();
		if (!state.declared && RenderGraphRuntime::Get().IsActive())
			Declare(state);
	}

	void RenderDrawData(ImDrawData* a_drawData)
	{
		auto& state = Renderer();
		if (!a_drawData || a_drawData->DisplaySize.x <= 0.0f || a_drawData->DisplaySize.y <= 0.0f)
			return;
		// HDR's switch is a new registration, adopted with a frame revision: until then the overlay is not drawn.
		if (!state.held || state.held->hdr != RenderGraph::Engine::UiTargets::DrawsIntoHdrUi())
			return;
		state.pending = a_drawData;
		FrameAnchors::Run(FrameAnchors::Anchor::Overlay);
		state.pending = nullptr;
	}

	void InvalidateTextures()
	{
		ImGuiBasicRHI::InvalidateTextures();
	}
}
