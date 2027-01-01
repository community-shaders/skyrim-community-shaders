#include "EnginePorts/Textures/HeightBounds.h"

#include "EnginePorts/Textures/SideTextures.h"
#include "RenderGraph/BufferRefs.h"
#include "RenderGraph/ComputeProgram.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/ProgramService.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "RenderGraph/RunGate.h"
#include "RenderGraph/ShaderBindings.h"
#include "RenderGraph/UndeclaredAccess.h"
#include "RenderGraph/Validation/Memcheck.h"
#include "Snapshot/Publication.h"
#include "TextureStreaming/Streamer.h"

#include <Render/LatchBlock.h>
#include <Render/PassBuilders.h>
#include <RenderPasses/Base/TypedRenderGraphPass.h>
#include <Resources/Buffers/Buffer.h>
#include <rhi.h>

#include <d3d11.h>
#include <winrt/base.h>

#include <algorithm>
#include <bit>
#include <deque>
#include <exception>
#include <format>
#include <span>

namespace DCLF
{
	namespace
	{
		constexpr std::string_view kName = "Extended Materials";
		// Also named at the pre-depth stage's EarlyPrepass step in RenderGraph/Frame/RecipeTable.h.
		constexpr const char* kClientId = "cs.emat.height-bounds";
		constexpr const char* kShader = "ExtendedMaterials/HeightPyramid.cs.hlsl";

		// ExtendedMaterialsHeightPyramidLayout.hlsli's PyramidCells, two bytes each. A place starts at a multiple of 64 bytes.
		constexpr std::uint32_t kCells = 21845;
		constexpr std::uint32_t kPyramidWords = (kCells + 1) / 2;
		constexpr std::uint32_t kPlaceBytes = (kPyramidWords * 4 + 63) / 64 * 64;
		static_assert(kPlaceBytes == 43712);
		// Places of one buffer, a bit each in Chunk::free: 2.8 MB.
		constexpr std::uint32_t kChunkPlaces = 64;

		// What one run builds at most. The first texture is always taken, however large it is.
		constexpr std::uint32_t kMaxBuilds = 8;
		constexpr std::uint64_t kMaxTexels = 16ull << 20;

		// The dispatches in order, each a gate entry. Dilate's 64 threads write a word each.
		enum Entry : std::uint32_t
		{
			kFine,
			kCoarse,
			kDilate,
			kEntries
		};
		constexpr std::array<const wchar_t*, kEntries> kEntryPoints{ L"BuildFine", L"BuildCoarse", L"Dilate" };
		constexpr std::uint32_t kFineGroups = 128 / 8;
		constexpr std::uint32_t kDilateGroups = (kPyramidWords + 63) / 64;

		// HeightPyramid.cs.hlsl's HeightPyramidBuild. The latch holds kMaxBuilds of them.
		struct BuildWords
		{
			std::uint32_t source = 0;
			std::uint32_t channel = 0;
			RenderGraph::BufferRef target;
		};
		static_assert(sizeof(BuildWords) == 16);

		// In HEIGHT_PYRAMID_RESOURCES order.
		struct PushBlock
		{
			ShaderBindings::Handle scratch;
			ShaderBindings::Latch builds;
		};

		std::atomic<std::uint32_t> g_live{ 0 }, g_chunks{ 0 };
		std::atomic<std::uint64_t> g_asked{ 0 }, g_built{ 0 }, g_dropped{ 0 };

