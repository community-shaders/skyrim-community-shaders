namespace ExtendedTranslucency
{
	namespace MaterialModel
	{
		static const uint Default = 0;  // Unused: the CPU always resolves an explicit model per draw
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
		static const uint IsotropicFiberWebDynamicStretch = 11;
		static const uint AnisotropicFabricUVOnly = 12;
		static const uint IsotropicFiberWebUVOnly = 13;
		static const uint Disabled = 14;  // Any value >= 14
	}

#if defined(VSHADER)
	// Per-vertex smooth stretch data (64 bytes, mirrors ExtendedTranslucency::VertexStretchData on CPU)
	struct VertexStretchData
	{
		float3 RestPos;
		uint PackedBones;
		float4 BoneWeights;
		float2 StaticLambda;
		float2 InvRestArc;
		uint4 Neighbors;  // (uPlus, uMinus, vPlus, vMinus) within the same skin partition
	};

	StructuredBuffer<VertexStretchData> VertexStretchBuffer : register(t121);

#	if defined(SKINNED)
	float GetBoneLinearScale(float4 bones[240], int boneRow)
	{
		float3 r0 = bones[boneRow].xyz;
		float3 r1 = bones[boneRow + 1].xyz;
		float3 r2 = bones[boneRow + 2].xyz;
		return sqrt((dot(r0, r0) + dot(r1, r1) + dot(r2, r2)) * (1.0 / 3.0));
	}

	float GetVertexBoneScale(float4 bones[240], int4 indices, float4 weights)
	{
		float scale = 0.0;
		if (weights.x > 0.0) {
			scale += weights.x * GetBoneLinearScale(bones, indices.x);
		}
		if (weights.y > 0.0) {
			scale += weights.y * GetBoneLinearScale(bones, indices.y);
		}
		if (weights.z > 0.0) {
			scale += weights.z * GetBoneLinearScale(bones, indices.z);
		}
		if (weights.w > 0.0) {
			scale += weights.w * GetBoneLinearScale(bones, indices.w);
		}
		return max(scale, 1e-4);
	}

	float3 SkinNeighborPosition(VertexStretchData n, float4 bones[240], float3 pivot)
	{
		int4 indices = int4(
			(n.PackedBones & 0xFFu) * 3u,
			((n.PackedBones >> 8u) & 0xFFu) * 3u,
			((n.PackedBones >> 16u) & 0xFFu) * 3u,
			((n.PackedBones >> 24u) & 0xFFu) * 3u);
		float3x4 mat = Skinned::GetBoneTransformMatrix(bones, indices, pivot, n.BoneWeights);
		return mul(float4(n.RestPos, 1.0), transpose(mat));
	}

	// Piecewise 2-ring arc stretch at vertex:
	//   arc = ||P(n+) - P(self)|| + ||P(self) - P(n-)||
	// Normalized by the exact local bone linear scale (handles actor scale and RaceMenu/XPMSSE per-bone
	// scales without LBS bend collapse). Using the piecewise arc through self preserves true surface
	// stretch on convex bent joints without chord-shortening, while 2-ring span + Gouraud interpolation
	// eliminates triangle faceting.
	float2 ComputeDynamicVertexStretch(VertexStretchData self, float3 selfWorldPos, float4 bones[240], float3 pivot, int4 selfBoneIndices, float4 selfBoneWeights)
	{
		float invBoneScale = rcp(GetVertexBoneScale(bones, selfBoneIndices, selfBoneWeights));
		float2 dyn = 1.0.xx;
		if (self.InvRestArc.x > 0.0) {
			float3 pPlus = SkinNeighborPosition(VertexStretchBuffer[self.Neighbors.x], bones, pivot);
			float3 pMinus = SkinNeighborPosition(VertexStretchBuffer[self.Neighbors.y], bones, pivot);
			float arcU = length(pPlus - selfWorldPos) + length(selfWorldPos - pMinus);
			dyn.x = arcU * self.InvRestArc.x * invBoneScale;
		}
		if (self.InvRestArc.y > 0.0) {
			float3 pPlus = SkinNeighborPosition(VertexStretchBuffer[self.Neighbors.z], bones, pivot);
			float3 pMinus = SkinNeighborPosition(VertexStretchBuffer[self.Neighbors.w], bones, pivot);
			float arcV = length(pPlus - selfWorldPos) + length(selfWorldPos - pMinus);
			dyn.y = arcV * self.InvRestArc.y * invBoneScale;
		}
		return dyn;
	}
#	endif
#endif

	bool IsValidMaterial(uint Material)
	{
		return Material > 0 && Material < MaterialModel::Disabled;
	}

	bool IsLegacyMaterial(uint Material)
	{
		return Material >= MaterialModel::RimLight && Material <= MaterialModel::AnisotropicFabric;
	}

	bool IsStaticStretchMaterial(uint Material)
	{
		static const uint mask = (1u << MaterialModel::AnisotropicFabricUVStretch) |
		                         (1u << MaterialModel::IsotropicFiberWebUVStretch) |
		                         (1u << MaterialModel::AnisotropicFabricUVOnly) |
		                         (1u << MaterialModel::IsotropicFiberWebUVOnly);
		return ((1u << Material) & mask) != 0u;
	}

	bool IsDynamicStretchMaterial(uint Material)
	{
		static const uint mask = (1u << MaterialModel::AnisotropicFabricDynamicStretch) |
		                         (1u << MaterialModel::IsotropicFiberWebDynamicStretch) |
		                         (1u << MaterialModel::AnisotropicFabricUVStretch) |
		                         (1u << MaterialModel::IsotropicFiberWebUVStretch);
		return ((1u << Material) & mask) != 0u;
	}

	bool IsRefinedFabric2DMaterial(uint Material)
	{
		static const uint mask = (1u << MaterialModel::AnisotropicFabricRefined) |
		                         (1u << MaterialModel::AnisotropicFabricUVStretch) |
		                         (1u << MaterialModel::AnisotropicFabricDynamicStretch) |
		                         (1u << MaterialModel::AnisotropicFabricUVOnly);
		return ((1u << Material) & mask) != 0u;
	}

	bool IsRefinedFabricMaterial(uint Material)
	{
		static const uint mask = (1u << MaterialModel::AnisotropicFabricRefined) |
		                         (1u << MaterialModel::AnisotropicFabricUVStretch) |
		                         (1u << MaterialModel::AnisotropicFabricDynamicStretch) |
		                         (1u << MaterialModel::AnisotropicFabricUVOnly) |
		                         (1u << MaterialModel::IsotropicFiberWeb) |
		                         (1u << MaterialModel::IsotropicFiberWebUVStretch) |
		                         (1u << MaterialModel::IsotropicFiberWebDynamicStretch) |
		                         (1u << MaterialModel::IsotropicFiberWebUVOnly);
		return ((1u << Material) & mask) != 0u;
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

	// Normalized Fresnel scattering efficiency ratio s(w) = R(n_f, n_m(w)) / R(n_f, 1.0)
	// as liquid water (n_w = 1.333) displaces air (n_a = 1.0) inside porous fabric.
	float GetWetScatteringRatio(float fiberIOR, float wetness)
	{
		float nm = lerp(1.0, 1.333, wetness);
		float rDry = (fiberIOR - 1.0) / (fiberIOR + 1.0);
		float rWet = (fiberIOR - nm) / (fiberIOR + nm);
		float ratio = rWet / max(rDry, 1e-4);
		return clamp(ratio * ratio, 0.02, 1.0);
	}

	// Real-time wet fabric translucency and hydrophilic yarn swelling.
	// Uses the exact pure-scattering Kubelka-Munk rational limit with albedo-luminance damping so
	// white/light fabrics turn dramatically sheerer when soaked while dark dyed fabrics mostly stay
	// opaque and rely on WetnessEffects for TIR darkening and water-film specular.
	void ApplyWetFabricOptics(inout float alpha, inout float kappa, float wetness, float fiberIOR, float swelling, float3 dryAlbedo)
	{
		float w = saturate(wetness);
		float y = saturate(dot(dryAlbedo, float3(0.2126, 0.7152, 0.0722)));
		float sRaw = GetWetScatteringRatio(fiberIOR, w);
		float sEff = lerp(1.0, sRaw, lerp(0.25, 1.0, y));

		// Pure-scattering K-M limit: alpha_wet = alpha0 * sEff / ((1 - alpha0) + alpha0 * sEff)
		alpha = (alpha * sEff) * rcp((1.0 - alpha) + alpha * sEff);

		// Optional hydrophilic radial fiber swelling gently thickens yarn cross-section and closes tiny pores
		float swellW = swelling * w;
		alpha = saturate(alpha + (1.0 - alpha) * (0.14 * swellW * (1.0 - alpha)));
		kappa *= 1.0 + 0.35 * swellW;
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

	// Clamp and exponent-shape stretch ratios (lambda_u, lambda_v) by StretchStrength.
	// Lower bound 0.85 avoids dark blotches on pinched LBS creases (real cloth buckles out-of-plane
	// under compression rather than packing threads arbitrarily denser in-plane).
	float2 ShapeStretch(float2 rawLambda, float strength)
	{
		float2 clamped = clamp(rawLambda, 0.85, 3.0);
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
