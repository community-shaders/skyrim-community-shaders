// The state of a sky pass (SkyModes.h) against the engine's steps, replayed pass by pass over every short list.
#include "Check.h"
#include "Features/DrawcallLimitFix/Features/Sky/SkyModes.h"

#include <array>
#include <span>
#include <vector>

namespace
{
	using namespace DCLF::Features::Sky;
	namespace Mode = ::SceneRenderer::Family::Mode;

	struct Pass
	{
		std::uint32_t technique = 0;
		std::uint32_t sub = 0;  // 1, 3 and 4 test alpha, 2 and 3 are two-sided
	};

	bool TwoSided(std::uint32_t a_sub) { return a_sub == 2 || a_sub == 3; }
	bool AlphaTest(std::uint32_t a_sub) { return a_sub == 1 || a_sub == 3 || a_sub == 4; }

	/** @brief The engine's shadow state while it draws a list. */
	struct Replay : Modes
	{
		/** @brief The state at the sky batch. */
		static Replay AtBatch(bool a_face)
		{
			Replay state;
			state.depth = Mode::kDepthTestWrite;
			state.stencil = a_face ? 2 : 0;
			state.cull = a_face ? 2 : Mode::kCullBack;
			state.write = Mode::kWriteOpaque;
			state.alphaTest = true;
			return state;
		}

		/** @brief RenderBatches' group step. */
		void Group(std::uint32_t a_sub, bool a_face)
		{
			if (!a_face)
				cull = TwoSided(a_sub) ? Mode::kCullNone : Mode::kCullBack;
			alphaTest = AlphaTest(a_sub);
			alphaToCoverage = 0;
		}

		/** @brief BSSkyShader::SetupTechnique, then SetupGeometry's blend for the sun and the moons. */
		void Setup(std::uint32_t a_technique)
		{
			depth = Mode::kDepthTest;
			switch (a_technique) {
			case Technique::kSunOcclude:
				write = Mode::kWriteNothing;
				blend = Mode::kBlendAdditive;
				break;
			case Technique::kSunGlare:
				depth = Mode::kDepthOff;
				blend = Mode::kBlendAdditive;
				write = Mode::kWriteBlended;
				break;
			case Technique::kMoonAndStarsMask:
				alphaTest = true;
				write = Mode::kWriteNothing;
				depth = Mode::kDepthTestWrite;
				depthBias = 3;
				break;
			case Technique::kStars:
				blend = Mode::kBlendAdditive;
				break;
			case Technique::kClouds:
			case Technique::kCloudsLerp:
			case Technique::kCloudsFade:
				blend = Mode::kBlendAlpha;
				depthBias = 2;
				break;
			case Technique::kTexture:
				blend = Mode::kBlendAdditive;
				depthBias = 2;
				break;
			case Technique::kSky:
				blend = Mode::kBlendAlpha;
				break;
			default:
				break;
			}
		}

		/** @brief BSSkyShader::RestoreTechnique. */
		void Restore()
		{
			blend = Mode::kBlendOff;
			write = Mode::kWriteOpaque;
			depth = Mode::kDepthTestWrite;
			alphaTest = false;
			depthBias = 0;
		}
	};

	/** @brief The batch, whose sub-groups each set their state once and restore their technique after their last pass (RenderBatches). */
	void CompareBatch(std::span<const Pass> a_passes, bool a_face, Replay a_state)
	{
		for (std::size_t i = 0; i < a_passes.size(); ++i) {
			const auto& pass = a_passes[i];
			if (!i || a_passes[i - 1].technique != pass.technique || a_passes[i - 1].sub != pass.sub) {
				if (i)
					a_state.Restore();
				a_state.Group(pass.sub, a_face);
				a_state.Setup(pass.technique);
			}
			Require(ModesOf(pass.technique, a_face, TwoSided(pass.sub), AlphaTest(pass.sub)) == static_cast<const Modes&>(a_state), "a pass has the engine's state");
		}
	}

	/** @brief The clouds, where each pass sets its cull mode alone (RenderPersistentPassList). */
	void CompareClouds(std::span<const Pass> a_passes, bool a_face, Replay a_state)
	{
		bool firstTechnique = true;
		for (std::size_t i = 0; i < a_passes.size(); ++i) {
			const auto& pass = a_passes[i];
			if (!a_face)
				a_state.cull = TwoSided(pass.sub) ? Mode::kCullNone : Mode::kCullBack;
			if (!i || a_passes[i - 1].technique != pass.technique) {
				if (i)
					a_state.Restore();
				a_state.Setup(pass.technique);
			}
			firstTechnique = firstTechnique && pass.technique == a_passes.front().technique;
			Require(ModesOf(pass.technique, a_face, TwoSided(pass.sub), false, firstTechnique) == static_cast<const Modes&>(a_state), "a cloud has the engine's state");
		}
	}

	/** @brief Every list of up to four passes of a_techniques, in any order. */
	void CompareLists(std::span<const std::uint32_t> a_techniques, bool a_face, const Replay& a_state, auto a_compare)
	{
		std::vector<Pass> passes;
		const auto extend = [&](const auto& a_self) -> void {
			a_compare(passes, a_face, a_state);
			if (passes.size() == 4)
				return;
			for (const auto technique : a_techniques)
				for (std::uint32_t sub = 0; sub < 5; ++sub) {
					passes.push_back({ technique, sub });
					a_self(a_self);
					passes.pop_back();
				}
		};
		extend(extend);
	}
}

int main()
{
	constexpr std::array<std::uint32_t, 4> kBatch{ Technique::kSky, Technique::kMoonAndStarsMask, Technique::kStars, Technique::kTexture };
	constexpr std::array<std::uint32_t, 3> kClouds{ Technique::kClouds, Technique::kCloudsLerp, Technique::kCloudsFade };
	for (const bool face : { false, true }) {
		const auto batch = Replay::AtBatch(face);
		CompareLists(kBatch, face, batch, CompareBatch);
		// The clouds follow the batch, or an empty batch. The engine sets write mode 11 before them. Their shaders do not test alpha, so the
		// test an empty batch leaves on does not count.
		for (const bool drew : { false, true }) {
			auto group = batch;
			if (drew)
				group.Restore();
			group.write = Mode::kWriteBlended;
			group.alphaTest = false;
			CompareLists(kClouds, face, group, CompareClouds);
		}
	}
	// The sun's query and glare are lists of one pass, each at its own point.
	for (std::uint32_t sub = 0; sub < 5; ++sub) {
		Replay glare;
		glare.Group(sub, false);
		glare.Setup(Technique::kSunGlare);
		Require(ModesOf(Technique::kSunGlare, false, TwoSided(sub), AlphaTest(sub)) == static_cast<const Modes&>(glare), "the glare has the engine's state");
	}
	auto query = Replay::AtBatch(false);
	query.alphaTest = false;
	query.Setup(Technique::kSunOcclude);
	Require(ModesOf(Technique::kSunOcclude, false, false, false) == static_cast<const Modes&>(query), "the sun's query has the engine's state");
	return 0;
}
