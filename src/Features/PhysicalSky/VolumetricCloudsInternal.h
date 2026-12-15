#pragma once

// Cloud helpers shared by VolumetricClouds.cpp and VolumetricCloudsRender.cpp.
// They cover unit conversion, the droplet phase fit, the multiple-scattering calibration and wind velocity limits.
// Only these two files include this header.

#include "Features/PhysicalSky.h"

#include <algorithm>
#include <array>
#include <cmath>

namespace VolumetricCloudsDetail
{
	constexpr float KilometersToGameUnits(float value) { return value / Util::Units::GAME_UNIT_TO_KM; }

	struct CloudMiePhase
	{
		float4 coefficients;

		explicit CloudMiePhase(float diameter)
		{
			const float d = std::isfinite(diameter) ? std::clamp(diameter, 5.f, 50.f) : 20.f;
			// Jendersie and d'Eon (2023), mean water-droplet diameter in micrometers.
			coefficients = float4{
				std::exp(-0.0990567f / (d - 1.67154f)),
				std::exp(-2.20679f / (d + 3.91029f) - 0.428934f),
				std::exp(3.62489f - 8.29288f / (d + 5.52825f)),
				std::exp(-0.599085f / (d - 0.641583f) - 0.665888f)
			};
		}

		double MeanCosine() const
		{
			const double g = coefficients.y;
			const double alpha = coefficients.z;
			const double meanDraine = g * (1.0 + alpha * (3.0 + 2.0 * g * g) / 5.0) /
			                          (1.0 + alpha * (1.0 + 2.0 * g * g) / 3.0);
			return std::lerp(static_cast<double>(coefficients.x), meanDraine, static_cast<double>(coefficients.w));
		}

		float4 AmbientPhase(float albedo) const
		{
			const double g = coefficients.y;
			const double g2 = g * g;
			const double alpha = coefficients.z;
			const double secondDraine = (g2 + alpha * (2.0 / 15.0 + 11.0 * g2 / 21.0 + 12.0 * g2 * g2 / 35.0)) /
			                            (1.0 + alpha * (1.0 + 2.0 * g2) / 3.0);
			const double first = MeanCosine();
			const double second = std::lerp(double(coefficients.x) * coefficients.x, secondDraine, double(coefficients.w));
			double fraction = first * first;
			double a = (first - fraction) / (1.0 - fraction);
			double b = (second - fraction) / (1.0 - fraction);
			const double vertex = b > 0.0 ? std::clamp(-a / (5.0 * b), -1.0, 1.0) : -1.0;
			if (b < 0.0 || 1.0 + 3.0 * a * vertex + 2.5 * b * (3.0 * vertex * vertex - 1.0) < 0.0) {
				fraction = std::max(0.0, (3.0 * first - 1.0) / 2.0);
				a = (first - fraction) / (1.0 - fraction);
				b = 0.0;
			}
			const double extinction = 1.0 - albedo * fraction;
			return { float(extinction), float(albedo * (1.0 - fraction) / extinction), float(std::sqrt(a)), float(std::sqrt(b)) };
		}

		double Evaluate4Pi(double cosine) const
		{
			const auto hg = [cosine](double g) {
				const double complement = 1.0 - g;
				const double denominator = complement * complement + 2.0 * g * (1.0 - cosine);
				return complement * (1.0 + g) / (denominator * std::sqrt(denominator));
			};
			const double g = coefficients.y;
			const double alpha = coefficients.z;
			const double draine = hg(g) * (1.0 + alpha * cosine * cosine) /
			                      (1.0 + alpha * (1.0 + 2.0 * g * g) / 3.0);
			return std::lerp(hg(coefficients.x), draine, static_cast<double>(coefficients.w));
		}
	};

	/** @brief Multiple-scattering calibration rows for an albedo and phase fit. Cached until the inputs change. */
	const std::array<float4, PhysicalSky::kCloudMsCalibrationSize>& CloudMsCoefficients(float albedo, const CloudMiePhase& phase);

	/** @brief Limits a wind velocity to 80 m/s; non-finite input gives zero. */
	float2 CloudVelocity(float2 velocity);
}
