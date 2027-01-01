// The distance fade of decals (LodFade.h) against the rule in the engine's GetRenderPasses.
#include "Check.h"
#include "SceneRenderer/Shading/LodFade.h"

using namespace SceneRenderer;

namespace
{
	bool Near(float a_one, float a_two) { return std::abs(a_one - a_two) < 1e-3f; }

	LodFadeFrame Frame()
	{
		LodFadeFrame frame;
		frame.metricScale = 1.0f / 7200.0f;
		frame.defaultScale = 0.2f;
		frame.fadesOn = 1.0f;
		for (auto& divisor : frame.divisors)
			divisor = 1.0f;
		frame.divisors[3] = 2.0f;
		frame.divisors[4] = 0.0f;
		return frame;
	}

	float NodeFade(const LodFadeFrame& a_frame, float a_metric, float a_word, float a_scale = 1.0f)
	{
		const float node[4]{ a_metric * 7200.0f / a_scale, 0.0f, 0.0f, a_word };
		const float bound[4]{ 0.0f, 0.0f, 0.0f, 10.0f };
		return DecalLodFade(a_frame, DecalFadeFrame{}, node, bound);
	}

	float BoundFade(const LodFadeFrame& a_frame, float a_metric, float a_radius)
	{
		const float node[4]{ 0.0f, 0.0f, 0.0f, kLodFadeDecal + kLodFadeNodeless };
		const float bound[4]{ 0.0f, a_metric * 30000.0f + a_radius, 0.0f, a_radius };
		return DecalLodFade(a_frame, DecalFadeFrame{}, node, bound);
	}
}

int main()
{
	// Which properties fade.
	constexpr std::uint64_t kDecal = 1ull << 26, kDynamicDecal = 1ull << 27, kNoFade = 1ull << 35, kMultiIndexSnow = 1ull << 41;
	Require(DecalLodFades(kDecal) && DecalLodFades(kDynamicDecal), "both kinds of decal fade");
	Require(!DecalLodFades(0) && !DecalLodFades(kNoFade), "other properties do not");
	Require(!DecalLodFades(kDecal | kNoFade) && !DecalLodFades(kDynamicDecal | kMultiIndexSnow), "the exempt decals do not");

	auto frame = Frame();
	// By the fade node.
	Require(NodeFade(frame, 0.04f, kLodFadeDecal) == 1.0f, "full before the start");
	Require(Near(NodeFade(frame, 0.055f, kLodFadeDecal), 0.5f), "half at the middle");
	Require(NodeFade(frame, 0.07f, kLodFadeDecal) == 0.0f, "gone past the end");
	Require(NodeFade(frame, 0.07f, kLodFadeDecal + kLodFadeHeld) == 0.0f, "the held bit is the other fades' alone");
	Require(NodeFade(frame, 0.07f, 0.0f) == 1.0f && NodeFade(frame, 0.07f, -1.0f) == 1.0f && NodeFade(frame, 0.07f, kLodFadeHeld) == 1.0f, "what is no decal stays");
	// The type's divisor and the default scale.
	Require(Near(NodeFade(frame, 0.055f, kLodFadeDecal + 3.0f, 0.5f), 0.5f), "the type's divisor");
	Require(Near(NodeFade(frame, 0.055f, kLodFadeDecal + 4.0f, 0.2f), 0.5f), "the default scale");
	// Without a fade node: by the shape's own bound, from its near side.
	Require(BoundFade(frame, 0.04f, 500.0f) == 1.0f, "by its bound, before the start");
	Require(Near(BoundFade(frame, 0.055f, 500.0f), 0.5f), "by its bound, at the middle");
	Require(BoundFade(frame, 0.07f, 500.0f) == 0.0f, "by its bound, past the end");
	Require(BoundFade(frame, -0.01f, 500.0f) == 1.0f, "from inside the bound");

	frame.overridden = 1.0f;
	Require(NodeFade(frame, 0.07f, kLodFadeDecal) == 1.0f, "the overriding metric");
	frame = Frame();
	frame.fadesOn = 0.0f;
	Require(NodeFade(frame, 0.07f, kLodFadeDecal) == 1.0f, "nodes whose metric the engine leaves alone");
	Require(BoundFade(frame, 0.07f, 500.0f) == 0.0f, "a bound's distance does not depend on that");
}
