// The decal buckets' sort for the colour epoch.

#include "SceneRenderer/Render/Internal.h"
#include "SceneRenderer/Render/Passes/PassesInternal.h"

#include <Render/PassBuilders.h>

namespace SceneRenderer::Draws
{
	// The colour BuildDraws appends visible decals with their ordinals to their bucket's staging half. The pass ranks them by engine ordinal
	// into the sorted half, which the bucket's plain draw reads.
	namespace
	{
		struct DecalSortBindings
		{
			org::DeclaredViewToken sequences, count;
		};

		struct DecalSortFrame
		{
			std::shared_ptr<const ComputeProgram> program;
			std::vector<DecalSortConstants> constants;
		};

		class DecalSortPass final : public org::TypedRenderGraphPass<DecalSortPass, DecalSortFrame, DecalSortBindings>
		{
		public:
			explicit DecalSortPass(std::shared_ptr<Resources> a_resources) :
				resources(std::move(a_resources)) {}

			DecalSortBindings Declare(org::PassBuilder& a_builder)
			{
				a_builder.PreferQueue(org::QueueKind::Graphics);
				return { a_builder.UnorderedAccess(*resources->sequences).View(), a_builder.ShaderResource(*resources->plainCounts).View() };
			}

			void Revision(std::vector<std::uint64_t>&) const {}

			DecalSortFrame Prepare(const DecalSortBindings&, const org::PassPrepareContext& a_preparation) const
			{
				DecalSortFrame prepared{};
				const auto frame = CurrentFrame(a_preparation, RenderGraphRuntime::Segment::MainOpaque);
				if (!frame || !frame->plainPlan || !BuildsDraws(a_preparation, *resources, RenderGraphRuntime::Segment::MainOpaque))
					return prepared;
				prepared.program = resources->decalSort;
				const auto& plan = *frame->plainPlan;
				for (std::size_t b = 0; b < plan.decals.size(); ++b) {
					const auto& bucket = plan.decals[b];
					if (!bucket.capacity)
						continue;
					DecalSortConstants constants{};
					constants.stagingBase = bucket.first;
					constants.capacity = bucket.capacity;
					constants.sequenceStride = static_cast<std::uint32_t>(sizeof(DrawSequence));
					constants.countOffset = plan.DecalCountWord(b) * static_cast<std::uint32_t>(sizeof(std::uint32_t));
					prepared.constants.push_back(constants);
				}
				return prepared;
			}

			static void Record(const DecalSortBindings& a_bindings, const DecalSortFrame& a_frame, org::PassRecordContext& a_recording)
			{
				if (!a_frame.program || a_frame.constants.empty())
					return;
				const std::uint32_t sequencesIndex = a_recording.Index(a_bindings.sequences);
				const std::uint32_t countIndex = a_recording.Index(a_bindings.count);
				for (auto constants : a_frame.constants) {
					constants.sequencesIndex = sequencesIndex;
					constants.countIndex = countIndex;
					// Threads past the count return.
					RecordDispatch(a_recording, *a_frame.program, constants, (constants.capacity + kDecalSortGroup - 1) / kDecalSortGroup);
				}
			}

		private:
			std::shared_ptr<Resources> resources;
		};
	}

	std::shared_ptr<org::RenderPass> MakeDecalSortPass(std::shared_ptr<Resources> a_resources)
	{
		return std::make_shared<DecalSortPass>(std::move(a_resources));
	}
}
