// The CPU-driven pipeline's draws as graph passes. Each draw site's epoch ends with a late pass recorded at execution,
// after the commit opened the site's run. In guest it records into DXVK's command buffer on DXVK's CS thread, in native
// inline into the epoch's own list. It declares its site's targets so the graph orders, times and names the draws.
// Its revision is constant because what it draws comes from its run, so a kept recording records it again each execution.

// Main/Resources.h goes first because volk must come before every Vulkan header.
#include "SceneRenderer/Render/Main/Resources.h"
#include "SceneRenderer/Extensions/DeferredRanges.h"
#include "SceneRenderer/Extensions/FrameBindings.h"
#include "SceneRenderer/Extensions/ObjectContributors.h"
#include "SceneRenderer/Extensions/PassContext.h"
#include "SceneRenderer/Gpu/FrameValues.h"
#include "SceneRenderer/Render/Direct/SiteFrame.h"
#include "SceneRenderer/Render/Direct/Sites.h"
#include "SceneRenderer/Render/DrawFamilies/FamilySlots.h"
#include "SceneRenderer/Render/Epochs/BuildState.h"
#include "SceneRenderer/Render/Epochs/GraphConditions.h"
#include "SceneRenderer/Render/Epochs/ViewEpoch.h"
#include "SceneRenderer/Render/Passes/DrawHelpers.h"
#include "SceneRenderer/Render/Resources/IndexPool.h"
#include "SceneRenderer/Render/Shadow/ShadowFrame.h"
#include "SceneRenderer/Render/Snapshot/ViewBatches.h"
#include "RenderGraph/BufferRefs.h"

#include <Render/PassBuilders.h>
#include <RenderPasses/Base/TypedRenderGraphPass.h>

#include <algorithm>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

namespace SceneRenderer::Direct
{
	namespace
	{
		struct SiteBindings
		{
			Site site = Site::Depth;
			detail::SitePart part = detail::SitePart::Whole;
			RenderGraph::DeclaredRefs sequences;  // the recorder pushes refs into these
			// The declared colours, then depths, which the recording resolves to the images this frame's graph binds.
			std::vector<org::DeclaredResourceUse> colours, depths;
			std::vector<std::uint32_t> order;  // SitePass's a_order
		};

		struct PreparedSite
		{
			std::uint32_t noTarget = 0;  // the depth site's: a bit per declared colour that its family does not draw into (Draws::HasIdTarget)
		};

		/** @brief A draw site's late pass, recording the executing run's draws. */
		class SitePass final : public org::TypedRenderGraphPass<SitePass, PreparedSite, SiteBindings>
		{
		public:
			using Textures = std::vector<FrameAnchors::Texture>;

			// A late recording worker may record it (GraphHost::SetLateRecording): Record takes its run from the table its commit
			// filled (TakeSiteRun), and the draws from the cull workers' batches of that run.
			static constexpr bool kRecordOnWorker = true;

			// Only in a GPU-driven graph, where ORG alone places the barriers. An external epoch's barriers are full anyway.
			using Reads = std::function<void(org::PassBuilder&)>;
			// a_order: the recording's colours as indices into a_colours, for a site that draws one of several target sets sharing
			// targets (the water sites). Empty: a_colours in order.
			SitePass(Site a_site, Textures a_colours, Textures a_depths, Reads a_reads, detail::SitePart a_part, std::vector<std::uint32_t> a_order = {}) :
				site(a_site), part(a_part), colours(std::move(a_colours)), depths(std::move(a_depths)), reads(std::move(a_reads)), order(std::move(a_order)) {}

			SiteBindings Declare(org::PassBuilder& a_builder)
			{
				a_builder.PreferQueue(org::QueueKind::Graphics);
				SiteBindings bindings{ site, part };
				bindings.order = order;
				for (const auto& colour : colours)
					bindings.colours.push_back(a_builder.RenderTarget(colour));
				for (const auto& depth : depths)
					bindings.depths.push_back(a_builder.DepthReadWrite(depth));
				if (reads)
					reads(a_builder);
				// The draws read t117 and t121-t123 through the frame record.
				FrameValues::Get().DeclareReads(a_builder);
				// And the batch set's sequences, through the ref every draw's push words carry.
				Draws::DeclareViewBatchReads(a_builder, bindings.sequences);
				// The sequences' rows are offsets from the payload's row parts.
				Draws::DeclarePayloadReads(a_builder);
				return bindings;
			}

