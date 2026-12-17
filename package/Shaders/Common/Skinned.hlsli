#ifndef __SKINNED_DEPENDENCY_HLSL__
#define __SKINNED_DEPENDENCY_HLSL__

cbuffer PreviousBonesBuffer : register(b9)
{
	float4 PreviousBones[240] : packoffset(c0);
}

cbuffer BonesBuffer : register(b10)
{
	float4 Bones[240] : packoffset(c0);
}

#if defined(VSHADER)
namespace Skinned
{
	float3x4 LoadBoneMatrix(float4 bonePositions[240], int baseIndex, float3 pivot)
	{
		float3x4 m = float3x4(
			bonePositions[baseIndex],
			bonePositions[baseIndex + 1],
			bonePositions[baseIndex + 2]);
		m[0].w -= pivot.x;
		m[1].w -= pivot.y;
		m[2].w -= pivot.z;
		return m;
	}

#	if !defined(SOFT_BODY)
	// Branchless Shepperd matrix-to-quaternion selecting the largest-magnitude component for 180-deg stability.
	float4 MatrixToQuaternion(float3x3 R)
	{
		float4 fourSq = float4(
			1.0f + R[0].x - R[1].y - R[2].z,
			1.0f - R[0].x + R[1].y - R[2].z,
			1.0f - R[0].x - R[1].y + R[2].z,
			1.0f + R[0].x + R[1].y + R[2].z);

		float4 q0 = float4(fourSq.x, R[0].y + R[1].x, R[0].z + R[2].x, R[2].y - R[1].z);
		float4 q1 = float4(R[0].y + R[1].x, fourSq.y, R[1].z + R[2].y, R[0].z - R[2].x);
		float4 q2 = float4(R[0].z + R[2].x, R[1].z + R[2].y, fourSq.z, R[1].x - R[0].y);
		float4 q3 = float4(R[2].y - R[1].z, R[0].z - R[2].x, R[1].x - R[0].y, fourSq.w);

		float4 q = (fourSq.x > fourSq.y) ? q0 : q1;
		float best = max(fourSq.x, fourSq.y);
		q = (fourSq.z > best) ? q2 : q;
		best = max(best, fourSq.z);
		q = (fourSq.w >= best) ? q3 : q;

		return q * rsqrt(max(dot(q, q), 1e-12f));
	}

	float3x3 QuaternionToMatrix(float4 q)
	{
		float3 q2 = q.xyz + q.xyz;
		float3 w = q.w * q2;
		float3 x = q.x * q2;
		float2 y = q.y * q2.yz;
		float z = q.z * q2.z;
		return float3x3(
			float3(1.0f - (y.x + z), x.y - w.z, x.z + w.y),
			float3(x.y + w.z, 1.0f - (x.x + z), y.y - w.x),
			float3(x.z - w.y, y.y + w.x, 1.0f - (x.x + y.x)));
	}

	bool DecomposeBoneRS(float3x3 M, out float4 qOut, out float3 sOut, out bool nonUnitScale)
	{
		float3 c0 = float3(M[0].x, M[1].x, M[2].x);
		float3 c1 = float3(M[0].y, M[1].y, M[2].y);
		float3 c2 = float3(M[0].z, M[1].z, M[2].z);

		float3 sSq = float3(dot(c0, c0), dot(c1, c1), dot(c2, c2));
		float minSq = min(sSq.x, min(sSq.y, sSq.z));
		float3 invS = rsqrt(max(sSq, 1e-12.xxx));
		sOut = sSq * invS;

		float3 r0 = c0 * invS.x;
		float3 r1 = c1 * invS.y;
		float3 r2 = c2 * invS.z;

		float detR = dot(r0, cross(r1, r2));
		float shear = abs(dot(r0, r1)) + abs(dot(r0, r2)) + abs(dot(r1, r2));

		if (shear > 1e-4f) {
			r0 = normalize(r0 - 0.5f * dot(r0, r1) * r1);
			r1 = normalize(r1 - dot(r0, r1) * r0);
			r2 = cross(r0, r1);
		}

		float3x3 R = float3x3(
			float3(r0.x, r1.x, r2.x),
			float3(r0.y, r1.y, r2.y),
			float3(r0.z, r1.z, r2.z));

		qOut = MatrixToQuaternion(R);
		nonUnitScale = dot(abs(sOut - 1.0.xxx), 1.0.xxx) > 1e-3f;
		return (minSq > 1e-8f) && (detR > 0.75f) && (shear <= 0.05f);
	}

