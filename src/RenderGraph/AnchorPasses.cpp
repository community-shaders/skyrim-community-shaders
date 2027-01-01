#include "RenderGraph/AnchorPasses.h"

#include "RenderGraph/ComputeProgram.h"
#include "RenderGraph/DxgiFormats.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/GraphResources.h"
#include "RenderGraph/HostHooks.h"
#include "RenderGraph/ProgramService.h"
#include "RenderGraph/PublishedResources.h"
#include "RenderGraph/RasterProgram.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "RenderGraph/RunGate.h"
#include "RenderGraph/SharedConstants.h"

#include <OpenRenderGraph/Host/HostAccess.h>
#include <Resources/GloballyIndexedResource.h>
#include <rhi_helpers.h>

#include <map>

namespace RenderGraph::AnchorPasses
{
	namespace
	{
		namespace Passes = org::services::passes;

		/** @brief Unknown for anything but a depth format, typeless or typed. */
		rhi::Format DepthViewFormatOf(rhi::Format a_format)
		{
			for (const auto typeless : DxgiFormats::kTypelessDepthFormats) {
				const auto dsv = rhi::helpers::ToRHI(DxgiFormats::DepthFormatsOf(typeless).dsv);
				if (a_format == rhi::helpers::ToRHI(typeless) || a_format == dsv)
					return dsv;
			}
			return rhi::Format::Unknown;
		}

		/** @brief For a depth texture of one slice, else Unknown. Read from the views, since ORG's own depth textures have no RHI description. */
		rhi::Format DepthCopyFormat(const FrameAnchors::Texture& a_texture)
		{
			const auto current = a_texture.Current();
			if (!current || !current->HasDSV() || current->GetNumDSVSlices() != 1)
				return rhi::Format::Unknown;
			return DepthViewFormatOf(a_texture.Format());
		}

		bool HasStencil(rhi::Format a_depthFormat)
		{
			for (const auto typeless : DxgiFormats::kTypelessDepthFormats)
				if (const auto dsv = DxgiFormats::DepthFormatsOf(typeless).dsv; a_depthFormat == rhi::helpers::ToRHI(dsv))
					return DxgiFormats::HasStencil(dsv);
			return false;
		}

		/** @brief Written once at setup (QueuePrograms). A format with stencil has no program where shaders cannot write stencil. */
		struct DepthCopies
		{
			bool queued = false;
			std::map<rhi::Format, Programs::Fixed<RasterProgram>> programs;
		};

		DepthCopies& DepthCopyPrograms()
		{
			static DepthCopies s_copies;
			return s_copies;
		}

		/** @brief Empty when the textures are not depth of one format, or the format has no program. */
		Passes::DepthCopyProgram DepthCopyProgramOf(const Passes::PassResource& a_source, const Passes::PassResource& a_target)
		{
			const auto format = DepthCopyFormat(FrameAnchors::Texture(a_target));
			if (format == rhi::Format::Unknown || DepthCopyFormat(FrameAnchors::Texture(a_source)) != format)
				return {};
			const auto& copies = DepthCopyPrograms();
			if (!copies.queued)
				RenderGraph::Fatal("AnchorPasses", "a depth copy was added before CS's setup queued the depth copy programs");
			const auto found = copies.programs.find(format);
			if (found == copies.programs.end() || !found->second)
				return {};
			// The program is read at a graph build, after CS's setup built it.
			return { [program = found->second] { return program.Get(); }, HasStencil(format) };
		}

		void QueueDepthCopy(rhi::Format a_depthFormat)
		{
			const auto device = org::host::Device(*RenderGraphRuntime::Get().Host());
			const bool stencil = HasStencil(a_depthFormat);
			::FixedFunctionFeatureInfo features{};
			if (stencil && (!rhi::IsOk(device.QueryFeatureInfo(&features.header)) || !features.stencilExport))
				return;
			RasterProgram::Desc desc{ .pixelSource = "RenderGraph/DepthCopy.hlsl",
				.pixelEntry = L"PSMain",
				.vertexSource = "RenderGraph/DepthCopy.hlsl",
				.vertexEntry = L"VSMain",
				.constantWords = stencil ? 2u : 1u,
				.depthFormat = a_depthFormat,
				.commonDefines = false };
			if (stencil)
				desc.defines.emplace_back(L"DEPTH_COPY_STENCIL", L"1");
			desc.depth = { .depthEnable = true, .depthWrite = true, .depthFunc = rhi::CompareOp::Always };
			if (stencil) {
				const rhi::StencilFaceState replace{ .passOp = rhi::StencilOp::Replace, .func = rhi::CompareOp::Always };
				desc.depth.stencilEnable = true;
				desc.depth.front = replace;
				desc.depth.back = replace;
			}
			DepthCopyPrograms().programs.emplace(a_depthFormat, Programs::Queue("AnchorPasses depth copy", std::move(desc)));
		}

		/** @brief Kept for the session, since the passes of old graphs read it. */
		const std::shared_ptr<const Passes::PassListHost>& Host()
		{
			static const auto s_listHost = std::make_shared<const Passes::PassListHost>(Passes::PassListHost{
				.hooks = MakeHostHooks(),
				.afterSubmit = [](std::function<void()> a_done) { FrameAnchors::AfterSubmit(std::move(a_done)); },
				.isPublished = [](std::string_view a_id) { return PublishedResources::IsRegistered(a_id); },
				.sharedWords = SharedConstants::kWords,
				.declareShared = [](org::RenderPassBuilder& a_builder) {
					const auto shared = SharedConstants::Declare(a_builder);
					return std::vector{ shared.frameBuffer, shared.sharedData, shared.featureData }; },
				.depthCopy = DepthCopyProgramOf });
			return s_listHost;
		}

