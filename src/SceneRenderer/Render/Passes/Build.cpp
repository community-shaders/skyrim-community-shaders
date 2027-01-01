// The main view's culling, both phases, and its member objects' portal queries.

#include "SceneRenderer/Gpu/FrameValues.h"
#include "SceneRenderer/Render/Epochs/GraphConditions.h"
#include "SceneRenderer/Render/Internal.h"
#include "SceneRenderer/Render/Passes/PassesInternal.h"

#include <Render/PassBuilders.h>
#include <utility>
#include <vector>

namespace SceneRenderer::Draws
{
	struct BuildDrawsBindings
	{
		org::DeclaredViewToken sequences, count, hzb, visibility, frustum;
		org::DeclaredViewToken memberResults;
		org::DeclaredViewToken fadeRoots;
		org::DeclaredViewToken bucketCounts, poolFirsts;        // the depth segment's
		org::DeclaredViewToken plainCounts;                     // colour segment
		org::DeclaredViewToken objectGates;                     // colour segment, strict lights
		org::DeclaredViewToken retests, retestDispatch;         // phase 1 appends, phase 2 reads
		org::DeclaredViewToken foliageRecords, foliageNumbers;  // the main view's foliage IDs
		org::ResourceBindingToken retestArguments;              // phase 2's dispatch as ExecuteIndirect arguments
	};

	struct BuildDrawsFrame
	{
		std::shared_ptr<const ComputeProgram> program;
		BuildDrawsConstants constants{};
		// The constants that the recording sets to a declared view's bindless index.
		std::vector<std::pair<std::uint32_t BuildDrawsConstants::*, org::DeclaredViewToken>> views;
		std::shared_ptr<const org::LatchBlock> latch;
		// Phase 2's retest list is dispatched from phase 1's groups, not the latch's.
		bool retestIndirect = false;
	};

	class BuildDrawsPass final : public org::TypedRenderGraphPass<BuildDrawsPass, BuildDrawsFrame, BuildDrawsBindings>
	{
	public:
		BuildDrawsPass(std::shared_ptr<Resources> a_resources, const GraphConditions& a_conditions, RenderGraphRuntime::Segment a_segment, std::uint32_t a_phase) :
			resources(std::move(a_resources)), conditions(a_conditions), segment(a_segment), fixedPhase(a_phase) {}

		BuildDrawsBindings Declare(org::PassBuilder& a_builder)
		{
			a_builder.PreferQueue(org::QueueKind::Graphics);
			BuildDrawsBindings bindings{};
			const bool depth = segment == RenderGraphRuntime::Segment::ZPrepass;
			Extensions::DeclareCullBindingPublications(a_builder, *resources->scene, { Api::CullBindingSlot::StrictGates });
			FrameValues::Get().DeclareReads(a_builder, FrameValues::kReadPlacements | FrameValues::kReadRowSets);
			if (const auto& results = Extensions::CullBindingBuffer(Api::CullBindingSlot::MemberResults, *resources->scene); results && depth && fixedPhase != 2)
				bindings.memberResults = a_builder.ShaderResource(*results).View();

			DeclarePayloadReads(a_builder);
			bindings.sequences = a_builder.UnorderedAccess(*resources->sequences).View();
			bindings.count = a_builder.UnorderedAccess(resources->count).View();
			bindings.visibility = a_builder.UnorderedAccess(*resources->visibility).View();
			if (resources->frustum)
				bindings.frustum = a_builder.UnorderedAccess(*resources->frustum).View();
			// Last frame's FadeStateCS states are undeclared, since nothing this frame writes them.
			if (const auto& roots = Extensions::CullBindingBuffer(Api::CullBindingSlot::RootRows, *resources->scene))
				bindings.fadeRoots = a_builder.ShaderResource(*roots).View();
			// Phase 1 sees last frame's HZB and phase 2 this frame's.
			if (resources->hzb)
				bindings.hzb = a_builder.ShaderResource(resources->hzb).View();
			if (depth && resources->pool) {
				bindings.bucketCounts = a_builder.UnorderedAccess(*resources->zBucketCounts[fixedPhase == 2 ? 1 : 0]).View();
				bindings.poolFirsts = a_builder.ShaderResource(*resources->pool->firsts).View();
			}
			if (depth && resources->retests && resources->retestDispatch) {
				if (fixedPhase == 2) {
					bindings.retests = a_builder.ShaderResource(*resources->retests).View();
					bindings.retestArguments = a_builder.IndirectArguments(resources->retestDispatch);
				} else {
					bindings.retests = a_builder.UnorderedAccess(*resources->retests).View();
					bindings.retestDispatch = a_builder.UnorderedAccess(resources->retestDispatch).View();
				}
			}
			if (!depth && resources->pool)
				bindings.poolFirsts = a_builder.ShaderResource(*resources->pool->firsts).View();
			if (!depth && resources->plainCounts)
				bindings.plainCounts = a_builder.UnorderedAccess(*resources->plainCounts).View();
			if (!depth)
				if (const auto& gates = Extensions::CullBindingBuffer(Api::CullBindingSlot::ObjectGates, *resources->scene))
					bindings.objectGates = a_builder.ShaderResource(*gates).View();
			if (const auto& foliage = resources->scene->foliage; foliage && !conditions.interior) {
				bindings.foliageRecords = a_builder.UnorderedAccess(org::ResourceResolverAndRange(*foliage->records->BufferVersions())).View();
				bindings.foliageNumbers = a_builder.UnorderedAccess(*foliage->numbers).View();
			}
			return bindings;
		}

