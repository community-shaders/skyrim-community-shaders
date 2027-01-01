
#include "EnginePorts/Scaleform/Passes.h"
#include "EnginePorts/Targets/EngineTargetSet.h"
#include "Snapshot/EngineReads.h"

#include "EnginePorts/Scaleform/Display.h"
#include "EnginePorts/Scaleform/UiTrace.h"
#include "EnginePorts/Textures/GpuTextures.h"
#include "EnginePorts/Tripwire/ForeignDraws.h"
#include "EnginePorts/Tripwire/Tripwire.h"
#include "EnginePorts/UiTargets.h"
#include "Features/HDRDisplay/HDRDisplayPasses.h"
#include "Globals.h"
#include "RenderGraph/AnchorPasses.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/Frame/MemoryDemand.h"
#include "RenderGraph/Frame/Observed.h"
#include "RenderGraph/Frame/ProgramSet.h"
#include "RenderGraph/Frame/Revision.h"
#include "RenderGraph/Frame/Transients.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/FrameStaging.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/ImageImport.h"
#include "RenderGraph/KeptBindings.h"
#include "RenderGraph/Native/Native.h"
#include "RenderGraph/ProgramService.h"
#include "RenderGraph/RasterProgram.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "RenderGraph/RunGate.h"
#include "RenderGraph/ShaderBindings.h"
#include "RenderGraph/UndeclaredAccess.h"
#include "Utils/Logging.h"

#include <OpenRenderGraph/Host/HostAccess.h>
#include <OpenRenderGraph/Host/HostOptions.h>
#include <Render/LatchBlock.h>
#include <Render/PreparedPass.h>
#include <Render/RenderGraph/RenderGraph.h>
#include <RenderPasses/Base/TypedRenderGraphPass.h>
#include <Resources/Buffers/Buffer.h>
#include <Resources/ExternalTextureResource.h>
#include <Resources/PixelBuffer.h>
#include <Resources/TextureDescription.h>
#include <rhi_helpers.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <optional>
#include <set>
#include <string>

namespace RenderGraph::Engine::Scaleform::Passes
{
	namespace
	{
		constexpr const char* kClientId = "cs.scaleform";

		/** @brief An engine target as the displays see it: they draw after the upscale, so kMAIN and its depth have the display size. */
		FrameAnchors::Texture AfterUpscale(Targets::TargetRef a_target)
		{
			if (auto display = Targets::DisplayTwinOf(a_target))
				return display;
			return FrameAnchors::EngineTexture(a_target);
		}
		constexpr const char* kVertexShader = "Scaleform/FillVS.hlsl";
		constexpr const char* kPixelShader = "Scaleform/FillPS.hlsl";
		constexpr const char* kFilterVertexShader = "Scaleform/FilterVS.hlsl";
		constexpr const char* kFilterPixelShader = "Scaleform/FilterPS.hlsl";
		// The UI stage's fixed instances, all declared every frame. Interface runs before a menu's scene use 16 to 31 and runs after it 0 to
		// 15. Runs after a second and a third scene, which only plugins draw, use 32 to 39 and 40 to 47. Runs past a step's own
		// instances use the next step's. Each open menu draws at least one segment, and UI mods keep menus open over the HUD.
		constexpr std::uint32_t kInstances = 48;
		// A blur needs its source and two intermediates, plus one for a nested target.
		constexpr std::uint32_t kScratchTargets = 4;
		// Only frees memory, it doesn't order work.
		constexpr std::uint64_t kStagingIdleFrames = 60;
		constexpr rhi::Format kScratchFormat = rhi::Format::R8G8B8A8_UNorm;

		using FrameAnchors::Anchor;

		// Must match the push block in Scaleform/Fill.hlsli.
		struct FillBlock
		{
			std::uint32_t geometry;
			std::uint32_t record;
			std::uint32_t textures[2];
			std::uint32_t sampler;
			std::uint32_t padding[3];
		};
		static_assert(sizeof(FillBlock) == 32);
		constexpr std::uint32_t kConstantWords = ShaderBindings::Words<FillBlock>();

		// Must match the push block in Scaleform/Filter.hlsli. The fill block's size, so every program has one layout.
		struct FilterBlock
		{
			std::uint32_t geometry;
			std::uint32_t vertexOffset;
			std::uint32_t matrixOffset;
			std::uint32_t constantsOffset;
			std::uint32_t source;
			std::uint32_t second;
			std::uint32_t sampler0;
			std::uint32_t sampler1;
		};
		static_assert(sizeof(FilterBlock) == sizeof(FillBlock));

		/** @brief A pipeline's draw state and pass formats. Depth is Unknown for a surface without a depth-stencil. */
		struct ProgramKey
		{
			DrawState state;
			rhi::Format colour = rhi::Format::Unknown;
			rhi::Format depth = rhi::Format::Unknown;

			auto operator<=>(const ProgramKey&) const = default;
		};

		struct FrameCommand
		{
			Command::Kind kind = Command::Kind::Draw;
			const RasterProgram* program = nullptr;
			std::uint32_t vertexCount = 0;
			std::uint32_t stencilRef = 0;
			bool lines = false;
			bool filter = false;  // the block is a FilterBlock
			// Per stage, the declared read whose view replaces the block's raw index. Null for a texture read untracked.
			std::array<const void*, 2> reads{};
			FillBlock block{};
		};

		/** @brief A tracked texture the displays read, which the passes declare. */
		struct Read
		{
			winrt::com_ptr<ID3D11ShaderResourceView> view;
			FrameAnchors::Texture texture;
			std::uint64_t lastCommit = 0;
			std::uint64_t generation = 0;  // the first readsGeneration whose client declares it
			bool engineTarget = false;     // read by its declared index only
		};

		using Reads = std::vector<FrameAnchors::Texture>;

		// A declared read unused for this many commits is dropped at the next registration.
		constexpr std::uint64_t kReadIdleCommits = 600;

		/** @brief What one run of a surface's pass records. Immutable once stored. */
		struct Frame
		{
			Staging staging;
			std::vector<FrameCommand> commands;
			rhi::Viewport viewport{};
			rhi::ScissorRect scissor{};
			std::uint32_t width = 0, height = 0;
			// Cleared to zero first, since PushRenderTarget clears a pushed target whole.
			bool clear = false;
			rhi::Format format = rhi::Format::Unknown;
			std::vector<std::shared_ptr<const void>> owners;
		};

		using Slots = RunSlots<Frame>;

		/** @brief The targets UI::DrawInterface binds for the displays, the only ones the graph draws onto. */
		enum class Role : std::uint8_t
		{
			Framebuffer,
			HdrUi,  // the interface's target while HDR is on (Engine::UiTargets)
			Main,   // the main menu's and loading menu's movies
			// kBOOK_TEXT_n: the book menu's pages.
			Book0,
			Book1,
			Book2,
			Book3,
		};
		constexpr std::array<Role, 7> kRoles{ Role::Framebuffer, Role::HdrUi, Role::Main, Role::Book0, Role::Book1, Role::Book2, Role::Book3 };

		/** @brief One past the highest instance a surface's displays reached: by role, then by scratch image. The render owner writes. */
		using InstanceCounts = std::array<std::atomic<std::uint32_t>, kRoles.size() + kScratchTargets>;
		InstanceCounts& InstancesUsed()
		{
			static InstanceCounts s_used{};
			return s_used;
		}

		bool IsBook(Role a_role) { return a_role >= Role::Book0 && a_role <= Role::Book3; }

		/** @brief A target the displays draw onto. Its pass attaches its depth-stencil, which masks need, whenever there is an importable one. */
		struct Surface
		{
			Role role = Role::Framebuffer;
			std::int32_t scratch = -1;                      // a scratch image's index, or -1 for a role
			winrt::com_ptr<ID3D11Texture2D> colourTexture;  // the surface's identity
			winrt::com_ptr<ID3D11Texture2D> depthTexture;
			FrameAnchors::Texture colour;
			FrameAnchors::Texture depth;  // none: the surface draws no masks
			std::string ownId;            // set when this client registers colour itself, as for HDR's twin
			rhi::Format colourFormat = rhi::Format::Unknown;
			rhi::Format depthFormat = rhi::Format::Unknown;
			std::uint32_t width = 0, height = 0;
			const GraphResources::Texture2D* declared = nullptr;  // a scratch image's. Its size changes only at adoption
			// One per instance. Empty when the graph can't draw onto the surface.
			std::vector<std::shared_ptr<const Slots>> slots;

			bool Drawable() const { return !slots.empty(); }
			std::uint32_t Width() const { return declared ? declared->Desc().Width : width; }
			std::uint32_t Height() const { return declared ? declared->Desc().Height : height; }

			/** @brief Empties every slot, so an older build's pass on this surface draws nothing more. */
			void Clear() const
			{
				for (const auto& instance : slots)
					instance->Clear();
			}
		};