		std::vector<FrameAnchors::PassDesc> PassesAt(FrameAnchors::Anchor a_anchor, std::vector<Passes::ListedPass> a_passes)
		{
			std::vector<FrameAnchors::PassDesc> passes;
			passes.reserve(a_passes.size());
			for (auto& pass : a_passes)
				passes.push_back({ .name = std::move(pass.name),
					.anchor = a_anchor,
					.order = pass.order,
					.kind = pass.kind,
					.make = std::move(pass.make),
					.atExecution = pass.atExecution });
			return passes;
		}
	}

	FrameAnchors::Texture TextureOf(const GraphResources::Resource& a_twin)
	{
		if (const auto& slot = a_twin.Versioned())
			return FrameAnchors::Texture(Passes::PassResource(slot).Named(a_twin.Name()), a_twin.Name());
		return FrameAnchors::Texture(Passes::PassResource(a_twin.Graph()).Named(a_twin.Name()));
	}

	Clear ClearOf(std::string a_name, const GraphResources::Resource& a_twin, std::array<float, 4> a_value, std::optional<std::uint32_t> a_gate)
	{
		return Clear{ .name = std::move(a_name), .target = TextureOf(a_twin), .value = a_value, .gate = a_gate };
	}

	Copy CopyOf(std::string a_name, const GraphResources::Resource& a_source, const GraphResources::Resource& a_target, std::uint32_t a_width,
		std::uint32_t a_height)
	{
		return Copy{ .name = std::move(a_name), .source = TextureOf(a_source), .target = TextureOf(a_target), .width = a_width, .height = a_height };
	}

	std::shared_ptr<org::RenderPass> MakeLatchCopy(std::vector<LatchPart> a_parts, std::shared_ptr<const org::LatchBlock> a_latch,
		std::shared_ptr<const RunGate> a_gate, std::uint32_t a_entry)
	{
		return org::services::MakeLatchCopyPass(std::move(a_parts), std::move(a_latch), std::move(a_gate), a_entry);
	}

	std::uint32_t WordCount(const std::vector<Bind>& a_bindings) { return Passes::WordCount(a_bindings, SharedConstants::kWords); }

	Builder::Builder(FrameAnchors::Anchor a_anchor, std::string a_prefix, std::int32_t a_orderBase, std::shared_ptr<const org::LatchBlock> a_latch,
		std::shared_ptr<const RunGate> a_gate) :
		PassList(Host(), std::move(a_prefix), a_orderBase, std::move(a_latch), std::move(a_gate)),
		anchor(a_anchor)
	{}

	void Builder::Finish(FrameAnchors::ClientDesc& a_client)
	{
		if (NeedsPrepare() && (a_client.repeats || a_client.maxInstances > 1))
			Fail("a client that repeats or has instances takes no prepare: its commit writes each tap's entries itself");
		auto finished = PassList::Finish();
		if (a_client.id.empty())
			a_client.id = Prefix();
		std::ranges::move(PassesAt(anchor, std::move(finished.passes)), std::back_inserter(a_client.passes));
		a_client.sharedConstants = a_client.sharedConstants || ReadsShared();
		if (!finished.resources.empty())
			a_client.registerResources = [first = std::move(a_client.registerResources), resources = std::move(finished.resources)](org::RenderGraph& a_graph) {
				if (first)
					first(a_graph);
				for (const auto& resource : resources)
					GraphResources::Register(a_graph, resource.Name(), resource.Slot(), resource.Buffer(), resource.Plain());
			};
		if (finished.prepare)
			a_client.commit = [first = std::move(a_client.commit), at = anchor, prepare = std::move(finished.prepare)](const FrameAnchors::Point& a_point) {
				if (first)
					first(a_point);
				// The passes of another anchor of the client have a run of their own.
				if (a_point.anchor == at)
					prepare(RunGate::Current());
			};
	}

	std::vector<FrameAnchors::PassDesc> Builder::Take() { return PassesAt(anchor, PassList::Take()); }

	std::vector<FrameAnchors::PassDesc> Builder::TakeOrFatal(std::string_view a_area)
	{
		if (Failed())
			RenderGraph::Fatal(a_area, Failure());
		return Take();
	}

	void QueuePrograms()
	{
		auto& copies = DepthCopyPrograms();
		if (copies.queued || !Programs::Available())
			return;
		for (const auto typeless : DxgiFormats::kTypelessDepthFormats)
			QueueDepthCopy(rhi::helpers::ToRHI(DxgiFormats::DepthFormatsOf(typeless).dsv));
		copies.queued = true;
	}

	std::vector<std::pair<std::wstring, std::wstring>> Defines(const std::vector<std::pair<std::string, std::string>>& a_defines)
	{
		std::vector<std::pair<std::wstring, std::wstring>> wide;
		for (const auto& [name, value] : a_defines)
			wide.emplace_back(std::wstring(name.begin(), name.end()), std::wstring(value.begin(), value.end()));
		return wide;
	}
}
