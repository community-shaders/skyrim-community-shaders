#pragma once

#include <array>
#include <filesystem>
#include <memory>
#include <string>

namespace DirectX
{
	class ScratchImage;
}

namespace GraphResources
{
	class Texture2D;
}

struct BokehResources
{
	static constexpr int NUM_BUILTIN_SHAPES = 6;
	static constexpr int MAX_CUSTOM_SHAPES = 4;
	static constexpr int MAX_SHAPES = NUM_BUILTIN_SHAPES + MAX_CUSTOM_SHAPES;
	static constexpr int GATHER_SAMPLE_COUNT = 120;

	struct alignas(16) ShapeSample
	{
		float x;
		float y;
		float radialWeight;
		// Radius in the aperture's canonical unit disc. This deliberately differs from length(xy):
		// polygon corners may extend beyond radius one while still belonging to the outer ring.
		float normalizedDistance;
	};
	static_assert(sizeof(ShapeSample) == 16);

	// Importance-sampled positions generated once when each texture is loaded. The shader still
	// samples the source texture for continuous coverage and colour; this table prevents sparse
	// silhouettes from throwing away most of the fixed gather taps.
	std::array<std::array<ShapeSample, GATHER_SAMPLE_COUNT>, MAX_SHAPES> shapeSamples = {};
	std::array<float, MAX_SHAPES> shapeSampleRadiusScales = {};
	std::array<float, MAX_SHAPES> shapeSampleMaxRadii = {};
	int numLoadedShapes = NUM_BUILTIN_SHAPES;

	const std::filesystem::path bokehShapesPath = "Data\\Shaders\\PostProcessing\\DoF\\bokehshapes";
	std::array<std::string, NUM_BUILTIN_SHAPES> builtinShapeFiles = {
		"moyheart.png",
		"hex.png",
		"fringy_soft_chr_rb.png",
		"hex_fringy_soft.png",
		"cutestar.png",
		"square.png"
	};
	std::array<std::string, MAX_CUSTOM_SHAPES> customShapePaths = {};
	std::array<std::string, MAX_CUSTOM_SHAPES> customShapeNames = {};

	void Setup();
	bool LoadCustomShape(const std::string& filePath, int slotIndex);
	/** @brief The loaded shape's texture; null when the slot is empty or its file did not load. */
	std::shared_ptr<GraphResources::Texture2D> GetShape(int shapeIndex) const;
	float GetShapeSampleRadiusScale(int shapeIndex) const;
	float GetShapeSampleMaxRadius(int shapeIndex) const;
	/** @brief The shape's gather sample table; null when the shape is not loaded. */
	const std::array<ShapeSample, GATHER_SAMPLE_COUNT>* GetShapeSamples(int shapeIndex) const;
	int GetTotalShapeCount() const { return numLoadedShapes; }

	const char* GetShapeName(int index) const;

private:
	std::array<std::shared_ptr<GraphResources::Texture2D>, MAX_SHAPES> shapes = {};

	bool LoadTextureFromFile(const std::filesystem::path& path, int index);
	bool BuildShapeSamples(const DirectX::ScratchImage& image, int index);
};