		std::vector<std::shared_ptr<const Slots>> MakeSlots()
		{
			std::vector<std::shared_ptr<const Slots>> slots;
			for (std::uint32_t i = 0; i < kInstances; ++i)
				slots.push_back(std::make_shared<const Slots>());
			return slots;
		}

		/** @brief The surfaces and reads generations a registration was made with. */
		struct ClientState
		{
			std::uint64_t surfaces = 0;
			std::uint64_t reads = 0;
		};

		struct ClientKey
		{
			std::uint64_t surfaces = 0;
			std::uint64_t reads = 0;
			bool operator==(const ClientKey&) const = default;
		};

		/** @brief An instance's passes skip together when no commit stored a display for it in the run. */
		class InstanceSkip final : public org::PassSkipGroup
		{
		public:
			InstanceSkip(std::shared_ptr<const RunGate> a_instances, std::uint32_t a_instance) :
				instances(std::move(a_instances)), instance(a_instance) {}
			bool Skips(const org::RunRef& a_run) const override { return !instances->IsOpen(a_run, instance); }

		private:
			std::shared_ptr<const RunGate> instances;
			std::uint32_t instance = 0;
		};

		struct PathState
		{
			bool setUp = false;
			std::array<org::OwnedDescriptorBinding, 4> samplers;  // by wrap * 2 + sample
			std::vector<std::shared_ptr<Surface>> surfaces;       // the roles that have a texture, and the scratch images
			std::array<RenderGraph::Frame::DeclaredTexture2D, kScratchTargets> scratch;
			// A new one makes the client register again after the run.
			std::vector<Read> reads;
			KeptBindings bindings;
			struct KeptStaging
			{
				Staging staging;
				std::vector<std::byte> bytes;
				std::uint64_t lastFrame = 0;
			};
			std::array<KeptStaging, kInstances> stagings;
			// Per instance, the slots a commit stored a frame in. The next commit of the instance empties them.
			std::array<std::vector<std::shared_ptr<const Slots>>, kInstances> filled;
			bool readsChanged = false;
			std::uint64_t readsGeneration = 0;
			// Made again when a revision starts with another key, which is new surfaces or new reads.
			RenderGraph::Frame::DeclaredClientOf<ClientState> client;
			RenderGraph::Frame::Observed<ClientKey> clientKey{ "Scaleform.Client" };
			std::uint64_t commits = 0;
			std::uint32_t registrations = 0;
			std::uint64_t surfacesGeneration = 0;
			std::unique_ptr<::RenderGraph::Frame::ProgramSet<ProgramKey, RasterProgram>> programs;
			// Entry i is open in a run whose commit stored a display for instance i.
			std::shared_ptr<RunGate> instances;
			std::vector<std::shared_ptr<const org::PassSkipGroup>> instanceSkips;
			// The display in progress, from Submit to the end of its anchor run.
			Display* pending = nullptr;
			Surface* pendingSurface = nullptr;
			bool pendingMasks = false;
			std::uint64_t pendingReads = 0;                                     // the reads generation the build it draws with declares
			std::vector<std::shared_ptr<const RasterProgram>> pendingPrograms;  // null for a clear
			bool committed = false;
			const char* commitReason = nullptr;
			const char* partialReason = nullptr;  // why some of its draws are missing while the rest is drawn
		};

		PathState& Path()
		{
			static PathState s_state;
			return s_state;
		}

		/**
		 * @brief The renderer's blend states. Indices 9 to 15 repeat 1 to 7 with source factor One for premultiplied filter output,
		 * read from SE 292046.
		 */
		rhi::BlendAttachment BlendOf(std::uint8_t a_index)
		{
			using F = rhi::BlendFactor;
			using O = rhi::BlendOp;
			if (a_index > 8) {
				rhi::BlendAttachment blend = BlendOf(static_cast<std::uint8_t>(a_index - 8));
				if (blend.srcColor == F::SrcAlpha)
					blend.srcColor = F::One;
				return blend;
			}
			switch (a_index) {
			case 2:  // add
				return { true, F::SrcAlpha, F::One, O::Add, F::Zero, F::One, O::Add };
			case 3:  // subtract
				return { true, F::SrcAlpha, F::One, O::RevSub, F::Zero, F::One, O::RevSub };
			case 4:  // multiply
				return { true, F::DstColor, F::Zero, O::Add, F::DstAlpha, F::Zero, O::Add };
			case 5:  // lighten
				return { true, F::SrcAlpha, F::One, O::Max, F::One, F::One, O::Max };
			case 6:  // darken
				return { true, F::SrcAlpha, F::One, O::Min, F::One, F::One, O::Min };
			case 7:  // no colour write: masks, and the Alpha and Erase modes
				return { false, F::SrcAlpha, F::InvSrcAlpha, O::Add, F::SrcAlpha, F::InvSrcAlpha, O::Add, static_cast<rhi::ColorWriteEnable>(0) };
			default:  // normal
				return { true, F::SrcAlpha, F::InvSrcAlpha, O::Add, F::One, F::InvSrcAlpha, O::Add };
			}
		}

		rhi::DepthStencilState DepthOf(Stencil a_stencil)
		{
			rhi::DepthStencilState depth{ .depthEnable = false, .depthWrite = false, .depthFunc = rhi::CompareOp::Always };
			if (a_stencil == Stencil::Off)
				return depth;
			depth.stencilEnable = true;
			depth.stencilReadMask = 0xFF;
			depth.stencilWriteMask = a_stencil == Stencil::Test ? 0 : 0xFF;
			rhi::StencilFaceState face{ .passOp = rhi::StencilOp::Keep, .func = rhi::CompareOp::Equal };
			if (a_stencil == Stencil::Clear)
				face = { .passOp = rhi::StencilOp::Replace, .func = rhi::CompareOp::Always };
			else if (a_stencil == Stencil::Increment)
				face.passOp = rhi::StencilOp::Incr;
			else if (a_stencil == Stencil::Decrement)
				face.passOp = rhi::StencilOp::Decr;
			depth.front = depth.back = face;
			return depth;
		}

		RasterProgram::Desc DescOf(const ProgramKey& a_key)
		{
			RasterProgram::Desc desc{};
			desc.constantWords = kConstantWords;
			if (a_key.state.filter) {
				desc.vertexSource = kFilterVertexShader;
				desc.pixelSource = kFilterPixelShader;
				desc.defines = { { L"FILTER", std::to_wstring(a_key.state.filter) } };
			} else {
				desc.vertexSource = kVertexShader;
				desc.pixelSource = kPixelShader;
				// Vertex shader indices 7 to 11 are the 3D kinds of 1 to 5.
				const bool threeD = a_key.state.vertexKind > 6;
				desc.defines = { { L"VS_KIND", std::to_wstring(threeD ? a_key.state.vertexKind - 6 : a_key.state.vertexKind) },
					{ L"PS_KIND", std::to_wstring(a_key.state.pixelKind) } };
				if (threeD)
					desc.defines.emplace_back(L"VS_3D", L"1");
			}
			desc.topology = a_key.state.lines ? rhi::PrimitiveTopology::LineStrip : rhi::PrimitiveTopology::TriangleList;
			RasterProgram::Target target{ .format = a_key.colour };
			target.blend = BlendOf(a_key.state.blend);
			desc.targets = { target };
			desc.depthFormat = a_key.depth;
			desc.depth = DepthOf(a_key.state.stencil);
			return desc;
		}

