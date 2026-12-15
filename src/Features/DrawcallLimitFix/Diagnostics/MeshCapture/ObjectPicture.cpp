// The capture's object picture. See ObjectPicture.h.

#include "Features/DrawcallLimitFix/Diagnostics/MeshCapture/ObjectPicture.h"
#include "Features/DrawcallLimitFix/Core/Render/Main/Resources.h"

#include "Features/DrawcallLimitFix/Core/Extensions/PassContext.h"
#include "Features/DrawcallLimitFix/Core/Gpu/Pipelines/DrawPipelines.h"
#include "Features/DrawcallLimitFix/Core/Gpu/Pipelines/DrawPipelinesRhi.h"
#include "Features/DrawcallLimitFix/Core/Gpu/SetupPrograms.h"
#include "Features/DrawcallLimitFix/Core/Render/Epochs/GraphConditions.h"
#include "Features/DrawcallLimitFix/Core/Render/Internal.h"
#include "Features/DrawcallLimitFix/Core/Render/Passes/DrawHelpers.h"
#include "Features/DrawcallLimitFix/Core/Render/Resources/IndexPool.h"
#include "Features/DrawcallLimitFix/Core/Render/Revision/Shapes.h"
#include "Features/DrawcallLimitFix/Diagnostics/Draws/DrawsView.h"

#include "RenderGraph/Async/Lanes.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "RenderGraph/ShaderTarget.h"
#include "Utils/Align.h"

#include <ORGModuleServices/ShaderCompiler.h>
#include <OpenRenderGraph/Host/HostAccess.h>
#include <Render/PassBuilders.h>
#include <RenderPasses/Base/TypedRenderGraphPass.h>
#include <Resources/PixelBuffer.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <fstream>

namespace DCLF::Diagnostics::ObjectPicture
{
	using namespace Draws;

	namespace
	{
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

		constexpr std::uint32_t kPixelBytes = 16;
		constexpr DXGI_FORMAT kTarget = DXGI_FORMAT_R32G32B32A32_UINT;

		const SetupPrograms::Compute kArgumentsProgram{ "DCLF object picture",
			[] { return ComputeProgram::Desc{ .source = "DrawcallLimitFix/ObjectPictureCS.hlsl", .constantWords = kConstantWords }; } };

		/** @brief One request's resources. The passes of the graphs built for it hold them. */
		struct Shared
		{
			std::shared_ptr<org::PixelBuffer> target;
			std::shared_ptr<org::Buffer> arguments;  // both phases' slots
			std::shared_ptr<org::Buffer> pixelsBack, argumentsBack, sequencesBack;
			std::uint32_t width = 0, height = 0, rowPitch = 0;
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
					if (SameHandle(depth, a_depth))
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

		struct CopyBindings
		{
			org::ResourceBindingToken target, arguments, sequences;
		};

		/** @brief Copies the picture to the host with the sequences it names, which the colour epoch writes over. */
		class CopyPass final : public org::TypedRenderGraphPass<CopyPass, Prepared, CopyBindings>
		{
		public:
			CopyPass(std::shared_ptr<Resources> a_resources, std::shared_ptr<Shared> a_shared, bool a_phaseTwo) :
				resources(std::move(a_resources)), shared(std::move(a_shared)), phaseTwo(a_phaseTwo) {}

			CopyBindings Declare(org::PassBuilder& a_builder)
			{
				a_builder.PreferQueue(org::QueueKind::Graphics);
				CopyBindings bindings{};
				bindings.target = a_builder.CopySource(shared->target);
				bindings.arguments = a_builder.CopySource(shared->arguments);
				bindings.sequences = a_builder.CopySource(*resources->sequences);
				a_builder.CopyDestination(shared->pixelsBack);
				a_builder.CopyDestination(shared->argumentsBack);
				a_builder.CopyDestination(shared->sequencesBack);
				return bindings;
			}

			void Revision(std::vector<std::uint64_t>&) const {}

			Prepared Prepare(const CopyBindings&, const org::PassPrepareContext& a_preparation) const
			{
				return { .frame = FrameOf(a_preparation, *shared, phaseTwo), .shared = shared, .phaseTwo = phaseTwo };
			}

