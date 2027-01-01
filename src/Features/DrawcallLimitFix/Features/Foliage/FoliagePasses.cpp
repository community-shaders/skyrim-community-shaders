// The foliage visibility path's compute passes, between the colour segment's BuildDraws and its draws.

#include "Features/DrawcallLimitFix/Features/Foliage/Foliage.h"
#include "SceneRenderer/Extensions/PassContext.h"
#include "SceneRenderer/Gpu/Pipelines/FoliageVisibility.h"
#include "SceneRenderer/Gpu/SetupPrograms.h"
#include "SceneRenderer/Render/DrawFamilies/FamilySlots.h"
#include "SceneRenderer/Render/Main/Resources.h"
#include "SceneRenderer/Render/Passes/DrawHelpers.h"
#include "SceneRenderer/Render/Resources/DrawIds.h"
#include "SceneRenderer/Render/Resources/FoliageLayout.h"
#include "SceneRenderer/Render/Resources/FrameSlots.h"
#include "SceneRenderer/Render/Revision/Shapes.h"

#include "RenderGraph/ComputeProgram.h"
#include "RenderGraph/LinearDispatch.h"
#include <Render/PassBuilders.h>
#include <RenderPasses/Base/TypedRenderGraphPass.h>
#include <rhi.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

namespace SceneRenderer::Draws
{
	namespace
	{
		using namespace FoliageLayout;

		enum class ListsKernel : std::uint32_t
		{
			Clear,
			Setup,
			Count,
			Ranges,
			Buckets,
			Groups,
			Scatter,
			Total
		};

		// FoliageListsCS.hlsl's.
		struct ListsConstants
		{
			std::uint32_t tablesIndex = 0, pixelsIndex = 0, idsIndex = 0, countIndex = 0, recordsIndex = 0;
			std::uint32_t width = 0, height = 0, padding = 0;
		};

		SetupPrograms::Compute ListsProgram(const wchar_t* a_entry)
		{
			return { "DCLF foliage lists",
				[a_entry] {
					return ComputeProgram::Desc{ .source = "SceneRenderer/FoliageListsCS.hlsl", .entry = a_entry, .constantWords = sizeof(ListsConstants) / sizeof(std::uint32_t) };
				},
				&FoliageVisibility::Supported };
		}
		// In the order they run.
		const std::array<SetupPrograms::Compute, static_cast<std::size_t>(ListsKernel::Total)> kListsPrograms{ ListsProgram(L"Clear"), ListsProgram(L"Setup"),
			ListsProgram(L"Count"), ListsProgram(L"Ranges"), ListsProgram(L"Buckets"), ListsProgram(L"Groups"), ListsProgram(L"Scatter") };

		org::ResourceResolverAndRange Slot(const ::RenderGraph::Frame::DeclaredBuffer& a_buffer) { return org::ResourceResolverAndRange(*a_buffer->BufferVersions()); }

		/** @brief Null unless the path's buffers exist and a main bucket's foliage has the compute pipelines. */
		std::shared_ptr<const PassFrame> FoliageFrame(const org::PassPrepareContext& a_preparation, RenderGraphRuntime::Segment a_segment, const org::DeclaredViewToken& a_records)
		{
			if (!HasFoliageBuffers(a_preparation, a_records))
				return nullptr;
			auto frame = CurrentFrame(a_preparation, a_segment);
			if (!frame || !frame->indirect.valid || !frame->plainPlan)
				return nullptr;
			const auto& main = frame->plainPlan->main;
			const auto last = main.begin() + std::min<std::size_t>(main.size(), kBuckets);
			if (std::none_of(main.begin(), last, [&](const auto& a_bucket) { return LightsFoliage(frame->indirect, a_bucket.set); }))
				return nullptr;
			return frame;
		}

		struct FoliageStages
		{
			std::shared_ptr<const PassFrame> frame;
			std::array<std::uint32_t, kFramePushWords> framePushWords{};
			std::shared_ptr<FrameTextureTables> frameTextures;
			rhi::CommandSignatureHandle dispatch{};
		};

		FoliageStages StagesOf(const Resources& a_resources, std::shared_ptr<const PassFrame> a_frame)
		{
			FoliageStages stages;
			if (!a_frame || !a_resources.frameBlocks || !a_resources.buildDraws)
				return stages;
			stages.frame = std::move(a_frame);
			stages.framePushWords = MainFramePushWords(a_resources.frameConstantsAddress, a_resources.frameConstantsRef, a_resources.frameBlocks.get());
			stages.frameTextures = a_resources.frameBlocks->textures;
			stages.dispatch = a_resources.buildDraws->dispatchSignature->GetHandle();
			return stages;
		}