		/** @brief Every draw state Translation.cpp can emit but the 3D ones, so that their pipelines are built ahead. */
		std::vector<DrawState> DrawStates(bool a_masks)
		{
			struct Kinds
			{
				std::uint8_t vertex;
				std::vector<std::uint8_t> pixels;
			};
			const std::array<Kinds, 5> fills{ { { 1, { 1, 2, 3 } }, { 2, { 4, 5, 6 } }, { 3, { 12, 13, 14, 16, 17, 18 } }, { 4, { 11, 13, 14, 15, 17, 18 } },
				{ 5, { 11, 14, 15, 18 } } } };
			const auto multiply = [](std::uint8_t a_pixel) { return a_pixel == 3 || a_pixel == 6 || a_pixel >= 15; };
			std::vector<DrawState> states;
			const auto add = [&](DrawState a_state, const std::vector<std::uint8_t>& a_blends) {
				for (const auto blend : a_blends) {
					a_state.blend = blend;
					a_state.stencil = Stencil::Off;
					states.push_back(a_state);
					if (a_masks) {
						a_state.stencil = Stencil::Test;
						states.push_back(a_state);
					}
				}
				if (a_masks) {
					a_state.blend = 7;
					for (const auto stencil : { Stencil::Clear, Stencil::Increment, Stencil::Decrement }) {
						a_state.stencil = stencil;
						states.push_back(a_state);
					}
				}
			};
			for (const auto& kinds : fills)
				for (const auto pixel : kinds.pixels) {
					// A solid fill in Multiply or Darken keeps kind 1, since its colour is moved towards white instead.
					const std::vector<std::uint8_t> blends = pixel == 4 || pixel == 1 ? std::vector<std::uint8_t>{ 1, 2, 3, 4, 5, 6, 7 } :
					                                         multiply(pixel)          ? std::vector<std::uint8_t>{ 4, 6, 7 } :
					                                                                    std::vector<std::uint8_t>{ 1, 2, 3, 5, 7 };
					add({ .vertexKind = kinds.vertex, .pixelKind = pixel }, blends);
				}
			add({ .vertexKind = 1, .pixelKind = 1, .lines = 1 }, { 1, 2, 3, 4, 5, 6, 7 });
			add({ .vertexKind = 0, .pixelKind = 0, .filter = 23 }, { 9, 10, 11, 13, 15, 7 });
			add({ .vertexKind = 0, .pixelKind = 0, .filter = 24 }, { 12, 14, 7 });
			// The blur's last pass uses the filters' blend for the mode. Earlier passes use the normal one.
			for (std::uint8_t filter = 1; filter <= 22; ++filter) {
				if (filter == 16 || filter == 18)
					continue;  // no filter of the game uses them
				const bool multiplies = filter == 4 || filter == 5 || filter == 6 || (filter >= 11 && filter <= 14) || filter == 17 || filter == 20 || filter == 22;
				add({ .vertexKind = 0, .pixelKind = 0, .filter = filter }, multiplies ? std::vector<std::uint8_t>{ 12, 14, 7 } : std::vector<std::uint8_t>{ 9, 10, 11, 13, 15, 7 });
			}
			return states;
		}

		struct PassBindings
		{
			org::DeclaredViewToken colour;
			org::DeclaredViewToken depth;
			bool hasDepth = false;
			std::vector<std::pair<const void*, org::DeclaredViewToken>> reads;
		};

		struct PassFrame
		{
			std::shared_ptr<const Slots> slots;
			std::shared_ptr<const org::PassSkipGroup> group;
		};

		/** @brief One pass of a surface, drawing the display a commit stored for this run. A run without that commit draws nothing. */
		class DisplayPass final : public org::TypedRenderGraphPass<DisplayPass, PassFrame, PassBindings>
		{
		public:
			DisplayPass(std::shared_ptr<const Surface> a_surface, std::shared_ptr<const Slots> a_slots, std::shared_ptr<const Reads> a_reads,
				std::shared_ptr<const org::PassSkipGroup> a_group) :
				surface(std::move(a_surface)), slots(std::move(a_slots)), reads(std::move(a_reads)), group(std::move(a_group)) {}

			PassBindings Declare(org::PassBuilder& a_builder)
			{
				PassBindings bindings{ a_builder.RenderTarget(surface->colour).View() };
				if (surface->depth) {
					bindings.depth = a_builder.DepthReadWrite(surface->depth).View();
					bindings.hasDepth = true;
				}
				// Declared so the graph orders the reads after the context's writes and moves them to shader-read.
				if (reads)
					for (const auto& read : *reads)
						if (read && read.Key() != surface->colour.Key() && (!surface->depth || read.Key() != surface->depth.Key()))
							bindings.reads.emplace_back(read.Key(), a_builder.ShaderResource(read).View());
				return bindings;
			}

			// Each commit fills another slot, so no two runs share a recording.
			void Revision(std::vector<std::uint64_t>& a_out) const { a_out.push_back(FrameAnchors::UniqueRevision()); }

			// Record reads only what the run's commit stored.
			static constexpr bool kRecordOnWorker = true;

			PassFrame Prepare(const PassBindings&, const org::PassPrepareContext&) const { return { slots, group }; }

			static std::shared_ptr<const org::PassSkipGroup> SkipGroup(const PassFrame& a_pass) { return a_pass.group; }

			// A surface no display drew on this run skips, and its barriers fold into the next pass.
			static bool SkipsAtExecution(const PassBindings&, const PassFrame& a_pass, const org::PassRecordContext& a_recording)
			{
				return a_pass.slots->Test(a_recording.Run(), [](const Frame* a_frame) {
					return !a_frame || !a_frame->staging || (a_frame->commands.empty() && !a_frame->clear);
				});
			}

			static void Record(const PassBindings& a_bindings, const PassFrame& a_pass, org::PassRecordContext& a_recording)
			{
				const auto frame = a_pass.slots->Take(a_recording.Run());
				if (!frame || !frame->staging || (frame->commands.empty() && !frame->clear))
					return;
				a_recording.Retain(frame);
				auto& commands = a_recording.Commands();

				rhi::ColorAttachment colour{};
				colour.rtv = a_recording.View(a_bindings.colour);
				colour.resource = a_recording.Resolve(a_bindings.colour).GetHandle();
				colour.loadOp = frame->clear ? rhi::LoadOp::Clear : rhi::LoadOp::Load;
				colour.storeOp = rhi::StoreOp::Store;
				if (frame->clear) {
					colour.clear.type = rhi::ClearValueType::Color;
					colour.clear.format = frame->format;
					colour.clear.rgba[0] = colour.clear.rgba[1] = colour.clear.rgba[2] = colour.clear.rgba[3] = 0.0f;
				}
				rhi::DepthAttachment depth{};
				if (a_bindings.hasDepth) {
					depth.dsv = a_recording.View(a_bindings.depth);
					depth.resource = a_recording.Resolve(a_bindings.depth).GetHandle();
					depth.depthLoad = rhi::LoadOp::Load;
					depth.depthStore = rhi::StoreOp::Store;
					depth.stencilLoad = rhi::LoadOp::Load;
					depth.stencilStore = rhi::StoreOp::Store;
					depth.clear.type = rhi::ClearValueType::DepthStencil;
				}
				rhi::PassBeginInfo begin{};
				begin.colors = { &colour, 1 };
				begin.depth = a_bindings.hasDepth ? &depth : nullptr;
				begin.width = frame->width;
				begin.height = frame->height;
				begin.debugName = "CS Scaleform";
				commands.BeginPass(begin);
				commands.SetPrimitiveTopology(rhi::PrimitiveTopology::TriangleList);
				commands.SetViewports({ &frame->viewport, 1 });
				commands.SetScissors({ &frame->scissor, 1 });
				const RasterProgram* bound = nullptr;
				// None sent yet: the list keeps the value an earlier pass set.
				std::uint32_t reference = ~0u;
				bool lines = false;
				for (const auto& command : frame->commands) {
					if (command.kind == Command::Kind::ClearStencil) {
						commands.ClearDepthStencilView(depth.dsv, false, true, 0.0f, 0);
						continue;
					}
					if (!command.program)
						continue;  // it reads a texture that is still loading
					if (command.program != bound) {
						commands.BindLayout(command.program->Layout(a_recording));
						commands.BindPipeline(command.program->Pipeline(a_recording));
						bound = command.program;
					}
					if (command.lines != lines) {
						commands.SetPrimitiveTopology(command.lines ? rhi::PrimitiveTopology::LineStrip : rhi::PrimitiveTopology::TriangleList);
						lines = command.lines;
					}
					if (command.stencilRef != reference) {
						commands.SetStencilRef(command.stencilRef);
						reference = command.stencilRef;
					}
					// A read this build does not declare yet keeps its raw index until the build with it is attached.
					std::uint32_t words[sizeof(FillBlock) / 4];
					std::memcpy(words, &command.block, sizeof(words));
					const std::size_t first = (command.filter ? offsetof(FilterBlock, source) : offsetof(FillBlock, textures)) / 4;
					for (std::uint32_t stage = 0; stage < 2; ++stage) {
						if (!command.reads[stage])
							continue;
						const auto declared = std::ranges::find(a_bindings.reads, command.reads[stage], &std::pair<const void*, org::DeclaredViewToken>::first);
						if (declared != a_bindings.reads.end())
							words[first + stage] = a_recording.Index(declared->second);
					}
					commands.PushConstants(rhi::ShaderStage::AllGraphics, 0, 0, 0, kConstantWords, words);
					commands.Draw(command.vertexCount, 1, 0, 0);
				}
				commands.EndPass();
			}

		private:
			std::shared_ptr<const Surface> surface;
			std::shared_ptr<const Slots> slots;
			std::shared_ptr<const Reads> reads;
			std::shared_ptr<const org::PassSkipGroup> group;
		};

