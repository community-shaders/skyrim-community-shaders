// The capture's object picture. See ObjectPicture.h.

#include "Features/DrawcallLimitFix/Diagnostics/MeshCapture/ObjectPicture.h"
#include "SceneRenderer/Render/Main/Resources.h"
#include "Diagnostics/Sections/Anchor.h"

#include "Features/DrawcallLimitFix/Diagnostics/Draws/DrawsView.h"
#include "SceneRenderer/Extensions/PassContext.h"
#include "SceneRenderer/Gpu/Pipelines/DrawPipelines.h"
#include "SceneRenderer/Gpu/Pipelines/DrawPipelinesRhi.h"
#include "SceneRenderer/Gpu/SetupPrograms.h"
#include "SceneRenderer/Render/Epochs/GraphConditions.h"
#include "SceneRenderer/Render/Internal.h"
#include "SceneRenderer/Render/Passes/DrawHelpers.h"
#include "SceneRenderer/Render/Resources/IndexPool.h"
#include "SceneRenderer/Render/Revision/Shapes.h"

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "RenderGraph/Async/Lanes.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "RenderGraph/ShaderTarget.h"

#include <ORGModuleServices/ShaderCompiler.h>
#include <OpenRenderGraph/Host/HostAccess.h>
#include <Render/PassBuilders.h>
#include <RenderPasses/Base/TypedRenderGraphPass.h>
#include <Resources/PixelBuffer.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <fstream>

namespace DCLF::Diagnostics::ObjectPicture
{
	using namespace Draws;

	namespace
	{
		constexpr const char *kArgumentsPass = "cs.dclf.object-picture.arguments", *kDrawsPass = "cs.dclf.object-picture.draws";
		constexpr const char* kPixelShader = "DrawcallLimitFix/ObjectPicturePS.hlsl";
		// Must match ObjectPictureCS.hlsl.
		struct PictureConstants
		{
			std::uint32_t sequencesIndex = 0, countsIndex = 0, argumentsIndex = 0, first = 0, capacity = 0, countWord = 0;
		};
		constexpr std::uint32_t kConstantWords = sizeof(PictureConstants) / 4;
		constexpr std::uint32_t kNoDraws = ~0u, kGroup = 64;
		constexpr std::uint32_t kArgumentWords = 6, kArgumentBytes = kArgumentWords * 4;
		static_assert(kSequenceDrawOffset == 116 && sizeof(DrawSequence) == 136, "ObjectPictureCS.hlsl's kSequenceArguments and kSequenceBytes");
		// The plain draws' push word that no vertex stage reads: ObjectPicturePS.hlsl's DrawIndex.
		constexpr std::uint32_t kPicturePushDraw = 17;
		static_assert(kPicturePushDraw < kDrawPushInstance);

		constexpr DXGI_FORMAT kTarget = DXGI_FORMAT_R32G32B32A32_UINT;

		const SetupPrograms::Compute kArgumentsProgram{ "DCLF object picture",
			[] { return ComputeProgram::Desc{ .source = "DrawcallLimitFix/ObjectPictureCS.hlsl", .constantWords = kConstantWords }; } };

		/** @brief One request's resources. The passes of the graphs built for it hold them. */
		struct Shared
		{
			std::shared_ptr<org::PixelBuffer> target;
			std::shared_ptr<org::Buffer> arguments;  // both phases' slots
			std::uint32_t width = 0, height = 0;
			std::uint32_t slots = 0;
			std::uint32_t phaseSlots = 0;

			std::atomic<bool> built{ false };
			PicturePipelines pipelines;  // before built
			std::string error;
			double pipelineMs = 0.0;
			std::atomic<std::uint32_t> missing{ 0 }, phaseTwoBase{ 0 };
			std::atomic<bool> tooSmall{ false };

			rhi::PipelineHandle VariantOf(rhi::PipelineHandle a_depth) const
			{
				for (const auto& [depth, variant] : pipelines.pipelines)
					if (depth == a_depth)
						return variant->GetHandle();
				return {};
			}
		};

		std::shared_ptr<Shared> current;  // render thread
		std::atomic<std::shared_ptr<Shared>> wanted;
		State state = State::Idle;
		std::string why;