			PreparedSite Prepare(const SiteBindings& a_bindings, const org::PassPrepareContext& a_preparation) const
			{
				// The draws read the ref latched when the frame took the set. This checks it against the declaration's.
				RenderGraph::CheckDeclaredRefs(a_bindings.sequences, a_preparation, "a CPU draw site");
				PreparedSite prepared{};
				if (a_bindings.site == Site::Depth)
					for (std::size_t i = 0; i < a_bindings.colours.size(); ++i)
						if (!Draws::HasIdTarget(a_preparation, a_bindings.colours[i].View()))
							prepared.noTarget |= 1u << i;
				return prepared;
			}

			void Revision(std::vector<std::uint64_t>& a_out) const
			{
				a_out.push_back(static_cast<std::uint64_t>(site));
				a_out.push_back(static_cast<std::uint64_t>(part));
			}

			// A worker gets the recording only once the run's culls and sorts are in, so it never waits on the pool work that makes them.
			static void WhenRecordable(const SiteBindings& a_bindings, const PreparedSite&, const org::PassRecordContext& a_recording,
				std::function<void()> a_ready)
			{
				detail::WhenSiteRecordable(a_bindings.site, a_recording.Run(), std::move(a_ready));
			}

			static void Record(const SiteBindings& a_bindings, const PreparedSite& a_prepared, org::PassRecordContext& a_recording)
			{
				// Find the run through the epoch's run, since the render thread may have opened the next site by now.
				const org::RunRef run = a_recording.Run();
				detail::SiteImages images;
				const auto resolve = [&](const std::vector<org::DeclaredResourceUse>& a_uses, std::vector<detail::SiteImages::Image>& a_out) {
					a_out.reserve(a_uses.size());
					for (const auto& use : a_uses)
						a_out.push_back({ a_recording.View(use.View()), a_recording.Resolve(use.Resource()).GetHandle() });
				};
				resolve(a_bindings.colours, images.colours);
				resolve(a_bindings.depths, images.depths);
				for (std::size_t i = 0; i < images.colours.size(); ++i)
					if ((a_prepared.noTarget >> i) & 1u)
						images.colours[i] = {};
				if (!a_bindings.order.empty()) {
					std::vector<detail::SiteImages::Image> ordered;
					ordered.reserve(a_bindings.order.size());
					for (const std::uint32_t index : a_bindings.order)
						ordered.push_back(images.colours[index]);
					images.colours = std::move(ordered);
				}
				(void)detail::RecordExecutingSite(a_bindings.site, a_recording.Commands(), &run, &images, a_bindings.part);
			}

		private:
			Site site;
			detail::SitePart part;
			Textures colours, depths;
			Reads reads;
			std::vector<std::uint32_t> order;
		};

		/** @brief A site's pass, or null when it would declare no target, since a pass that writes nothing would be culled. */
		std::shared_ptr<org::RenderPass> MakeSitePass(Site a_site, SitePass::Textures a_colours, SitePass::Textures a_depths, SitePass::Reads a_reads = nullptr,
			detail::SitePart a_part = detail::SitePart::Whole)
		{
			std::erase(a_colours, nullptr);
			std::erase(a_depths, nullptr);
			if (a_colours.empty() && a_depths.empty())
				return nullptr;
			return std::make_shared<SitePass>(a_site, std::move(a_colours), std::move(a_depths), std::move(a_reads), a_part);
		}

		/** @brief What the forward family's draws read of the main resources, declared in a GPU-driven graph. */
		void DeclareMainReads(org::PassBuilder& a_builder, const Draws::Resources& a_main)
		{
			const std::span<const org::SrvView> noViews{};
			(void)a_builder.IndexBuffer(*a_main.pool->indices);
			if (a_main.scene->vertexStream)
				a_builder.ShaderResource(*a_main.scene->vertexStream, noViews);
			Draws::DeclareFrameBuffers(a_builder, a_main);
			a_builder.ShaderResource(a_main.frameConstants, noViews);
		}

		/**
		 * @brief What a main site's draws read and write by buffer view ref, declared in every graph. External epochs have full
		 * barriers, so the declarations are there for ordering.
		 */
		void DeclareFrameReads(org::PassBuilder& a_builder, const Draws::Resources& a_main)
		{
			a_builder.ShaderResource(a_main.frameConstants, std::span<const org::SrvView>{});
		}

		/**
		 * @brief What a CPU-driven colour site's draws read through the colour commit's frame record, as the GPU-driven colour passes
		 * declare it. The frame textures' ids among them are what lets the colour commit read the published resources (Light Limit
		 * Fix's local shadow data at t102 has no importable export), and they order those reads after their producers' writes.
		 */
		void DeclareColourRecordReads(org::PassBuilder& a_builder, const Draws::Resources& a_main)
		{
			Draws::DeclareFrameBuffers(a_builder, a_main);
			DeclareFrameReads(a_builder, a_main);
		}