		/** @brief The engine render target whose texture a_texture is, or -1. */
		std::int32_t EngineTargetOf(const ID3D11Resource* a_texture)
		{
			auto* renderer = CS_ENGINE_READ(Renderer, globals::game::renderer);
			if (!renderer || !a_texture)
				return -1;
			const auto& targets = renderer->GetRuntimeData().renderTargets;
			for (std::uint32_t i = 0; i < static_cast<std::uint32_t>(RE::RENDER_TARGET::kTOTAL); ++i)
				if (const auto* texture = REX::W32::AsReal(targets[i].texture);
					texture && (static_cast<const ID3D11Resource*>(texture) == a_texture || static_cast<const ID3D11Resource*>(Tripwire::Unwrap(texture)) == a_texture))
					return static_cast<std::int32_t>(i);
			return -1;
		}

		/** @brief The engine render target a_view reads, or -1. */
		std::int32_t EngineTargetOfView(ID3D11ShaderResourceView* a_view)
		{
			if (!a_view)
				return -1;
			// GFx has a view of its own, so the target is found by its texture.
			winrt::com_ptr<ID3D11Resource> resource;
			Tripwire::Unwrap(a_view)->GetResource(resource.put());
			return EngineTargetOf(resource.get());
		}

		/** @brief The declared read for a display texture, or null when it is read untracked. a_new: the build drawn with does not declare it yet. */
		const void* DeclaredRead(PathState& a_state, ID3D11ShaderResourceView* a_view, bool& a_new, bool& a_engineTarget)
		{
			a_new = false;
			a_engineTarget = false;
			if (!a_view)
				return nullptr;
			for (auto& read : a_state.reads)
				if (read.view.get() == a_view) {
					read.lastCommit = a_state.commits;
					a_new = read.generation > a_state.pendingReads;
					a_engineTarget = read.engineTarget;
					return read.texture.Key();
				}
			FrameAnchors::Texture texture;
			const auto target = EngineTargetOfView(a_view);
			if (target >= 0) {
				// Such as the local map's image.
				texture = AfterUpscale(FrameAnchors::Colour(static_cast<std::uint32_t>(target)));
			} else if (auto promoted = Engine::Native::PromotedTextureOf(a_view)) {
				texture = FrameAnchors::Texture(std::move(promoted));
			} else if (Engine::Native::IsTrackedTexture(a_view)) {
				winrt::com_ptr<ID3D11Resource> resource;
				a_view->GetResource(resource.put());
				const auto texture2D = resource.try_as<ID3D11Texture2D>();
				NativeResourceInfo info{};
				if (!texture2D || !Engine::Native::DescribeResource(texture2D.get(), info) || info.kind != NativeResourceKind::Image)
					return nullptr;
				D3D11_SHADER_RESOURCE_VIEW_DESC viewDesc{};
				a_view->GetDesc(&viewDesc);
				org::TextureDescription desc{};
				desc.contentLifetime = rhi::ContentLifetime::Persistent;
				desc.format = rhi::helpers::ToRHI(viewDesc.Format);
				desc.channels = 4;
				desc.hasSRV = true;
				desc.srvFormat = desc.format;
				texture = FrameAnchors::ShareImage(texture2D.get(), info.image, desc, "cs.scaleform.read");
			}
			if (!texture)
				return nullptr;
			Read read;
			read.view.copy_from(a_view);
			read.texture = texture;
			read.lastCommit = a_state.commits;
			read.generation = a_state.readsGeneration + 1;  // RegisterReads raises it after this run
			read.engineTarget = target >= 0;
			a_engineTarget = read.engineTarget;
			a_state.reads.push_back(std::move(read));
			a_state.readsChanged = true;
			a_new = true;
			return texture.Key();
		}

		const Surface* ScratchSurface(const PathState& a_state, std::int32_t a_scratch)
		{
			if (a_scratch < 0)
				return nullptr;
			for (const auto& surface : a_state.surfaces)
				if (surface->scratch == a_scratch)
					return surface.get();
			return nullptr;
		}

		void NoteInstance(const Surface& a_surface, std::uint32_t a_instance)
		{
			const auto place = a_surface.scratch >= 0 ? kRoles.size() + static_cast<std::size_t>(a_surface.scratch) : static_cast<std::size_t>(a_surface.role);
			auto& used = InstancesUsed()[place];
			if (used.load(std::memory_order_relaxed) <= a_instance)
				used.store(a_instance + 1, std::memory_order_relaxed);
		}

		/** @brief Stores the pending display's frame for this run. */
		void Commit()
		{
			auto& state = Path();
			auto* host = RenderGraphRuntime::Get().Host();
			if (!host)
				return;
			const org::RunRef run = org::host::CurrentRun(*host);
			const std::uint32_t instance = FrameAnchors::TapInstance();
			if (state.pending && state.pendingSurface)
				NoteInstance(*state.pendingSurface, instance);
			if (instance >= kInstances) {
				state.commitReason = "an Interface run past the UI stage's instances";
				return;
			}
			for (const auto& filled : state.filled[instance])
				filled->Store(run, nullptr);
			state.filled[instance].clear();
			if (!state.pending || !state.pendingSurface)
				return;
			const Display& display = *state.pending;
			const Surface& surface = *state.pendingSurface;
			if (surface.slots.size() <= instance)
				return;
			const auto& slots = surface.slots[instance];
			auto frame = std::make_shared<Frame>();

			++state.commits;
			std::vector<std::uint32_t> textures(display.textures.size(), 0);
			std::vector<const void*> reads(display.textures.size(), nullptr);
			// Textures that can't be read yet. Only the draws that read them are left out.
			std::vector<bool> waiting(display.textures.size(), false);
			const bool tracing = UiTrace::On();
			for (std::size_t i = 0; i < display.textures.size(); ++i) {
				auto* view = display.textures[i];
				// Other plugins' draws: a texture both devices share, read by its own descriptor.
				std::uint32_t layerIndex = 0;
				if (std::shared_ptr<const void> layerOwner; Tripwire::ForeignDraws::ResolvePicture(view, layerIndex, layerOwner)) {
					textures[i] = layerIndex;
					frame->owners.push_back(std::move(layerOwner));
					continue;
				}
				bool added = false, engineTarget = false;
				reads[i] = DeclaredRead(state, view, added, engineTarget);
				const char* readKind = !tracing                                ? nullptr :
				                       !reads[i]                               ? "untracked" :
				                       engineTarget                            ? "engine target" :
				                       added                                   ? "tracked (new: declared from the next build)" :
				                       Engine::Native::PromotedTextureOf(view) ? "promoted" :
				                                                                 "tracked";
				// The client declares the read from its next build on, and until that build switches in the raw index is the fallback. The glyph
				// cache's texture may be read then: a context write to a promoted texture ends with a move back to shader-read.
				std::optional<RenderGraph::UndeclaredAccess::DeclaredViewScope> declared;
				if (reads[i])
					declared.emplace();
				// An engine target has no binding of its own: Record puts the declared read's index in its place.
				if (reads[i] && engineTarget) {
					declared.reset();
					if (tracing)
						UiTrace::Resolved(i, readKind, added ? "a new engine target read, declared from the next build" : "");
					if (added) {
						state.partialReason = "a draw of a new engine target read (drawn once the UI stage's build declares it)";
						waiting[i] = true;
					}
					continue;
				}
				const KeptBindings::Kept* kept = nullptr;
				const auto outcome = state.bindings.Resolve(view, ::DCLF::GpuTextures::Tag(::DCLF::GpuTextures::Source::Scaleform)).Take(kept);
				declared.reset();
				if (!outcome.Ready()) {
					if (tracing)
						UiTrace::Resolved(i, readKind, ::DCLF::GpuTextures::DescribeFailure(view, 0, outcome));
					if (outcome.Waits()) {
						state.partialReason = "a draw of a texture that is still loading";
						waiting[i] = true;
						continue;
					}
					// Never readable: its draws read zero, as D3D11 reads a texture without a view.
					state.partialReason = "a texture that cannot be read (its draws read zero)";
					::RenderGraph::Frame::Driver::NoteTapError(::RenderGraph::Frame::Driver::TapError::Refused, ::RenderGraph::Frame::SegmentId::Count,
						fmt::format("a Scaleform texture reads zero: {}", ::DCLF::GpuTextures::DescribeFailure(view, 0, outcome)));
					textures[i] = ::DCLF::GpuTextures::Get().NullIndex();
					reads[i] = nullptr;
					continue;
				}
				if (tracing)
					UiTrace::Resolved(i, readKind);
				textures[i] = kept->index;
				frame->owners.push_back(kept->owner);
				frame->owners.push_back(kept->view);  // GFx may release its own before the GPU is done
			}

			// The GPU only reads a staging region, so frames with the same bytes share it.
			const std::uint64_t frameNumber = RenderGraph::Frame::Driver::Current().frame;
			for (auto& idle : state.stagings)
				if (idle.staging && idle.lastFrame + kStagingIdleFrames < frameNumber)
					idle = {};
			auto& kept = state.stagings[instance];
			kept.lastFrame = frameNumber;
			if (!kept.staging || kept.bytes != display.staging) {
				kept.staging = AcquireStaging("Scaleform", display.staging.size());
				if (!display.staging.empty())
					std::memcpy(kept.staging->mapped, display.staging.data(), display.staging.size());
				kept.bytes = display.staging;
			}
			frame->staging = kept.staging;

			frame->commands.reserve(display.commands.size());
			const auto waits = [&](const Command& a_command) {
				return std::ranges::any_of(a_command.textures, [&](std::int32_t a_texture) { return a_texture >= 0 && waiting[static_cast<std::size_t>(a_texture)]; });
			};
			for (std::size_t i = 0; i < display.commands.size(); ++i) {
				const Command& command = display.commands[i];
				if (command.kind == Command::Kind::ClearStencil && !state.pendingMasks)
					continue;
				FrameCommand& out = frame->commands.emplace_back();
				out.kind = command.kind;
				if (command.kind != Command::Kind::Draw)
					continue;
				out.program = waits(command) ? nullptr : state.pendingPrograms[i].get();
				out.vertexCount = command.vertexCount;
				out.stencilRef = command.stencilRef;
				out.lines = command.state.lines != 0;
				const auto textureOf = [&](std::uint32_t a_stage) {
					const std::int32_t texture = command.textures[a_stage];
					return texture >= 0 ? textures[static_cast<std::size_t>(texture)] : 0u;
				};
				for (std::uint32_t stage = 0; stage < 2; ++stage) {
					const std::int32_t texture = command.textures[stage];
					const auto* scratch = ScratchSurface(state, ScratchOf(texture));
					out.reads[stage] = texture >= 0 ? reads[static_cast<std::size_t>(texture)] : (scratch ? scratch->colour.Key() : nullptr);
				}
				out.filter = command.state.filter != 0;
				if (command.state.filter) {
					const FilterBlock filter{ .geometry = frame->staging->srvIndex,
						.vertexOffset = command.record,
						.matrixOffset = command.record + kFilterMatrixOffset,
						.constantsOffset = command.record + kFilterConstantsOffset,
						.source = textureOf(0),
						.second = textureOf(1),
						.sampler0 = state.samplers[command.samplers[0] & 3].Index(),
						.sampler1 = state.samplers[command.samplers[1] & 3].Index() };
					std::memcpy(&out.block, &filter, sizeof(filter));
					continue;
				}
				out.block = { .geometry = frame->staging->srvIndex,
					.record = command.record,
					.textures = { textureOf(0), textureOf(1) },
					.sampler = state.samplers[command.samplers[0] & 3].Index() };
			}
			for (const auto& program : state.pendingPrograms)
				if (program)
					frame->owners.push_back(program);
			for (const auto& sampler : state.samplers)
				frame->owners.push_back(sampler.Owner());

			const auto width = surface.Width(), height = surface.Height();
			frame->width = width;
			frame->height = height;
			frame->clear = display.clearTarget;
			frame->format = surface.colourFormat;
			// GFx lays a movie out for the screen size it was loaded at. After a window resize it is stretched onto the new size.
			float viewport[4] = { display.viewport[0], display.viewport[1], display.viewport[2], display.viewport[3] };
			if (display.scratch == -1 && display.layout[0] > 0.0f && display.layout[1] > 0.0f) {
				const float sx = static_cast<float>(width) / display.layout[0];
				const float sy = static_cast<float>(height) / display.layout[1];
				viewport[0] *= sx;
				viewport[1] *= sy;
				viewport[2] *= sx;
				viewport[3] *= sy;
			}
			frame->viewport = { viewport[0], viewport[1], viewport[2], viewport[3], 0.0f, 1.0f };
			// D3D11 clips to the viewport.
			const float left = std::clamp(viewport[0], 0.0f, static_cast<float>(width));
			const float top = std::clamp(viewport[1], 0.0f, static_cast<float>(height));
			const float right = std::clamp(viewport[0] + viewport[2], left, static_cast<float>(width));
			const float bottom = std::clamp(viewport[1] + viewport[3], top, static_cast<float>(height));
			frame->scissor = { static_cast<std::int32_t>(std::floor(left)), static_cast<std::int32_t>(std::floor(top)),
				static_cast<std::uint32_t>(std::ceil(right) - std::floor(left)), static_cast<std::uint32_t>(std::ceil(bottom) - std::floor(top)) };

			slots->Store(run, std::move(frame));
			state.instances->OpenDraw(run, instance, 1);
			state.filled[instance].push_back(slots);
			state.committed = true;
		}

