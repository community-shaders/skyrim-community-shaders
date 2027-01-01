// The fade update's two texts, FadeUpdate.cpp and FadeUpdate.hlsli, to the bit, over long runs of random roots. The shader's text is built
// as C++: CMake turns its inout and out parameters into references and drops its includes. Then a few updates against values worked
// out by hand, so that the two can't be wrong together.
#include "Check.h"
#include "Features/DrawcallLimitFix/Features/Fades/FadeUpdate.h"

#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <random>

namespace Shader
{
	using uint = std::uint32_t;
	using std::sqrt;
	struct float3
	{
		float x, y, z;
	};
	struct float4
	{
		float values[4];
		float operator[](uint a_at) const { return values[a_at]; }
	};
	// Only the shader's helpers for its buffers name it. No test here reads one.
	template <class T>
	struct StructuredBuffer
	{
		void GetDimensions(uint& a_count, uint& a_stride) const
		{
			a_count = 0;
			a_stride = sizeof(T);
		}
		T operator[](uint) const { return {}; }
	};
// The C++ side builds without fused multiplies, so every sum is rounded where the shader's precise ones are.
#define precise
#include "FadeUpdateShader.h"
#undef precise
}

namespace
{
	using namespace SceneRenderer;
	namespace FadeState = DCLF::FadeState;

	static_assert(sizeof(Shader::FadeNodeState) == sizeof(FadeNodeState));
	static_assert(sizeof(Shader::FadeRootStatic) == sizeof(FadeRootStatic));
	static_assert(sizeof(Shader::FadeFrame) == sizeof(FadeFrame));

	/** @brief The engine's usual values, with the numbers the hand-made cases below use. */
	FadeFrame Frame()
	{
		FadeFrame frame;
		frame.lodAdjust = 1.0f;
		frame.counter = 100;
		frame.deltaTime = 0.1f;
		frame.fadesOn = 1;
		frame.lodUpdates = 1;
		frame.fadeInTime = 1.0f;
		frame.fadeOutTime = 1.0f;
		frame.fadeInAbove = 0.1f;
		frame.fadeOutBelow = 0.05f;
		frame.blendTime = 0.2f;
		frame.distanceMult = 1.0f;
		frame.stepMax = 0.25f;
		frame.amountTime = 1.0f;
		frame.metricScale = 0.01f;
		frame.defaultScale = 1.0f;
		frame.lodFar = 300.0f;
		frame.lodNear = 100.0f;
		frame.treeLodFar = 600.0f;
		frame.treeLodNear = 200.0f;
		frame.amountSnapAbove = 1.0f;
		frame.amountSnapOffset = 1.0f;
		frame.snapRadiusLimit = 1000.0f;
		frame.treeHeightLimit = std::numeric_limits<float>::infinity();
		for (auto& divisor : frame.divisors)
			divisor = 1.0f;
		return frame;
	}

	FadeRootStatic Root(std::uint32_t a_bits = 0)
	{
		FadeRootStatic root;
		root.nearDistance = 100.0f;
		root.farDistance = 200.0f;
		root.bits = a_bits;
		return root;
	}

	void SameState(const Shader::FadeNodeState& a_shader, const FadeNodeState& a_cpu, std::uint32_t a_run, std::uint32_t a_step)
	{
		if (std::memcmp(&a_shader, &a_cpu, sizeof(a_cpu)) == 0)
			return;
		std::printf("run %u, step %u: the shader has flags %08X fade %.9g levels %04X blend %.9g metric %.9g, the port flags %08X fade %.9g levels %04X blend %.9g metric %.9g\n",
			a_run, a_step, a_shader.Flags, a_shader.CurrentFade, a_shader.Levels, a_shader.Blend, a_shader.Metric, a_cpu.flags, a_cpu.currentFade, a_cpu.levels, a_cpu.blend,
			a_cpu.metric);
		std::exit(1);
	}