		/** @brief Whether the view's texture can have a pyramid, and the texels of its finest loaded mip. */
		bool Suits(ID3D11ShaderResourceView* a_view, std::uint32_t a_channel, std::uint64_t& a_texels)
		{
			D3D11_SHADER_RESOURCE_VIEW_DESC view{};
			a_view->GetDesc(&view);
			if (view.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D)
				return false;
			if (a_channel == 3) {
				// Formats whose alpha is more than a cut-out's.
				switch (view.Format) {
				case DXGI_FORMAT_BC2_UNORM:
				case DXGI_FORMAT_BC2_UNORM_SRGB:
				case DXGI_FORMAT_BC3_UNORM:
				case DXGI_FORMAT_BC3_UNORM_SRGB:
				case DXGI_FORMAT_BC7_UNORM:
				case DXGI_FORMAT_BC7_UNORM_SRGB:
				case DXGI_FORMAT_R8G8B8A8_UNORM:
				case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
				case DXGI_FORMAT_B8G8R8A8_UNORM:
				case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
				case DXGI_FORMAT_B4G4R4A4_UNORM:
				case DXGI_FORMAT_R16G16B16A16_UNORM:
				case DXGI_FORMAT_R16G16B16A16_FLOAT:
				case DXGI_FORMAT_R32G32B32A32_FLOAT:
					break;
				default:
					return false;
				}
			}
			winrt::com_ptr<ID3D11Resource> resource;
			a_view->GetResource(resource.put());
			const auto texture = resource.try_as<ID3D11Texture2D>();
			if (!texture)
				return false;
			D3D11_TEXTURE2D_DESC desc{};
			texture->GetDesc(&desc);
			// The GPU can write a render target at any time. A plugin's texture is a copy, and each new copy is a new import.
			if ((desc.BindFlags & (D3D11_BIND_RENDER_TARGET | D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_DEPTH_STENCIL)) != 0 &&
				!RenderGraph::Engine::SideTextures::Follow(a_view))
				return false;
			std::uint32_t top = view.Texture2D.MostDetailedMip;
			std::string path;
			std::uint32_t residentTop = 0, wantedTop = 0;
			if (TextureStreaming::Describe(a_view, path, residentTop, wantedTop) && residentTop < desc.MipLevels)
				top = (std::max)(top, residentTop);
			top = (std::min)(top, 31u);
			a_texels = std::uint64_t((std::max)(desc.Width >> top, 1u)) * (std::max)(desc.Height >> top, 1u);
			return true;
		}
	}

	/** @brief The scene lane's, except the buffer and its ref, which never change. */
	struct HeightBounds::Chunk
	{
		std::shared_ptr<org::Buffer> buffer;
		RenderGraph::BufferRef ref;
		std::uint64_t free = ~0ull;  // a bit per place
	};

	namespace
	{
		struct Freed
		{
			std::shared_ptr<HeightBounds::Chunk> chunk;
			std::uint32_t place = 0;
		};
		// Pyramids give their places back from the thread that lets go last. The scene lane takes them.
		RenderGraph::Frame::EventQueue<Freed, 1024>& FreedPlaces()
		{
			static auto* queue = new RenderGraph::Frame::EventQueue<Freed, 1024>();
			return *queue;
		}
	}

	HeightBounds::Pyramid::~Pyramid()
	{
		g_live.fetch_sub(1, std::memory_order_relaxed);
		if (chunk)
			FreedPlaces().Push({ std::move(chunk), place });
	}

	struct HeightBounds::Build
	{
		std::array<RenderGraph::Programs::Fixed<ComputeProgram>, kEntries> programs;
		std::unique_ptr<GraphResources::StructuredBuffer> scratch;
		std::shared_ptr<org::LatchBlock> latch;  // BuildWords by build
		std::shared_ptr<RenderGraph::RunGate> gate;
		RenderGraph::Frame::DeclaredClient client;
		// From the scene lane, weak: a pyramid nobody holds any more is not built.
		RenderGraph::Frame::EventQueue<std::weak_ptr<Pyramid>, 1024> asked;
		// The render owner's.
		std::deque<std::weak_ptr<Pyramid>> pending;

		static std::shared_ptr<Build>& Instance()
		{
			static std::shared_ptr<Build> instance;
			return instance;
		}

		bool Pending()
		{
			asked.Drain([this](std::weak_ptr<Pyramid>&& a_pyramid) { pending.push_back(std::move(a_pyramid)); });
			return !pending.empty();
		}

		void Commit();
		bool MakeClient(FrameAnchors::ClientDesc& a_client);

		struct Frame
		{
			std::array<std::shared_ptr<const ComputeProgram>, kEntries> programs;
			std::shared_ptr<const org::LatchBlock> latch;
			std::shared_ptr<const RenderGraph::RunGate> gate;
			bool operator==(const Frame&) const = default;
		};
		struct Bindings
		{
			org::DeclaredViewToken scratch;
		};
		class Pass;
	};