		FrameAnchors::ClientDesc MakeClient(const PathState& a_state)
		{
			FrameAnchors::ClientDesc client{};
			client.id = kClientId;
			const auto groups = a_state.instanceSkips;
			auto declared = std::make_shared<Reads>();
			for (const auto& read : a_state.reads)
				declared->push_back(read.texture);
			// The first instance declares no scratch images, since nothing earlier in the frame wrote them.
			auto withScratch = std::make_shared<Reads>(*declared);
			for (const auto& surface : a_state.surfaces)
				if (surface->scratch >= 0 && surface->Drawable())
					withScratch->push_back(surface->colour);
			std::shared_ptr<const Reads> reads = std::move(withScratch);
			std::shared_ptr<const Reads> firstReads = std::move(declared);
			const auto firstInstance = FrameAnchors::FirstGraphInstance(Anchor::Interface);
			for (std::size_t i = 0; i < a_state.surfaces.size(); ++i) {
				std::shared_ptr<const Surface> surface = a_state.surfaces[i];
				if (!surface->Drawable())
					continue;
				// Scratch passes come first, as GFx draws a render target before the segment that reads it.
				FrameAnchors::PassDesc pass{ .name = fmt::format("cs.scaleform.draw.{}", i),
					.anchor = Anchor::Interface,
					.order = surface->scratch >= 0 ? surface->scratch : 100 + static_cast<std::int32_t>(i),
					.kind = FrameAnchors::PassKind::Render,
					.atExecution = true };
				pass.makeInstance = [surface, reads, firstReads, firstInstance, groups](std::uint32_t a_instance) -> std::shared_ptr<org::RenderPass> {
					if (a_instance >= surface->slots.size())
						return nullptr;
					return std::make_shared<DisplayPass>(surface, surface->slots[a_instance], firstInstance == a_instance ? firstReads : reads,
						a_instance < groups.size() ? groups[a_instance] : nullptr);
				};
				client.passes.push_back(std::move(pass));
			}
			client.maxInstances = kInstances;
			client.instances = [] { return kInstances; };
			client.instanceMajor = true;
			client.registerResources = [](org::RenderGraph& a_graph) {
				for (const auto& surface : Path().surfaces) {
					if (surface->declared)
						surface->declared->Register(a_graph);
					else if (!surface->ownId.empty() && surface->colour.Plain())
						a_graph.RegisterResource(org::ResourceIdentifier(surface->ownId), surface->colour.Plain());
				}
			};
			client.commit = [](const FrameAnchors::Point&) { Commit(); };
			return client;
		}

		/** @brief When the key changed, the next revision start makes the client again. */
		void ObserveClientKey(PathState& a_state)
		{
			a_state.clientKey.Observe(ClientKey{ a_state.surfacesGeneration, a_state.readsGeneration });
		}

		void DeclareInterfaceClient(PathState& a_state)
		{
			ObserveClientKey(a_state);
			a_state.client = RenderGraph::Frame::DeclareClient<ClientKey, ClientState>(
				kClientId, RenderGraph::Frame::DependsOn(a_state.clientKey.Var()),
				[](const RenderGraph::Frame::Inputs& a_in) -> std::optional<ClientKey> {
					const auto* key = Path().clientKey.Get(a_in);
					return key ? std::optional<ClientKey>(*key) : std::nullopt;
				},
				[](const ClientKey& a_key, FrameAnchors::ClientDesc& a_client) -> std::shared_ptr<ClientState> {
					auto& state = Path();
					std::erase_if(state.reads, [&](const Read& a_read) { return a_read.lastCommit + kReadIdleCommits < state.commits; });
					a_client = MakeClient(state);
					++state.registrations;
					const auto drawable = std::ranges::count_if(state.surfaces, [](const auto& a_surface) { return a_surface->Drawable(); });
					logger::info("[ORG] Scaleform: a client for the next revision with {} surfaces and {} tracked reads (registration {})", drawable,
						state.reads.size(), state.registrations);
					return std::make_shared<ClientState>(ClientState{ a_key.surfaces, a_key.reads });
				});
		}

		/** @brief Declares new tracked reads. Until the build with them switches in, they are drawn through their raw indices. */
		void RegisterReads(PathState& a_state)
		{
			a_state.readsChanged = false;
			++a_state.readsGeneration;
			ObserveClientKey(a_state);
			logger::info("[ORG] Scaleform: {} tracked textures read by the displays; the client is made again at the next revision to declare them",
				a_state.reads.size());
		}