	void Differential()
	{
		std::mt19937 random(0x46414445);
		const auto chance = [&](std::uint32_t a_in) { return random() % a_in == 0; };
		const auto between = [&](float a_low, float a_high) { return std::uniform_real_distribution<float>(a_low, a_high)(random); };
		std::uint32_t fading = 0, blending = 0, hidden = 0;
		for (std::uint32_t run = 0; run < 20000; ++run) {
			FadeFrame frame = Frame();
			frame.fadesOn = chance(12) ? 0u : 1u;
			frame.lodUpdates = chance(12) ? 0u : 1u;
			frame.overridden = chance(12) ? 1u : 0u;
			frame.metricOverride = between(0.0f, 5.0f);
			frame.lodMinimum = chance(3) ? between(0.0f, 400.0f) : 0.0f;
			frame.lodFar = chance(8) ? 0.0f : between(100.0f, 500.0f);
			frame.lodNear = chance(8) ? 0.0f : between(20.0f, 200.0f);
			frame.amountSnapAbove = between(0.5f, 2.0f);
			frame.treeHeightLimit = chance(3) ? between(-100.0f, 300.0f) : std::numeric_limits<float>::infinity();
			for (auto& divisor : frame.divisors)
				divisor = chance(6) ? 0.0f : between(0.5f, 2.0f);
			frame.eye[0] = between(-50.0f, 50.0f), frame.eye[1] = between(-50.0f, 50.0f), frame.eye[2] = between(-50.0f, 50.0f);

			FadeRootStatic root = Root((random() & 3u) | ((random() & 3u) << kFadeRootBitsShift));
			root.bits |= (chance(2) ? kFadeRootTreeLod : 0u) | (chance(2) ? kFadeRootTreeThresholds : 0u);
			root.fadeAmount = chance(3) ? between(0.0f, 1.0f) : chance(20) ? 0.0f :
			                                                                 1.0f;
			root.lodScale = between(0.5f, 2.0f);
			root.nearDistance = between(20.0f, 200.0f);
			root.farDistance = root.nearDistance + between(10.0f, 300.0f);

			FadeNodeState state;
			state.flags = random() & kFadeFlagMask;
			state.currentFade = chance(2) ? 1.0f : chance(2) ? 0.0f :
			                                                   between(0.0f, 1.0f);
			state.amountFade = chance(2) ? 1.0f : between(0.0f, 1.0f);
			state.snapRadius = chance(4) ? 2000.0f : 50.0f;
			state.lastVisible = frame.counter - static_cast<std::int32_t>(random() % 30);
			state.blend = between(0.0f, 1.0f);
			state.levels = random() & 0xFFFFu;
			auto shader = std::bit_cast<Shader::FadeNodeState>(state);
			const auto shaderRoot = std::bit_cast<Shader::FadeRootStatic>(root);

			float c[3]{ between(-400.0f, 400.0f), between(-400.0f, 400.0f), between(-100.0f, 200.0f) };
			const float move[3]{ between(-20.0f, 20.0f), between(-20.0f, 20.0f), 0.0f };
			for (std::uint32_t step = 0; step < 24; ++step) {
				frame.updates = 1 + random() % 3;
				frame.counter += static_cast<std::int32_t>(frame.updates);
				frame.deltaTime = between(0.001f, 0.1f) * static_cast<float>(frame.updates);
				frame.animEye[0] = frame.eye[0], frame.animEye[1] = frame.eye[1], frame.animEye[2] = frame.eye[2] + 1.0f;
				frame.animLodAdjust = frame.lodAdjust;
				frame.animCounter = frame.counter;
				frame.animDeltaTime = frame.deltaTime;
				frame.animStepMax = 0.25f;
				for (int k = 0; k < 3; ++k)
					c[k] += move[k];
				const Shader::float3 centre{ c[0], c[1], c[2] };
				Shader::F = std::bit_cast<Shader::FadeFrame>(frame);
				if (chance(5)) {
					// The animation job's updates, as FadeStateCS steps them.
					const std::uint32_t updates = 1 + random() % 3;
					FadeState::AnimatedUpdate(state, root, c, frame, updates);
					const auto whole = Shader::F;
					Shader::F.Eye = Shader::F.AnimEye;
					Shader::F.LodAdjust = Shader::F.AnimLodAdjust;
					Shader::F.Counter = Shader::F.AnimCounter;
					Shader::F.DeltaTime = Shader::F.AnimDeltaTime;
					Shader::F.StepMax = Shader::F.AnimStepMax;
					for (std::uint32_t u = 0; u < updates; ++u)
						Shader::FadeUpdate(shader, shaderRoot, centre, shaderRoot.FadeAmount);
					Shader::F = whole;
					SameState(shader, state, run, step);
				}
				if (chance(6))
					continue;  // out of view: no update
				const std::uint32_t verdict = FadeState::OnVisible(state, root, c, frame);
				CHECK(Shader::OnVisible(shader, shaderRoot, centre) == verdict);
				SameState(shader, state, run, step);
				fading += state.currentFade > 0.0f && state.currentFade < 1.0f ? 1u : 0u;
				blending += ((state.levels >> 8) & kFadeTransitionMask) != kFadeTransitionSettled ? 1u : 0u;
				hidden += (verdict & kFadeVerdictDrawn) ? 0u : 1u;
			}
		}
		// The runs reach the states they are there for.
		CHECK(fading > 10000 && blending > 10000 && hidden > 10000);
	}