		/** @brief The frame's calls of both phases, as the Z-prepass recorded them. */
		struct Call
		{
			std::uint32_t first = 0, capacity = 0, bucket = 0, phase = 0;
			rhi::PipelineHandle pipeline{};
			bool offsetDepth = false;
		};
		std::vector<Call> CallsOf(const PassFrame& a_frame, bool a_phaseTwo)
		{
			std::vector<Call> calls;
			for (std::uint32_t phase = 0; phase < (a_phaseTwo ? 2u : 1u); ++phase)
				for (const auto& call : a_frame.zCalls)
					calls.push_back({ phase * a_frame.sequenceDraws + call.first, call.capacity, call.bucket, phase, call.pipeline, call.terrainNear });
			return calls;
		}

		std::shared_ptr<const PassFrame> FrameOf(const org::PassPrepareContext& a_preparation, const Shared& a_shared, bool a_phaseTwo)
		{
			auto frame = CurrentFrame(a_preparation, RenderGraphRuntime::Segment::ZPrepass);
			return frame && frame->indirect.valid && frame->sequenceDraws * (a_phaseTwo ? 2u : 1u) <= a_shared.slots && frame->width <= a_shared.width &&
			               frame->height <= a_shared.height ?
			           frame :
			           nullptr;
		}

		struct ArgumentsBindings
		{
			org::DeclaredViewToken sequences, arguments;
			std::array<org::DeclaredViewToken, 2> counts;
		};
		struct Prepared
		{
			std::shared_ptr<const PassFrame> frame;
			std::shared_ptr<Shared> shared;
			std::shared_ptr<const ComputeProgram> program;
			std::array<std::uint32_t, kFramePushWords> framePushWords{};
			bool phaseTwo = false;
		};

		class ArgumentsPass final : public org::TypedRenderGraphPass<ArgumentsPass, Prepared, ArgumentsBindings>
		{
		public:
			ArgumentsPass(std::shared_ptr<Resources> a_resources, std::shared_ptr<Shared> a_shared, bool a_phaseTwo) :
				resources(std::move(a_resources)), shared(std::move(a_shared)), phaseTwo(a_phaseTwo) {}

			ArgumentsBindings Declare(org::PassBuilder& a_builder)
			{
				a_builder.PreferQueue(org::QueueKind::Graphics);
				ArgumentsBindings bindings{};
				bindings.sequences = a_builder.ShaderResource(*resources->sequences).View();
				for (std::size_t i = 0; i < bindings.counts.size(); ++i)
					bindings.counts[i] = a_builder.ShaderResource(*resources->zBucketCounts[i]).View();
				bindings.arguments = a_builder.UnorderedAccess(shared->arguments).View();
				return bindings;
			}

			void Revision(std::vector<std::uint64_t>&) const {}

			Prepared Prepare(const ArgumentsBindings&, const org::PassPrepareContext& a_preparation) const
			{
				Prepared prepared{ .frame = FrameOf(a_preparation, *shared, phaseTwo), .shared = shared, .program = kArgumentsProgram.Get(), .phaseTwo = phaseTwo };
				shared->tooSmall.store(!prepared.frame, std::memory_order_relaxed);
				if (prepared.frame)
					shared->phaseTwoBase.store(prepared.frame->sequenceDraws, std::memory_order_relaxed);
				return prepared;
			}

			static void Record(const ArgumentsBindings& a_bindings, const Prepared& a_prepared, org::PassRecordContext& a_recording)
			{
				if (!a_prepared.frame)
					return;
				const auto dispatch = [&](std::uint32_t a_first, std::uint32_t a_capacity, std::uint32_t a_countWord, std::uint32_t a_phase) {
					const PictureConstants constants{ a_recording.Index(a_bindings.sequences), a_recording.Index(a_bindings.counts[a_phase]), a_recording.Index(a_bindings.arguments),
						a_first, a_capacity, a_countWord };
					a_prepared.program->Dispatch(a_recording, std::span(reinterpret_cast<const std::uint32_t*>(&constants), kConstantWords), (a_capacity + kGroup - 1) / kGroup, 1, 1);
				};
				// Slots outside this frame's buckets may hold an earlier frame's draws.
				dispatch(0, a_prepared.shared->slots, kNoDraws, 0);
				const rhi::GlobalBarrier barrier = rhi::FullMemoryBarrier();
				a_recording.Commands().Barriers({ {}, {}, { &barrier, 1 } });
				for (const auto& call : CallsOf(*a_prepared.frame, a_prepared.phaseTwo))
					if (call.capacity)
						dispatch(call.first, call.capacity, call.bucket, call.phase);
			}

