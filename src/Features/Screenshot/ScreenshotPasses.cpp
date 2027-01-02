#include "ScreenshotPasses.h"

#include "EnginePorts/Targets/EngineTargetSet.h"
#include "EnginePorts/UiTargets.h"
#include "Features/HDRDisplay.h"
#include "Features/HDRDisplay/HDRDisplayPasses.h"
#include "Globals.h"
#include "RenderGraph/AnchorPasses.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/Frame/Observed.h"
#include "RenderGraph/Frame/Variables.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/RunGate.h"
#include "RenderGraph/ShaderBindings.h"
#include "State.h"

#include <Render/LatchBlock.h>

#include <optional>
#include <utility>

namespace
{
	constexpr const char* kCleanClientId = "cs.screenshot.clean";

	namespace Vars = RenderGraph::Frame::Vars;

	struct CleanKey
	{
		Vars::Extent2D display{};
		FrameAnchors::Texture source;  // kFRAMEBUFFER's slot, stable for the session
		bool hdr = false;
		bool operator==(const CleanKey&) const = default;
	};

	/** @brief Render thread. */
	struct CleanScene
	{
		RenderGraph::Frame::DeclaredTexture2D texture;
		RenderGraph::Frame::DeclaredClientOf<const CleanKey> client;
		std::shared_ptr<RenderGraph::RunGate> gate;
		std::shared_ptr<org::LatchBlock> latch;  // the HDR composite's constants
		bool armed = false;                      // SnapshotCleanScene is running the anchor
		std::uint32_t staged = ~0u;              // the last frame whose stage copies it
		std::uint32_t copied = ~0u;              // the last frame whose copy was submitted
		// WantCleanScene. The texture exists only then.
		RenderGraph::Frame::Observed<bool> wanted{ "Screenshot.CleanSceneWanted" };
	};
}

struct ScreenshotPasses::Impl
{
	std::shared_ptr<CleanScene> clean;
};

ScreenshotPasses::ScreenshotPasses() = default;
ScreenshotPasses::~ScreenshotPasses() = default;

namespace
{
	std::shared_ptr<CleanScene> DeclareCleanScene();
}

void ScreenshotPasses::Setup()
{
	if (!BeginSetup())
		return;
	auto state = std::make_unique<Impl>();
	state->clean = DeclareCleanScene();
	impl = std::move(state);
}

namespace
{
	/** @brief One gated copy, or with HDR the composite without the UI. Only a commit SnapshotCleanScene armed opens it. */
	void MakeCleanClient(const std::shared_ptr<CleanScene>& a_clean, const CleanKey& a_key, FrameAnchors::ClientDesc& a_client)
	{
		auto& clean = *a_clean;
		RenderGraph::AnchorPasses::Builder builder(FrameAnchors::Anchor::FrameGeneration, kCleanClientId, 100, a_key.hdr ? clean.latch : nullptr, clean.gate);
		auto target = RenderGraph::AnchorPasses::TextureOf(*clean.texture);
		if (a_key.hdr)
			builder.Add(HDRDisplayPasses::Get().CleanComposite("composite", std::move(target), 0, 0));
		else
			builder.Add(RenderGraph::AnchorPasses::Copy{ .name = "copy", .source = a_key.source, .target = std::move(target), .gate = 0u });
		a_client.sharedConstants = builder.ReadsSharedConstants();
		a_client.passes = builder.TakeOrFatal("Screenshot");
		a_client.registerResources = [twin = clean.texture.Get()](org::RenderGraph& a_graph) { twin->Register(a_graph); };
		const std::weak_ptr<CleanScene> weak = a_clean;
		a_client.active = [weak] {
			const auto current = weak.lock();
			return current && current->armed;
		};
		a_client.commit = [weak, hdr = a_key.hdr, display = a_key.display](const FrameAnchors::Point&) {
			const auto current = weak.lock();
			if (!current || !current->armed)
				return;
			if (hdr) {
				current->latch->WriteValue(RenderGraph::RunGate::Current(), 0, HDRDisplayPasses::CleanConstants());
				current->gate->OpenDispatch(0, HDRDisplayPasses::Groups(display.width), HDRDisplayPasses::Groups(display.height), 1);
			} else {
				current->gate->OpenDraw(0);
			}
			current->staged = globals::state->frameCount;
			FrameAnchors::AfterSubmit([weak, frame = current->staged] {
				if (const auto submitted = weak.lock())
					submitted->copied = frame;
			});
		};
		// The hudless copy's tap uses the same step in the frame.
		a_client.repeats = true;
		logger::info("[ORG] Screenshot: the clean scene's copy is made for the next revision ({}x{})", a_key.display.width, a_key.display.height);
	}