		void Revision(std::vector<std::uint64_t>& a_out) const
		{
			a_out.push_back(static_cast<std::uint64_t>(segment));
			a_out.push_back(fixedPhase);
		}

		BuildDrawsFrame Prepare(const BuildDrawsBindings& a_bindings, const org::PassPrepareContext& a_preparation) const
		{
			BuildDrawsFrame prepared{};
			const auto frame = CurrentFrame(a_preparation, segment);
			if (!frame || !resources->buildDraws || !frame->latch)
				return prepared;
			const bool depth = segment == RenderGraphRuntime::Segment::ZPrepass;
			const std::uint32_t phase = Phase();
			prepared.program = resources->buildDraws;
			prepared.latch = frame->latch;
			auto& constants = prepared.constants;
			using Constants = BuildDrawsConstants;
			const auto view = [&](std::uint32_t Constants::* a_field, const org::DeclaredViewToken& a_view) { prepared.views.emplace_back(a_field, a_view); };
			if (phase == 1 && a_bindings.memberResults.layout)
				view(&Constants::memberResultsIndex, a_bindings.memberResults);

			view(&Constants::sequencesIndex, a_bindings.sequences);
			view(&Constants::countIndex, a_bindings.count);
			SetRowStrides(constants);
			constants.phaseBits = (phase & 0xFu) << 4;
			view(&Constants::visibilityIndex, a_bindings.visibility);
			// Only depth phase 1 tests every candidate's frustum.
			if (resources->frustum && phase == 1)
				view(&Constants::frustumIndex, a_bindings.frustum);
			if (RootRowsCurrent(*resources->scene))
				view(&Constants::fadeRootsIndex, a_bindings.fadeRoots);
			const bool occlusion = Draws::OcclusionTested(conditions, *resources, *frame);
			if (occlusion) {
				view(&Constants::hzbIndex, a_bindings.hzb);
				constants.hzbSizePacked = (resources->hzbWidth & 0xFFFF) | (resources->hzbHeight << 16);
				constants.hzbMips = resources->hzbMips;
			}
			// Both phases decide this from the same shape, so phase 2 never reads a list phase 1 did not fill. Without it phase 2 runs over every
			// input.
			if (occlusion && depth && a_bindings.retests.layout) {
				if (phase == 2) {
					view(&Constants::retestsIndex, a_bindings.retests);
					prepared.retestIndirect = true;
				} else if (a_bindings.retestDispatch.layout) {
					view(&Constants::retestsIndex, a_bindings.retests);
					view(&Constants::retestDispatchIndex, a_bindings.retestDispatch);
				}
			}
			if (depth && resources->pool)
				view(&Constants::bucketCountsIndex, a_bindings.bucketCounts);
			if (resources->pool)
				view(&Constants::poolFirstsIndex, a_bindings.poolFirsts);
			// Without them foliage draws as any other object.
			if (HasFoliageBuffers(a_preparation, a_bindings.foliageRecords)) {
				view(&Constants::foliageRecordsIndex, a_bindings.foliageRecords);
				view(&Constants::foliageNumbersIndex, a_bindings.foliageNumbers);
				constants.foliagePoseGroups = static_cast<std::uint32_t>(NamedUnitsOf(a_preparation, resources->scene->foliage->posed));
			}
			constants.decalStride = frame->sequenceDecals;
			if (!depth && resources->plainCounts)
				view(&Constants::plainCountsIndex, a_bindings.plainCounts);
			if (a_bindings.objectGates.layout)
				view(&Constants::objectGatesIndex, a_bindings.objectGates);
			return prepared;
		}

		static void Record(const BuildDrawsBindings& a_bindings, const BuildDrawsFrame& a_frame, org::PassRecordContext& a_recording)
		{
			if (!a_frame.program || !a_frame.latch)
				return;
			auto constants = a_frame.constants;
			for (const auto& [field, view] : a_frame.views)
				constants.*field = a_recording.Index(view);
			SetLatchWords(constants, *a_frame.latch, a_recording.Run());
			if (a_frame.retestIndirect)
				a_frame.program->DispatchIndirect(a_recording, ConstantWords(constants), a_recording.Resolve(a_bindings.retestArguments).GetHandle(), 0);
			else
				a_frame.program->DispatchIndirect(a_recording, ConstantWords(constants), *a_frame.latch, 0);
		}