	float4 MakeDualPart(float3 t, float4 q)
	{
		return 0.5f * float4(
						  t.x * q.w + t.y * q.z - t.z * q.y,
						  -t.x * q.z + t.y * q.w + t.z * q.x,
						  t.x * q.y - t.y * q.x + t.z * q.w,
						  -t.x * q.x - t.y * q.y - t.z * q.z);
	}

	float3 ExtractDualTranslation(float4 qr, float4 qd)
	{
		return 2.0f * float3(
						  -qd.w * qr.x + qd.x * qr.w - qd.y * qr.z + qd.z * qr.y,
						  -qd.w * qr.y + qd.x * qr.z + qd.y * qr.w - qd.z * qr.x,
						  -qd.w * qr.z - qd.x * qr.y + qd.y * qr.x + qd.z * qr.w);
	}

	float3 SolveSPD3x3(float3 r0, float3 r1, float3 r2, float3 b)
	{
		float3 c0 = cross(r1, r2);
		float det = dot(r0, c0);
		float invDet = (abs(det) > 1e-12f) ? rcp(det) : 0.0f;
		return (b.x * c0 + b.y * cross(r2, r0) + b.z * cross(r0, r1)) * invDet;
	}

	void ApplyJacobiStep(inout float4 A[4], inout float4 V[4], int p, int q)
	{
		float apq = A[p][q];
		if (abs(apq) > 1e-7f) {
			float app = A[p][p];
			float aqq = A[q][q];
			float tau = (aqq - app) * rcp(2.0f * apq);
			float absTau = abs(tau);
			float t = rcp(absTau + sqrt(1.0f + tau * tau));
			t = (tau >= 0.0f) ? t : -t;
			float c = rsqrt(1.0f + t * t);
			float s = t * c;

			float4 rp = A[p];
			float4 rq = A[q];
			A[p] = c * rp - s * rq;
			A[q] = s * rp + c * rq;

			[unroll] for (int r = 0; r < 4; ++r)
			{
				float arp = A[r][p];
				float arq = A[r][q];
				A[r][p] = c * arp - s * arq;
				A[r][q] = s * arp + c * arq;

				float vrp = V[r][p];
				float vrq = V[r][q];
				V[r][p] = c * vrp - s * vrq;
				V[r][q] = s * vrp + c * vrq;
			}
		}
	}

	// Sign-invariant, slot-order-invariant Markley quaternion average via 3-sweep 4x4 cyclic Jacobi.
	// Returns principal unit eigenvector qPrincipal, top eigenvalue lam1, and spectral-gap DQS blend weight alpha.
	void SolveMarkleyQuaternion(float4 qList[4], float wArr[4], out float4 qPrincipal, out float lam1, out float alpha)
	{
		float4 A[4] = { 0.0.xxxx, 0.0.xxxx, 0.0.xxxx, 0.0.xxxx };
		[unroll] for (int i = 0; i < 4; ++i)
		{
			float wi = wArr[i];
			if (wi > 1e-5f) {
				float4 qi = qList[i];
				A[0] += (wi * qi.x) * qi;
				A[1] += (wi * qi.y) * qi;
				A[2] += (wi * qi.z) * qi;
				A[3] += (wi * qi.w) * qi;
			}
		}

		float4 V[4] = {
			float4(1.0f, 0.0f, 0.0f, 0.0f),
			float4(0.0f, 1.0f, 0.0f, 0.0f),
			float4(0.0f, 0.0f, 1.0f, 0.0f),
			float4(0.0f, 0.0f, 0.0f, 1.0f)
		};

		[loop] for (int sweep = 0; sweep < 3; ++sweep)
		{
			ApplyJacobiStep(A, V, 0, 1);
			ApplyJacobiStep(A, V, 2, 3);
			ApplyJacobiStep(A, V, 0, 2);
			ApplyJacobiStep(A, V, 1, 3);
			ApplyJacobiStep(A, V, 0, 3);
			ApplyJacobiStep(A, V, 1, 2);
		}

		float d[4] = { A[0].x, A[1].y, A[2].z, A[3].w };
		int bestIdx = 0;
		lam1 = d[0];
		[unroll] for (int c = 1; c < 4; ++c)
		{
			if (d[c] > lam1) {
				lam1 = d[c];
				bestIdx = c;
			}
		}

		float lam2 = -1.0f;
		[unroll] for (int k = 0; k < 4; ++k)
		{
			if (k != bestIdx) {
				lam2 = max(lam2, d[k]);
			}
		}

		float4 vBest = float4(V[0][bestIdx], V[1][bestIdx], V[2][bestIdx], V[3][bestIdx]);
		qPrincipal = vBest * rsqrt(max(dot(vBest, vBest), 1e-12f));
		alpha = smoothstep(0.04f, 0.22f, lam1 - max(lam2, 0.0f));
	}
#	endif  // !SOFT_BODY