		SitePass::Textures MainColours(const Draws::Resources& a_resources)
		{
			return { a_resources.native.begin(), a_resources.native.begin() + a_resources.targetCount };
		}

		// main.depth: main depth, the families' depth and the hosted views.
		std::shared_ptr<org::RenderPass> DepthSite(const Api::PassContext& a_context)
		{
			const auto& main = *a_context.Main();
			std::vector<std::shared_ptr<Draws::ViewResources>> hosted(a_context.hosted.begin(), a_context.hosted.end());
			// A face-drawn set's faces (the reflection's) draw into its target here. Use the build state's target, since the render thread imports the live one.
			struct Cube
			{
				FrameAnchors::Texture target;
				std::uint32_t faces = 0;
			};
			std::vector<Cube> cubes;
			for (const auto& view : hosted)
				if (const auto* built = a_context.Build().ViewOf(view.get()); built && built->target && view->traits && DrawsOwnTarget(Direct::ViewTypeOfSet(view->traits->kind)))
					cubes.push_back({ built->target, view->traits->faces });
			// The families' ID targets. An interior's graph has none of those families' passes.
			SitePass::Textures ids;
			for (const auto& family : Extensions::DrawFamilies())
				if (family.taken && family.contribution.main.target && !a_context.Interior())
					if (auto target = family.contribution.main.target(*main.scene); target.Key())
						ids.push_back(std::move(target));
			return MakeSitePass(Site::Depth, std::move(ids), { main.nativeDepth },
				[resources = a_context.Main(), hosted = std::move(hosted), cubes = std::move(cubes)](org::PassBuilder& a_builder) {
					DeclareFrameReads(a_builder, *resources);
					for (const auto& cube : cubes)
						for (std::uint32_t f = 0; f < cube.faces; ++f)
							(void)a_builder.RenderTarget(cube.target, org::RtvView{ UINT32_MAX, 0, f });
					// The hosted views read their blocks through their push words. Their latched copies are this epoch's, so the graph knows them.
					const std::span<const org::SrvView> noViews{};
					for (const auto& view : hosted) {
						if (view->frameConstants)
							a_builder.ShaderResource(view->frameConstants, noViews);
						if (view->blocks)
							a_builder.ShaderResource(view->blocks, noViews);
					}
				});
		}

		// main.depth, GPU-driven graph only: the focus marks the depth commit culled, into the main depth before first person's depth.
		// The CPU-driven graph's depth site records them itself.
		std::shared_ptr<org::RenderPass> FocusMarksSite(const Api::PassContext& a_context)
		{
			const auto& main = *a_context.Main();
			if (a_context.Conditions().cpuPipeline || !main.pool)
				return nullptr;
			return MakeSitePass(Site::Depth, {}, { main.nativeDepth }, [resources = a_context.Main()](org::PassBuilder& a_builder) { DeclareMainReads(a_builder, *resources); });
		}

		// main.colour: main colour, the decals, the families' colour and the second pass.
		std::shared_ptr<org::RenderPass> ColourSite(const Api::PassContext& a_context)
		{
			const auto& main = *a_context.Main();
			SitePass::Reads reads;
			if (a_context.Conditions().cpuPipeline)
				reads = [resources = a_context.Main()](org::PassBuilder& a_builder) { DeclareColourRecordReads(a_builder, *resources); };
			else
				reads = [resources = a_context.Main()](org::PassBuilder& a_builder) { DeclareFrameReads(a_builder, *resources); };
			return MakeSitePass(Site::Colour, MainColours(main), { main.nativeDepth }, std::move(reads));
		}

		// forward: the forward range and refraction normals. The GPU-driven graph draws its forward family here too.
		std::shared_ptr<org::RenderPass> ForwardSite(const Api::PassContext& a_context)
		{
			const auto& conditions = a_context.Conditions();
			const auto& main = *a_context.Main();
			if (!conditions.cpuPipeline && !main.pool)
				return nullptr;
			auto colours = MainColours(main);
			colours.push_back(main.refractionNormals);
			SitePass::Reads reads;
			if (!conditions.cpuPipeline)
				reads = [resources = a_context.Main()](org::PassBuilder& a_builder) { DeclareMainReads(a_builder, *resources); };
			else
				reads = [resources = a_context.Main()](org::PassBuilder& a_builder) { DeclareColourRecordReads(a_builder, *resources); };
			return MakeSitePass(Site::Forward, std::move(colours), { main.nativeDepth }, std::move(reads));
		}