		private:
			std::shared_ptr<Resources> resources;
			std::shared_ptr<Shared> shared;
			bool phaseTwo;
		};

		struct DrawBindings
		{
			org::DeclaredViewToken target, depth;
			org::ResourceBindingToken sequences, arguments, pool;
		};

		class DrawPass final : public org::TypedRenderGraphPass<DrawPass, Prepared, DrawBindings>
		{
		public:
			DrawPass(std::shared_ptr<Resources> a_resources, std::shared_ptr<Shared> a_shared, bool a_phaseTwo) :
				resources(std::move(a_resources)), shared(std::move(a_shared)), phaseTwo(a_phaseTwo) {}

			DrawBindings Declare(org::PassBuilder& a_builder)
			{
				a_builder.PreferQueue(org::QueueKind::Graphics);
				const std::span<const org::SrvView> noViews{};
				DrawBindings bindings{};
				bindings.target = a_builder.RenderTarget(shared->target).View();
				bindings.depth = a_builder.DepthReadWrite(resources->nativeDepth).View();
				bindings.arguments = a_builder.IndirectArguments(shared->arguments);
				a_builder.ShaderResource(*resources->sequences, noViews);
				bindings.sequences = a_builder.IndirectArguments(*resources->sequences).Resource();
				bindings.pool = a_builder.IndexBuffer(*resources->pool->indices);
				if (resources->scene->vertexStream)
					a_builder.ShaderResource(*resources->scene->vertexStream, noViews);
				DeclareFrameBuffers(a_builder, *resources, FrameRecordKind::Depth);
				a_builder.ShaderResource(resources->frameConstants, noViews);
				return bindings;
			}

			void Revision(std::vector<std::uint64_t>&) const {}

			Prepared Prepare(const DrawBindings&, const org::PassPrepareContext& a_preparation) const
			{
				return { .frame = FrameOf(a_preparation, *shared, phaseTwo), .shared = shared, .framePushWords = MainFramePushWords(resources->frameConstantsAddress, resources->frameConstantsRef, resources->frameBlocks.get()), .phaseTwo = phaseTwo };
			}

			static void Record(const DrawBindings& a_bindings, const Prepared& a_prepared, org::PassRecordContext& a_recording)
			{
				if (!a_prepared.frame)
					return;
				const auto& frame = *a_prepared.frame;
				const auto& shared = *a_prepared.shared;
				auto& commands = a_recording.Commands();
				commands.SetDescriptorHeaps(frame.resourceHeap, frame.samplerHeap);
				auto depth = LoadedDepth(a_recording, a_bindings.depth);
				rhi::ColorAttachment colour{};
				colour.rtv = a_recording.View(a_bindings.target);
				colour.loadOp = rhi::LoadOp::Clear;
				colour.storeOp = rhi::StoreOp::Store;
				colour.clear.type = rhi::ClearValueType::Color;
				colour.clear.format = rhi::helpers::ToRHI(kTarget);
				std::fill(std::begin(colour.clear.rgba), std::end(colour.clear.rgba), 0.0f);
				colour.resource = a_recording.Resolve(a_bindings.target.Resource()).GetHandle();
				rhi::PassBeginInfo begin{};
				begin.width = frame.width;
				begin.height = frame.height;
				begin.minDepth = frame.minDepth;
				begin.maxDepth = frame.maxDepth;
				begin.depth = &depth;
				begin.colors = { &colour, 1 };
				begin.debugName = "DCLF object picture";
				commands.BeginPass(begin);
				commands.SetPrimitiveTopology(rhi::PrimitiveTopology::TriangleList);
				commands.BindLayout(frame.indirect.zLayout);
				commands.PushConstants(rhi::ShaderStage::AllGraphics, 0, kFramePushBinding, 0, kFramePushWords, a_prepared.framePushWords.data());
				commands.SetIndexBuffer(rhi::IndexBufferView{ a_recording.Resolve(a_bindings.pool).GetHandle(), 0, 0, rhi::Format::R16_UInt });
				const RenderGraph::BufferRef sequencesRef = RecordingBufferRef(a_recording, a_bindings.sequences);
				const auto arguments = a_recording.Resolve(a_bindings.arguments).GetHandle();
				const std::uint64_t argumentsOffset = PlainDrawArgumentsOffset() - (kSequenceDrawOffset - 4);
				std::uint32_t missing = 0;
				for (const auto& call : CallsOf(frame, a_prepared.phaseTwo)) {
					const auto variant = shared.VariantOf(call.pipeline);
					if (!variant.valid()) {
						missing += call.capacity ? 1u : 0u;
						continue;
					}
					commands.BindPipeline(variant);
					// The instance a draw's vertex stage finds its sequence by counts from its bucket's first.
					std::uint32_t words[kDrawPushWords]{};
					const RenderGraph::BufferRef sequence = sequencesRef + std::uint64_t(call.first) * sizeof(DrawSequence);
					words[kZDrawPushSequences] = sequence.viewSlot;
					words[kZDrawPushSequences + 1] = sequence.byteOffset;
					words[kZDrawPushOffsetDepth] = call.offsetDepth ? 1u : 0u;
					for (std::uint32_t i = 0; i < call.capacity; ++i) {
						words[kPicturePushDraw] = call.first + i;
						commands.PushConstants(rhi::ShaderStage::AllGraphics, 0, kDrawPushBinding, 0, kDrawPushWords, words);
						commands.ExecuteIndirect(frame.indirect.zDrawSignature, arguments, std::uint64_t(call.first + i) * kArgumentBytes + argumentsOffset, {}, 0, 1);
					}
				}
				commands.EndPass();
				a_prepared.shared->missing.store(missing, std::memory_order_relaxed);
			}