	// Scale-aware, order-independent Markley Dual Quaternion Skinning (DQS).
	// Automatically yields exact LBS baseline on SOFT_BODY draws so CPU soft-body/cloth offsets are never double-applied.
	float3x4 GetBoneTransformMatrix(float4 bonePositions[240], int4 boneIndices, float3 pivot, float4 boneWeights)
	{
		float3x4 b0 = LoadBoneMatrix(bonePositions, boneIndices.x, pivot);
		float3x4 b1 = LoadBoneMatrix(bonePositions, boneIndices.y, pivot);
		float3x4 b2 = LoadBoneMatrix(bonePositions, boneIndices.z, pivot);
		float3x4 b3 = LoadBoneMatrix(bonePositions, boneIndices.w, pivot);

		float3x4 result = b0 * boneWeights.x + b1 * boneWeights.y + b2 * boneWeights.z + b3 * boneWeights.w;

#	if !defined(SOFT_BODY)
		float wSum = dot(boneWeights, 1.0.xxxx);
		float maxW = max(max(boneWeights.x, boneWeights.y), max(boneWeights.z, boneWeights.w));

		[branch] if (wSum > 1e-5f && maxW < 0.9995f * wSum)
		{
			float invWSum = rcp(wSum);
			float4 wn = boneWeights * invWSum;
			float3x4 bm[4] = { b0, b1, b2, b3 };
			float wArr[4] = { wn.x, wn.y, wn.z, wn.w };

			float4 qList[4] = {
				float4(0.0f, 0.0f, 0.0f, 1.0f),
				float4(0.0f, 0.0f, 0.0f, 1.0f),
				float4(0.0f, 0.0f, 0.0f, 1.0f),
				float4(0.0f, 0.0f, 0.0f, 1.0f)
			};
			float3 sAcc = 0.0.xxx;
			bool validDQS = true;
			bool anyScale = false;

			[loop] for (int i = 0; i < 4; ++i)
			{
				if (wArr[i] > 1e-5f) {
					float4 qi;
					float3 si;
					bool hasSc;
					bool ok = DecomposeBoneRS(float3x3(bm[i][0].xyz, bm[i][1].xyz, bm[i][2].xyz), qi, si, hasSc);
					validDQS = validDQS && ok;
					qList[i] = qi;
					sAcc += wArr[i] * si;
					anyScale = anyScale || hasSc;
				}
			}

			[branch] if (validDQS)
			{
				float4 qr;
				float lam1;
				float alpha;
				SolveMarkleyQuaternion(qList, wArr, qr, lam1, alpha);

				[branch] if (alpha > 1e-5f && lam1 > 1e-5f)
				{
					float3 c = 0.0.xxx;
					[branch] if (anyScale)
					{
						// Fit residuals relative to the weighted mean transform (order-independent, preserves exact common pivot)
						float3x4 meanM = result * invWSum;
						float3x3 mBar = float3x3(meanM[0].xyz, meanM[1].xyz, meanM[2].xyz);
						float3 tBar = float3(meanM[0].w, meanM[1].w, meanM[2].w);

						float3 ata0 = float3(1e-3f, 0.0f, 0.0f);
						float3 ata1 = float3(0.0f, 1e-3f, 0.0f);
						float3 ata2 = float3(0.0f, 0.0f, 1e-3f);
						float3 atb = 0.0.xxx;

						[loop] for (int k = 0; k < 4; ++k)
						{
							float wk = wArr[k];
							if (wk > 1e-5f) {
								float3x3 A = float3x3(bm[k][0].xyz, bm[k][1].xyz, bm[k][2].xyz) - mBar;
								float3 rhs = tBar - float3(bm[k][0].w, bm[k][1].w, bm[k][2].w);
								float3x3 AT = transpose(A);
								float3x3 prod = mul(AT, A);
								ata0 += wk * prod[0];
								ata1 += wk * prod[1];
								ata2 += wk * prod[2];
								atb += wk * mul(AT, rhs);
							}
						}
						c = clamp(SolveSPD3x3(ata0, ata1, ata2, atb), -500.0.xxx, 500.0.xxx);
					}

					float4 qdAcc = 0.0.xxxx;
					[unroll] for (int m = 0; m < 4; ++m)
					{
						float wm = wArr[m];
						if (wm > 1e-5f) {
							float3 tm = float3(bm[m][0].w, bm[m][1].w, bm[m][2].w);
							if (anyScale) {
								tm += mul(float3x3(bm[m][0].xyz, bm[m][1].xyz, bm[m][2].xyz), c);
							}
							qdAcc += (wm * dot(qList[m], qr)) * MakeDualPart(tm, qList[m]);
						}
					}

					float4 qd = qdAcc * rcp(lam1);
					float3x3 rOut = QuaternionToMatrix(qr);
					float3x3 mOut = float3x3(
						rOut[0] * sAcc,
						rOut[1] * sAcc,
						rOut[2] * sAcc);
					float3 tOut = ExtractDualTranslation(qr, qd);
					if (anyScale) {
						tOut -= mul(mOut, c);
					}

					float3x4 dqs = wSum * float3x4(
											  float4(mOut[0], tOut.x),
											  float4(mOut[1], tOut.y),
											  float4(mOut[2], tOut.z));
					result = lerp(result, dqs, alpha);
				}
			}
		}
#	endif  // !SOFT_BODY

		return result;
	}

