#include "Composite.h"

#include "CODBloom.h"
#include "Features/PostProcessing.h"
#include "HistogramAutoExposure.h"
#include "LensFlare.h"
#include "LocalExposure.h"
#include "PhysicalGlare.h"
#include "PhysicalLens.h"

#include "State.h"
#include "Util.h"

void Composite::UpdateAutoEnabled()
{
	if (!owner)
		return;

	auto* bloom = owner->GetPipelineFeature<CODBloom>(PostProcessing::FeaturePipelineIndex::CODBloom);
	auto* flare = owner->GetPipelineFeature<LensFlare>(PostProcessing::FeaturePipelineIndex::LensFlare);
	auto* physicalLens = owner->GetPipelineFeature<PhysicalLens>(PostProcessing::FeaturePipelineIndex::PhysicalLens);
	auto* glare = owner->GetPipelineFeature<PhysicalGlare>(PostProcessing::FeaturePipelineIndex::PhysicalGlare);
	auto* exposure = owner->GetPipelineFeature<HistogramAutoExposure>(PostProcessing::FeaturePipelineIndex::AutoExposure);
	auto* localExposure = owner->GetPipelineFeature<LocalExposure>(PostProcessing::FeaturePipelineIndex::LocalExposure);

	enabled = globals::state->preExposure != 1.0f || (bloom && bloom->enabled) || (flare && flare->enabled) || (glare && glare->enabled) || (physicalLens && physicalLens->enabled) || (exposure && exposure->IsActive()) || (localExposure && localExposure->enabled);
}

Composite::CompositeCB Composite::Constants(float2 a_outputSize, bool a_bloom, bool a_flare, bool a_physicalFlare, bool a_physicalLens) const
{
	CompositeCB cbData = {};
	cbData.OutputSize[0] = a_outputSize.x;
	cbData.OutputSize[1] = a_outputSize.y;
	cbData.HasPhysicalFlare = a_physicalFlare ? 1.f : 0.f;
	cbData.HasPhysicalLens = a_physicalLens ? 1.f : 0.f;
	if (!owner)
		return cbData;
	if (a_bloom) {
		const auto* bloom = owner->GetPipelineFeature<CODBloom>(PostProcessing::FeaturePipelineIndex::CODBloom);
		if (!bloom)
			return cbData;
		cbData.BloomRadius = bloom->settings.UpsampleRadius;
		cbData.BloomIntensity = bloom->settings.BlendFactor;
	}
	if (a_flare) {
		const auto* flare = owner->GetPipelineFeature<LensFlare>(PostProcessing::FeaturePipelineIndex::LensFlare);
		if (!flare)
			return cbData;
		std::copy(flare->settings.Tint.begin(), flare->settings.Tint.end(), cbData.FlareTint);
		cbData.FlareIntensity = flare->settings.Intensity;
	}
	return cbData;
}