		/** @brief The refusal reason for a display onto another target, naming the engine target when it is one. */
		const char* OtherTargetReason(ID3D11Texture2D* a_texture)
		{
			static const std::array<std::string, static_cast<std::size_t>(RE::RENDER_TARGET::kTOTAL)> s_engine = [] {
				std::array<std::string, static_cast<std::size_t>(RE::RENDER_TARGET::kTOTAL)> names;
				for (std::size_t i = 0; i < names.size(); ++i)
					names[i] = fmt::format("a render target that is not a surface (engine target {})", i);
				return names;
			}();
			const auto target = EngineTargetOf(a_texture);
			return target >= 0 ? s_engine[static_cast<std::size_t>(target)].c_str() :
			                     "a render target that is not a surface (not an engine target)";
		}

		std::int32_t EngineDepthOf(ID3D11Texture2D* a_texture)
		{
			auto* renderer = CS_ENGINE_READ(Renderer, globals::game::renderer);
			if (!renderer || !a_texture)
				return -1;
			const auto& targets = renderer->GetDepthStencilData().depthStencils;
			for (std::uint32_t i = 0; i < static_cast<std::uint32_t>(RE::RENDER_TARGETS_DEPTHSTENCIL::kTOTAL); ++i)
				if (targets[i].texture && Tripwire::Unwrap(targets[i].texture) == a_texture)
					return static_cast<std::int32_t>(i);
			return -1;
		}

		ID3D11RenderTargetView* FramebufferRtv()
		{
			auto* renderer = CS_ENGINE_READ(Renderer, globals::game::renderer);
			return renderer ? REX::W32::AsReal(renderer->GetRuntimeData().renderTargets[static_cast<std::uint32_t>(RE::RENDER_TARGET::kFRAMEBUFFER)].RTV) : nullptr;
		}

		winrt::com_ptr<ID3D11Texture2D> TextureOf(ID3D11RenderTargetView* a_rtv, DXGI_FORMAT& a_format)
		{
			a_format = DXGI_FORMAT_UNKNOWN;
			if (!a_rtv)
				return nullptr;
			auto* rtv = Tripwire::Unwrap(a_rtv);
			winrt::com_ptr<ID3D11Resource> resource;
			rtv->GetResource(resource.put());
			auto texture = resource.try_as<ID3D11Texture2D>();
			if (!texture)
				return nullptr;
			D3D11_RENDER_TARGET_VIEW_DESC desc{};
			rtv->GetDesc(&desc);
			a_format = desc.Format;
			return texture;
		}

		/** @brief The role's texture now and its view format. Null when the role has none. */
		winrt::com_ptr<ID3D11Texture2D> RoleTexture(Role a_role, DXGI_FORMAT& a_format)
		{
			if (a_role == Role::Framebuffer)
				return TextureOf(FramebufferRtv(), a_format);
			if (a_role == Role::Main || IsBook(a_role)) {
				auto* renderer = CS_ENGINE_READ(Renderer, globals::game::renderer);
				a_format = DXGI_FORMAT_UNKNOWN;
				const auto target = a_role == Role::Main ? static_cast<std::uint32_t>(RE::RENDER_TARGET::kMAIN) :
				                                           static_cast<std::uint32_t>(RE::RENDER_TARGET::kBOOK_TEXT_0) + (static_cast<std::uint32_t>(a_role) - static_cast<std::uint32_t>(Role::Book0));
				return renderer ? TextureOf(REX::W32::AsReal(renderer->GetRuntimeData().renderTargets[target].RTV), a_format) : nullptr;
			}
			winrt::com_ptr<ID3D11Texture2D> ui;
			ui.copy_from(HDRDisplayPasses::Get().UiTexture());
			a_format = ui ? DXGI_FORMAT_R8G8B8A8_UNORM : DXGI_FORMAT_UNKNOWN;
			return ui;
		}

		const char* RoleName(Role a_role)
		{
			static constexpr std::array<const char*, kRoles.size()> kNames{ "framebuffer", "HDR UI", "kMAIN", "kBOOK_TEXT_0", "kBOOK_TEXT_1", "kBOOK_TEXT_2", "kBOOK_TEXT_3" };
			return kNames[static_cast<std::size_t>(a_role)];
		}

		ID3D11Texture2D* RoleDepth(Role a_role)
		{
			auto* renderer = CS_ENGINE_READ(Renderer, globals::game::renderer);
			if (!renderer)
				return nullptr;
			const auto index = IsBook(a_role) ? RE::RENDER_TARGETS_DEPTHSTENCIL::kBOOK_TEXT : RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN;
			const auto& depth = renderer->GetDepthStencilData().depthStencils[static_cast<std::uint32_t>(index)];
			return depth.texture ? Tripwire::Unwrap(depth.texture) : nullptr;
		}

		/** @brief Imports a target that is neither an engine target nor HDR's UI texture. */
		FrameAnchors::Texture ImportTarget(ID3D11Texture2D* a_texture, DXGI_FORMAT a_format, const std::string& a_id)
		{
			org::TextureDescription desc{};
			desc.contentLifetime = rhi::ContentLifetime::Persistent;
			desc.format = rhi::helpers::ToRHI(a_format);
			desc.channels = 4;
			desc.hasRTV = true;
			desc.rtvFormat = desc.format;
			return FrameAnchors::ImportTexture(a_id, { .texture = a_texture, .views = &desc });
		}

		struct ColourTarget
		{
			ID3D11Texture2D* texture = nullptr;
			DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
		};

		/** @brief The display's target. While HDR is on, a display bound to kFRAMEBUFFER draws into HDR's UI texture instead. */
		ColourTarget UiTargetOf(const Display& a_display)
		{
			ColourTarget target{ a_display.target, a_display.targetFormat };
			if (a_display.scratch != -1 || !RenderGraph::Engine::UiTargets::DrawsIntoHdrUi())
				return target;
			DXGI_FORMAT format{};
			if (RoleTexture(Role::Framebuffer, format).get() != target.texture)
				return target;
			// HDR Display's twin keeps the texture alive, so the raw pointer outlives the com_ptr.
			const auto ui = RoleTexture(Role::HdrUi, format);
			if (!ui || format == DXGI_FORMAT_UNKNOWN)
				RenderGraph::Fatal("Scaleform", "HDR is on and its UI texture has no render target view");
			return { ui.get(), format };
		}

		/** @brief The graph texture of a role's target. A remade texture becomes that import's next version, never a new id. */
		FrameAnchors::Texture ColourOf(Role a_role, ID3D11Texture2D* a_colour, DXGI_FORMAT a_format, std::string& a_ownId)
		{
			a_ownId.clear();
			if (const auto target = EngineTargetOf(a_colour); target >= 0) {
				// UiTargetOf sends the displays to HDR's texture, so a surface of the back buffer is only drawn while HDR is off.
				if (target == static_cast<std::int32_t>(RE::RENDER_TARGET::kFRAMEBUFFER))
					if (auto backBuffer = RenderGraph::Engine::UiTargets::With(false).backBuffer)
						return backBuffer;
				return AfterUpscale(FrameAnchors::Colour(static_cast<std::uint32_t>(target)));
			}
			if (a_role == Role::HdrUi) {
				a_ownId = "cs.scaleform.hdr-ui";
				return HDRDisplayPasses::Get().Slot(HDRDisplayPasses::Texture::Ui);
			}
			return ImportTarget(a_colour, a_format, fmt::format("cs.scaleform.target.{}", static_cast<int>(a_role)));
		}

		FrameAnchors::Texture DepthTextureOf(ID3D11Texture2D* a_depth)
		{
			if (!a_depth)
				return {};
			const auto depth = EngineDepthOf(a_depth);
			return depth >= 0 ? AfterUpscale(FrameAnchors::Depth(static_cast<std::uint32_t>(depth))) : FrameAnchors::Texture{};
		}

		/** @brief Takes the size a_surface's draws can cover. Its depth may be the smaller one: main depth stands for the display-sized one. */
		D3D11_TEXTURE2D_DESC TakeSize(Surface& a_surface)
		{
			D3D11_TEXTURE2D_DESC desc{};
			a_surface.colourTexture->GetDesc(&desc);
			a_surface.width = desc.Width;
			a_surface.height = desc.Height;
			if (a_surface.depthTexture && a_surface.depth) {
				a_surface.width = std::min(a_surface.width, a_surface.depth.Width());
				a_surface.height = std::min(a_surface.height, a_surface.depth.Height());
			}
			return desc;
		}

