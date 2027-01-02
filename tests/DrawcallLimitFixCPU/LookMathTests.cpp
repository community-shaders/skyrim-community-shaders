#include "Check.h"
#include "Features/CameraLatencyFix/LookMath.h"

#include <cmath>
#include <iostream>
#include <numbers>

namespace
{
	using namespace CameraLatency::LookMath;

	constexpr float kPi = std::numbers::pi_v<float>;
	constexpr float kDegree = kPi / 180.0f;
	constexpr float kLimit = kPi / 2;

	void Near(float a_value, float a_expected, const char* a_what, float a_tolerance = 0.02f * kDegree)
	{
		if (std::abs(Wrap(a_value - a_expected)) <= a_tolerance)
			return;
		std::cerr << a_what << ": " << a_value / kDegree << " degrees, not " << a_expected / kDegree << '\n';
		++failures;
	}

	/** @brief A rotation whose columns are forward, up and right, as the game's cameras hold it. */
	struct Rotation
	{
		float entry[3][3];
	};

	Rotation Camera(const Angles& a_angles)
	{
		const float sh = std::sin(a_angles.yaw), ch = std::cos(a_angles.yaw), se = std::sin(a_angles.elevation), ce = std::cos(a_angles.elevation);
		return { { { sh * ce, -sh * se, ch }, { ch * ce, -ch * se, -sh }, { se, ce, 0.0f } } };
	}

	Rotation Multiply(const float (&a_a)[3][3], const float (&a_b)[3][3])
	{
		Rotation out{};
		for (int i = 0; i < 3; ++i)
			for (int j = 0; j < 3; ++j)
				for (int k = 0; k < 3; ++k)
					out.entry[i][j] += a_a[i][k] * a_b[k][j];
		return out;
	}

	Angles Of(const Rotation& a_rotation)
	{
		return { Util::CameraAngles::Heading(a_rotation.entry), Util::CameraAngles::Elevation(a_rotation.entry) };
	}

	Angles Plus(const Angles& a_a, const Angles& a_b)
	{
		return { a_a.yaw + a_b.yaw, a_a.elevation + a_b.elevation };
	}

	/** @brief The angles drawn when the game built its camera from a_base and put a_added on top. */
	Angles Drawn(const Angles& a_target, const Angles& a_base, const Angles& a_added, const Angles& a_input, float a_matrix[3][3] = nullptr)
	{
		const auto camera = Camera(Plus(a_base, a_added));
		const auto turn = TurnOf(a_target, a_base, a_input, 0.0f, kLimit);
		float matrix[3][3];
		TurnMatrix(camera.entry, turn.total.yaw, turn.total.elevation, matrix);
		if (a_matrix)
			for (int i = 0; i < 9; ++i)
				a_matrix[i / 3][i % 3] = matrix[i / 3][i % 3];
		return Of(Multiply(matrix, camera.entry));
	}

	/** @brief The engine's quaternion of a pitch about x (down positive) and a heading about z, as a camera state's UpdateRotation makes it. */
	Angles StateRotation(float a_pitch, float a_heading)
	{
		const float cx = std::cos(a_pitch / 2), sx = std::sin(a_pitch / 2), cz = std::cos(a_heading / 2), sz = std::sin(a_heading / 2);
		return OfQuaternion(cz * cx, -cz * sx, sx * sz, -cx * sz);
	}
}