		private:
			std::shared_ptr<Resources> resources;
			std::shared_ptr<Shared> shared;
			bool phaseTwo;
		};

		std::vector<std::byte> CompilePixelStage(std::string& a_error)
		{
			const auto path = std::filesystem::path(RenderGraphRuntime::kShaderDirectory) / kPixelShader;
			std::ifstream file(path, std::ios::binary);
			const std::string text((std::istreambuf_iterator<char>(file)), {});
			auto* compiler = RenderGraphRuntime::Get().ShaderCompiler();
			if (text.empty() || !compiler) {
				a_error = text.empty() ? fmt::format("{} is missing", path.string()) : "no shader compiler";
				return {};
			}
			org::services::ShaderCompileRequest request{};
			request.sourceName = path.string();
			request.source = std::as_bytes(std::span(text));
			request.entryPoint = L"main";
			request.target = ::RenderGraph::Backend::IsD3D12() && !::RenderGraph::Backend::D3D12InstanceWord() ? L"ps_6_8" : L"ps_6_6";
			::RenderGraph::ShaderTarget::Apply(request);
			request.languageVersion = L"2018";
			request.includeDirectories = { RenderGraphRuntime::kShaderDirectory };
			const auto artifact = compiler->CompileHere(std::move(request));
			if (!artifact)
				a_error = artifact.diagnostics.substr(0, 1000);
			return artifact.binary;
		}

		State Fail(std::string a_why)
		{
			why = std::move(a_why);
			wanted.store(nullptr, std::memory_order_release);
			return state = State::Failed;
		}
	}

	bool Wanted()
	{
		const auto shared = wanted.load(std::memory_order_acquire);
		return shared && shared->built.load(std::memory_order_acquire);
	}

	void Emit(const Api::PassContext& a_context, Api::PassOut& a_out)
	{
		const auto shared = a_context.Conditions().objectPicture ? wanted.load(std::memory_order_acquire) : nullptr;
		const auto& resources = a_context.Main();
		if (!shared || !resources->pool)
			return;
		const bool phaseTwo = a_context.PhaseTwo();
		a_out.Add(kArgumentsPass, Api::PassKind::Compute, std::make_shared<ArgumentsPass>(resources, shared, phaseTwo));
		a_out.Add(kDrawsPass, Api::PassKind::Render, std::make_shared<DrawPass>(resources, shared, phaseTwo));
	}

