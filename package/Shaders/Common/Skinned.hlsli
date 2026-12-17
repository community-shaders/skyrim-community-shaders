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

	// Scale-aware, pivot-compensated Dual Quaternion Skinning (DQS) with single-bone fast-path and LBS fallback.
	float3x4 GetBoneTransformMatrix(float4 bonePositions[240], int4 boneIndices, float3 pivot, float4 boneWeights)
	{
		float3x4 b0 = LoadBoneMatrix(bonePositions, boneIndices.x, pivot);
		float3x4 b1 = LoadBoneMatrix(bonePositions, boneIndices.y, pivot);
		float3x4 b2 = LoadBoneMatrix(bonePositions, boneIndices.z, pivot);
		float3x4 b3 = LoadBoneMatrix(bonePositions, boneIndices.w, pivot);

		float3x4 result = b0 * boneWeights.x + b1 * boneWeights.y + b2 * boneWeights.z + b3 * boneWeights.w;

		float wSum = dot(boneWeights, 1.0.xxxx);
		float maxW = max(max(boneWeights.x, boneWeights.y), max(boneWeights.z, boneWeights.w));

		[branch] if (wSum > 1e-5f && maxW < 0.9995f * wSum)
		{
			float4 wn = boneWeights * rcp(wSum);
			float3x4 bm[4] = { b0, b1, b2, b3 };
			float wArr[4] = { wn.x, wn.y, wn.z, wn.w };

			int anchor = 0;
			float bestW = wArr[0];
			[unroll] for (int j = 1; j < 4; ++j)
			{
				if (wArr[j] > bestW) {
					bestW = wArr[j];
					anchor = j;
				}
			}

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
				float3 c = 0.0.xxx;
				[branch] if (anyScale)
				{
					float3x3 M0 = float3x3(bm[anchor][0].xyz, bm[anchor][1].xyz, bm[anchor][2].xyz);
					float3 t0 = float3(bm[anchor][0].w, bm[anchor][1].w, bm[anchor][2].w);
					float3 ata0 = float3(1e-3f, 0.0f, 0.0f);
					float3 ata1 = float3(0.0f, 1e-3f, 0.0f);
					float3 ata2 = float3(0.0f, 0.0f, 1e-3f);
					float3 atb = 0.0.xxx;

					[loop] for (int k = 0; k < 4; ++k)
					{
						if (k != anchor && wArr[k] > 1e-5f) {
							float wk = wArr[k];
							float3x3 A = M0 - float3x3(bm[k][0].xyz, bm[k][1].xyz, bm[k][2].xyz);
							float3 rhs = float3(bm[k][0].w, bm[k][1].w, bm[k][2].w) - t0;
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

				float4 qAnchor = qList[anchor];
				float4 qrAcc = 0.0.xxxx;
				float4 qdAcc = 0.0.xxxx;

				[unroll] for (int m = 0; m < 4; ++m)
				{
					float wm = wArr[m];
					if (wm > 1e-5f) {
						float4 q = (dot(qList[m], qAnchor) < 0.0f) ? -qList[m] : qList[m];
						float3 tm = float3(bm[m][0].w, bm[m][1].w, bm[m][2].w);
						if (anyScale) {
							tm += mul(float3x3(bm[m][0].xyz, bm[m][1].xyz, bm[m][2].xyz), c);
						}
						qrAcc += wm * q;
						qdAcc += wm * MakeDualPart(tm, q);
					}
				}

				float qrLenSq = dot(qrAcc, qrAcc);
				if (qrLenSq > 1e-8f) {
					float invQrLen = rsqrt(qrLenSq);
					float4 qr = qrAcc * invQrLen;
					float4 qd = qdAcc * invQrLen;

					float3x3 rOut = QuaternionToMatrix(qr);
					float3x3 mOut = float3x3(
						rOut[0] * sAcc,
						rOut[1] * sAcc,
						rOut[2] * sAcc);
					float3 tOut = ExtractDualTranslation(qr, qd);
					if (anyScale) {
						tOut -= mul(mOut, c);
					}

					result = wSum * float3x4(
										float4(mOut[0], tOut.x),
										float4(mOut[1], tOut.y),
										float4(mOut[2], tOut.z));
				}
			}
		}

		return result;
	}

	float3x3 GetBoneRSMatrix(float4 bonePositions[240], int4 boneIndices, float4 boneWeights)
	{
		float3x3 m0 = float3x3(bonePositions[boneIndices.x].xyz, bonePositions[boneIndices.x + 1].xyz, bonePositions[boneIndices.x + 2].xyz);
		float3x3 m1 = float3x3(bonePositions[boneIndices.y].xyz, bonePositions[boneIndices.y + 1].xyz, bonePositions[boneIndices.y + 2].xyz);
		float3x3 m2 = float3x3(bonePositions[boneIndices.z].xyz, bonePositions[boneIndices.z + 1].xyz, bonePositions[boneIndices.z + 2].xyz);
		float3x3 m3 = float3x3(bonePositions[boneIndices.w].xyz, bonePositions[boneIndices.w + 1].xyz, bonePositions[boneIndices.w + 2].xyz);

		float3x3 result = m0 * boneWeights.x + m1 * boneWeights.y + m2 * boneWeights.z + m3 * boneWeights.w;

		float wSum = dot(boneWeights, 1.0.xxxx);
		float maxW = max(max(boneWeights.x, boneWeights.y), max(boneWeights.z, boneWeights.w));

		[branch] if (wSum > 1e-5f && maxW < 0.9995f * wSum)
		{
			float4 wn = boneWeights * rcp(wSum);
			float3x3 mm[4] = { m0, m1, m2, m3 };
			float wArr[4] = { wn.x, wn.y, wn.z, wn.w };

			int anchor = 0;
			float bestW = wArr[0];
			[unroll] for (int j = 1; j < 4; ++j)
			{
				if (wArr[j] > bestW) {
					bestW = wArr[j];
					anchor = j;
				}
			}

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
				float4 qAnchor = qList[anchor];
				float4 qrAcc = 0.0.xxxx;

				[unroll] for (int m = 0; m < 4; ++m)
				{
					float wm = wArr[m];
					if (wm > 1e-5f) {
						float4 q = (dot(qList[m], qAnchor) < 0.0f) ? -qList[m] : qList[m];
						qrAcc += wm * q;
					}
				}

				float qrLenSq = dot(qrAcc, qrAcc);
				if (qrLenSq > 1e-8f) {
					float3x3 rOut = QuaternionToMatrix(qrAcc * rsqrt(qrLenSq));
					result = wSum * float3x3(
										rOut[0] * sAcc,
										rOut[1] * sAcc,
										rOut[2] * sAcc);
				}
			}
		}

		return result;
	}
}
#endif  // VSHADER

#endif  // __SKINNED_DEPENDENCY_HLSL__