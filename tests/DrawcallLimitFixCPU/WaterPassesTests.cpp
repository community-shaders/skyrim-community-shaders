// DCLF classifies a water shape once, with a neutral frame, and draws it in every frame. What GetRenderPasses would pick in a frame must be
// what the draw comes to (FrameDescriptors).

#include "Features/DrawcallLimitFix/Features/Water/Port/WaterPasses.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <iterator>

namespace
{
	using namespace DCLF::Features::Water::Port;

	int failures = 0;

	void Fail(const PassShape& a_shape, const PassFrame& a_frame, const char* a_what, std::uint32_t a_engine, std::uint32_t a_drawn)
	{
		if (++failures <= 20)
			std::printf("flags %#x, vertex %#x, frame %d%d%d%d: %s: the engine %#x, expected %#x\n", a_shape.waterFlags, a_shape.vertexDescLow,
				a_frame.cameraUnderwater, a_frame.interior, a_frame.waterEnabled, a_frame.localMapPasses, a_what, a_engine, a_drawn);
	}

	// A new input must be added to FrameOf, or the test would pass without it.
	constexpr std::uint32_t kFrameInputs = 4;
	static_assert(sizeof(PassFrame) == kFrameInputs * sizeof(bool));
	PassFrame FrameOf(std::uint32_t a_bits)
	{
		return { .cameraUnderwater = (a_bits & 1) != 0, .interior = (a_bits & 2) != 0, .waterEnabled = (a_bits & 4) != 0, .localMapPasses = (a_bits & 8) != 0 };
	}

	void Check(const PassShape& a_shape)
	{
		const bool uv = (a_shape.vertexDescLow & 0xF00) != 0;
		const auto classified = DeriveRenderPasses(a_shape, 0, kNeutralPassFrame);
		for (std::uint32_t bits = 0; bits < (1u << kFrameInputs); ++bits) {
			const PassFrame frame = FrameOf(bits);
			const auto engine = DeriveRenderPasses(a_shape, 0, frame);
			// Expected from the inputs alone, since the comparisons below hold for a frame that should draw nothing too.
			const bool none = !frame.waterEnabled, localMap = !none && frame.localMapPasses, drawsWater = !none && !localMap;
			if (engine.none != none)
				Fail(a_shape, frame, "no passes", engine.none, none);
			if (engine.localMap != localMap)
				Fail(a_shape, frame, "the local map's passes", engine.localMap, localMap);
			if (engine.surface.present != drawsWater)
				Fail(a_shape, frame, "surface present", engine.surface.present, drawsWater);
			if (engine.stencil.present != drawsWater)
				Fail(a_shape, frame, "mask present", engine.stencil.present, drawsWater);
			if (!drawsWater)
				continue;
			const auto drawn = FrameDescriptors(classified, frame);
			std::uint32_t lookup = engine.lookupDescriptor;
			// Under water the engine asks for texture coordinates a shape may not have (UnderwaterDescriptor).
			if (!uv && TechniqueOf(lookup) == kTechniqueUnderwater)
				lookup &= ~Flag::kNormalTexCoord;
			if (drawn.lookup != lookup)
				Fail(a_shape, frame, "surface program", lookup, drawn.lookup);
			if (const std::uint32_t runtime = engine.surfaceDescriptor & kTestedRuntimeBits; drawn.runtime != runtime)
				Fail(a_shape, frame, "run-time bits", runtime, drawn.runtime);
			// The mask's program comes from the vertex layout alone, and the claim from the hint.
			if (engine.stencil.passEnum != classified.stencil.passEnum)
				Fail(a_shape, frame, "mask pass", engine.stencil.passEnum, classified.stencil.passEnum);
			if (engine.surface.accumulationHint != classified.surface.accumulationHint)
				Fail(a_shape, frame, "hint", engine.surface.accumulationHint, classified.surface.accumulationHint);
		}
	}
}

int main()
{
	// Every combination of the flags GetRenderPasses tests, but wading (bit 0), which DCLF does not claim.
	constexpr std::uint32_t kFlags[] = { 0x2, 0x4, 0x20, 0x40, 0x80, 0x100, 0x200, 0x4000, 0x8000, 0x10000 };
	constexpr std::uint32_t kLayouts[] = { 0, 0x100, 0x4u << 0x16, 0x100 | 0x4u << 0x16 };  // texture coordinates, colours
	for (std::uint32_t set = 0; set < (1u << std::size(kFlags)); ++set) {
		PassShape shape;
		for (std::uint32_t i = 0; i < std::size(kFlags); ++i)
			if (set & (1u << i))
				shape.waterFlags |= kFlags[i];
		for (const std::uint32_t layout : kLayouts) {
			shape.vertexDescLow = layout;
			Check(shape);
		}
	}
	if (failures) {
		std::printf("%d water descriptors differ from the engine's\n", failures);
		return EXIT_FAILURE;
	}
	std::printf("water passes: every frame draws what GetRenderPasses picks\n");
}