			static void Record(const CopyBindings& a_bindings, const Prepared& a_prepared, org::PassRecordContext& a_recording)
			{
				if (!a_prepared.frame)
					return;
				const auto& shared = *a_prepared.shared;
				auto& commands = a_recording.Commands();
				rhi::BufferTextureCopyFootprint copy{};
				copy.texture = a_recording.Resolve(a_bindings.target).GetHandle();
				copy.buffer = shared.pixelsBack->GetAPIResource().GetHandle();
				copy.footprint = { 0, shared.rowPitch, shared.width, shared.height, 1 };
				commands.CopyTextureToBuffer(copy);
				commands.CopyBufferRegion(shared.argumentsBack->GetAPIResource().GetHandle(), 0, a_recording.Resolve(a_bindings.arguments).GetHandle(), 0,
					std::uint64_t(shared.slots) * kArgumentBytes);
				const std::uint32_t slots = a_prepared.frame->sequenceDraws * (a_prepared.phaseTwo ? 2u : 1u);
				commands.CopyBufferRegion(shared.sequencesBack->GetAPIResource().GetHandle(), 0, a_recording.Resolve(a_bindings.sequences).GetHandle(), 0,
					std::uint64_t(slots) * sizeof(DrawSequence));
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

		std::shared_ptr<org::Buffer> HostCopy(std::uint64_t a_bytes, const char* a_name)
		{
			auto buffer = org::Buffer::CreateShared(rhi::ContentLifetime::Transient, rhi::HeapType::Readback, a_bytes);
			buffer->SetName(a_name);
			return buffer;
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
		a_out.Add("cs.dclf.object-picture.arguments", Api::PassKind::Compute, std::make_shared<ArgumentsPass>(resources, shared, phaseTwo));
		a_out.Add("cs.dclf.object-picture.draws", Api::PassKind::Render, std::make_shared<DrawPass>(resources, shared, phaseTwo));
		a_out.Add("cs.dclf.object-picture.copy", Api::PassKind::Copy, std::make_shared<CopyPass>(resources, shared, phaseTwo));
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
		shared->rowPitch = Util::AlignUp<std::uint32_t>(shared->width * kPixelBytes, 256);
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
			shared->target->SetName("cs.dclf.object-picture");
			shared->arguments = CreateWords(std::uint64_t(shared->slots) * kArgumentWords, true, "cs.dclf.object-picture.arguments");
			shared->pixelsBack = HostCopy(std::uint64_t(shared->rowPitch) * shared->height, "cs.dclf.object-picture.pixels-host");
			shared->argumentsBack = HostCopy(std::uint64_t(shared->slots) * kArgumentBytes, "cs.dclf.object-picture.arguments-host");
			shared->sequencesBack = HostCopy(std::uint64_t(shared->slots) * sizeof(DrawSequence), "cs.dclf.object-picture.sequences-host");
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

	void Clear()
	{
		if (!current)
			return;
		void* data = nullptr;
		current->argumentsBack->GetAPIResource().Map(&data);
		if (data) {
			std::memset(data, 0xFF, kArgumentBytes);
			current->argumentsBack->GetAPIResource().Unmap(0, kArgumentBytes);
		}
	}

	bool Read(Picture& a_picture, std::string& a_why)
	{
		if (!current) {
			a_why = "it was not asked for";
			return false;
		}
		auto& s = *current;
		const auto map = [](const std::shared_ptr<org::Buffer>& a_buffer) {
			void* data = nullptr;
			a_buffer->GetAPIResource().Map(&data);
			return static_cast<const std::byte*>(data);
		};
		const auto* arguments = reinterpret_cast<const std::uint32_t*>(map(s.argumentsBack));
		const auto* sequences = reinterpret_cast<const DrawSequence*>(map(s.sequencesBack));
		const auto* pixels = map(s.pixelsBack);
		const auto unmap = [&] {
			for (const auto& buffer : { s.argumentsBack, s.sequencesBack, s.pixelsBack })
				buffer->GetAPIResource().Unmap(0, 0);
		};
		if (!arguments || !sequences || !pixels || arguments[1] == ~0u) {
			a_why = s.tooSmall.load(std::memory_order_relaxed) ? "the frame's draws outgrew its buffers, or the resolution changed" : "the depth epoch did not run in that frame";
			unmap();
			return false;
		}
		a_picture.width = s.width;
		a_picture.height = s.height;
		a_picture.pipelines = static_cast<std::uint32_t>(s.pipelines.pipelines.size());
		a_picture.pipelinesFailed = s.pipelines.failed;
		a_picture.pipelinesMissing = s.missing.load(std::memory_order_relaxed);
		a_picture.stageBytes = s.pipelines.stageBytes;
		a_picture.pipelineMs = s.pipelineMs;
		const std::uint32_t phaseTwoBase = s.phaseTwoBase.load(std::memory_order_relaxed);
		std::vector<std::uint32_t> at(s.slots, kNone);
		for (std::uint32_t slot = 0; slot < s.slots; ++slot)
			if (arguments[std::size_t(slot) * kArgumentWords + 1]) {
				at[slot] = static_cast<std::uint32_t>(a_picture.draws.size());
				a_picture.draws.push_back({ slot, slot >= phaseTwoBase, sequences[slot], 0 });
			}
		const std::size_t count = std::size_t(s.width) * s.height;
		a_picture.draw.resize(count);
		a_picture.triangle.resize(count);
		a_picture.depth.resize(count);
		for (std::uint32_t y = 0; y < s.height; ++y) {
			const auto* row = reinterpret_cast<const std::uint32_t*>(pixels + std::size_t(y) * s.rowPitch);
			for (std::uint32_t x = 0; x < s.width; ++x, row += 4) {
				const std::size_t i = std::size_t(y) * s.width + x;
				a_picture.draw[i] = row[0] - 1;  // 0, no draw, becomes kNone
				a_picture.triangle[i] = row[1];
				a_picture.depth[i] = row[2];
				if (row[0] && row[0] - 1 < s.slots && at[row[0] - 1] != kNone)
					++a_picture.draws[at[row[0] - 1]].pixels;
			}
		}
		unmap();
		return true;
	}

	void End()
	{
		wanted.store(nullptr, std::memory_order_release);
		current.reset();
		state = State::Idle;
	}
}