int main()
{
	const Angles target{ 40.0f * kDegree, 10.0f * kDegree };
	const Angles shake{ 3.0f * kDegree, -2.0f * kDegree };

	// A shake with no lag and no input: the camera isn't turned at all.
	{
		const auto turn = TurnOf(target, target, {}, 0.0f, kLimit);
		Check(turn.total.yaw == 0.0f && turn.total.elevation == 0.0f && !turn.atLimit, "a shake alone turns nothing");
		const auto drawn = Drawn(target, target, shake, {});
		Near(drawn.yaw, target.yaw + shake.yaw, "shake kept, yaw");
		Near(drawn.elevation, target.elevation + shake.elevation, "shake kept, elevation");
	}
	// Lag, with and without a shake and input: the lag goes, the rest stays.
	{
		const Angles behind{ 28.0f * kDegree, 7.0f * kDegree }, input{ -5.0f * kDegree, 4.0f * kDegree };
		auto drawn = Drawn(target, behind, {}, {});
		Near(drawn.yaw, target.yaw, "lag removed, yaw");
		Near(drawn.elevation, target.elevation, "lag removed, elevation");
		drawn = Drawn(target, behind, shake, input);
		Near(drawn.yaw, target.yaw + input.yaw + shake.yaw, "lag, shake and input, yaw");
		Near(drawn.elevation, target.elevation + input.elevation + shake.elevation, "lag, shake and input, elevation");
	}
	// Without a base the camera's own angles stand for it: the drawn camera is the target, whatever was on top.
	{
		const auto camera = Plus(target, shake);
		const auto drawn = Drawn(target, camera, {}, {});
		Near(drawn.yaw, target.yaw, "no base, yaw");
		Near(drawn.elevation, target.elevation, "no base, elevation");
	}
	// Angles on both sides of south.
	{
		const Angles west{ -179.0f * kDegree, 0.0f }, east{ 178.0f * kDegree, 0.0f };
		Near(TurnOf(west, east, {}, 0.0f, kLimit).total.yaw, 3.0f * kDegree, "wrapped lag");
		Check(std::abs(TurnOf(west, east, {}, 0.0f, kLimit).total.yaw) < 4.0f * kDegree, "the lag turns the short way");
		Near(Added({ -179.0f * kDegree, 0.0f }, { 178.0f * kDegree, 0.0f }).yaw, 3.0f * kDegree, "wrapped addition");
		Near(Drawn(west, east, shake, {}).yaw, west.yaw + shake.yaw, "wrapped lag with a shake");
	}
	// The pitch limit holds the look, not the shake, and the camera doesn't move with input there.
	{
		const Angles top{ 0.0f, kLimit }, up{ 0.0f, 5.0f * kDegree }, down{ 0.0f, -5.0f * kDegree };
		auto turn = TurnOf(top, top, up, 0.0f, kLimit);
		Check(turn.atLimit && turn.total.elevation == 0.0f, "held at the limit");
		turn = TurnOf(top, top, down, 0.0f, kLimit);
		Near(turn.total.elevation, down.elevation, "input away from the limit");
		Check(!turn.atLimit, "not held away from the limit");
		// The blend placed the camera 2 degrees below the newest look: that much is left to the limit.
		turn = TurnOf(top, top, up, -2.0f * kDegree, kLimit);
		Near(turn.total.elevation, 2.0f * kDegree, "the blend's part counts at the limit");
	}
	// Third person: the eye orbits the pivot by the lag and the input, and not by the shake.
	{
		const Angles behind{ 30.0f * kDegree, 10.0f * kDegree }, input{ 6.0f * kDegree, 0.0f };
		float matrix[3][3];
		Drawn(target, behind, shake, input, matrix);
		const float eye[2]{ -200.0f * std::sin(behind.yaw), -200.0f * std::cos(behind.yaw) };
		const float turned[2]{ matrix[0][0] * eye[0] + matrix[0][1] * eye[1], matrix[1][0] * eye[0] + matrix[1][1] * eye[1] };
		Near(std::atan2(-turned[0], -turned[1]), target.yaw + input.yaw, "orbit");
		Near(std::hypot(turned[0], turned[1]) / 200.0f, 1.0f, "orbit distance", 1e-4f);
		Drawn(target, target, shake, {}, matrix);
		Check(matrix[0][0] == 1.0f && matrix[0][1] == 0.0f && matrix[2][2] == 1.0f, "a shake doesn't move the eye");
	}
	// Two turns one after the other are one turn by the sums, for a camera that is rolled too.
	{
		const float roll = 7.0f * kDegree, cr = std::cos(roll), sr = std::sin(roll);
		const auto level = Camera(Plus(target, shake));
		const auto camera = Multiply(level.entry, { { 1.0f, 0.0f, 0.0f }, { 0.0f, cr, -sr }, { 0.0f, sr, cr } });
		const Angles first{ -8.0f * kDegree, 5.0f * kDegree }, second{ 35.0f * kDegree, -20.0f * kDegree }, sum = Plus(first, second);
		const auto turned = [](const Rotation& a_rotation, const Angles& a_turn) {
			float matrix[3][3];
			TurnMatrix(a_rotation.entry, a_turn.yaw, a_turn.elevation, matrix);
			return Multiply(matrix, a_rotation.entry);
		};
		const auto twice = turned(turned(camera, first), second), once = turned(camera, sum);
		bool same = true;
		for (int i = 0; i < 9; ++i)
			same = same && std::abs(twice.entry[i / 3][i % 3] - once.entry[i / 3][i % 3]) < 1e-5f;  // false for a NaN
		Check(same, "two turns are one turn by the sums");
	}
	// The camera states' rotation, straight up and down included.
	for (int heading = -180; heading < 180; heading += 15)
		for (int pitch = -90; pitch <= 90; pitch += 15) {
			const auto angles = StateRotation(static_cast<float>(pitch) * kDegree, static_cast<float>(heading) * kDegree);
			Near(angles.yaw, static_cast<float>(heading) * kDegree, "state rotation, yaw");
			Near(angles.elevation, static_cast<float>(-pitch) * kDegree, "state rotation, elevation");
		}
	return failures ? 1 : 0;
}