	bool Begin(std::string& a_why)
	{
		End();
		auto* host = RenderGraphRuntime::Get().Host();
		const auto* draws = DrawsView::Find();
		const auto resources = draws ? draws->resources : nullptr;
		const auto catalog = DrawPipelines::Get().HeldCatalog(InNativeGameHalf());
		if (!host || !resources || !resources->sequences || !resources->width || !resources->height) {
			a_why = "the main view's GPU resources do not exist yet";
			return false;
		}
		if (GraphBuiltForCpu()) {
			a_why = "this cell is drawn by the CPU-driven pipeline (interiors, and GPUs without the GPU pipeline), which the picture does not cover";
			return false;
		}
		if (!catalog || !IndirectStateValid(*catalog)) {
			a_why = "no draw pipeline is published yet";
			return false;
		}
		auto shared = std::make_shared<Shared>();
		shared->width = resources->width;
		shared->height = resources->height;
		// The sequence buffer's size, so a frame that fits it fits here. One that outgrows it meanwhile is left out and noted.
		const auto sequences = resources->sequences->Get();
		shared->slots = static_cast<std::uint32_t>(sequences->GetSize() / sizeof(DrawSequence));
		try {
			org::TextureDescription desc{};
			desc.contentLifetime = rhi::ContentLifetime::Transient;
			desc.imageDimensions = { { shared->width, shared->height, 0, 0 } };
			desc.channels = 4;
			desc.format = rhi::helpers::ToRHI(kTarget);
			desc.hasRTV = true;
			desc.rtvFormat = desc.format;
			shared->target = org::PixelBuffer::CreateShared(desc);
			shared->target->SetName(::Diagnostics::Anchor::kObjectPicture);
			shared->arguments = CreateWords(std::uint64_t(shared->slots) * kArgumentWords, true, "cs.dclf.object-picture.arguments");
		} catch (const std::exception& e) {
			a_why = fmt::format("its buffers could not be made: {}", e.what());
			return false;
		}
		const bool posted = ::RenderGraph::Frame::Detach(::RenderGraph::Frame::Executor::Streaming, "DCLF object picture pipelines", [shared, catalog, device = org::host::Device(*host)] {
			const auto start = std::chrono::steady_clock::now();
			if (const auto pixel = CompilePixelStage(shared->error); !pixel.empty())
				shared->pipelines = MakePicturePipelines(*catalog, device, pixel, kTarget);
			shared->pipelineMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
			shared->built.store(true, std::memory_order_release);
		});
		if (!posted) {
			a_why = "the scheduler refused its pipelines";
			return false;
		}
		current = shared;
		wanted.store(std::move(shared), std::memory_order_release);
		state = State::Building;
		why.clear();
		return true;
	}

	State Poll()
	{
		if (state != State::Building && state != State::Ready)
			return state;
		if (!current->built.load(std::memory_order_acquire))
			return state;
		if (current->pipelines.pipelines.empty())
			return Fail(fmt::format("no pipeline for it could be built ({})", current->error.empty() ? current->pipelines.error : current->error));
		if (GraphBuiltForCpu())
			return Fail("the cell changed to one the CPU-driven pipeline draws");
		return state = AttachedGraphConditions().objectPicture ? State::Ready : State::Building;
	}

	const std::string& Why() { return why; }

	std::optional<org::capture::CopyChoice> Choose(const org::capture::WriteInfo& a_info)
	{
		// The sequences are taken where the picture reads them: the colour epoch writes over them.
		if (a_info.input ? a_info.pass == kDrawsPass && !a_info.texture && a_info.name.starts_with("cs.dclf.sequences") :
						   (a_info.pass == kDrawsPass && a_info.texture && a_info.format == rhi::helpers::ToRHI(kTarget)) || a_info.pass == kArgumentsPass)
			return org::capture::CopyChoice{ .full = 1 };
		return std::nullopt;
	}

	bool WantsInputs(std::string_view a_pass) { return a_pass == kDrawsPass; }

