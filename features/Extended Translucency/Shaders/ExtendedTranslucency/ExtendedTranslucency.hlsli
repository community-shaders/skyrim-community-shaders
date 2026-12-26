namespace ExtendedTranslucency
{
	namespace MaterialModel
	{
		static const uint Default = 0;  // Use ExtendedTranslucencySettings
		// Legacy modes (kept unchanged for compatibility and A/B comparison)
		static const uint RimLight = 1;
		static const uint IsotropicFabric = 2;
		static const uint AnisotropicFabric = 3;
		// Refined physical modes
		static const uint AnisotropicFabricRefined = 4;
		static const uint AnisotropicFabricUVStretch = 5;
		static const uint AnisotropicFabricDynamicStretch = 6;
		static const uint IsotropicFiberWeb = 7;
		static const uint IsotropicFiberWebUVStretch = 8;
		static const uint BeerLambertSlab = 9;
		static const uint DielectricGlass = 10;
		static const uint Disabled = 11;  // Any value >= 11
	}

	bool IsValidMaterial(uint Material)
	{
		return Material > 0 && Material < MaterialModel::Disabled;
	}

	bool IsLegacyMaterial(uint Material)
	{
		return Material >= MaterialModel::RimLight && Material <= MaterialModel::AnisotropicFabric;
	}

	bool IsUVStretchMaterial(uint Material)
	{
		return Material == MaterialModel::AnisotropicFabricUVStretch ||
		       Material == MaterialModel::IsotropicFiberWebUVStretch;
	}

	bool IsDynamicStretchMaterial(uint Material)
	{
		return Material == MaterialModel::AnisotropicFabricDynamicStretch;
	}

	bool IsRefinedFabric2DMaterial(uint Material)
	{
		return Material >= MaterialModel::AnisotropicFabricRefined &&
		       Material <= MaterialModel::AnisotropicFabricDynamicStretch;
	}

	uint GetMaterialModelFromDescriptor(uint Descriptor)
	{
		// Bits 16..20 (5 bits) in ExtraFeatureDescriptor
		return (Descriptor >> 16) & 31;
	}

	// --- Legacy models (bit-for-bit preserved for compatibility and comparison) ---

	float GetViewDependentAlphaNaive(float alpha, float3 view, float3 normal)
	{
		return 1.0 - (1.0 - alpha) * dot(view, normal);
	}

	float GetViewDependentAlphaFabric1D(float alpha, float3 view, float3 normal)
	{
		return alpha / min(1.0, (abs(dot(view, normal)) + 0.001));
	}

	float GetViewDependentAlphaFabric2D(float alpha, float3 view, float3x3 tbnTr)
	{
		float3 t = tbnTr[0];
		float3 b = tbnTr[1];
		float3 n = tbnTr[2];
		float3 v = view;
		float a0 = 1 - sqrt(1.0 - alpha);
		return a0 * (length(cross(v, t)) + length(cross(v, b))) / (abs(dot(v, n)) + 0.001) - a0 * a0;
	}

	float SoftClamp(float alpha, float limit)
	{
		// soft clamp [alpha,1] and remap the transparency
		alpha = min(alpha, limit / (1 + exp(-4 * (alpha - limit * 0.5) / limit)));
		return saturate(alpha);
	}

	// --- Refined physical models ---

	// Endpoint-preserving optical-depth reduction: maps 0 -> 0 and 1 -> 1 seamlessly (no alpha=1 seam).
	float ReduceAlphaOptical(float alpha, float reduction)
	{
		if (reduction <= 0.0) {
			return alpha;
		}
		return 1.0 - pow(max(1.0 - alpha, 1e-6), 1.0 - reduction);
	}

	// Compute world/model UV Jacobian vectors J_u = dP/du, J_v = dP/dv from precomputed screen derivatives.
	// Returns false on degenerate UV triangles.
	bool ComputeUVJacobianFromGradients(float3 dPdx, float3 dPdy, float2 dUVdx, float2 dUVdy, out float3 Ju, out float3 Jv)
	{
		float det = dUVdx.x * dUVdy.y - dUVdx.y * dUVdy.x;
		if (abs(det) < 1e-10) {
			Ju = 0.0;
			Jv = 0.0;
			return false;
		}
		float invDet = rcp(det);
		Ju = (dUVdy.y * dPdx - dUVdx.y * dPdy) * invDet;
		Jv = (-dUVdy.x * dPdx + dUVdx.x * dPdy) * invDet;
		return true;
	}

	// Clamp and exponent-shape raw stretch ratios (lambda_u, lambda_v) by StretchStrength.
	float2 ShapeStretch(float2 rawLambda, float strength)
	{
		float2 clamped = clamp(rawLambda, 0.5, 3.0);
		return pow(clamped, strength);
	}

	// Orthonormalize (t, b) against the chosen surface normal so elliptical dot-product projections are exact.
	void BuildOrthonormalFabricBasis(float3 t, float3 b, float3 n, out float3 outT, out float3 outB)
	{
		float3 tProj = t - dot(t, n) * n;
		float tLenSq = dot(tProj, tProj);
		if (tLenSq > 1e-6) {
			outT = tProj * rsqrt(tLenSq);
			outB = cross(n, outT);
		} else {
			float3 bProj = b - dot(b, n) * n;
			float bLenSq = dot(bProj, bProj);
			outB = bLenSq > 1e-6 ? bProj * rsqrt(bLenSq) : float3(0.0, 1.0, 0.0);
			outT = cross(outB, n);
		}
	}

	// Exact 2D elliptical multi-ply woven fabric model with optional anisotropic stretch (lambda_u, lambda_v).
	// - softness = 0 -> single-ply periodic opaque cylinders: a_t + a_b - a_t * a_b (clamped per family)
	// - softness = 1 -> 2D Beer-Lambert stochastic/fuzzy yarn limit: 1 - (1 - alpha)^(0.5 * (p_t + p_b))
	// - kappa = h / w controls yarn cross-section aspect ratio (1 = circular, < 1 = flattened woven yarn)
	// - stretch.x (lambda_u) widens weft spacing along u; stretch.y (lambda_v) widens warp spacing along v
	float GetViewDependentAlphaFabric2DRefined(float alpha, float3 view, float3 t, float3 b, float3 n, float kappa, float softness, float2 stretch)
	{
		float vn = max(abs(dot(view, n)), 1e-4);
		float vt = dot(view, t);
		float vb = dot(view, b);
		float k2 = kappa * kappa;

		// Warp runs along t (u), spaced along b (v) -> divide by stretch.y (lambda_v)
		// Weft runs along b (v), spaced along t (u) -> divide by stretch.x (lambda_u)
		float pt = sqrt(vn * vn + k2 * vb * vb) / (vn * stretch.y);
		float pb = sqrt(vn * vn + k2 * vt * vt) / (vn * stretch.x);

		float oneMinusAlpha = max(1.0 - alpha, 1e-6);
		float invM = 1.0 - softness;
		if (invM < 0.01) {
			return saturate(1.0 - pow(oneMinusAlpha, 0.5 * (pt + pb)));
		}

		float aLayer = 1.0 - pow(oneMinusAlpha, 0.5 * invM);
		float Tt = saturate(1.0 - aLayer * pt);
		float Tb = saturate(1.0 - aLayer * pb);
		float Tprod = Tt * Tb;
		return Tprod <= 0.0 ? 1.0 : saturate(1.0 - pow(Tprod, rcp(invM)));
	}

	// True isotropic planar web of elliptical cylindrical fibers.
	// Uses Ramanujan's ellipse-perimeter approximation to (2/pi)*E(sin theta)/cos theta (<0.01% error up to 75 deg).
	float GetViewDependentAlphaIsotropicWeb(float alpha, float3 view, float3 normal, float kappa, float softness, float areaStretch)
	{
		float vn = max(abs(dot(view, normal)), 1e-4);
		float sin2 = saturate(1.0 - vn * vn);
		float a = sqrt(vn * vn + kappa * kappa * sin2);
		float b = vn;
		float pIso = (3.0 * (a + b) - sqrt((3.0 * a + b) * (a + 3.0 * b))) / (2.0 * vn * areaStretch);

		float oneMinusAlpha = max(1.0 - alpha, 1e-6);
		float invM = 1.0 - softness;
		if (invM < 0.01) {
			return saturate(1.0 - pow(oneMinusAlpha, pIso));
		}

		float aLayer = 1.0 - pow(oneMinusAlpha, invM);
		float T = saturate(1.0 - aLayer * pIso);
		return T <= 0.0 ? 1.0 : saturate(1.0 - pow(T, rcp(invM)));
	}

	// Homogeneous absorbing/scattering Beer-Lambert thin slab: 1 - (1 - alpha)^(1 / |v.n|).
	float GetViewDependentAlphaBeerLambert(float alpha, float3 view, float3 normal)
	{
		float vn = max(abs(dot(view, normal)), 1e-4);
		return saturate(1.0 - pow(max(1.0 - alpha, 1e-6), rcp(vn)));
	}

	// Thin dielectric glass/acrylic pane: Snell-refracted Beer-Lambert absorption x double-interface Schlick Fresnel.
	float GetViewDependentAlphaDielectricGlass(float alpha, float3 view, float3 normal, float ior)
	{
		float vn = max(abs(dot(view, normal)), 1e-4);
		float iorSafe = max(ior, 1.01);
		float f0 = (iorSafe - 1.0) / (iorSafe + 1.0);
		f0 *= f0;

		float om = 1.0 - vn;
		float om2 = om * om;
		float F = f0 + (1.0 - f0) * (om2 * om2 * om);

		float sin2 = saturate(1.0 - vn * vn);
		float cosT = sqrt(max(1e-4, 1.0 - sin2 / (iorSafe * iorSafe)));
		float T_abs = pow(max(1.0 - alpha, 1e-6), rcp(cosT));
		float T_rel = ((1.0 - F) * (1.0 + f0)) / ((1.0 + F) * (1.0 - f0));
		return saturate(1.0 - T_abs * T_rel);
	}
}