		/** @brief One indirect dispatch per main bucket that lights foliage. a_words are DCLFPushData's (DCLF_FOLIAGE). */
		void RecordStages(org::PassRecordContext& a_recording, const FoliageStages& a_stages, rhi::PipelineLayoutHandle a_layout, const std::vector<rhi::PipelineHandle>& a_pipelines,
			rhi::ResourceHandle a_tables, std::uint32_t a_arguments, std::array<std::uint32_t, kDrawPushWords> a_words)
		{
			const auto& frame = *a_stages.frame;
			auto& commands = a_recording.Commands();
			commands.SetDescriptorHeaps(frame.resourceHeap, frame.samplerHeap);
			commands.BindLayout(a_layout);
			auto frameWords = a_stages.framePushWords;
			if (a_stages.frameTextures)
				frameWords[kFramePushTextures] = a_stages.frameTextures->First(a_recording.Run());
			commands.PushConstants(rhi::ShaderStage::Compute, 0, kFramePushBinding, 0, kFramePushWords, frameWords.data());
			const auto& main = frame.plainPlan->main;
			for (std::uint32_t b = 0; b < std::min<std::size_t>(main.size(), kBuckets); ++b) {
				if (!LightsFoliage(frame.indirect, main[b].set))
					continue;
				commands.BindPipeline(a_pipelines[main[b].set]);
				a_words[3] = b;
				commands.PushConstants(rhi::ShaderStage::Compute, 0, kDrawPushBinding, 0, kDrawPushWords, a_words.data());
				commands.ExecuteIndirect(a_stages.dispatch, a_tables, std::uint64_t(b) * kBucketBytes + a_arguments, {}, 0, 1);
			}
		}

		struct ListsBindings
		{
			org::DeclaredViewToken tables, pixels, ids, count, records;
		};

		struct ListsPrepared
		{
			std::array<std::shared_ptr<const ComputeProgram>, static_cast<std::size_t>(ListsKernel::Total)> programs;
			ListsConstants constants;
		};
	}

	/** @brief Sorts the screen's foliage pixels into lists, and lists the vertices they need. */
	class FoliageListsPass final : public org::TypedRenderGraphPass<FoliageListsPass, ListsPrepared, ListsBindings>
	{
	public:
		FoliageListsPass(std::shared_ptr<Resources> a_resources, RenderGraphRuntime::Segment a_segment) :
			resources(std::move(a_resources)), segment(a_segment) {}

		ListsBindings Declare(org::PassBuilder& a_builder)
		{
			a_builder.PreferQueue(org::QueueKind::Graphics);
			const auto& foliage = *resources->scene->foliage;
			ListsBindings bindings{};
			bindings.tables = a_builder.UnorderedAccess(Slot(foliage.tables)).View();
			bindings.pixels = a_builder.UnorderedAccess(Slot(foliage.pixels)).View();
			bindings.ids = a_builder.ShaderResource(::RenderGraph::AnchorPasses::TextureOf(*resources->scene->drawIds)).View();
			bindings.count = a_builder.UnorderedAccess(resources->count).View();
			bindings.records = a_builder.ShaderResource(Slot(foliage.records)).View();
			return bindings;
		}

		void Revision(std::vector<std::uint64_t>&) const {}

		ListsPrepared Prepare(const ListsBindings& a_bindings, const org::PassPrepareContext& a_preparation) const
		{
			ListsPrepared prepared{};
			const auto frame = FoliageFrame(a_preparation, segment, a_bindings.records);
			if (!frame)
				return prepared;
			for (std::size_t i = 0; i < kListsPrograms.size(); ++i)
				prepared.programs[i] = kListsPrograms[i].Get();
			const auto ids = a_preparation.Describe(a_bindings.ids).texture;
			prepared.constants.width = std::min(frame->width, ids.width);
			prepared.constants.height = std::min(frame->height, ids.height);
			return prepared;
		}