		/**
		 * @brief What the shadow site's draws read, declared in every graph: the shadow constants, view blocks, index pool and the sun's
		 * caster clip textures. The declarations order the site after the passes that write them.
		 */
		void DeclareShadowReads(org::PassBuilder& a_builder, const Draws::ShadowResources& a_shadow)
		{
			const std::span<const org::SrvView> noViews{};
			if (a_shadow.constants)
				a_builder.ShaderResource(a_shadow.constants, noViews);
			if (a_shadow.viewBlocks.buffer)
				a_builder.ShaderResource(*a_shadow.viewBlocks.buffer, noViews);
			if (a_shadow.pool && a_shadow.pool->indices)
				(void)a_builder.IndexBuffer(*a_shadow.pool->indices);
			(void)Extensions::DeclareGraphTextures(a_builder, Extensions::SunCasterClipIds());
		}

		// shadow: every shadow view and occlusion map, into the imported maps.
		std::shared_ptr<org::RenderPass> ShadowSite(const Api::PassContext& a_context)
		{
			// Use the build state's shadow maps, since the render thread imports the live ones.
			const auto& depth = a_context.Build().shadowSlots->depth;
			return MakeSitePass(Site::Shadow, {}, { depth.begin(), depth.end() },
				[resources = a_context.Shadow()](org::PassBuilder& a_builder) { DeclareShadowReads(a_builder, *resources); });
		}

		/** @brief A part of first person's colour, against kPOST_ZPREPASS_COPY: the buckets into kMAIN and the motion vectors, or the forward part into every main target. */
		std::shared_ptr<org::RenderPass> FirstPersonSite(const Api::PassContext& a_context, detail::SitePart a_part)
		{
			const auto& conditions = a_context.Conditions();
			// Use the build state's target and main resources, since the render thread imports the live ones.
			const auto* view = a_context.Build().ViewOf(a_context.View().get());
			if (!view || !view->main || (!conditions.cpuPipeline && !view->main->pool))
				return nullptr;
			SitePass::Reads reads;
			if (!conditions.cpuPipeline)
				reads = [resources = a_context.View(), main = view->main](org::PassBuilder& a_builder) {
					a_builder.ShaderResource(resources->blocks, std::span<const org::SrvView>{});
					DeclareMainReads(a_builder, *main);
				};
			else
				reads = [main = view->main](org::PassBuilder& a_builder) { DeclareColourRecordReads(a_builder, *main); };
			auto colours = MainColours(*view->main);
			if (a_part == detail::SitePart::Colour)
				colours.resize(std::min<std::size_t>(colours.size(), 2));
			return MakeSitePass(Site::FirstPerson, std::move(colours), { view->target }, std::move(reads), a_part);
		}

		// fp.colour, CPU-driven graph only: first person's buckets.
		std::shared_ptr<org::RenderPass> FirstPersonColourSite(const Api::PassContext& a_context) { return FirstPersonSite(a_context, detail::SitePart::Colour); }

		// fp.colour: first person's forward part, after the membranes.
		std::shared_ptr<org::RenderPass> FirstPersonForwardSite(const Api::PassContext& a_context) { return FirstPersonSite(a_context, detail::SitePart::Forward); }

		constexpr Api::PassDef kSitePasses[] = {
			{ .key = "core.z.direct", .passName = "cs.dclf.z.direct", .kind = Api::PassKind::Render, .make = &DepthSite, .cpuPipeline = true, .recordAtExecution = true },
			{ .key = "core.z.focus-marks", .passName = "cs.dclf.z.focus-marks", .kind = Api::PassKind::Render, .make = &FocusMarksSite, .cpuPipeline = true, .recordAtExecution = true, .gpuLate = true },
			{ .key = "core.direct", .passName = "cs.dclf.direct", .kind = Api::PassKind::Render, .make = &ColourSite, .cpuPipeline = true, .recordAtExecution = true },
			{ .key = "core.forward-direct", .passName = "cs.dclf.forward.direct", .kind = Api::PassKind::Render, .make = &ForwardSite, .cpuPipeline = true, .recordAtExecution = true, .gpuLate = true },
			{ .key = "core.shadow-direct", .passName = "cs.dclf.shadow.direct", .kind = Api::PassKind::Render, .make = &ShadowSite, .cpuPipeline = true, .recordAtExecution = true },
			{ .key = "view.direct-colour", .passName = "{view}.direct-colour", .kind = Api::PassKind::Render, .make = &FirstPersonColourSite, .cpuPipeline = true, .recordAtExecution = true },
			{ .key = "view.direct", .passName = "{view}.direct", .kind = Api::PassKind::Render, .make = &FirstPersonForwardSite, .cpuPipeline = true, .recordAtExecution = true, .gpuLate = true },
		};
	}

	std::span<const Api::PassDef> SitePassDefs()
	{
		return kSitePasses;
	}
}
