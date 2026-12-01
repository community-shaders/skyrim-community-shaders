#pragma once

#include <array>
#include <cstring>

namespace PhysicalSkyLut
{
	/**
	 * @brief Every constant the transmittance and multiscatter LUT shaders read.
	 *
	 * A constant newly read by LutGen.cs.hlsl LUTGEN 0 or 1 must be added here or the cached LUTs go stale.
	 */
	using AtmosphereLutKey = std::array<float, 22>;

	template <class Data>
	AtmosphereLutKey MakeAtmosphereLutKey(const Data& d)
	{
		return {
			d.rPlanet, d.rAtmosphere,
			d.rayleighFalloff, d.aerosolFalloff,
			d.ozoneAltitude, d.ozoneThickness,
			d.rayleighScatter.x, d.rayleighScatter.y, d.rayleighScatter.z,
			d.aerosolScatter.x, d.aerosolScatter.y, d.aerosolScatter.z,
			d.aerosolAbsorption.x, d.aerosolAbsorption.y, d.aerosolAbsorption.z,
			d.ozoneAbsorption.x, d.ozoneAbsorption.y, d.ozoneAbsorption.z,
			d.groundAlbedo.x, d.groundAlbedo.y, d.groundAlbedo.z,
			d.diskAngularRadius.x
		};
	}

	/** @brief Remembers the constants the cached atmosphere LUTs were generated from. */
	class AtmosphereLutCache
	{
	public:
		/** @brief Records a_key as the LUT source. @return True when the LUTs must be regenerated. */
		bool Update(const AtmosphereLutKey& a_key)
		{
			if (valid && std::memcmp(key.data(), a_key.data(), sizeof(key)) == 0)
				return false;
			key = a_key;
			valid = true;
			return true;
		}

		/** @brief Forces the next Update to regenerate, for new shaders or textures. */
		void Invalidate() { valid = false; }

	private:
		AtmosphereLutKey key{};
		bool valid = false;
	};
}
