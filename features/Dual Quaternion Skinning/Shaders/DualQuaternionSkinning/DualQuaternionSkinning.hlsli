#ifndef __DUAL_QUATERNION_SKINNING_DEPENDENCY_HLSL__
#define __DUAL_QUATERNION_SKINNING_DEPENDENCY_HLSL__

namespace Skinned
{
	float3 SafeNormalize(float3 v, float3 fallback)
	{
		float lenSq = dot(v, v);
		return (lenSq > 1e-20f) ? (v * rsqrt(lenSq)) : fallback;
	}

	float3 BuildOrthoTangent(float3 n)
	{
		float3 axis = (abs(n.z) < 0.999f) ? float3(0.0f, 0.0f, 1.0f) : float3(1.0f, 0.0f, 0.0f);
		return SafeNormalize(cross(axis, n), float3(1.0f, 0.0f, 0.0f));
	}

	// Transform model-space TBN rows (T, B, N) by arbitrary linear block M (may be non-uniformly scaled or rank-deficient).
	// Returns worldTbnTr whose columns are guaranteed finite orthonormal (T', B', N') preserving tangent & mirror handedness.
	float3x3 TransformTBN(float3x3 M, float3x3 tbn)
	{
		float3 T = tbn[0];
		float3 B = tbn[1];
		float3 N = tbn[2];

		float3 m0 = M[0];
		float3 m1 = M[1];
		float3 m2 = M[2];

		float3 cof0 = cross(m1, m2);
		float3 cof1 = cross(m2, m0);
		float3 cof2 = cross(m0, m1);

		float detM = dot(m0, cof0);
		float detSign = (detM < 0.0f) ? -1.0f : 1.0f;
		float hModel = (dot(cross(N, T), B) < 0.0f) ? -1.0f : 1.0f;
		float h = hModel * detSign;

		float mScaleSq = dot(m0, m0) + dot(m1, m1) + dot(m2, m2);
		float cofThresh = max(1e-12f * mScaleSq * mScaleSq, 1e-20f);
		float fwdThresh = max(1e-12f * mScaleSq, 1e-20f);

		float3 nCof = detSign * float3(dot(cof0, N), dot(cof1, N), dot(cof2, N));
		float nCofSq = dot(nCof, nCof);
		float3 nOut;
		if (nCofSq > cofThresh) {
			nOut = nCof * rsqrt(nCofSq);
		} else {
			float3 nFwd = mul(M, N);
			float nFwdSq = dot(nFwd, nFwd);
			if (nFwdSq > fwdThresh) {
				nOut = nFwd * rsqrt(nFwdSq);
			} else {
				nOut = SafeNormalize(N, float3(0.0f, 0.0f, 1.0f));
			}
		}

		float3 tRaw = mul(M, T);
		float3 tProj = tRaw - nOut * dot(nOut, tRaw);
		float tProjSq = dot(tProj, tProj);
		float3 tOut;
		if (tProjSq > fwdThresh) {
			tOut = tProj * rsqrt(tProjSq);
		} else {
			float3 bRaw = mul(M, B);
			float3 tFromB = h * cross(bRaw, nOut);
			float tFromBSq = dot(tFromB, tFromB);
			if (tFromBSq > fwdThresh) {
				tOut = tFromB * rsqrt(tFromBSq);
			} else {
				float3 tModelProj = T - nOut * dot(nOut, T);
				float tModelSq = dot(tModelProj, tModelProj);
				if (tModelSq > 1e-12f) {
					tOut = tModelProj * rsqrt(tModelSq);
				} else {
					tOut = BuildOrthoTangent(nOut);
				}
			}
		}

		float3 bOut = h * cross(nOut, tOut);
		return float3x3(
			float3(tOut.x, bOut.x, nOut.x),
			float3(tOut.y, bOut.y, nOut.y),
			float3(tOut.z, bOut.z, nOut.z));
	}