	float3x3 GetBoneRSMatrix(float4 bonePositions[240], int4 boneIndices, float4 boneWeights)
	{
		float3x3 m0 = float3x3(bonePositions[boneIndices.x].xyz, bonePositions[boneIndices.x + 1].xyz, bonePositions[boneIndices.x + 2].xyz);
		float3x3 m1 = float3x3(bonePositions[boneIndices.y].xyz, bonePositions[boneIndices.y + 1].xyz, bonePositions[boneIndices.y + 2].xyz);
		float3x3 m2 = float3x3(bonePositions[boneIndices.z].xyz, bonePositions[boneIndices.z + 1].xyz, bonePositions[boneIndices.z + 2].xyz);
		float3x3 m3 = float3x3(bonePositions[boneIndices.w].xyz, bonePositions[boneIndices.w + 1].xyz, bonePositions[boneIndices.w + 2].xyz);

		float3x3 result = m0 * boneWeights.x + m1 * boneWeights.y + m2 * boneWeights.z + m3 * boneWeights.w;

#	if !defined(SOFT_BODY)
		float wSum = dot(boneWeights, 1.0.xxxx);
		float maxW = max(max(boneWeights.x, boneWeights.y), max(boneWeights.z, boneWeights.w));

		[branch] if (wSum > 1e-5f && maxW < 0.9995f * wSum)
		{
			float4 wn = boneWeights * rcp(wSum);
			float3x3 mm[4] = { m0, m1, m2, m3 };
			float wArr[4] = { wn.x, wn.y, wn.z, wn.w };

			float4 qList[4] = {
				float4(0.0f, 0.0f, 0.0f, 1.0f),
				float4(0.0f, 0.0f, 0.0f, 1.0f),
				float4(0.0f, 0.0f, 0.0f, 1.0f),
				float4(0.0f, 0.0f, 0.0f, 1.0f)
			};
			float3 sAcc = 0.0.xxx;
			bool validDQS = true;

			[loop] for (int i = 0; i < 4; ++i)
			{
				if (wArr[i] > 1e-5f) {
					float4 qi;
					float3 si;
					bool hasSc;
					bool ok = DecomposeBoneRS(mm[i], qi, si, hasSc);
					validDQS = validDQS && ok;
					qList[i] = qi;
					sAcc += wArr[i] * si;
				}
			}

			[branch] if (validDQS)
			{
				float4 qr;
				float lam1;
				float alpha;
				SolveMarkleyQuaternion(qList, wArr, qr, lam1, alpha);

				if (alpha > 1e-5f && lam1 > 1e-5f) {
					float3x3 rOut = QuaternionToMatrix(qr);
					float3x3 dqsRS = wSum * float3x3(
												rOut[0] * sAcc,
												rOut[1] * sAcc,
												rOut[2] * sAcc);
					result = lerp(result, dqsRS, alpha);
				}
			}
		}
#	endif  // !SOFT_BODY

		return result;
	}
}
#endif  // VSHADER

#endif  // __SKINNED_DEPENDENCY_HLSL__