	Shot Take()
	{
		Shot shot;
		if (!current)
			return shot;
		const auto& s = *current;
		shot.width = s.width;
		shot.height = s.height;
		shot.slots = s.slots;
		shot.phaseTwoBase = s.phaseTwoBase.load(std::memory_order_relaxed);
		shot.tooSmall = s.tooSmall.load(std::memory_order_relaxed);
		shot.pipelines = static_cast<std::uint32_t>(s.pipelines.pipelines.size());
		shot.pipelinesFailed = s.pipelines.failed;
		shot.pipelinesMissing = s.missing.load(std::memory_order_relaxed);
		shot.stageBytes = s.pipelines.stageBytes;
		shot.pipelineMs = s.pipelineMs;
		return shot;
	}

	bool Read(const Shot& a_shot, const org::capture::ContentsRecord& a_contents, Picture& a_picture, std::string& a_why)
	{
		using Copy = org::capture::ContentsRecord::Copy;
		using What = org::capture::ContentsRecord::What;
		if (!a_shot.slots) {
			a_why = "it was not asked for";
			return false;
		}
		if (a_shot.tooSmall) {
			a_why = "the frame's draws outgrew its buffers, or the resolution changed";
			return false;
		}
		const Copy *pixels = nullptr, *arguments = nullptr, *sequences = nullptr;
		for (const auto& copy : a_contents.index) {
			if (copy.pass == kArgumentsPass && copy.what == What::Buffer && !copy.input)
				arguments = &copy;
			else if (copy.pass == kDrawsPass && copy.what == What::Full && !copy.input && copy.format == rhi::helpers::ToRHI(kTarget))
				pixels = &copy;
			else if (copy.pass == kDrawsPass && copy.what == What::Buffer && copy.input)
				sequences = &copy;
		}
		if (!pixels || !arguments || !sequences || arguments->bytes < std::uint64_t(a_shot.slots) * kArgumentBytes) {
			a_why = "the frame has no copy of it: the depth epoch did not run, or the capture's budget had no room";
			return false;
		}
		const auto bytes = std::ranges::find(a_contents.files, "contents.bin", &org::capture::FrameRecord::File::name);
		if (bytes == a_contents.files.end()) {
			a_why = "the frame's copies have no bytes";
			return false;
		}
		// Copied out: the copies follow each other without alignment.
		const auto words = [&](const Copy& a_copy, void* a_to, std::uint64_t a_offset, std::size_t a_size) {
			if (a_offset + a_size <= a_copy.bytes)
				std::memcpy(a_to, bytes->bytes.data() + a_copy.offset + a_offset, a_size);
			else
				std::memset(a_to, 0, a_size);
		};
		static_cast<Shot&>(a_picture) = a_shot;
		std::vector<std::uint32_t> at(a_shot.slots, kNone);
		for (std::uint32_t slot = 0; slot < a_shot.slots; ++slot) {
			std::uint32_t instances = 0;
			words(*arguments, &instances, std::uint64_t(slot) * kArgumentBytes + 4, sizeof(instances));
			if (!instances)
				continue;
			at[slot] = static_cast<std::uint32_t>(a_picture.draws.size());
			auto& draw = a_picture.draws.emplace_back(Draw{ .slot = slot, .phaseTwo = slot >= a_shot.phaseTwoBase });
			words(*sequences, &draw.sequence, std::uint64_t(slot) * sizeof(DrawSequence), sizeof(DrawSequence));
		}
		const std::size_t count = std::size_t(a_shot.width) * a_shot.height;
		a_picture.draw.resize(count);
		a_picture.triangle.resize(count);
		a_picture.depth.resize(count);
		std::vector<std::array<std::uint32_t, 4>> row(a_shot.width);
		for (std::uint32_t y = 0; y < a_shot.height; ++y) {
			words(*pixels, row.data(), y * pixels->rowPitch, row.size() * sizeof(row[0]));
			for (std::uint32_t x = 0; x < a_shot.width; ++x) {
				const std::size_t i = std::size_t(y) * a_shot.width + x;
				const auto& pixel = row[x];
				a_picture.draw[i] = pixel[0] - 1;  // 0, no draw, becomes kNone
				a_picture.triangle[i] = pixel[1];
				a_picture.depth[i] = pixel[2];
				if (pixel[0] && pixel[0] - 1 < a_shot.slots && at[pixel[0] - 1] != kNone)
					++a_picture.draws[at[pixel[0] - 1]].pixels;
			}
		}
		return true;
	}

	void End()
	{
		wanted.store(nullptr, std::memory_order_release);
		current.reset();
		state = State::Idle;
	}
}