		std::uint32_t Phase() const
		{
			if (fixedPhase)
				return fixedPhase;
			return segment == RenderGraphRuntime::Segment::ZPrepass ? 1u : 3u;
		}

	private:
		std::shared_ptr<Resources> resources;
		GraphConditions conditions;  // the build's
		RenderGraphRuntime::Segment segment;
		std::uint32_t fixedPhase = 0;
	};

	std::shared_ptr<org::RenderPass> MakeBuildDrawsPass(std::shared_ptr<Resources> a_resources, const GraphConditions& a_conditions, RenderGraphRuntime::Segment a_segment,
		std::uint32_t a_phase)
	{
		return std::make_shared<BuildDrawsPass>(std::move(a_resources), a_conditions, a_segment, a_phase);
	}

	namespace
	{
		struct MemberQueryBindings
		{
			org::DeclaredViewToken queries;
			org::DeclaredViewToken rootPrograms;  // each root's portal program
		};

		struct MemberQueryFrame
		{
			std::shared_ptr<const ComputeProgram> clear, prepare;
			std::uint32_t clearGroups = 0;
			bool rootPrograms = false;
			std::shared_ptr<const org::LatchBlock> latch;
		};

		/** @brief Clears the member queries and writes those of the depth phase's inputs. */
		class MemberQueriesPass final : public org::TypedRenderGraphPass<MemberQueriesPass, MemberQueryFrame, MemberQueryBindings>
		{
		public:
			MemberQueriesPass(std::shared_ptr<Resources> a_resources, RenderGraphRuntime::Segment a_segment) :
				resources(std::move(a_resources)), segment(a_segment) {}

			MemberQueryBindings Declare(org::PassBuilder& a_builder)
			{
				a_builder.PreferQueue(org::QueueKind::Graphics);
				MemberQueryBindings bindings{};
				if (const auto& queries = Extensions::CullBindingBuffer(Api::CullBindingSlot::MemberQueries, *resources->scene))
					bindings.queries = a_builder.UnorderedAccess(*queries).View();
				if (const auto& programs = Extensions::CullBindingBuffer(Api::CullBindingSlot::RootPrograms, *resources->scene))
					bindings.rootPrograms = a_builder.ShaderResource(*programs).View();
				// Late-bound, so the copies that fill them come first on whatever queue this pass runs.
				Extensions::DeclareCullBindingPublications(a_builder, *resources->scene,
					{ Api::CullBindingSlot::Programs, Api::CullBindingSlot::StrictGates });
				FrameValues::Get().DeclareReads(a_builder, FrameValues::kReadPlacements);
				DeclarePayloadReads(a_builder);
				return bindings;
			}

			void Revision(std::vector<std::uint64_t>& a_out) const { a_out.push_back(static_cast<std::uint64_t>(segment)); }

			MemberQueryFrame Prepare(const MemberQueryBindings& a_bindings, const org::PassPrepareContext& a_preparation) const
			{
				const auto frame = CurrentFrame(a_preparation, segment);
				if (!frame || !frame->latch || !a_bindings.queries.layout)
					return {};
				const auto capacity = NamedUnitsOf(a_preparation, Extensions::CullBindingBuffer(Api::CullBindingSlot::MemberQueries, *resources->scene));
				return { .clear = resources->clearPortalQueries,
					.prepare = resources->preparePortalQueries,
					.clearGroups = static_cast<std::uint32_t>((capacity + 63) / 64),
					.rootPrograms = RootRowsCurrent(*resources->scene) && a_bindings.rootPrograms.layout,
					.latch = frame->latch };
			}

			static void Record(const MemberQueryBindings& a_bindings, const MemberQueryFrame& a_frame, org::PassRecordContext& a_recording)
			{
				if (!a_frame.clear || !a_frame.prepare)
					return;
				BuildDrawsConstants constants{};
				constants.phaseBits = 1u << 4;
				constants.memberQueriesIndex = a_recording.Index(a_bindings.queries);
				if (a_frame.rootPrograms)
					constants.rootProgramsIndex = a_recording.Index(a_bindings.rootPrograms);
				SetLatchWords(constants, *a_frame.latch, a_recording.Run());
				RecordDispatch(a_recording, *a_frame.clear, constants, a_frame.clearGroups);
				const auto barrier = rhi::FullMemoryBarrier();
				a_recording.Commands().Barriers(rhi::BarrierBatch{ {}, {}, { &barrier, 1 } });
				a_frame.prepare->DispatchIndirect(a_recording, ConstantWords(constants), *a_frame.latch, 0);
			}

		private:
			std::shared_ptr<Resources> resources;
			RenderGraphRuntime::Segment segment;
		};
	}

	std::shared_ptr<org::RenderPass> MakeMemberQueriesPass(std::shared_ptr<Resources> a_resources, RenderGraphRuntime::Segment a_segment)
	{
		return std::make_shared<MemberQueriesPass>(std::move(a_resources), a_segment);
	}
}