	/**
	 * @brief The sources and the pyramids are reached by heap slot and declared by no pass: a source is a texture at rest, and draws read a
	 * pyramid only in runs submitted after this one. So the pass places full memory barriers itself, for the sources' uploads, between its
	 * dispatches, and for the draws.
	 */
	class HeightBounds::Build::Pass final : public org::TypedRenderGraphPass<HeightBounds::Build::Pass, HeightBounds::Build::Frame, HeightBounds::Build::Bindings>
	{
	public:
		Pass(std::shared_ptr<org::Resource> a_scratch, Frame a_frame) :
			scratch(std::move(a_scratch)), frame(std::move(a_frame)) {}

		Bindings Declare(org::PassBuilder& a_builder)
		{
			// The draws' queue, so the last barrier reaches them.
			a_builder.PreferQueue(org::QueueKind::Graphics);
			a_builder.MayNotWrite();
			return { a_builder.UnorderedAccess(scratch).View() };
		}

		void Revision(std::vector<std::uint64_t>& a_out) const
		{
			FrameAnchors::RevisionOf(a_out, frame.programs[kFine].get(), frame.programs[kCoarse].get(), frame.programs[kDilate].get(), frame.latch.get(), frame.gate.get());
		}

		Frame Prepare(const Bindings&, const org::PassPrepareContext&) const { return frame; }

		// Its commands depend on the run only through SkipsAtExecution and its latch regions.
		static constexpr bool kRecordKeyedBySkip = true;
		// Record reads only its run, bindings and frame data.
		static constexpr bool kRecordOnWorker = true;

		static bool SkipsAtExecution(const Bindings&, const Frame& a_frame, const org::PassRecordContext& a_recording)
		{
			return !a_frame.gate->IsOpen(a_recording.Run(), kFine);
		}

		static void Record(const Bindings& a_bindings, const Frame& a_frame, org::PassRecordContext& a_recording)
		{
			const PushBlock block{ a_recording.Index(a_bindings.scratch), ShaderBindings::LatchOf(*a_frame.latch, a_recording.Run()) };
			const rhi::GlobalBarrier global = rhi::FullMemoryBarrier();
			const rhi::BarrierBatch batch{ {}, {}, { &global, 1 } };
			a_recording.Commands().Barriers(batch);
			for (std::uint32_t entry = 0; entry < kEntries; ++entry) {
				a_frame.gate->Dispatch(a_recording, *a_frame.programs[entry], ShaderBindings::Data(block), entry);
				a_recording.Commands().Barriers(batch);
			}
		}

	private:
		std::shared_ptr<org::Resource> scratch;
		Frame frame;
	};

	void HeightBounds::Build::Commit()
	{
		if (!Pending())
			return;
		std::array<BuildWords, kMaxBuilds> words{};
		std::vector<std::shared_ptr<Pyramid>> taken;
		std::uint64_t texels = 0;
		while (!pending.empty() && taken.size() < kMaxBuilds) {
			auto pyramid = pending.front().lock();
			if (!pyramid || pyramid->Built()) {
				pending.pop_front();
				continue;
			}
			auto source = pyramid->source.lock();
			if (!source) {
				// Whoever asked asks again for the texture it has now.
				pending.pop_front();
				g_dropped.fetch_add(1, std::memory_order_relaxed);
				pyramid->replies->Push(pyramid.get());
				continue;
			}
			if (!taken.empty() && texels + pyramid->texels > kMaxTexels)
				break;
			texels += pyramid->texels;
			words[taken.size()] = { pyramid->sourceIndex, pyramid->channel, pyramid->ref };
			FrameAnchors::HoldForRun(std::move(source));
			FrameAnchors::HoldForRun(pyramid);
			taken.push_back(std::move(pyramid));
			pending.pop_front();
		}
		if (taken.empty())
			return;
		const auto builds = static_cast<std::uint32_t>(taken.size());
		latch->WriteValue(RenderGraph::RunGate::Current(), 0, words);
		gate->OpenDispatch(kFine, kFineGroups, kFineGroups, builds);
		gate->OpenDispatch(kCoarse, 1, 1, builds);
		gate->OpenDispatch(kDilate, kDilateGroups, builds, 1);
		// A stage whose work is dropped never calls back, so what this run took goes back in front until then.
		for (auto it = taken.rbegin(); it != taken.rend(); ++it)
			pending.push_front(*it);
		FrameAnchors::AfterSubmit([taken = std::move(taken)] {
			if (!g_built.fetch_add(taken.size(), std::memory_order_relaxed))
				logger::info("[ORG] {}: parallax traces through height bounds; the first {} pyramids were built", kName, taken.size());
			for (const auto& pyramid : taken) {
				pyramid->built.store(true, std::memory_order_release);
				pyramid->replies->Push(pyramid.get());
			}
		});
	}