		/** @brief Makes the role's surface. It has no passes when the target can't be imported. */
		std::shared_ptr<Surface> MakeSurface(Role a_role, ID3D11Texture2D* a_colour, DXGI_FORMAT a_format, ID3D11Texture2D* a_depth)
		{
			auto surface = std::make_shared<Surface>();
			surface->role = a_role;
			surface->colourTexture.copy_from(a_colour);
			surface->depthTexture.copy_from(a_depth);
			surface->colourFormat = rhi::helpers::ToRHI(a_format);
			surface->colour = ColourOf(a_role, a_colour, a_format, surface->ownId);
			surface->depth = DepthTextureOf(a_depth);
			if (surface->depth)
				surface->depthFormat = surface->depth.Format();
			const auto colourDesc = TakeSize(*surface);
			logger::info("[ORG] Scaleform: the {} surface: {} ({}x{}, DXGI format {}), depth {}", RoleName(a_role),
				!surface->ownId.empty() ? surface->ownId : (surface->colour.Id().empty() ? std::string("an engine target") : surface->colour.Id()), colourDesc.Width, colourDesc.Height, static_cast<int>(a_format),
				surface->depth ? "an engine depth-stencil" : (a_depth ? "not importable" : "none"));
			if (surface->colour && surface->colourFormat != rhi::Format::Unknown)
				surface->slots = MakeSlots();
			return surface;
		}

		/** @brief Queues every pipeline the surface may need, so they build while the game loads. */
		void QueuePrograms(PathState& a_state, const Surface& a_surface)
		{
			if (!a_surface.Drawable())
				return;
			const auto states = DrawStates(static_cast<bool>(a_surface.depth));
			for (const auto& drawState : states)
				a_state.programs->Queue({ drawState, a_surface.colourFormat, a_surface.depthFormat });
			logger::info("[ORG] Scaleform: {} pipelines queued for the {} surface", states.size(), RoleName(a_surface.role));
		}

		Surface* Find(const PathState& a_state, ID3D11Texture2D* a_colour)
		{
			for (const auto& surface : a_state.surfaces)
				if (surface->scratch < 0 && a_colour && surface->colourTexture.get() == a_colour)
					return surface.get();
			return nullptr;
		}

		/** @brief The role's surface now, or null. */
		Surface* RoleSurface(const PathState& a_state, Role a_role)
		{
			for (const auto& surface : a_state.surfaces)
				if (surface->scratch < 0 && surface->role == a_role)
					return surface.get();
			return nullptr;
		}

		/** @brief Replaces the role's surface with one made from its current texture. False when the role has none. */
		bool DeclareSurface(PathState& a_state, Role a_role)
		{
			DXGI_FORMAT format{};
			const auto texture = RoleTexture(a_role, format);
			if (!texture || format == DXGI_FORMAT_UNKNOWN)
				return false;
			auto surface = MakeSurface(a_role, texture.get(), format, RoleDepth(a_role));
			QueuePrograms(a_state, *surface);
			std::erase_if(a_state.surfaces, [&](const std::shared_ptr<Surface>& a_old) {
				if (a_old->scratch >= 0 || a_old->role != a_role)
					return false;
				// An older build's pass that still holds it draws nothing more.
				a_old->Clear();
				RenderGraphRuntime::Get().ReleaseAfterGpu(a_old);
				return true;
			});
			a_state.surfaces.push_back(std::move(surface));
			return true;
		}

		/** @brief Keeps a role's surface when its remade texture is the same graph texture, so nothing is rebuilt. Null when it isn't. */
		Surface* RefreshSurface(PathState& a_state, Role a_role, const ColourTarget& a_target)
		{
			auto* surface = RoleSurface(a_state, a_role);
			if (!surface || !surface->Drawable() || surface->colourFormat != rhi::helpers::ToRHI(a_target.format))
				return nullptr;
			std::string ownId;
			const auto colour = ColourOf(a_role, a_target.texture, a_target.format, ownId);
			if (!colour || !(colour == surface->colour) || ownId != surface->ownId)
				return nullptr;
			auto* depthTexture = RoleDepth(a_role);
			if (!(DepthTextureOf(depthTexture) == surface->depth))
				return nullptr;
			surface->colourTexture.copy_from(a_target.texture);
			surface->depthTexture.copy_from(depthTexture);
			const auto desc = TakeSize(*surface);
			logger::info("[ORG] Scaleform: the {} texture was made again ({}x{}); its surface draws it as the slot's next version, nothing is built",
				RoleName(a_role), desc.Width, desc.Height);
			return surface;
		}

		/**
		 * @brief After an adoption: the role surfaces take their targets' new engine objects, so that one nothing draws onto doesn't hold the
		 * replaced versions. While a book has its memory SurfaceFor does this for the pages, since a repeated render can still name the old one.
		 */
		void ReleaseReplacedTextures(PathState& a_state)
		{
			const bool booksHeld = ::RenderGraph::Frame::MemoryDemand::Held(::RenderGraph::Frame::MemoryDemand::Use::Book);
			for (const auto role : kRoles) {
				if (booksHeld && IsBook(role))
					continue;
				DXGI_FORMAT format{};
				const auto texture = RoleTexture(role, format);
				if (!texture)
					continue;
				const auto* surface = RoleSurface(a_state, role);
				if (!surface || surface->colourTexture.get() != texture.get() || surface->depthTexture.get() != RoleDepth(role))
					(void)RefreshSurface(a_state, role, { texture.get(), format });
			}
		}

		/** @brief The surface a_display draws onto. Null with a_reason when there is none yet or the graph can't draw onto it. */
		Surface* SurfaceFor(PathState& a_state, const Display& a_display, const ColourTarget& a_target, bool a_masks, const char*& a_reason)
		{
			if (a_display.scratch != -1) {
				auto* scratch = const_cast<Surface*>(ScratchSurface(a_state, a_display.scratch));
				if (!scratch || !scratch->Drawable())
					a_reason = "a render target of GFx's that no scratch image could take (larger than the screen, or all in use)";
				return scratch && scratch->Drawable() ? scratch : nullptr;
			}
			if (auto* surface = Find(a_state, a_target.texture)) {
				if (!surface->Drawable()) {
					a_reason = "a render target the graph cannot import";
					return nullptr;
				}
				if (surface->colourFormat != rhi::helpers::ToRHI(a_target.format)) {
					a_reason = "a render target view in another format than its surface's";
					return nullptr;
				}
				// The engine makes its main depth again when the render size changes, while the graph texture after the upscale stays.
				if (a_masks && surface->depth && a_display.depth && a_display.depth != surface->depthTexture.get() &&
					DepthTextureOf(a_display.depth) == surface->depth)
					surface->depthTexture.copy_from(a_display.depth);
				if (a_masks && (!surface->depth || a_display.depth != surface->depthTexture.get())) {
					a_reason = "a mask on a depth-stencil other than kMAIN's, or one the graph cannot import";
					return nullptr;
				}
				return surface;
			}
			for (const auto role : kRoles) {
				DXGI_FORMAT format{};
				if (RoleTexture(role, format).get() != a_target.texture)
					continue;
				if (auto* refreshed = RefreshSurface(a_state, role, a_target))
					return refreshed;
				logger::info("[ORG] Scaleform: the {} texture was made again as another graph resource; the Interface graph is built again with it",
					RoleName(role));
				if (DeclareSurface(a_state, role)) {
					++a_state.surfacesGeneration;
					ObserveClientKey(a_state);
				}
				a_reason = "a surface made again (drawn once the Interface graph is built with it)";
				return nullptr;
			}
			a_reason = OtherTargetReason(a_target.texture);
			return nullptr;
		}

		/** @brief Logs a draw state that was not queued ahead, once. */
		void NoteLateProgram(const ProgramKey& a_key)
		{
			static std::set<ProgramKey> s_logged;
			if (!s_logged.insert(a_key).second)
				return;
			logger::info(
				"[ORG] Scaleform programs: the pipeline for vertex kind {}, pixel kind {}, filter {}, blend {}, stencil {}, {} (colour format {}, "
				"depth format {}) was not queued ahead; its segments wait until it is built",
				a_key.state.vertexKind, a_key.state.pixelKind, a_key.state.filter, a_key.state.blend, static_cast<int>(a_key.state.stencil),
				a_key.state.lines ? "line strip" : "triangle list", static_cast<int>(a_key.colour), static_cast<int>(a_key.depth));
		}

		void Failure(const char* a_reason)
		{
			static Util::ReasonLog s_failures("[ORG] Scaleform: a segment did not draw on the graph and is left out", spdlog::level::err);
			s_failures.Report(a_reason);
		}

		const char* ReasonOf(FrameAnchors::RunStatus a_status)
		{
			switch (a_status) {
			case FrameAnchors::RunStatus::Idle:
				return "the Interface epoch did not run (idle)";
			case FrameAnchors::RunStatus::Refused:
				return "the Interface epoch refused the run";
			default:
				return "the Interface epoch failed";
			}
		}

