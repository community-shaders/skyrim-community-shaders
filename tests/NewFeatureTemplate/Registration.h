#pragma once

// The lines that the feature template's steps add to src/Globals.h, for its build alone (cmake/FeatureTemplate.cmake).
struct NewFeature;

namespace globals::features
{
	extern NewFeature newFeature;
}