	bool HeightBounds::Build::MakeClient(FrameAnchors::ClientDesc& a_client)
	{
		Frame frame{ .latch = latch, .gate = gate };
		for (std::uint32_t entry = 0; entry < kEntries; ++entry)
			frame.programs[entry] = programs[entry].Get();
		a_client.id = kClientId;
		a_client.passes.push_back({ .name = std::format("{}.build", kClientId),
			.anchor = FrameAnchors::Anchor::EarlyPrepass,
			.kind = FrameAnchors::PassKind::Compute,
			.make = [resource = scratch->Graph(), frame]() -> std::shared_ptr<org::RenderPass> { return std::make_shared<Pass>(resource, frame); },
			.atExecution = true });
		a_client.registerResources = [this](org::RenderGraph& a_graph) { scratch->Register(a_graph); };
		a_client.active = [this] { return Pending(); };
		a_client.commit = [this](const FrameAnchors::Point&) { Commit(); };
		return true;
	}

	HeightBounds& HeightBounds::Get()
	{
		static auto* instance = new HeightBounds();
		return *instance;
	}

	void HeightBounds::Setup()
	{
		auto& build = Build::Instance();
		if (build)
			return;
		(void)RenderGraph::RequireGraphHost(kName);
		auto made = std::make_shared<Build>();
		for (std::uint32_t entry = 0; entry < kEntries; ++entry)
			made->programs[entry] = RenderGraph::Programs::Queue(kName,
				ComputeProgram::Desc{ .source = kShader, .entry = kEntryPoints[entry], .constantWords = ShaderBindings::Words<PushBlock>() });
		// 16 bits a bound.
		D3D11_BUFFER_DESC desc{};
		desc.ByteWidth = kCells * kMaxBuilds * sizeof(std::uint32_t);
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
		desc.StructureByteStride = sizeof(std::uint32_t);
		made->scratch = std::make_unique<GraphResources::StructuredBuffer>(desc, kCells * kMaxBuilds, "ExtendedMaterials::HeightBoundsScratch",
			GraphResources::Options{ .lifetime = GraphResources::Lifetime::Persistent });
		if (!*made->scratch)
			RenderGraph::Fatal(kName, "the height bounds' scratch buffer could not be made");
		made->latch = RenderGraph::MakeLatch("ExtendedMaterials::HeightBounds::Latch", sizeof(BuildWords) * kMaxBuilds);
		made->gate = RenderGraph::RunGate::Create("ExtendedMaterials::HeightBounds::Gate", kEntries);
		using namespace RenderGraph::Frame;
		// The client never changes, so its key is constant.
		made->client = DeclareClient<bool>(
			kClientId, {}, [](const Inputs&) -> std::optional<bool> { return true; },
			[state = made.get()](const bool&, FrameAnchors::ClientDesc& a_client) { return state->MakeClient(a_client); });
		build = std::move(made);
		ready.store(true, std::memory_order_release);
		wantedSerial.fetch_add(1, std::memory_order_acq_rel);
	}

	void HeightBounds::SetWanted(bool a_parallax, bool a_masks)
	{
		const std::uint32_t next = (a_parallax ? 1u << 0 : 0u) | (a_masks ? 1u << 3 : 0u);
		if (wanted.exchange(next, std::memory_order_acq_rel) != next)
			wantedSerial.fetch_add(1, std::memory_order_acq_rel);
	}

