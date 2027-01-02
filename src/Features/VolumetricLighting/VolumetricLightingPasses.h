#pragma once

#include "RenderGraph/Port.h"
#include "Snapshot/FrameSnapshot.h"

#include <array>
#include <cstdint>
#include <memory>
#include <string_view>

/**
* @brief The engine's volumetric lighting (VL), which CS runs in its place, also with the feature off: CS captures the game data and
* runs the passes at the VolumetricLighting anchor. The density volume follows the settings through the frame revisions. Render
* thread throughout.
*/
class VolumetricLightingPasses : public RenderGraph::Port<VolumetricLightingPasses>
{
public:
	static constexpr std::string_view kName = "Volumetric Lighting";

	static void Install();

	/** @brief After the features' SetupResources. A failure is fatal. */
	void Setup();

	/** @brief The game data of the engine's VL render (SE 100306, AE 107023), captured on the game thread. */
	struct Block
	{
		static constexpr Snapshot::BlockId kId = Snapshot::BlockId::VolumetricLightingRender;
		bool renders = false;  // VL is on, and so are its apply and blur on this update
		// The VL descriptor's first twelve floats, which are the weather's render data as last copied.
		std::array<float, 12> descriptor{};
		std::array<float, 3> sunDirection{};  // the sun shadow light's direction, normalised (zero when too short)
		std::array<float, 3> sunDiffuse{};    // the sun light's diffuse, which the VL colour blends from: the engine's or Physical Sky's
		bool sunWorking = false;              // sunDiffuse is Physical Sky's, in the working space and at its own scale
		std::array<float, 3> noiseOffset{};   // the noise scroll, stepped once per game update
		bool cascadeFlag = false;             // the generate's row 18 x (an INI value equal to 1)
		float temporal = 0.0f;                // the weather's temporal factor (SE 100298, AE 107015)
		bool linearLighting = false;          // Linear Lighting is active: the VL colour goes to its working space
		bool acescg = false;                  // that working space is ACEScg
		// Null before it loads. The engine keeps it for the session.
		ID3D11ShaderResourceView* noiseGradient = nullptr;
		std::uint32_t noTemporal = 0;  // apply requests with no temporal blend so far (the apply effect's +0x9, taken here)
		bool operator==(const Block&) const = default;
	};

	/** @brief The VL colour (SE 100300, AE 107017), in Linear Lighting's working space while it is on. */
	static std::array<float, 3> NativeColour();

	struct Result
	{
		bool drawn = false;        // the targets hold a result: this frame's or, when its run was skipped, the last one
		std::uint32_t parity = 0;  // which target the composite reads
	};

	/** @brief The frame's run, before the composite. Called every world frame: one with VL off forgets the last result. */
	Result Run();

	~VolumetricLightingPasses();

private:
	friend class RenderGraph::Port<VolumetricLightingPasses>;
	struct Impl;

	VolumetricLightingPasses();

	std::unique_ptr<Impl> impl;
};