	bool Near(float a_a, float a_b) { return std::abs(a_a - a_b) < 1e-5f; }

	void Fades()
	{
		constexpr std::uint32_t kDrawn = kFadeVerdictInView | kFadeVerdictServiced | kFadeVerdictDrawn;
		const float middle[3]{ 150.0f, 0.0f, 0.0f }, away[3]{ 199.0f, 0.0f, 0.0f };  // fade values 0.5 and 0.01
		const auto root = Root();
		FadeFrame frame = Frame();
		// In view in the last frame: one step in.
		FadeNodeState state;
		state.currentFade = 0.25f;
		state.lastVisible = 99;
		CHECK(FadeState::OnVisible(state, root, middle, frame) == kDrawn);
		CHECK(Near(state.currentFade, 0.35f) && !(state.flags & kFadeFlagFadedIn) && state.lastVisible == 100);
		// Missed by the last cull: at its target at once.
		state.currentFade = 0.25f;
		state.lastVisible = 95;
		CHECK(FadeState::OnVisible(state, root, middle, frame) == kDrawn);
		CHECK(state.currentFade == 1.0f && (state.flags & kFadeFlagFadedIn));
		// A render that stands for five game updates did not miss it.
		state.currentFade = 0.25f;
		state.flags = 0;
		state.lastVisible = 95;
		frame.updates = 5;
		CHECK(FadeState::OnVisible(state, root, middle, frame) == kDrawn);
		CHECK(Near(state.currentFade, 0.35f));
		// Too far: ten steps out, and then its children aren't visited.
		frame = Frame();
		state.currentFade = 1.0f;
		state.flags = kFadeFlagFadedIn;
		for (int step = 1; step <= 9; ++step) {
			state.lastVisible = frame.counter - 1;
			CHECK(FadeState::OnVisible(state, root, away, frame) == kDrawn);
			CHECK(Near(state.currentFade, 1.0f - 0.1f * static_cast<float>(step)) && (state.flags & kFadeFlagFadedIn));
			++frame.counter;
		}
		for (int step = 0; step < 2; ++step) {  // two, since ten tenths may leave a rest
			(void)FadeState::OnVisible(state, root, away, frame);
			++frame.counter;
		}
		CHECK(state.currentFade == 0.0f && !(state.flags & kFadeFlagFadedIn));
		CHECK(FadeState::OnVisible(state, root, away, frame) == (kFadeVerdictInView | kFadeVerdictServiced));
	}

	void FirstUpdates()
	{
		const float middle[3]{ 150.0f, 0.0f, 0.0f };
		const auto root = Root();
		FadeFrame frame = Frame();
		// Missed by the last cull: drawn at once, in full.
		FadeNodeState state;
		state.currentFade = 0.0f;
		state.lastVisible = 95;
		FadeState::FirstUpdate(state, root, middle, frame);
		CHECK(state.verdict == (kFadeVerdictServiced | kFadeVerdictDrawn) && state.currentFade == 1.0f);
		// With fades off it is drawn too, and its fade stays.
		state = {};
		state.currentFade = 0.0f;
		frame.fadesOn = 0;
		FadeState::FirstUpdate(state, root, middle, frame);
		CHECK(state.verdict == (kFadeVerdictServiced | kFadeVerdictDrawn) && state.currentFade == 0.0f);
		// Without a camera there is no update.
		state = {};
		frame.lodAdjust = 0.0f;
		FadeState::FirstUpdate(state, root, middle, frame);
		CHECK(state.verdict == 0);
	}

	void LodLevels()
	{
		// From level 1 to 3 at a distance of 50: a level at a time, each with a cross-fade of two steps.
		const auto root = Root();
		const float close[3]{ 50.0f, 0.0f, 0.0f };
		FadeFrame frame = Frame();
		FadeNodeState state;
		state.flags = kFadeFlagFadedIn | kFadeFlagLodInUpdate;
		state.levels = 0x2001;
		const struct
		{
			std::uint32_t levels;
			float blend;
		} expected[]{ { 0xC011, 0.0f }, { 0x3011, 0.5f }, { 0xA012, 1.0f }, { 0xC022, 0.0f }, { 0x3022, 0.5f }, { 0xA023, 1.0f }, { 0x2033, 1.0f } };
		for (const auto& next : expected) {
			state.lastVisible = frame.counter - 1;
			(void)FadeState::OnVisible(state, root, close, frame);
			CHECK(state.levels == next.levels && state.blend == next.blend);
			++frame.counter;
		}
	}
}

int main()
{
	Fades();
	FirstUpdates();
	LodLevels();
	Differential();
	std::printf("The fade update's port and shader agree\n");
}