	// Singular-safe normal transform matrix proportional to M^{-T} when invertible, or finite orthonormal fallback when rank-deficient.
	float3x3 GetNormalMatrix(float3x3 M)
	{
		float3 m0 = M[0];
		float3 m1 = M[1];
		float3 m2 = M[2];

		float3 cof0 = cross(m1, m2);
		float3 cof1 = cross(m2, m0);
		float3 cof2 = cross(m0, m1);

		float detM = dot(m0, cof0);
		float detSign = (detM < 0.0f) ? -1.0f : 1.0f;
		float mScaleSq = dot(m0, m0) + dot(m1, m1) + dot(m2, m2);
		float cofNormSq = dot(cof0, cof0) + dot(cof1, cof1) + dot(cof2, cof2);
		float cofThresh = max(1e-12f * mScaleSq * mScaleSq, 1e-20f);

		float3x3 normalMat;
		if (cofNormSq > cofThresh) {
			float s = detSign * 1.73205081f * rsqrt(cofNormSq);
			normalMat = float3x3(cof0 * s, cof1 * s, cof2 * s);
		} else {
			float3x3 identTbn = float3x3(
				float3(1.0f, 0.0f, 0.0f),
				float3(0.0f, 1.0f, 0.0f),
				float3(0.0f, 0.0f, 1.0f));
			normalMat = TransformTBN(M, identTbn);
		}
		return normalMat;
	}

	float3 TransformNormal(float3x3 M, float3 nModel)
	{
		float3 m0 = M[0];
		float3 m1 = M[1];
		float3 m2 = M[2];

		float3 cof0 = cross(m1, m2);
		float3 cof1 = cross(m2, m0);
		float3 cof2 = cross(m0, m1);

		float detM = dot(m0, cof0);
		float detSign = (detM < 0.0f) ? -1.0f : 1.0f;
		float mScaleSq = dot(m0, m0) + dot(m1, m1) + dot(m2, m2);
		float cofThresh = max(1e-12f * mScaleSq * mScaleSq, 1e-20f);
		float fwdThresh = max(1e-12f * mScaleSq, 1e-20f);

		float3 nCof = detSign * float3(dot(cof0, nModel), dot(cof1, nModel), dot(cof2, nModel));
		float nCofSq = dot(nCof, nCof);
		float3 nOut;
		if (nCofSq > cofThresh) {
			nOut = nCof * rsqrt(nCofSq);
		} else {
			float3 nFwd = mul(M, nModel);
			float nFwdSq = dot(nFwd, nFwd);
			if (nFwdSq > fwdThresh) {
				nOut = nFwd * rsqrt(nFwdSq);
			} else {
				nOut = SafeNormalize(nModel, float3(0.0f, 0.0f, 1.0f));
			}
		}
		return nOut;
	}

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