	std::shared_ptr<HeightBounds::Chunk> HeightBounds::Place(std::uint32_t& a_place)
	{
		FreedPlaces().Drain([](Freed&& a_freed) { a_freed.chunk->free |= 1ull << a_freed.place; });
		// The first chunk with room, so the last ones empty. An empty one past it goes.
		std::shared_ptr<Chunk> found;
		std::erase_if(chunks, [&](const std::shared_ptr<Chunk>& a_chunk) {
			if (!found && a_chunk->free)
				found = a_chunk;
			return found != a_chunk && a_chunk->free == ~0ull;
		});
		if (!found) {
			const auto load = Snapshot::LoadEpoch() + 1;
			if (failedIn == load)
				return nullptr;
			try {
				auto chunk = std::make_shared<Chunk>();
				chunk->buffer = org::Buffer::CreateShared(rhi::ContentLifetime::Persistent, rhi::HeapType::DeviceLocal, std::uint64_t(kPlaceBytes) * kChunkPlaces, true);
				chunk->buffer->SetName("ExtendedMaterials::HeightBounds");
				// The material rows hold its raw refs, so it stays where it is.
				(void)chunk->buffer->PinBacking();
				if (RenderGraph::UndeclaredAccess::On())
					RenderGraph::UndeclaredAccess::NoteHostFeedback(chunk->buffer);
				RenderGraph::Memcheck::DeclareFeedback(chunk->buffer->GetAPIResource().GetHandle());
				chunk->ref = RenderGraph::BufferRefOf(*chunk->buffer);
				if (chunk->ref)
					found = std::move(chunk);
			} catch (const std::exception& e) {
				logger::warn("[ORG] {}: no memory for height bounds ({})", kName, e.what());
			}
			if (!found) {
				failedIn = load;
				logger::warn("[ORG] {}: height textures joining until the next load have no height bounds, so their parallax takes even steps", kName);
				return nullptr;
			}
			chunks.push_back(found);
		}
		g_chunks.store(static_cast<std::uint32_t>(chunks.size()), std::memory_order_relaxed);
		a_place = static_cast<std::uint32_t>(std::countr_zero(found->free));
		found->free &= found->free - 1;
		return found;
	}

	std::shared_ptr<const HeightBounds::Pyramid> HeightBounds::Request(ID3D11ShaderResourceView* a_view, const std::shared_ptr<const void>& a_owner,
		std::uint32_t a_index, std::uint32_t a_channel, Replies& a_replies)
	{
		if (!ready.load(std::memory_order_acquire) || !a_view || !a_owner || !((wanted.load(std::memory_order_acquire) >> a_channel) & 1))
			return nullptr;
		const std::pair<const void*, std::uint32_t> key{ a_owner.get(), a_channel };
		if (const auto it = live.find(key); it != live.end()) {
			// Another import can have a dead one's address.
			if (auto pyramid = it->second.lock(); pyramid && pyramid->source.lock() == a_owner)
				return pyramid;
			live.erase(it);
		}
		std::uint64_t texels = 0;
		if (!Suits(a_view, a_channel, texels))
			return nullptr;
		std::uint32_t place = 0;
		auto chunk = Place(place);
		if (!chunk)
			return nullptr;
		std::shared_ptr<Pyramid> pyramid(new Pyramid());
		g_live.fetch_add(1, std::memory_order_relaxed);
		g_asked.fetch_add(1, std::memory_order_relaxed);
		pyramid->ref = chunk->ref + std::uint64_t(place) * kPlaceBytes;
		pyramid->chunk = std::move(chunk);
		pyramid->place = place;
		pyramid->view = a_view;
		pyramid->channel = a_channel;
		pyramid->source = a_owner;
		pyramid->sourceIndex = a_index;
		pyramid->texels = texels;
		pyramid->replies = &a_replies;
		live[key] = pyramid;
		for (std::uint32_t i = 0; i < 2 && !live.empty(); ++i) {
			liveSweep = (liveSweep + 1) % live.size();
			if (const auto swept = live.begin() + static_cast<std::ptrdiff_t>(liveSweep); swept->second.expired())
				live.erase(swept);
		}
		Build::Instance()->asked.Push(pyramid);
		return pyramid;
	}

	std::string HeightBounds::Describe() const
	{
		const auto chunkCount = g_chunks.load(std::memory_order_relaxed);
		return std::format("{} pyramids in {} buffers ({:.1f} MB); {} asked for, {} built, {} dropped with their texture", g_live.load(std::memory_order_relaxed),
			chunkCount, double(chunkCount) * kChunkPlaces * kPlaceBytes / 1048576.0, g_asked.load(std::memory_order_relaxed), g_built.load(std::memory_order_relaxed),
			g_dropped.load(std::memory_order_relaxed));
	}
}