		/** @brief Declares the scratch images that GFx's pushed render targets draw into, at the display size. */
		void MakeScratch(PathState& a_state)
		{
			const D3D11_TEXTURE2D_DESC desc{ .Width = 1,
				.Height = 1,
				.MipLevels = 1,
				.ArraySize = 1,
				.Format = DXGI_FORMAT_R8G8B8A8_UNORM,
				.SampleDesc = { .Count = 1 },
				.Usage = D3D11_USAGE_DEFAULT,
				.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET };
			for (std::uint32_t i = 0; i < kScratchTargets; ++i) {
				auto& texture = a_state.scratch[i];
				texture = RenderGraph::Frame::DeclareTexture2D(fmt::format("Scaleform::Scratch{}", i), RenderGraph::Frame::DisplaySized(desc),
					GraphResources::Options{ .lifetime = GraphResources::Lifetime::Transient, .versioned = true, .contentAcrossRuns = true });
				if (!texture || !texture->Versioned())
					RenderGraph::Fatal("Scaleform", fmt::format("scratch image {} could not be declared", i));
				auto surface = std::make_shared<Surface>();
				surface->scratch = static_cast<std::int32_t>(i);
				surface->ownId = texture->Name();
				surface->declared = texture.Get();
				surface->colour = RenderGraph::AnchorPasses::TextureOf(*texture);
				surface->colourFormat = kScratchFormat;
				surface->slots = MakeSlots();
				if (i == 0)
					QueuePrograms(a_state, *surface);
				a_state.surfaces.push_back(std::move(surface));
			}
			logger::info("[ORG] Scaleform: {} scratch images of {}x{} for GFx's render targets, declared on the display size", kScratchTargets,
				a_state.scratch[0]->Desc().Width, a_state.scratch[0]->Desc().Height);
		}
	}

	bool ScratchSize(std::uint32_t& a_width, std::uint32_t& a_height)
	{
		const auto& state = Path();
		a_width = a_height = 0;
		if (!state.setUp || !state.scratch[0])
			return false;
		a_width = state.scratch[0]->Desc().Width;
		a_height = state.scratch[0]->Desc().Height;
		return a_width && a_height;
	}

	std::uint32_t ScratchCount()
	{
		const auto& state = Path();
		return static_cast<std::uint32_t>(std::ranges::count_if(state.surfaces, [](const auto& a_surface) { return a_surface->scratch >= 0; }));
	}

	void Setup()
	{
		auto& state = Path();
		if (state.setUp)
			return;
		if (!RenderGraphRuntime::Get().IsActive())
			RenderGraph::Fatal("Scaleform", "the render graph is not active");
		for (std::uint32_t i = 0; i < state.samplers.size(); ++i) {
			// CreateShaders' samplers use LOD bias -0.5 and the top mip only.
			D3D11_SAMPLER_DESC desc{};
			desc.Filter = (i & 1) ? D3D11_FILTER_MIN_MAG_MIP_LINEAR : D3D11_FILTER_MIN_MAG_MIP_POINT;
			desc.AddressU = desc.AddressV = desc.AddressW = (i & 2) ? D3D11_TEXTURE_ADDRESS_CLAMP : D3D11_TEXTURE_ADDRESS_WRAP;
			desc.MipLODBias = -0.5f;
			desc.MaxAnisotropy = 1;
			desc.ComparisonFunc = D3D11_COMPARISON_ALWAYS;
			desc.MinLOD = 0.0f;
			desc.MaxLOD = 0.0f;
			state.samplers[i] = ShaderBindings::CreateSamplerFromD3D11(desc);
			if (!state.samplers[i])
				RenderGraph::Fatal("Scaleform", "the samplers could not be made (no descriptor service)");
		}
		state.instances = RunGate::Create("cs.scaleform.instances", kInstances);
		for (std::uint32_t i = 0; i < kInstances; ++i)
			state.instanceSkips.push_back(std::make_shared<InstanceSkip>(state.instances, i));
		state.programs = std::make_unique<::RenderGraph::Frame::ProgramSet<ProgramKey, RasterProgram>>("Scaleform.Programs",
			[](const ProgramKey& a_key) { return DescOf(a_key); });
		for (const auto role : kRoles)
			(void)DeclareSurface(state, role);
		MakeScratch(state);
		state.surfacesGeneration = 1;
		if (std::ranges::none_of(state.surfaces, [](const auto& a_surface) { return a_surface->Drawable(); }))
			RenderGraph::Fatal("Scaleform", "none of the surfaces' targets can be imported");
		DeclareInterfaceClient(state);
		// After the engine target set's own listener, which points the engine's targets at the new versions.
		::RenderGraph::Frame::Revision::OnVersionsAdopted([&state] { ReleaseReplacedTextures(state); });
		state.setUp = true;
		logger::info("[ORG] Scaleform: on; the client joins the Interface graph with the first revision");
	}

	bool Ready()
	{
		const auto& state = Path();
		return state.setUp && RenderGraphRuntime::Get().IsActive();
	}

	std::string DescribeInstances()
	{
		std::string out;
		const auto& used = InstancesUsed();
		for (std::size_t place = 0; place < used.size(); ++place)
			if (const auto reached = used[place].load(std::memory_order_relaxed))
				out += fmt::format("{}{} {}", out.empty() ? "" : ", ",
					place < kRoles.size() ? std::string(RoleName(kRoles[place])) : fmt::format("scratch {}", place - kRoles.size()), reached);
		return fmt::format("instances reached per surface, of {}: {}", kInstances, out.empty() ? "none" : out);
	}

	bool Submit(Display& a_display, const char*& a_reason, bool& a_lagged)
	{
		auto& state = Path();
		a_lagged = false;
		if (!Ready()) {
			a_reason = "the graph path is not set up";
			return false;
		}
		if (a_display.commands.empty() && !a_display.clearTarget)
			return true;  // the engine's renderer would draw nothing too
		// Masks inside a pushed render target are not drawn, because scratch images have no stencil surface.
		const bool masks = a_display.scratch == -1 && a_display.depth && std::ranges::any_of(a_display.commands, [](const Command& a_command) {
			return a_command.kind == Command::Kind::ClearStencil || a_command.state.stencil != Stencil::Off;
		});
		Surface* surface = SurfaceFor(state, a_display, UiTargetOf(a_display), masks, a_reason);
		if (!surface)
			return false;
		// The render thread never builds a pipeline. Until a revision with it is adopted the whole segment waits, since a missing fill or
		// mask would show wrong shapes. A missing texture leaves out only its own draws: it can take long, and the text around it is useful.
		state.pendingPrograms.assign(a_display.commands.size(), nullptr);
		bool building = false;
		for (std::size_t i = 0; i < a_display.commands.size(); ++i) {
			const Command& command = a_display.commands[i];
			if (command.kind != Command::Kind::Draw)
				continue;
			ProgramKey key{ command.state, surface->colourFormat, surface->depthFormat };
			if (!masks)
				key.state.stencil = Stencil::Off;
			state.pendingPrograms[i] = state.programs->Adopted(key);
			if (state.pendingPrograms[i])
				continue;
			if (state.programs->Want(key))
				NoteLateProgram(key);
			building = true;
		}
		const auto holdBack = [&](const char* a_text, bool a_lag = true) {
			state.pendingPrograms.clear();
			a_reason = a_text;
			a_lagged = a_lag;
			return false;
		};
		if (building)
			return holdBack("a pipeline is still building (drawn once it is built)");
		const auto held = state.client.Held(Anchor::Interface);
		if (!held.Placement().InStage()) {
			if (!FrameAnchors::IsRenderOwner())
				return holdBack("a segment off the render owner", false);
			return holdBack("no UI stage holds the client now (drawn once one does)");
		}
		if (held.Lagging())
			return holdBack("the UI stage's schedule does not hold the client yet");
		if (held->surfaces != state.surfacesGeneration)
			return holdBack("a surface made again (drawn once the UI stage's build with it switches in)");

		state.pending = &a_display;
		state.pendingSurface = surface;
		state.pendingMasks = masks;
		state.pendingReads = held->reads;
		state.partialReason = nullptr;
		state.commitReason = nullptr;
		state.committed = false;
		a_reason = nullptr;
		const auto result = FrameAnchors::Tap(kClientId);
		if (!result)
			a_reason = ReasonOf(result.status);
		else if (!state.committed)
			a_reason = state.commitReason ? state.commitReason : "the commit did not run";
		state.pending = nullptr;
		state.pendingSurface = nullptr;
		state.pendingPrograms.clear();
		if (state.readsChanged)
			RegisterReads(state);
		if (!a_reason) {
			a_reason = state.partialReason;
			return true;
		}
		Failure(a_reason);
		return false;
	}
}