		static void Record(const ListsBindings& a_bindings, const ListsPrepared& a_prepared, org::PassRecordContext& a_recording)
		{
			if (!a_prepared.programs.front())
				return;
			auto constants = a_prepared.constants;
			constants.tablesIndex = a_recording.Index(a_bindings.tables);
			constants.pixelsIndex = a_recording.Index(a_bindings.pixels);
			constants.idsIndex = a_recording.Index(a_bindings.ids);
			constants.countIndex = a_recording.Index(a_bindings.count);
			constants.recordsIndex = a_recording.Index(a_bindings.records);
			auto& commands = a_recording.Commands();
			constexpr std::uint32_t kGroup = 64;
			const rhi::GlobalBarrier barrier = rhi::FullMemoryBarrier();
			for (std::size_t i = 0; i < a_prepared.programs.size(); ++i) {
				std::array<std::uint32_t, 2> groups{ kNumbers / kGroup, 1 };
				switch (static_cast<ListsKernel>(i)) {
				case ListsKernel::Clear:
					// The tables before the lists. A thread clears 16 bytes.
					groups[0] = (kLists + kGroup * 16 - 1) / (kGroup * 16);
					break;
				case ListsKernel::Count:
				case ListsKernel::Scatter:
					groups = { (constants.width + 7) / 8, (constants.height + 7) / 8 };
					break;
				case ListsKernel::Buckets:
					groups[0] = kBuckets / kGroup;
					break;
				default:
					break;
				}
				if (i)
					commands.Barriers({ {}, {}, { &barrier, 1 } });
				const auto& program = *a_prepared.programs[i];
				commands.BindLayout(program.Layout(a_recording));
				commands.BindPipeline(program.Pipeline(a_recording));
				commands.PushConstants(rhi::ShaderStage::Compute, 0, 0, 0, sizeof(constants) / 4, reinterpret_cast<const std::uint32_t*>(&constants));
				commands.Dispatch(groups[0], groups[1], 1);
			}
		}

	private:
		std::shared_ptr<Resources> resources;
		RenderGraphRuntime::Segment segment;
	};

	namespace
	{
		struct PoseBindings
		{
			org::ResourceBindingToken arguments;
			org::DeclaredViewToken tables, records, posed;
		};
	}

	/** @brief Poses the listed draws' vertices once for all their pixels: now, in the frame before, and their axes. */
	class FoliagePosePass final : public org::TypedRenderGraphPass<FoliagePosePass, FoliageStages, PoseBindings>
	{
	public:
		FoliagePosePass(std::shared_ptr<Resources> a_resources, RenderGraphRuntime::Segment a_segment) :
			resources(std::move(a_resources)), segment(a_segment) {}

		PoseBindings Declare(org::PassBuilder& a_builder)
		{
			a_builder.PreferQueue(org::QueueKind::Graphics);
			const std::span<const org::SrvView> noViews{};  // Device-address reads need ordering, not a descriptor.
			const auto& foliage = *resources->scene->foliage;
			PoseBindings bindings{};
			bindings.arguments = a_builder.IndirectArguments(Slot(foliage.tables));
			bindings.tables = a_builder.ShaderResource(Slot(foliage.tables)).View();
			bindings.records = a_builder.ShaderResource(Slot(foliage.records)).View();
			bindings.posed = a_builder.UnorderedAccess(*foliage.posed).View();
			if (resources->scene->vertexStream)
				a_builder.ShaderResource(*resources->scene->vertexStream, noViews);
			DeclareFrameBuffers(a_builder, *resources, FrameRecordKind::Colour);
			a_builder.ShaderResource(resources->frameConstants, noViews);  // the frame record's slots, by address
			return bindings;
		}

		void Revision(std::vector<std::uint64_t>&) const {}

		FoliageStages Prepare(const PoseBindings& a_bindings, const org::PassPrepareContext& a_preparation) const
		{
			return StagesOf(*resources, FoliageFrame(a_preparation, segment, a_bindings.records));
		}

		static void Record(const PoseBindings& a_bindings, const FoliageStages& a_stages, org::PassRecordContext& a_recording)
		{
			if (!a_stages.frame)
				return;
			std::array<std::uint32_t, kDrawPushWords> words{};
			words[0] = a_recording.Index(a_bindings.records);
			words[2] = a_recording.Index(a_bindings.posed);
			words[4] = a_recording.Index(a_bindings.tables);
			RecordStages(a_recording, a_stages, a_stages.frame->indirect.foliagePoseLayout, a_stages.frame->indirect.foliagePose,
				a_recording.Resolve(a_bindings.arguments).GetHandle(), kBucketPoseArgs, words);
		}

	private:
		std::shared_ptr<Resources> resources;
		RenderGraphRuntime::Segment segment;
	};

	namespace
	{
		struct LightBindings
		{
			org::ResourceBindingToken arguments;
			org::DeclaredViewToken tables, records, posed, pixels, ids, depth;
			std::array<org::DeclaredViewToken, kColorTargets> targets{};
		};
	}

	/**
	 * @brief Lights the listed pixels. Before the colour draws, so a pixel whose ID is no longer its depth's owner, but as near as the ID test can
	 * tell, is then drawn over by the owner's EQUAL draw.
	 */
	class FoliageLightPass final : public org::TypedRenderGraphPass<FoliageLightPass, FoliageStages, LightBindings>
	{
	public:
		FoliageLightPass(std::shared_ptr<Resources> a_resources, RenderGraphRuntime::Segment a_segment) :
			resources(std::move(a_resources)), segment(a_segment) {}