	// Continuous per-bone rotation + local stretch-shear decomposition with C1 validity confidence.
	// Degenerate/collinear columns are guarded before orthonormalization so intermediate NaNs cannot occur.
	float DecomposeBoneRS(float3x3 M, out float4 qOut, out float3x3 sMatOut, out float nonRigidDev)
	{
		float3 c0 = float3(M[0].x, M[1].x, M[2].x);
		float3 c1 = float3(M[0].y, M[1].y, M[2].y);
		float3 c2 = float3(M[0].z, M[1].z, M[2].z);

		float3 sSq = float3(dot(c0, c0), dot(c1, c1), dot(c2, c2));
		float minSq = min(sSq.x, min(sSq.y, sSq.z));
		float minScale = sqrt(max(minSq, 0.0f));
		float3 invS = rsqrt(max(sSq, 1e-20.xxx));

		float3 r0 = c0 * invS.x;
		float3 r1 = c1 * invS.y;
		float3 r2 = c2 * invS.z;

		float detR = dot(r0, cross(r1, r2));
		float d01 = dot(r0, r1);
		float shear = abs(d01) + abs(dot(r0, r2)) + abs(dot(r1, r2));

		float scaleConf = smoothstep(2e-5f, 4e-4f, minScale);
		float detConf = smoothstep(0.55f, 0.85f, detR);
		float shearConf = 1.0f - smoothstep(0.015f, 0.085f, shear);
		float conf = scaleConf * detConf * shearConf;

		if (minSq > 1e-12f && abs(d01) < 0.95f) {
			float3 u0 = r0 - 0.5f * d01 * r1;
			r0 = u0 * rsqrt(max(dot(u0, u0), 1e-20f));
			float3 u1 = r1 - dot(r0, r1) * r0;
			r1 = u1 * rsqrt(max(dot(u1, u1), 1e-20f));
			r2 = cross(r0, r1);
		} else {
			r0 = float3(1.0f, 0.0f, 0.0f);
			r1 = float3(0.0f, 1.0f, 0.0f);
			r2 = float3(0.0f, 0.0f, 1.0f);
		}

		float3x3 R = float3x3(
			float3(r0.x, r1.x, r2.x),
			float3(r0.y, r1.y, r2.y),
			float3(r0.z, r1.z, r2.z));

		qOut = MatrixToQuaternion(R);
		float3x3 Rq = QuaternionToMatrix(qOut);
		sMatOut = mul(transpose(Rq), M);

		float3 e0 = sMatOut[0] - float3(1.0f, 0.0f, 0.0f);
		float3 e1 = sMatOut[1] - float3(0.0f, 1.0f, 0.0f);
		float3 e2 = sMatOut[2] - float3(0.0f, 0.0f, 1.0f);
		nonRigidDev = sqrt(dot(e0, e0) + dot(e1, e1) + dot(e2, e2));
		return conf;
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

	void ApplyJacobiStep3x3(inout float3 G[3], inout float3 U[3], int p, int q)
	{
		float gpq = G[p][q];
		if (abs(gpq) > 1e-12f) {
			float gpp = G[p][p];
			float gqq = G[q][q];
			float tau = (gqq - gpp) * rcp(2.0f * gpq);
			float absTau = abs(tau);
			float t = rcp(absTau + sqrt(1.0f + tau * tau));
			t = (tau >= 0.0f) ? t : -t;
			float c = rsqrt(1.0f + t * t);
			float s = t * c;

			float3 rp = G[p];
			float3 rq = G[q];
			G[p] = c * rp - s * rq;
			G[q] = s * rp + c * rq;

			[unroll] for (int r = 0; r < 3; ++r)
			{
				float grp = G[r][p];
				float grq = G[r][q];
				G[r][p] = c * grp - s * grq;
				G[r][q] = s * grp + c * grq;

				float urp = U[r][p];
				float urq = U[r][q];
				U[r][p] = c * urp - s * urq;
				U[r][q] = s * urp + c * urq;
			}
		}
	}

	// Minimum-norm Moore-Penrose pseudoinverse via 4-sweep 3x3 symmetric Jacobi eigendecomposition.
	// Zero Tikhonov bias on identifiable axes; smoothly filters rank-deficient / nullspace directions to 0.
	float3 SolveSymmetricPseudoinverse3x3(float3 g0, float3 g1, float3 g2, float3 rhs)
	{
		float3 G[3] = { g0, g1, g2 };
		float3 U[3] = {
			float3(1.0f, 0.0f, 0.0f),
			float3(0.0f, 1.0f, 0.0f),
			float3(0.0f, 0.0f, 1.0f)
		};

		[loop] for (int sweep = 0; sweep < 4; ++sweep)
		{
			ApplyJacobiStep3x3(G, U, 0, 1);
			ApplyJacobiStep3x3(G, U, 0, 2);
			ApplyJacobiStep3x3(G, U, 1, 2);
		}

		float3 mu = float3(G[0].x, G[1].y, G[2].z);
		float muMax = max(mu.x, max(mu.y, mu.z));
		float thresh = max(1e-6f * muMax, 1e-8f);

		float3 cOut = 0.0.xxx;
		[unroll] for (int d = 0; d < 3; ++d)
		{
			float md = mu[d];
			float filt = smoothstep(0.25f * thresh, thresh, md);
			float wInv = filt * rcp(max(md, 0.25f * thresh));
			float3 ud = float3(U[0][d], U[1][d], U[2][d]);
			cOut += (wInv * dot(ud, rhs)) * ud;
		}
		return cOut;
	}

	void ApplyJacobiStep(inout float4 A[4], inout float4 V[4], int p, int q)
	{
		float apq = A[p][q];
		if (abs(apq) > 1e-9f) {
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

	// Sign-invariant, slot-order-invariant Markley quaternion average via 4-sweep 4x4 cyclic Jacobi.
	void SolveMarkleyQuaternion(float4 qList[4], float uArr[4], out float4 qPrincipal, out float lam1, out float gapConfidence)
	{
		float4 A[4] = { 0.0.xxxx, 0.0.xxxx, 0.0.xxxx, 0.0.xxxx };
		[unroll] for (int i = 0; i < 4; ++i)
		{
			float ui = uArr[i];
			if (ui > 0.0f) {
				float4 qi = qList[i];
				A[0] += (ui * qi.x) * qi;
				A[1] += (ui * qi.y) * qi;
				A[2] += (ui * qi.z) * qi;
				A[3] += (ui * qi.w) * qi;
			}
		}

		float4 V[4] = {
			float4(1.0f, 0.0f, 0.0f, 0.0f),
			float4(0.0f, 1.0f, 0.0f, 0.0f),
			float4(0.0f, 0.0f, 1.0f, 0.0f),
			float4(0.0f, 0.0f, 0.0f, 1.0f)
		};

		[loop] for (int sweep = 0; sweep < 4; ++sweep)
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
		gapConfidence = smoothstep(0.04f, 0.22f, lam1 - max(lam2, 0.0f));
	}

	float3x4 EvaluateSkinning(float4 bonePositions[240], int4 boneIndices, float3 pivot, float4 boneWeights, bool computeTranslation)
	{
		float3x4 b0 = (float3x4)0;
		float3x4 b1 = (float3x4)0;
		float3x4 b2 = (float3x4)0;
		float3x4 b3 = (float3x4)0;

		if (boneWeights.x > 0.0f) {
			b0 = LoadBoneMatrix(bonePositions, boneIndices.x, pivot);
		}
		if (boneWeights.y > 0.0f) {
			b1 = LoadBoneMatrix(bonePositions, boneIndices.y, pivot);
		}
		if (boneWeights.z > 0.0f) {
			b2 = LoadBoneMatrix(bonePositions, boneIndices.z, pivot);
		}
		if (boneWeights.w > 0.0f) {
			b3 = LoadBoneMatrix(bonePositions, boneIndices.w, pivot);
		}

		float3x4 result = b0 * boneWeights.x + b1 * boneWeights.y + b2 * boneWeights.z + b3 * boneWeights.w;

		float wSum = dot(boneWeights, 1.0.xxxx);
		float maxW = max(max(boneWeights.x, boneWeights.y), max(boneWeights.z, boneWeights.w));

		[branch] if (wSum > 1e-7f && maxW < 0.9997f * wSum)
		{
			float invWSum = rcp(wSum);
			float4 wn = boneWeights * invWSum;
			float nonDom = saturate(1.0f - maxW * invWSum);
			float weightConfidence = smoothstep(0.0003f, 0.0007f, nonDom);

			float3x4 bm[4] = { b0, b1, b2, b3 };
			float wArr[4] = { wn.x, wn.y, wn.z, wn.w };

			float4 qList[4] = {
				float4(0.0f, 0.0f, 0.0f, 1.0f),
				float4(0.0f, 0.0f, 0.0f, 1.0f),
				float4(0.0f, 0.0f, 0.0f, 1.0f),
				float4(0.0f, 0.0f, 0.0f, 1.0f)
			};
			float3x3 sValidAcc = (float3x3)0;
			float wValid[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
			float devValidAcc = 0.0f;
			float validSum = 0.0f;

			[loop] for (int i = 0; i < 4; ++i)
			{
				float wi = wArr[i];
				if (wi > 0.0f) {
					float4 qi;
					float3x3 siMat;
					float devi;
					float conf = DecomposeBoneRS(float3x3(bm[i][0].xyz, bm[i][1].xyz, bm[i][2].xyz), qi, siMat, devi);
					qList[i] = qi;
					float wv = wi * conf;
					wValid[i] = wv;
					validSum += wv;
					sValidAcc += wv * siMat;
					devValidAcc += wv * devi;
				}
			}

			float badMass = saturate(1.0f - validSum);
			float matrixConfidence = 1.0f - smoothstep(0.0f, 0.18f, badMass);

			[branch] if (matrixConfidence > 1e-6f && validSum > 0.5f)
			{
				float invValidSum = rcp(validSum);
				float uArr[4] = {
					wValid[0] * invValidSum,
					wValid[1] * invValidSum,
					wValid[2] * invValidSum,
					wValid[3] * invValidSum
				};

				float3x3 sAcc = sValidAcc * invValidSum;
				float scaleDev = devValidAcc * invValidSum;
				int anchorIdx = 0;
				float bestU = uArr[0];
				[unroll] for (int s = 1; s < 4; ++s)
				{
					if (uArr[s] > bestU) {
						bestU = uArr[s];
						anchorIdx = s;
					}
				}

				float4 qr;
				float lam1;
				float gapConfidence;
				SolveMarkleyQuaternion(qList, uArr, qr, lam1, gapConfidence);

				float baseAlpha = gapConfidence * weightConfidence * matrixConfidence;
				[branch] if (baseAlpha > 1e-6f && lam1 > 1e-5f)
				{
					float3 cEff = 0.0.xxx;
					float pivotConfidence = 1.0f;

					[branch] if (scaleDev > 1e-6f)
					{
						float scaleWeight = smoothstep(1e-6f, 1e-4f, scaleDev);
						float3 tAnchor = float3(bm[anchorIdx][0].w, bm[anchorIdx][1].w, bm[anchorIdx][2].w);

						float3x3 mBar = (float3x3)0;
						float3 dtBar = 0.0.xxx;
						[unroll] for (int p = 0; p < 4; ++p)
						{
							float up = uArr[p];
							if (up > 0.0f) {
								mBar += up * float3x3(bm[p][0].xyz, bm[p][1].xyz, bm[p][2].xyz);
								float3 dtp = float3(bm[p][0].w, bm[p][1].w, bm[p][2].w) - tAnchor;
								dtBar += up * dtp;
							}
						}

						float3 ata0 = 0.0.xxx;
						float3 ata1 = 0.0.xxx;
						float3 ata2 = 0.0.xxx;
						float3 atb = 0.0.xxx;

						[loop] for (int k = 0; k < 4; ++k)
						{
							float uk = uArr[k];
							if (uk > 0.0f) {
								float3x3 Ak = float3x3(bm[k][0].xyz, bm[k][1].xyz, bm[k][2].xyz) - mBar;
								float3 dtk = float3(bm[k][0].w, bm[k][1].w, bm[k][2].w) - tAnchor;
								float3 rhsk = dtBar - dtk;
								float3x3 AkT = transpose(Ak);
								float3x3 prod = mul(AkT, Ak);
								ata0 += uk * prod[0];
								ata1 += uk * prod[1];
								ata2 += uk * prod[2];
								atb += uk * mul(AkT, rhsk);
							}
						}

						float3 cRaw = SolveSymmetricPseudoinverse3x3(ata0, ata1, ata2, atb);
						float cLen = sqrt(dot(cRaw, cRaw));
						float radiusConf = 1.0f - smoothstep(450.0f, 500.0f, cLen);
						float clampScale = (cLen > 500.0f) ? (500.0f * rcp(cLen)) : 1.0f;
						float3 cClamped = cRaw * clampScale;

						float rhoSq = 0.0f;
						[unroll] for (int q = 0; q < 4; ++q)
						{
							float uq = uArr[q];
							if (uq > 0.0f) {
								float3x3 Aq = float3x3(bm[q][0].xyz, bm[q][1].xyz, bm[q][2].xyz) - mBar;
								float3 dtq = float3(bm[q][0].w, bm[q][1].w, bm[q][2].w) - tAnchor;
								float3 errVec = mul(Aq, cClamped) + (dtq - dtBar);
								rhoSq += uq * dot(errVec, errVec);
							}
						}

						float rho = sqrt(max(rhoSq, 0.0f));
						float residConf = 1.0f - smoothstep(0.02f, 0.10f, scaleDev * rho);
						pivotConfidence = lerp(1.0f, radiusConf * residConf, scaleWeight);
						cEff = scaleWeight * cClamped;
					}

					float alpha = baseAlpha * pivotConfidence;
					if (alpha > 1e-6f) {
						float3x3 rOut = QuaternionToMatrix(qr);
						float3x3 mOut = mul(rOut, sAcc);
						float3 tOut = 0.0.xxx;

						if (computeTranslation) {
							float3 tmArr[4] = { 0.0.xxx, 0.0.xxx, 0.0.xxx, 0.0.xxx };
							float4 qdAcc = 0.0.xxxx;
							[unroll] for (int m = 0; m < 4; ++m)
							{
								float um = uArr[m];
								if (um > 0.0f) {
									float3 tm = float3(bm[m][0].w, bm[m][1].w, bm[m][2].w) +
									            mul(float3x3(bm[m][0].xyz, bm[m][1].xyz, bm[m][2].xyz), cEff);
									tmArr[m] = tm;
									qdAcc += (um * dot(qList[m], qr)) * MakeDualPart(tm, qList[m]);
								}
							}

							float4 qd = qdAcc * rcp(lam1);
							tOut = ExtractDualTranslation(qr, qd);

							float3 axial = 0.0.xxx;
							[unroll] for (int j = 0; j < 4; ++j)
							{
								float uj = uArr[j];
								if (uj > 0.0f) {
									float4 qj = qList[j];
									float3 v = qr.w * qj.xyz - qj.w * qr.xyz - cross(qj.xyz, qr.xyz);
									axial += uj * v * dot(v, tmArr[j] - tOut);
								}
							}
							tOut += axial - mul(mOut, cEff);
						}

						float3x4 dqsUnit = float3x4(
							float4(mOut[0], tOut.x),
							float4(mOut[1], tOut.y),
							float4(mOut[2], tOut.z));

						float3x4 lbsExcluded =
							bm[0] * ((wArr[0] - wValid[0]) * wSum) +
							bm[1] * ((wArr[1] - wValid[1]) * wSum) +
							bm[2] * ((wArr[2] - wValid[2]) * wSum) +
							bm[3] * ((wArr[3] - wValid[3]) * wSum);

						float3x4 dqsFull = (wSum * validSum) * dqsUnit + lbsExcluded;
						result = lerp(result, dqsFull, alpha);
					}
				}
			}
		}

		return result;
	}

	float3x4 GetBoneTransformMatrix(float4 bonePositions[240], int4 boneIndices, float3 pivot, float4 boneWeights)
	{
		return EvaluateSkinning(bonePositions, boneIndices, pivot, boneWeights, true);
	}

	float3x3 GetBoneRSMatrix(float4 bonePositions[240], int4 boneIndices, float4 boneWeights)
	{
		float3x4 m = EvaluateSkinning(bonePositions, boneIndices, 0.0.xxx, boneWeights, false);
		return float3x3(m[0].xyz, m[1].xyz, m[2].xyz);
	}
}

#endif  // __DUAL_QUATERNION_SKINNING_DEPENDENCY_HLSL__