	/** @brief In kFRAMEBUFFER's format, which is fixed when the swap chain is made. */
	std::shared_ptr<CleanScene> DeclareCleanScene()
	{
		using namespace RenderGraph::Frame;
		const D3D11_TEXTURE2D_DESC desc{ .Width = 1,
			.Height = 1,
			.MipLevels = 1,
			.ArraySize = 1,
			.Format = RenderGraph::Engine::Targets::FramebufferFormat(),
			.SampleDesc = { .Count = 1 },
			.Usage = D3D11_USAGE_DEFAULT,
			// HDR's composite writes it.
			.BindFlags = D3D11_BIND_SHADER_RESOURCE | (globals::features::hdrDisplay.loaded ? UINT(D3D11_BIND_UNORDERED_ACCESS) : 0u) };
		auto clean = std::make_shared<CleanScene>();
		clean->gate = RenderGraph::RunGate::Create("cs.screenshot.clean.gate");
		clean->latch = RenderGraph::MakeLatch("cs.screenshot.clean.latch", static_cast<std::uint32_t>(sizeof(HDRDisplay::HDROutputConstants)));
		const std::weak_ptr<CleanScene> weak = clean;
		clean->texture = DeclareTexture2D("Screenshot::CleanScene", DisplaySized(desc), GraphResources::Options{ .lifetime = GraphResources::Lifetime::Persistent },
			ExistsWhen(DependsOn(clean->wanted.Var()), [weak](const Inputs& a_in) {
				const auto current = weak.lock();
				const auto* wanted = current ? current->wanted.Get(a_in) : nullptr;
				return wanted && *wanted;
			}));
		if (!clean->texture->Versioned())
			RenderGraph::Fatal(ScreenshotPasses::kName,
				fmt::format("the clean scene's texture could not be declared (format {})", static_cast<int>(desc.Format)));
		clean->client = DeclareClient<CleanKey, const CleanKey>(
			kCleanClientId, DependsOn(Vars::DisplaySize(), Vars::HdrEnabled()),
			[weak](const Inputs& a_in) -> std::optional<CleanKey> {
				const auto current = weak.lock();
				if (!current)
					return std::nullopt;
				auto source = RenderGraph::Engine::UiTargets::Current(a_in).backBuffer;
				if (!source)
					RenderGraph::Fatal(ScreenshotPasses::kName, "kFRAMEBUFFER has no graph slot for the clean scene's copy");
				return CleanKey{ a_in.Get(Vars::DisplaySize()), std::move(source), a_in.Get(Vars::HdrEnabled()) };
			},
			[weak](const CleanKey& a_key, FrameAnchors::ClientDesc& a_client) -> std::shared_ptr<const CleanKey> {
				const auto current = weak.lock();
				if (!current)
					return nullptr;
				MakeCleanClient(current, a_key, a_client);
				return std::make_shared<const CleanKey>(a_key);
			},
			[](const CleanKey& a_key, const CleanKey&) {
				logger::info("[ORG] Screenshot: the clean scene's copy switches in with the revision adopted at frame {} ({}x{})", globals::state->frameCount,
					a_key.display.width, a_key.display.height);
			});
		return clean;
	}
}

void ScreenshotPasses::WantCleanScene(bool a_wanted)
{
	if (IsActive())
		impl->clean->wanted.Observe(a_wanted);
}

bool ScreenshotPasses::CleanSceneReady() const
{
	const auto held = impl ? impl->clean->client.Adopted() : nullptr;
	const auto target = CleanSceneTexture();
	return held && held->display.width == target.Width() && held->display.height == target.Height();
}

void ScreenshotPasses::SnapshotCleanScene()
{
	if (!CleanSceneReady())
		return;
	auto& clean = *impl->clean;
	clean.armed = true;
	(void)FrameAnchors::Run(FrameAnchors::Anchor::FrameGeneration);
	clean.armed = false;
}

bool ScreenshotPasses::StagedCleanScene() const
{
	return impl && impl->clean->staged == globals::state->frameCount;
}

bool ScreenshotPasses::HasFreshCleanScene() const
{
	return impl && impl->clean->copied == globals::state->frameCount;
}

bool ScreenshotPasses::CleanSceneIsHdr() const
{
	const auto held = impl ? impl->clean->client.Adopted() : nullptr;
	return held && held->hdr;
}

FrameAnchors::Texture ScreenshotPasses::CleanSceneTexture() const
{
	return impl ? RenderGraph::AnchorPasses::TextureOf(*impl->clean->texture) : FrameAnchors::Texture{};
}