		LightBindings Declare(org::PassBuilder& a_builder)
		{
			a_builder.PreferQueue(org::QueueKind::Graphics);
			const std::span<const org::SrvView> noViews{};  // as in FoliagePosePass
			const auto& foliage = *resources->scene->foliage;
			LightBindings bindings{};
			bindings.arguments = a_builder.IndirectArguments(Slot(foliage.tables));
			bindings.tables = a_builder.ShaderResource(Slot(foliage.tables)).View();
			bindings.records = a_builder.ShaderResource(Slot(foliage.records)).View();
			bindings.posed = a_builder.ShaderResource(*foliage.posed).View();
			bindings.pixels = a_builder.ShaderResource(Slot(foliage.pixels)).View();
			bindings.ids = a_builder.ShaderResource(::RenderGraph::AnchorPasses::TextureOf(*resources->scene->drawIds)).View();
			bindings.depth = a_builder.ShaderResource(resources->nativeDepth).View();
			for (std::uint32_t i = 0; i < resources->targetCount; ++i)
				bindings.targets[i] = a_builder.UnorderedAccess(resources->native[i]).View();
			if (resources->shadowMask)
				a_builder.ShaderResource(resources->shadowMask, noViews);
			if (resources->scene->vertexStream)
				a_builder.ShaderResource(*resources->scene->vertexStream, noViews);
			DeclareFrameBuffers(a_builder, *resources, FrameRecordKind::Colour);
			a_builder.ShaderResource(resources->frameConstants, noViews);  // the frame record's slots, by address
			return bindings;
		}

		void Revision(std::vector<std::uint64_t>&) const {}

		FoliageStages Prepare(const LightBindings& a_bindings, const org::PassPrepareContext& a_preparation) const
		{
			return StagesOf(*resources, FoliageFrame(a_preparation, segment, a_bindings.records));
		}

		static void Record(const LightBindings& a_bindings, const FoliageStages& a_stages, org::PassRecordContext& a_recording)
		{
			if (!a_stages.frame)
				return;
			const auto& frame = *a_stages.frame;
			std::array<std::uint32_t, kDrawPushWords> words{};
			words[0] = a_recording.Index(a_bindings.records);
			words[2] = a_recording.Index(a_bindings.posed);
			words[4] = a_recording.Index(a_bindings.tables);
			words[5] = frame.indirect.foliageFrontCCW ? 1u : 0u;
			words[6] = a_recording.Index(a_bindings.pixels);
			words[7] = a_recording.Index(a_bindings.ids);
			// A key is drawn as IDs only with all eight targets (MainPipelines.cpp).
			for (std::size_t i = 0; i < kColorTargets; ++i)
				if (a_bindings.targets[i].layout)
					words[8 + i] = a_recording.Index(a_bindings.targets[i]);
			words[16] = std::bit_cast<std::uint32_t>(frame.minDepth);
			words[17] = std::bit_cast<std::uint32_t>(frame.maxDepth);
			words[22] = a_recording.Index(a_bindings.depth);
			words[23] = frame.width | (frame.height << 16);
			RecordStages(a_recording, a_stages, frame.indirect.foliageLightLayout, frame.indirect.foliageLight, a_recording.Resolve(a_bindings.arguments).GetHandle(),
				kBucketLightArgs, words);
		}

	private:
		std::shared_ptr<Resources> resources;
		RenderGraphRuntime::Segment segment;
	};
}

namespace DCLF::Features::Foliage
{
	namespace
	{
		template <class Pass>
		std::shared_ptr<org::RenderPass> Make(const Api::PassContext& a_context)
		{
			// An interior's view is drawn CPU-driven, which writes no IDs.
			if (a_context.Interior() || !a_context.Main()->scene->foliage)
				return nullptr;
			return std::make_shared<Pass>(a_context.Main(), a_context.segment);
		}
	}

	void RegisterPasses(Api::InstallContext& a_context)
	{
		a_context.RegisterPass({ .key = "foliage.lists", .passName = "cs.dclf.foliage-lists", .make = &Make<Draws::FoliageListsPass> });
		a_context.RegisterPass({ .key = "foliage.pose", .passName = "cs.dclf.foliage-pose", .make = &Make<Draws::FoliagePosePass> });
		a_context.RegisterPass({ .key = "foliage.light", .passName = "cs.dclf.foliage-light", .make = &Make<Draws::FoliageLightPass> });
	}
}
