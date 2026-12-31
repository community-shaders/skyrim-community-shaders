#include "ExtendedTranslucency.h"

#include <DirectXPackedVector.h>
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

#include "../I18n/I18n.h"
#include "../Menu/MenuIcons.h"
#include "../ShaderCache.h"
#include "../State.h"
#include "../Util.h"
#include "../Utils/D3D.h"
#include "../Utils/UI.h"
#include "ExtendedTranslucency/MeshConfig.h"

#define I18N_KEY_PREFIX "feature.extended_translucency."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	ExtendedTranslucency::Settings,
	AlphaMode,
	AlphaReduction,
	AlphaIncrease,
	AlphaSoftness,
	AlphaStrength,
	ThreadThickness,
	StretchStrength,
	UseNormalMap,
	GlassIOR,
	WetnessStrength,
	FiberIOR,
	WetnessSwelling,
	SkinnedOnly);

const RE::BSFixedString ExtendedTranslucency::NiExtraDataName_AnisotropicAlphaMaterial = "AnisotropicAlphaMaterial";
const RE::BSFixedString ExtendedTranslucency::NiExtraDataName_UVScale = "ExtendedTranslucencyUVScale";

namespace
{
	// Mirrors ExtendedTranslucency::VertexStretchData in ExtendedTranslucency.hlsli (64 bytes per vertex)
	struct alignas(16) VertexStretchData
	{
		float RestPos[3];
		uint32_t PackedBones;
		float BoneWeights[4];
		float StaticLambda[2];
		float InvRestArc[2];
		uint32_t Neighbors[4];  // (uPlus, uMinus, vPlus, vMinus)
	};
	static_assert(sizeof(VertexStretchData) == 64);

	struct MeshStretchEntry
	{
		uint32_t vertexCount = 0;
		uint32_t triangleCount = 0;
		uint64_t vertexHash = 0;
		float explicitScale = 0.0f;
		float lu0 = 0.0f;
		float lv0 = 0.0f;
		winrt::com_ptr<ID3D11Buffer> buffer;
		winrt::com_ptr<ID3D11ShaderResourceView> srv;
	};

	struct MeshStretchResult
	{
		ID3D11ShaderResourceView* srv = nullptr;
		float lu0 = 0.0f;
		float lv0 = 0.0f;
	};

	std::mutex g_stretchCacheMutex;
	std::unordered_map<const void*, MeshStretchEntry> g_stretchCache;
	constexpr size_t kMaxStretchCacheEntries = 512;

	RE::NiPoint3 ReadVertexPosition(const uint8_t* a_vertex, bool a_fullPrecision)
	{
		RE::NiPoint3 pos{};
		if (a_fullPrecision) {
			std::memcpy(&pos.x, a_vertex, 3 * sizeof(float));
		} else {
			using DirectX::PackedVector::XMConvertHalfToFloat;
			uint16_t halves[3];
			std::memcpy(halves, a_vertex, sizeof(halves));
			pos.x = XMConvertHalfToFloat(halves[0]);
			pos.y = XMConvertHalfToFloat(halves[1]);
			pos.z = XMConvertHalfToFloat(halves[2]);
		}
		return pos;
	}

	std::pair<float, float> ReadVertexUV(const uint8_t* a_vertex, uint32_t a_uvOffset)
	{
		using DirectX::PackedVector::XMConvertHalfToFloat;
		uint16_t halves[2];
		std::memcpy(halves, a_vertex + a_uvOffset, sizeof(halves));
		return { XMConvertHalfToFloat(halves[0]), XMConvertHalfToFloat(halves[1]) };
	}

	void ReadVertexSkinning(const uint8_t* a_vertex, uint32_t a_skinOffset, uint32_t& a_outPackedBones, float (&a_outWeights)[4])
	{
		using DirectX::PackedVector::XMConvertHalfToFloat;
		uint16_t weightHalves[4];
		uint8_t boneBytes[4];
		std::memcpy(weightHalves, a_vertex + a_skinOffset, sizeof(weightHalves));
		std::memcpy(boneBytes, a_vertex + a_skinOffset + sizeof(weightHalves), sizeof(boneBytes));

		uint32_t packed = 0;
		for (int k = 0; k < 4; ++k) {
			float w = XMConvertHalfToFloat(weightHalves[k]);
			a_outWeights[k] = std::isfinite(w) ? w : 0.0f;
			// Bones[240] holds 80 bones (3 float4 rows each -> max bone index 79)
			const uint32_t boneIdx = std::min<uint32_t>(boneBytes[k], 79u);
			packed |= (boneIdx << (k * 8));
		}
		a_outPackedBones = packed;
	}

	float WeightedPercentile(std::vector<std::pair<float, float>>& a_samples, float a_fraction)
	{
		if (a_samples.empty()) {
			return 0.0f;
		}
		std::sort(a_samples.begin(), a_samples.end(), [](const auto& a_lhs, const auto& a_rhs) {
			return a_lhs.first < a_rhs.first;
		});

		double totalWeight = 0.0;
		for (const auto& [val, weight] : a_samples) {
			totalWeight += static_cast<double>(weight);
		}
		if (totalWeight <= 0.0) {
			return 0.0f;
		}

		const double target = totalWeight * static_cast<double>(a_fraction);
		double acc = 0.0;
		for (const auto& [val, weight] : a_samples) {
			acc += static_cast<double>(weight);
			if (acc >= target) {
				return val;
			}
		}
		return a_samples.back().first;
	}

	// Builds and caches a per-vertex StructuredBuffer<VertexStretchData> SRV for smooth VS-interpolated
	// static UV stretch (3-pass Laplacian-smoothed over mesh connectivity) and 2-ring piecewise-arc
	// dynamic skinning stretch (computed per skin partition so neighbor bone indices stay valid).
	MeshStretchResult GetOrBuildMeshStretch(RE::BSGeometry* a_geometry)
	{
		if (!a_geometry) {
			return {};
		}

		// Optional explicit modder override via NiFloatExtraData("ExtendedTranslucencyUVScale")
		float explicitScale = 0.0f;
		if (const auto* extra = a_geometry->GetExtraData(ExtendedTranslucency::NiExtraDataName_UVScale)) {
			static const REL::Relocation<const RE::NiRTTI*> niFloatExtraDataRTTI{ RE::NiFloatExtraData::Ni_RTTI };
			if (extra->GetRTTI() == niFloatExtraDataRTTI.get()) {
				const float val = static_cast<const RE::NiFloatExtraData*>(extra)->value;
				if (std::isfinite(val) && val > 1e-4f) {
					explicitScale = val;
				}
			}
		}

		// BSDynamicTriShape updates vertex positions on CPU (morphs/dynamic meshes); let those fall back to PS ddx/ddy
		if (a_geometry->AsDynamicTriShape() != nullptr) {
			return { nullptr, explicitScale, explicitScale };
		}

		auto* triShape = a_geometry->AsTriShape();
		if (!triShape) {
			return { nullptr, explicitScale, explicitScale };
		}

		const auto& geomData = a_geometry->GetGeometryRuntimeData();
		RE::BSGraphics::TriShape* meshData = geomData.rendererData;
		uint32_t vertexCount = triShape->GetTrishapeRuntimeData().vertexCount;
		uint32_t totalTriangles = triShape->GetTrishapeRuntimeData().triangleCount;
		bool useSkinPartitions = false;
		RE::NiSkinPartition* skinPart = nullptr;

		if ((!meshData || !meshData->rawVertexData || !meshData->rawIndexData || totalTriangles == 0) &&
			geomData.skinInstance && geomData.skinInstance->skinPartition) {
			skinPart = geomData.skinInstance->skinPartition.get();
			if (skinPart->numPartitions > 0) {
				uint32_t skinTriangles = 0;
				for (uint32_t p = 0; p < skinPart->numPartitions; ++p) {
					const auto& part = skinPart->partitions[p];
					skinTriangles += part.triangles;
					if (!meshData && part.buffData && part.buffData->rawVertexData) {
						meshData = part.buffData;
					}
				}
				if (meshData && meshData->rawVertexData && skinTriangles > 0 && skinPart->vertexCount > 0) {
					vertexCount = skinPart->vertexCount;
					totalTriangles = skinTriangles;
					useSkinPartitions = true;
				}
			}
		}

		if (!meshData || !meshData->rawVertexData || !meshData->vertexBuffer || vertexCount < 3 || totalTriangles == 0) {
			return { nullptr, explicitScale, explicitScale };
		}

		using Vertex = RE::BSGraphics::Vertex;
		const auto& desc = meshData->vertexDesc;
		const uint32_t stride = static_cast<uint32_t>(std::bit_cast<uint64_t>(desc) & 0xFu) * sizeof(uint32_t);
		if (!desc.HasFlag(Vertex::VF_VERTEX) || !desc.HasFlag(Vertex::VF_UV) || stride < 12) {
			return { nullptr, explicitScale, explicitScale };
		}

		const uint32_t uvOffset = desc.GetAttributeOffset(Vertex::VA_TEXCOORD0);
		const bool fullPrecision = uvOffset ? (uvOffset >= 16) : (desc.HasFlag(Vertex::VF_FULLPREC) || stride >= 16);
		const uint32_t posSize = fullPrecision ? 12u : 6u;
		if (uvOffset < posSize || uvOffset + sizeof(uint32_t) > stride) {
			return { nullptr, explicitScale, explicitScale };
		}

		const bool hasSkinning = desc.HasFlag(Vertex::VF_SKINNED);
		const uint32_t skinOffset = hasSkinning ? desc.GetAttributeOffset(Vertex::VA_SKINNING) : 0u;
		const bool validSkinning = hasSkinning && (skinOffset + 12u <= stride);

		// Quick content fingerprint from first vertex to guard against recycled vertexBuffer addresses
		uint64_t vertexHash = 0;
		const size_t hashBytes = std::min<size_t>(stride, sizeof(vertexHash));
		std::memcpy(&vertexHash, meshData->rawVertexData, hashBytes);

		const void* cacheKey = meshData->vertexBuffer;
		{
			std::scoped_lock lock(g_stretchCacheMutex);
			if (const auto it = g_stretchCache.find(cacheKey); it != g_stretchCache.end()) {
				const auto& entry = it->second;
				if (entry.vertexCount == vertexCount && entry.triangleCount == totalTriangles &&
					entry.vertexHash == vertexHash && entry.explicitScale == explicitScale) {
					return { entry.srv.get(), entry.lu0, entry.lv0 };
				}
			}
		}

		// Decode vertex attributes once
		const uint8_t* rawVerts = meshData->rawVertexData;
		std::vector<RE::NiPoint3> positions(vertexCount);
		std::vector<std::pair<float, float>> uvs(vertexCount);
		std::vector<VertexStretchData> gpuVerts(vertexCount);

		for (uint32_t v = 0; v < vertexCount; ++v) {
			const uint8_t* vp = rawVerts + static_cast<size_t>(v) * stride;
			positions[v] = ReadVertexPosition(vp, fullPrecision);
			uvs[v] = ReadVertexUV(vp, uvOffset);

			auto& dst = gpuVerts[v];
			dst.RestPos[0] = positions[v].x;
			dst.RestPos[1] = positions[v].y;
			dst.RestPos[2] = positions[v].z;
			dst.PackedBones = 0;
			dst.BoneWeights[0] = 0.0f;
			dst.BoneWeights[1] = 0.0f;
			dst.BoneWeights[2] = 0.0f;
			dst.BoneWeights[3] = 0.0f;
			dst.StaticLambda[0] = 1.0f;
			dst.StaticLambda[1] = 1.0f;
			dst.InvRestArc[0] = 0.0f;
			dst.InvRestArc[1] = 0.0f;
			dst.Neighbors[0] = v;
			dst.Neighbors[1] = v;
			dst.Neighbors[2] = v;
			dst.Neighbors[3] = v;

			if (validSkinning) {
				ReadVertexSkinning(vp, skinOffset, dst.PackedBones, dst.BoneWeights);
			}
		}

		// Accumulate UV-area-weighted Jacobian lengths onto vertices and build per-partition adjacency.
		// Track per-vertex partition ownership so dynamic stretch neighbors never cross into a
		// different skin partition's bone palette.
		static constexpr uint32_t kUnassignedPart = UINT32_MAX;
		static constexpr uint32_t kSharedPart = UINT32_MAX - 1u;
		std::vector<float> sumU(vertexCount, 0.0f);
		std::vector<float> sumV(vertexCount, 0.0f);
		std::vector<float> sumW(vertexCount, 0.0f);
		std::vector<std::vector<uint32_t>> adj(vertexCount);
		std::vector<uint32_t> vertexPart(vertexCount, kUnassignedPart);

		auto tagPartition = [&](uint32_t a_v, uint32_t a_partId) {
			if (vertexPart[a_v] == kUnassignedPart) {
				vertexPart[a_v] = a_partId;
			} else if (vertexPart[a_v] != a_partId) {
				vertexPart[a_v] = kSharedPart;
			}
		};

		auto processTriangleList = [&](const uint16_t* a_indices, uint32_t a_triCount, const uint16_t* a_vertexMap, uint32_t a_partVertCount, uint32_t a_partId) {
			if (!a_indices || a_triCount == 0) {
				return;
			}
			for (uint32_t t = 0; t < a_triCount; ++t) {
				uint32_t i0 = a_indices[t * 3 + 0];
				uint32_t i1 = a_indices[t * 3 + 1];
				uint32_t i2 = a_indices[t * 3 + 2];
				if (a_vertexMap) {
					if (i0 >= a_partVertCount || i1 >= a_partVertCount || i2 >= a_partVertCount) {
						continue;
					}
					i0 = a_vertexMap[i0];
					i1 = a_vertexMap[i1];
					i2 = a_vertexMap[i2];
				}
				if (i0 >= vertexCount || i1 >= vertexCount || i2 >= vertexCount) {
					continue;
				}

				tagPartition(i0, a_partId);
				tagPartition(i1, a_partId);
				tagPartition(i2, a_partId);

				adj[i0].push_back(i1);
				adj[i0].push_back(i2);
				adj[i1].push_back(i0);
				adj[i1].push_back(i2);
				adj[i2].push_back(i0);
				adj[i2].push_back(i1);

				const auto [u0, w0] = uvs[i0];
				const auto [u1, w1] = uvs[i1];
				const auto [u2, w2] = uvs[i2];
				const float du1 = u1 - u0;
				const float dv1 = w1 - w0;
				const float du2 = u2 - u0;
				const float dv2 = w2 - w0;
				const float det = du1 * dv2 - dv1 * du2;
				if (!std::isfinite(det) || std::abs(det) < 1e-8f) {
					continue;
				}

				const RE::NiPoint3 dp1 = positions[i1] - positions[i0];
				const RE::NiPoint3 dp2 = positions[i2] - positions[i0];
				const float invDet = 1.0f / det;
				const RE::NiPoint3 ju = (dp1 * dv2 - dp2 * dv1) * invDet;
				const RE::NiPoint3 jv = (dp2 * du1 - dp1 * du2) * invDet;
				const float lenU = ju.Length();
				const float lenV = jv.Length();
				const float uvArea = 0.5f * std::abs(det);

				if (std::isfinite(lenU) && std::isfinite(lenV) && lenU > 1e-4f && lenV > 1e-4f && uvArea > 0.0f) {
					sumU[i0] += lenU * uvArea;
					sumV[i0] += lenV * uvArea;
					sumW[i0] += uvArea;
					sumU[i1] += lenU * uvArea;
					sumV[i1] += lenV * uvArea;
					sumW[i1] += uvArea;
					sumU[i2] += lenU * uvArea;
					sumV[i2] += lenV * uvArea;
					sumW[i2] += uvArea;
				}
			}
		};

		if (useSkinPartitions) {
			uint32_t sharedIbTriOffset = 0;
			const uint16_t* firstRawIB = (skinPart->partitions[0].buffData) ? skinPart->partitions[0].buffData->rawIndexData : nullptr;
			for (uint32_t p = 0; p < skinPart->numPartitions; ++p) {
				const auto& part = skinPart->partitions[p];
				if (part.buffData && part.buffData->rawIndexData) {
					const uint16_t* rawIB = part.buffData->rawIndexData;
					const uint16_t* partIndices = (p > 0 && rawIB == firstRawIB) ? (rawIB + static_cast<size_t>(sharedIbTriOffset) * 3u) : rawIB;
					processTriangleList(partIndices, part.triangles, nullptr, 0u, p);
				} else if (part.triList) {
					processTriangleList(part.triList, part.triangles, part.vertexMap, part.vertices, p);
				}
				sharedIbTriOffset += part.triangles;
			}
		} else {
			processTriangleList(meshData->rawIndexData, totalTriangles, nullptr, 0u, 0u);
		}

		// Deduplicate 1-ring adjacency and compute initial per-vertex UV lengths
		std::vector<float> curU(vertexCount, 0.0f);
		std::vector<float> curV(vertexCount, 0.0f);
		for (uint32_t v = 0; v < vertexCount; ++v) {
			auto& nb = adj[v];
			std::sort(nb.begin(), nb.end());
			nb.erase(std::unique(nb.begin(), nb.end()), nb.end());
			if (sumW[v] > 0.0f) {
				curU[v] = sumU[v] / sumW[v];
				curV[v] = sumV[v] / sumW[v];
			}
		}

		// 3 iterations of Laplacian smoothing across mesh edges to remove polygon-ring jitter
		std::vector<float> nextU(vertexCount);
		std::vector<float> nextV(vertexCount);
		for (int iter = 0; iter < 3; ++iter) {
			for (uint32_t v = 0; v < vertexCount; ++v) {
				if (curU[v] <= 0.0f) {
					nextU[v] = 0.0f;
					nextV[v] = 0.0f;
					continue;
				}
				float nbSumU = 0.0f;
				float nbSumV = 0.0f;
				uint32_t nbCount = 0;
				for (uint32_t u : adj[v]) {
					if (curU[u] > 0.0f) {
						nbSumU += curU[u];
						nbSumV += curV[u];
						++nbCount;
					}
				}
				if (nbCount > 0) {
					const float invN = 1.0f / static_cast<float>(nbCount);
					nextU[v] = 0.5f * curU[v] + 0.5f * (nbSumU * invN);
					nextV[v] = 0.5f * curV[v] + 0.5f * (nbSumV * invN);
				} else {
					nextU[v] = curU[v];
					nextV[v] = curV[v];
				}
			}
			curU.swap(nextU);
			curV.swap(nextV);
		}

		// Compute baseline unstretched reference (Lu0, Lv0) as UV-area-weighted 25th percentile
		float lu0 = explicitScale;
		float lv0 = explicitScale;
		if (explicitScale <= 1e-4f) {
			std::vector<std::pair<float, float>> samplesU;
			std::vector<std::pair<float, float>> samplesV;
			samplesU.reserve(vertexCount);
			samplesV.reserve(vertexCount);
			for (uint32_t v = 0; v < vertexCount; ++v) {
				if (sumW[v] > 0.0f && curU[v] > 1e-4f && curV[v] > 1e-4f) {
					samplesU.emplace_back(curU[v], sumW[v]);
					samplesV.emplace_back(curV[v], sumW[v]);
				}
			}
			lu0 = WeightedPercentile(samplesU, 0.25f);
			lv0 = WeightedPercentile(samplesV, 0.25f);
		}

		// Populate smooth StaticLambda and 2-ring piecewise-arc dynamic stretch neighbors
		std::vector<uint32_t> visitStamp(vertexCount, 0u);
		uint32_t stamp = 0u;
		std::vector<std::pair<uint32_t, bool>> candidates;
		candidates.reserve(48);

		for (uint32_t v = 0; v < vertexCount; ++v) {
			auto& dst = gpuVerts[v];
			if (lu0 > 1e-4f && lv0 > 1e-4f && curU[v] > 1e-4f && curV[v] > 1e-4f) {
				dst.StaticLambda[0] = std::clamp(curU[v] / lu0, 0.5f, 3.5f);
				dst.StaticLambda[1] = std::clamp(curV[v] / lv0, 0.5f, 3.5f);
			}

			const uint32_t myPart = vertexPart[v];
			if (!validSkinning || adj[v].empty() || myPart == kUnassignedPart || myPart == kSharedPart) {
				continue;
			}

			// Gather 1-ring and 2-ring neighbors strictly within the same skin partition
			++stamp;
			visitStamp[v] = stamp;
			candidates.clear();
			for (uint32_t n1 : adj[v]) {
				if (visitStamp[n1] != stamp && vertexPart[n1] == myPart) {
					visitStamp[n1] = stamp;
					candidates.emplace_back(n1, false);
				}
			}
			const size_t ring1Count = candidates.size();
			for (size_t idx = 0; idx < ring1Count; ++idx) {
				const uint32_t n1 = candidates[idx].first;
				for (uint32_t n2 : adj[n1]) {
					if (visitStamp[n2] != stamp && vertexPart[n2] == myPart) {
						visitStamp[n2] = stamp;
						candidates.emplace_back(n2, true);
					}
				}
			}

			const auto [uvX, uvY] = uvs[v];
			uint32_t bestUP = v, bestUM = v, bestVP = v, bestVM = v;
			float scoreUP = 0.0f, scoreUM = 0.0f, scoreVP = 0.0f, scoreVM = 0.0f;

			for (const auto& [nb, isRing2] : candidates) {
				const float du = uvs[nb].first - uvX;
				const float dv = uvs[nb].second - uvY;
				const float dUV = std::hypot(du, dv);
				if (dUV < 1e-6f) {
					continue;
				}
				const float ringBias = isRing2 ? 2.0f : 1.0f;
				const float cu = du / dUV;
				const float cv = dv / dUV;

				if (cu > 0.55f) {
					const float s = cu * cu * ringBias;
					if (s > scoreUP) {
						scoreUP = s;
						bestUP = nb;
					}
				} else if (cu < -0.55f) {
					const float s = cu * cu * ringBias;
					if (s > scoreUM) {
						scoreUM = s;
						bestUM = nb;
					}
				}

				if (cv > 0.55f) {
					const float s = cv * cv * ringBias;
					if (s > scoreVP) {
						scoreVP = s;
						bestVP = nb;
					}
				} else if (cv < -0.55f) {
					const float s = cv * cv * ringBias;
					if (s > scoreVM) {
						scoreVM = s;
						bestVM = nb;
					}
				}
			}

			const float restArcU = (positions[bestUP] - positions[v]).Length() + (positions[v] - positions[bestUM]).Length();
			const float restArcV = (positions[bestVP] - positions[v]).Length() + (positions[v] - positions[bestVM]).Length();
			dst.Neighbors[0] = bestUP;
			dst.Neighbors[1] = bestUM;
			dst.Neighbors[2] = bestVP;
			dst.Neighbors[3] = bestVM;
			dst.InvRestArc[0] = (std::isfinite(restArcU) && restArcU > 1e-4f) ? (1.0f / restArcU) : 0.0f;
			dst.InvRestArc[1] = (std::isfinite(restArcV) && restArcV > 1e-4f) ? (1.0f / restArcV) : 0.0f;
		}

		// Upload immutable per-vertex structured buffer + SRV
		winrt::com_ptr<ID3D11Buffer> buffer;
		winrt::com_ptr<ID3D11ShaderResourceView> srv;

		if (auto* device = globals::d3d::device) {
			D3D11_BUFFER_DESC bufDesc{};
			bufDesc.ByteWidth = static_cast<UINT>(gpuVerts.size() * sizeof(VertexStretchData));
			bufDesc.Usage = D3D11_USAGE_IMMUTABLE;
			bufDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			bufDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
			bufDesc.StructureByteStride = sizeof(VertexStretchData);

			D3D11_SUBRESOURCE_DATA initData{};
			initData.pSysMem = gpuVerts.data();

			if (SUCCEEDED(device->CreateBuffer(&bufDesc, &initData, buffer.put()))) {
				Util::SetResourceName(buffer.get(), "ExtendedTranslucency::VertexStretchBuffer");

				D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
				srvDesc.Format = DXGI_FORMAT_UNKNOWN;
				srvDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
				srvDesc.Buffer.FirstElement = 0;
				srvDesc.Buffer.NumElements = static_cast<UINT>(gpuVerts.size());

				if (SUCCEEDED(device->CreateShaderResourceView(buffer.get(), &srvDesc, srv.put()))) {
					Util::SetResourceName(srv.get(), "ExtendedTranslucency::VertexStretchBuffer SRV");
				} else {
					buffer = nullptr;
				}
			}
		}

		ID3D11ShaderResourceView* rawSrv = srv.get();
		{
			std::scoped_lock lock(g_stretchCacheMutex);
			g_stretchCache[cacheKey] = MeshStretchEntry{
				vertexCount,
				totalTriangles,
				vertexHash,
				explicitScale,
				lu0,
				lv0,
				std::move(buffer),
				std::move(srv)
			};
		}

		return { rawSrv, lu0, lv0 };
	}

	bool UsesStaticStretchMode(uint32_t a_mode)
	{
		return a_mode == ExtendedTranslucency::MaterialModel::AnisotropicFabricUVStretch ||
		       a_mode == ExtendedTranslucency::MaterialModel::IsotropicFiberWebUVStretch ||
		       a_mode == ExtendedTranslucency::MaterialModel::AnisotropicFabricUVOnly ||
		       a_mode == ExtendedTranslucency::MaterialModel::IsotropicFiberWebUVOnly;
	}

	bool UsesDynamicStretchMode(uint32_t a_mode)
	{
		return a_mode == ExtendedTranslucency::MaterialModel::AnisotropicFabricDynamicStretch ||
		       a_mode == ExtendedTranslucency::MaterialModel::IsotropicFiberWebDynamicStretch ||
		       a_mode == ExtendedTranslucency::MaterialModel::AnisotropicFabricUVStretch ||
		       a_mode == ExtendedTranslucency::MaterialModel::IsotropicFiberWebUVStretch;
	}

	bool IsRefinedFabricMode(uint32_t a_mode)
	{
		return (a_mode >= ExtendedTranslucency::MaterialModel::AnisotropicFabricRefined &&
				   a_mode <= ExtendedTranslucency::MaterialModel::IsotropicFiberWebUVStretch) ||
		       a_mode == ExtendedTranslucency::MaterialModel::IsotropicFiberWebDynamicStretch ||
		       a_mode == ExtendedTranslucency::MaterialModel::AnisotropicFabricUVOnly ||
		       a_mode == ExtendedTranslucency::MaterialModel::IsotropicFiberWebUVOnly;
	}

	bool IsRefined2DMode(uint32_t a_mode)
	{
		return (a_mode >= ExtendedTranslucency::MaterialModel::AnisotropicFabricRefined &&
				   a_mode <= ExtendedTranslucency::MaterialModel::AnisotropicFabricDynamicStretch) ||
		       a_mode == ExtendedTranslucency::MaterialModel::AnisotropicFabricUVOnly;
	}
}

void ExtendedTranslucency::Reset()
{
	ETMeshConfig::OnFrame();
	drawStretchSRV = nullptr;
	boundStretchSRV = nullptr;

	// Evict oversized cache safely between frames when no SRV pointer is bound
	std::scoped_lock lock(g_stretchCacheMutex);
	if (g_stretchCache.size() > kMaxStretchCacheEntries) {
		g_stretchCache.clear();
	}
}

void ExtendedTranslucency::ClearShaderCache()
{
	ETMeshConfig::ClearCaches();
	drawStretchSRV = nullptr;
	boundStretchSRV = nullptr;
	std::scoped_lock lock(g_stretchCacheMutex);
	g_stretchCache.clear();
}

void ExtendedTranslucency::SetShaderResources(ID3D11DeviceContext* a_context)
{
	const auto shader = globals::state->currentShader;
	if (!shader || shader->shaderType.get() != RE::BSShader::Type::Lighting) {
		return;
	}
	if (drawStretchSRV && drawStretchSRV != boundStretchSRV) {
		a_context->VSSetShaderResources(VertexStretchSlot, 1, &drawStretchSRV);
		boundStretchSRV = drawStretchSRV;
	}
}

bool ExtendedTranslucency::DefaultAppliesTo(bool a_skinned, bool a_additive)
{
	const auto& defaults = globals::features::extendedTranslucency.settings;
	// Refined models are not meant for additive effects (fire, magic, glow); legacy modes keep their old behaviour.
	const bool skipAdditive = a_additive && defaults.AlphaMode >= MaterialModel::AnisotropicFabricRefined;
	return !skipAdditive && (!defaults.SkinnedOnly || a_skinned);
}

void ExtendedTranslucency::BSLightingShader_SetupGeometry(RE::BSRenderPass* pass)
{
	auto& permutation = globals::state->permutationData;
	auto& feature = globals::features::extendedTranslucency;

	static constexpr uint32_t etPerDrawFlagsMask =
		static_cast<uint32_t>(State::ExtraFeatureDescriptors::ETHasVertexStretch) |
		static_cast<uint32_t>(State::ExtraFeatureDescriptors::ETUseDynamicVertexStretch) |
		static_cast<uint32_t>(State::ExtraFeatureDescriptors::ETUseStaticVertexStretch) |
		static_cast<uint32_t>(State::ExtraFeatureDescriptors::ETUseNormalMap) |
		static_cast<uint32_t>(State::ExtraFeatureDescriptors::ETHighlight);

	auto SetFeatureDescriptor = [&permutation](uint32_t material) {
		static constexpr uint32_t mask = ExtraFeatureDescriptorMask << ExtraFeatureDescriptorShift;
		static constexpr uint32_t shift = ExtraFeatureDescriptorShift;
		permutation.ExtraFeatureDescriptor = (permutation.ExtraFeatureDescriptor & ~(mask | etPerDrawFlagsMask)) |
		                                     ((material & ExtraFeatureDescriptorMask) << shift);
	};

	// Clear the ExtraFeatureDescriptor and stretch constants to disable this effect by default
	SetFeatureDescriptor(MaterialModel::DescriptorDisabled);
	permutation.ExtendedTranslucencyInvUVScaleU = 0.0f;
	permutation.ExtendedTranslucencyInvUVScaleV = 0.0f;
	permutation.ExtendedTranslucencyInvWorldScale = 1.0f;
	feature.drawStretchSRV = nullptr;

	const auto& geomData = pass->geometry->GetGeometryRuntimeData();
	auto& property0 = geomData.alphaProperty;
	auto& property1 = geomData.shaderProperty;
	auto* property2 = pass->shaderProperty;
	auto alphaProperty = property0 && property0->GetRTTI() == globals::rtti::NiAlphaPropertyRTTI.get() ? static_cast<RE::NiAlphaProperty*>(property0.get()) : nullptr;
	auto lightProperty = property1 && property1->GetRTTI() == globals::rtti::BSLightingShaderPropertyRTTI.get() ? static_cast<RE::BSLightingShaderProperty*>(property1.get()) : nullptr;
	auto passProperty = property2 && property2->GetRTTI() == globals::rtti::BSLightingShaderPropertyRTTI.get() ? static_cast<RE::BSLightingShaderProperty*>(property2) : nullptr;

	bool hasAlpha = (passProperty && passProperty->alpha < 0.999f) ||
	                (lightProperty && lightProperty->alpha < 0.999f) ||
	                (alphaProperty && alphaProperty->GetAlphaBlending());

	// This effect only matters when alpha property exists and blending is enabled.
	// Geometries with alpha < 1 have an implicit alpha blend property.
	if (!hasAlpha) {
		return;
	}

	const bool isAdditiveBlend = alphaProperty && alphaProperty->GetAlphaBlending() &&
	                             alphaProperty->GetDestBlendMode() == RE::NiAlphaProperty::AlphaFunction::kOne;
	const bool isSkinned = geomData.skinInstance != nullptr;

	// Explicit material model from NIF extra data (0 = none, DescriptorDisabled = invalid/disabled)
	uint32_t nifModel = 0;
	if (const auto* data = pass->geometry->GetExtraData(NiExtraDataName_AnisotropicAlphaMaterial)) {
		nifModel = MaterialModel::DescriptorDisabled;
		if (data->GetRTTI() == globals::rtti::NiIntegerExtraDataRTTI.get()) {
			const int32_t rawValue = static_cast<const RE::NiIntegerExtraData*>(data)->value;
			if (rawValue > 0 && static_cast<uint32_t>(rawValue) < MaterialModel::Count) {
				nifModel = static_cast<uint32_t>(rawValue);
			}
		}
		// A wrong extra data type is treated as disabled: logging is too expensive here and it only happens for modders
	}

	ETMeshConfig::Record(pass->geometry, isAdditiveBlend, nifModel);

	// Resolve the material: per-mesh override (JSON) > NIF extra data > global default
	MaterialParams params;
	bool apply = false;
	const auto meshOverride = ETMeshConfig::Lookup(pass->geometry);
	switch (meshOverride.kind) {
	case ETMeshConfig::LookupKind::Disabled:
		break;
	case ETMeshConfig::LookupKind::UseDefault:
		params = feature.settings;
		apply = true;
		break;
	case ETMeshConfig::LookupKind::Params:
		params = meshOverride.params;
		apply = true;
		break;
	default:
		if (nifModel != 0) {
			// NIF extra data selects only the model; every other parameter keeps its neutral value
			if (nifModel < MaterialModel::Count) {
				params.AlphaMode = nifModel;
				apply = true;
			}
		} else if (DefaultAppliesTo(isSkinned, isAdditiveBlend)) {
			params = feature.settings;
			apply = true;
		}
		break;
	}
	apply = apply && params.AlphaMode != MaterialModel::Disabled && params.AlphaMode < MaterialModel::Count;

	if (meshOverride.highlight) {
		permutation.ExtraFeatureDescriptor |= static_cast<uint32_t>(State::ExtraFeatureDescriptors::ETHighlight);
	}
	if (!apply) {
		return;
	}

	SetFeatureDescriptor(params.AlphaMode);
	if (meshOverride.highlight) {
		permutation.ExtraFeatureDescriptor |= static_cast<uint32_t>(State::ExtraFeatureDescriptors::ETHighlight);
	}
	if (params.UseNormalMap) {
		permutation.ExtraFeatureDescriptor |= static_cast<uint32_t>(State::ExtraFeatureDescriptors::ETUseNormalMap);
	}
	permutation.ExtendedTranslucencyReduction = params.AlphaReduction;
	permutation.ExtendedTranslucencyAlphaIncrease = params.AlphaIncrease;
	permutation.ExtendedTranslucencySoftness = params.AlphaSoftness;
	permutation.ExtendedTranslucencyStrength = params.AlphaStrength;
	permutation.ExtendedTranslucencyThreadThickness = params.ThreadThickness;
	permutation.ExtendedTranslucencyStretchStrength = params.StretchStrength;
	permutation.ExtendedTranslucencyGlassIOR = params.GlassIOR;
	permutation.ExtendedTranslucencyWetnessStrength = params.WetnessStrength;
	permutation.ExtendedTranslucencyFiberIOR = params.FiberIOR;
	permutation.ExtendedTranslucencyWetnessSwelling = params.WetnessSwelling;
	// Upload per-draw stretch constants and smooth per-vertex stretch SRV only for stretch modes
	// (skip static meshes for pure Pose Only stretch since they have no skeletal deformation)
	const bool useStaticStretch = UsesStaticStretchMode(params.AlphaMode);
	const bool useDynamicStretch = UsesDynamicStretchMode(params.AlphaMode) && isSkinned;
	if (useStaticStretch || useDynamicStretch) {
		float worldScale = (isSkinned && geomData.skinInstance->rootParent) ?
		                       geomData.skinInstance->rootParent->world.scale :
		                       pass->geometry->world.scale;
		if (!std::isfinite(worldScale) || worldScale <= 1e-4f) {
			worldScale = 1.0f;
		}
		permutation.ExtendedTranslucencyInvWorldScale = 1.0f / worldScale;

		const auto stretch = GetOrBuildMeshStretch(pass->geometry);
		if (stretch.srv) {
			feature.drawStretchSRV = stretch.srv;
			uint32_t stretchFlags = static_cast<uint32_t>(State::ExtraFeatureDescriptors::ETHasVertexStretch);
			if (useStaticStretch) {
				stretchFlags |= static_cast<uint32_t>(State::ExtraFeatureDescriptors::ETUseStaticVertexStretch);
			}
			if (useDynamicStretch) {
				stretchFlags |= static_cast<uint32_t>(State::ExtraFeatureDescriptors::ETUseDynamicVertexStretch);
			}
			permutation.ExtraFeatureDescriptor |= stretchFlags;
		} else if (useStaticStretch && stretch.lu0 > 1e-4f && stretch.lv0 > 1e-4f) {
			// PS ddx/ddy fallback when vertex SRV could not be built
			float texScaleU = 1.0f;
			float texScaleV = 1.0f;
			auto* activeShaderProp = passProperty ? passProperty : lightProperty;
			if (activeShaderProp && activeShaderProp->material) {
				const auto& scale = activeShaderProp->material->texCoordScale[0];
				if (std::isfinite(scale.x) && std::abs(scale.x) > 1e-4f) {
					texScaleU = std::abs(scale.x);
				}
				if (std::isfinite(scale.y) && std::abs(scale.y) > 1e-4f) {
					texScaleV = std::abs(scale.y);
				}
			}
			permutation.ExtendedTranslucencyInvUVScaleU = texScaleU / (stretch.lu0 * worldScale);
			permutation.ExtendedTranslucencyInvUVScaleV = texScaleV / (stretch.lv0 * worldScale);
		}
	}
}

struct ExtendedTranslucency::Hooks
{
	struct BSLightingShader_SetupGeometry
	{
		static void thunk(RE::BSShader* This, RE::BSRenderPass* Pass, uint32_t RenderFlags)
		{
			ExtendedTranslucency::BSLightingShader_SetupGeometry(Pass);
			func(This, Pass, RenderFlags);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	static void Install()
	{
		stl::write_vfunc<0x6, BSLightingShader_SetupGeometry>(RE::VTABLE_BSLightingShader[0]);
		logger::info("[ExtendedTranslucency] Installed hooks - BSLightingShader_SetupGeometry");
	}
};

void ExtendedTranslucency::PostPostLoad()
{
	Hooks::Install();
}

ExtendedTranslucency::ModelChoice ExtendedTranslucency::DecomposeModel(uint32_t a_model)
{
	switch (a_model) {
	case MaterialModel::RimLight:
		return { BaseModel::RimLight, Formulation::Legacy, StretchOption::None };
	case MaterialModel::IsotropicFabric:
		return { BaseModel::Isotropic, Formulation::Legacy, StretchOption::None };
	case MaterialModel::AnisotropicFabric:
		return { BaseModel::Anisotropic, Formulation::Legacy, StretchOption::None };
	case MaterialModel::AnisotropicFabricRefined:
		return { BaseModel::Anisotropic, Formulation::Refined, StretchOption::None };
	case MaterialModel::AnisotropicFabricUVStretch:
		return { BaseModel::Anisotropic, Formulation::Refined, StretchOption::UVAndPose };
	case MaterialModel::AnisotropicFabricDynamicStretch:
		return { BaseModel::Anisotropic, Formulation::Refined, StretchOption::PoseOnly };
	case MaterialModel::AnisotropicFabricUVOnly:
		return { BaseModel::Anisotropic, Formulation::Refined, StretchOption::UVOnly };
	case MaterialModel::IsotropicFiberWeb:
		return { BaseModel::Isotropic, Formulation::Refined, StretchOption::None };
	case MaterialModel::IsotropicFiberWebUVStretch:
		return { BaseModel::Isotropic, Formulation::Refined, StretchOption::UVAndPose };
	case MaterialModel::IsotropicFiberWebDynamicStretch:
		return { BaseModel::Isotropic, Formulation::Refined, StretchOption::PoseOnly };
	case MaterialModel::IsotropicFiberWebUVOnly:
		return { BaseModel::Isotropic, Formulation::Refined, StretchOption::UVOnly };
	case MaterialModel::BeerLambertSlab:
		return { BaseModel::BeerLambertSlab, Formulation::Refined, StretchOption::None };
	case MaterialModel::DielectricGlass:
		return { BaseModel::DielectricGlass, Formulation::Refined, StretchOption::None };
	default:
		return { BaseModel::Disabled, Formulation::Refined, StretchOption::None };
	}
}

uint32_t ExtendedTranslucency::ComposeModel(const ModelChoice& a_choice)
{
	const bool refined = a_choice.formulation == Formulation::Refined;
	switch (a_choice.base) {
	case BaseModel::RimLight:
		return MaterialModel::RimLight;
	case BaseModel::Isotropic:
		if (!refined) {
			return MaterialModel::IsotropicFabric;
		}
		return a_choice.stretch == StretchOption::UVAndPose ? MaterialModel::IsotropicFiberWebUVStretch :
		       a_choice.stretch == StretchOption::PoseOnly  ? MaterialModel::IsotropicFiberWebDynamicStretch :
		       a_choice.stretch == StretchOption::UVOnly    ? MaterialModel::IsotropicFiberWebUVOnly :
		                                                      MaterialModel::IsotropicFiberWeb;
	case BaseModel::Anisotropic:
		if (!refined) {
			return MaterialModel::AnisotropicFabric;
		}
		return a_choice.stretch == StretchOption::UVAndPose ? MaterialModel::AnisotropicFabricUVStretch :
		       a_choice.stretch == StretchOption::PoseOnly  ? MaterialModel::AnisotropicFabricDynamicStretch :
		       a_choice.stretch == StretchOption::UVOnly    ? MaterialModel::AnisotropicFabricUVOnly :
		                                                      MaterialModel::AnisotropicFabricRefined;
	case BaseModel::BeerLambertSlab:
		return MaterialModel::BeerLambertSlab;
	case BaseModel::DielectricGlass:
		return MaterialModel::DielectricGlass;
	default:
		return MaterialModel::Disabled;
	}
}

void ExtendedTranslucency::SanitizeParams(MaterialParams& a_params, const MaterialParams& a_defaults)
{
	if (a_params.AlphaMode >= MaterialModel::Count) {
		a_params.AlphaMode = a_defaults.AlphaMode;
	}
	a_params.AlphaReduction = Util::ClampFinite(a_params.AlphaReduction, a_defaults.AlphaReduction, 0.0f, 1.0f);
	a_params.AlphaIncrease = Util::ClampFinite(a_params.AlphaIncrease, a_defaults.AlphaIncrease, 0.0f, 1.0f);
	a_params.AlphaSoftness = Util::ClampFinite(a_params.AlphaSoftness, a_defaults.AlphaSoftness, 0.0f, 1.0f);
	a_params.AlphaStrength = Util::ClampFinite(a_params.AlphaStrength, a_defaults.AlphaStrength, 0.0f, 1.0f);
	a_params.ThreadThickness = Util::ClampFinite(a_params.ThreadThickness, a_defaults.ThreadThickness, 0.1f, 1.5f);
	a_params.StretchStrength = Util::ClampFinite(a_params.StretchStrength, a_defaults.StretchStrength, 0.0f, 2.0f);
	a_params.UseNormalMap = a_params.UseNormalMap ? 1u : 0u;
	a_params.GlassIOR = Util::ClampFinite(a_params.GlassIOR, a_defaults.GlassIOR, 1.1f, 2.4f);
	a_params.WetnessStrength = Util::ClampFinite(a_params.WetnessStrength, a_defaults.WetnessStrength, 0.0f, 1.0f);
	a_params.FiberIOR = Util::ClampFinite(a_params.FiberIOR, a_defaults.FiberIOR, 1.40f, 1.72f);
	a_params.WetnessSwelling = Util::ClampFinite(a_params.WetnessSwelling, a_defaults.WetnessSwelling, 0.0f, 1.0f);
}

namespace
{
	template <typename TValue>
	bool DrawRevertButton(const char* a_id, TValue& a_value, const TValue& a_default)
	{
		if (a_value == a_default) {
			return false;
		}
		ImGui::SameLine();
		if (Util::IconButton(a_id, Icons::TI(ICON_TI_RESTORE), T(TKEY("revert_to_default"), "Revert to default"))) {
			a_value = a_default;
			return true;
		}
		return false;
	}
}

bool ExtendedTranslucency::DrawMaterialParamsEditor(MaterialParams& a_params, bool a_modelOnly)
{
	constexpr MaterialParams kDefaults{};
	bool changed = false;
	auto choice = DecomposeModel(a_params.AlphaMode);

	const char* baseNames[] = {
		T(TKEY("base_disabled"), "Disabled"),
		T(TKEY("base_rim_light"), "Rim Light"),
		T(TKEY("base_isotropic"), "Isotropic Fabric"),
		T(TKEY("base_anisotropic"), "Anisotropic Fabric"),
		T(TKEY("base_beer_lambert_slab"), "Beer-Lambert Slab"),
		T(TKEY("base_dielectric_glass"), "Dielectric Glass"),
	};
	static_assert(std::size(baseNames) == static_cast<size_t>(BaseModel::Count));

	int base = static_cast<int>(choice.base);
	if (ImGui::Combo(T(TKEY("material_model"), "Material Model"), &base, baseNames, static_cast<int>(std::size(baseNames)))) {
		choice.base = static_cast<BaseModel>(base);
		changed = true;
	}
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("material_model_tooltip"),
							  "Adjusts translucent surface opacity based on your viewing angle.\n"
							  "  - Disabled: Flat alpha, no view-angle adjustment.\n"
							  "  - Rim Light: Simple edge falloff (legacy only).\n"
							  "  - Isotropic Fabric: Threads in every direction (felt, gauze, non-woven cloth).\n"
							  "  - Anisotropic Fabric: Woven threads with a warp and a weft direction (silk, nylon, lace).\n"
							  "  - Beer-Lambert Slab: Homogeneous absorbing/scattering layer.\n"
							  "  - Dielectric Glass: Thin glass/acrylic pane with refraction and Fresnel reflection."));
	}
	if (DrawRevertButton("##revert_model", a_params.AlphaMode, kDefaults.AlphaMode)) {
		choice = DecomposeModel(a_params.AlphaMode);
		changed = true;
	}

	const bool hasFormulation = choice.base == BaseModel::Isotropic || choice.base == BaseModel::Anisotropic;
	if (hasFormulation) {
		bool legacyMode = choice.formulation == Formulation::Legacy;
		if (ImGui::Checkbox(T(TKEY("legacy_mode"), "Legacy Mode"), &legacyMode)) {
			choice.formulation = legacyMode ? Formulation::Legacy : Formulation::Refined;
			changed = true;
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("legacy_mode_tooltip"),
								  "Off (default): physically based refined thread model with seamless transparency increase, thread thickness and optional stretching.\n"
								  "On: original legacy formulas, kept unchanged for compatibility and comparison."));
		}
	}

	if (hasFormulation && choice.formulation == Formulation::Refined) {
		const char* stretchNames[] = {
			T(TKEY("stretch_none"), "None"),
			T(TKEY("stretch_uv_only"), "UV Only"),
			T(TKEY("stretch_pose_only"), "Pose Only"),
			T(TKEY("stretch_uv_and_pose"), "UV + Pose"),
		};
		int stretch = static_cast<int>(choice.stretch);
		if (ImGui::Combo(T(TKEY("stretch_option"), "Fabric Stretch"), &stretch, stretchNames, static_cast<int>(std::size(stretchNames)))) {
			choice.stretch = static_cast<StretchOption>(stretch);
			changed = true;
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("stretch_option_tooltip"),
								  "How stretching fabric opens the weave and increases sheerness.\n"
								  "  - None: Fabric is never stretched.\n"
								  "  - UV Only: Static tension sculpted into the mesh (UV assumed unstretched), with no skeletal pose stretch.\n"
								  "  - Pose Only: Stretch caused by the skeleton animation (bending a knee, raising an arm). The bind pose is the rest state.\n"
								  "  - UV + Pose: Static UV tension combined with skeletal pose stretch."));
		}
	}

	if (changed) {
		a_params.AlphaMode = ComposeModel(choice);
	}

	if (a_modelOnly || choice.base == BaseModel::Disabled) {
		return changed;
	}

	if (ImGui::SliderFloat(T(TKEY("transparency_increase"), "Transparency Increase"), &a_params.AlphaReduction, 0.0f, 1.0f, "%.3f", ImGuiSliderFlags_AlwaysClamp)) {
		changed = true;
	}
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("transparency_increase_tooltip"), "Translucent material will make the material more opaque on average, which could be different from the intent. Reduce the alpha to counter this effect and increase the dynamic range of the output."));
	}
	changed |= DrawRevertButton("##revert_reduction", a_params.AlphaReduction, kDefaults.AlphaReduction);

	if (ImGui::SliderFloat(T(TKEY("alpha_increase"), "Alpha Increase"), &a_params.AlphaIncrease, 0.0f, 1.0f, "%.3f", ImGuiSliderFlags_AlwaysClamp)) {
		changed = true;
	}
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("alpha_increase_tooltip"), "Additively increases the surface alpha before view-angle translucency is applied (clamped to [0, 1])."));
	}
	changed |= DrawRevertButton("##revert_alpha_increase", a_params.AlphaIncrease, kDefaults.AlphaIncrease);

	if (ImGui::SliderFloat(T(TKEY("softness"), "Softness"), &a_params.AlphaSoftness, 0.0f, 1.0f, "%.3f", ImGuiSliderFlags_AlwaysClamp)) {
		changed = true;
	}
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("softness_tooltip"), "Control the softness of the alpha increase. In refined fabric modes, smoothly transitions from crisp single-ply opaque threads (0) to soft multi-ply / Beer-Lambert yarns (1)."));
	}
	changed |= DrawRevertButton("##revert_softness", a_params.AlphaSoftness, kDefaults.AlphaSoftness);

	if (ImGui::SliderFloat(T(TKEY("blend_weight"), "Blend Weight"), &a_params.AlphaStrength, 0.0f, 1.0f, "%.3f", ImGuiSliderFlags_AlwaysClamp)) {
		changed = true;
	}
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("blend_weight_tooltip"), "Control the blend back toward the original flat alpha (0 = full effect, 1 = original flat alpha)."));
	}
	changed |= DrawRevertButton("##revert_strength", a_params.AlphaStrength, kDefaults.AlphaStrength);

	if (IsRefinedFabricMode(a_params.AlphaMode)) {
		if (ImGui::SliderFloat(T(TKEY("thread_thickness"), "Thread Thickness"), &a_params.ThreadThickness, 0.1f, 1.5f, "%.2f", ImGuiSliderFlags_AlwaysClamp)) {
			changed = true;
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("thread_thickness_tooltip"), "Cross-sectional thickness-to-width ratio of woven threads (1.0 = circular yarn, <1.0 = flattened woven silk/nylon ribbons, >1.0 = thick knit)."));
		}
		changed |= DrawRevertButton("##revert_thickness", a_params.ThreadThickness, kDefaults.ThreadThickness);

		if (ImGui::SliderFloat(T(TKEY("wetness_strength"), "Wetness Response"), &a_params.WetnessStrength, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp)) {
			changed = true;
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("wetness_strength_tooltip"), "How strongly environmental wetness (Wetness Effects rain, splashes, and water) increases fabric translucency via refractive index matching (0 = waterproof, 1 = full physical response)."));
		}
		changed |= DrawRevertButton("##revert_wetness_strength", a_params.WetnessStrength, kDefaults.WetnessStrength);

		if (a_params.WetnessStrength > 0.0f) {
			if (ImGui::SliderFloat(T(TKEY("fiber_ior"), "Fiber IOR"), &a_params.FiberIOR, 1.40f, 1.72f, "%.2f", ImGuiSliderFlags_AlwaysClamp)) {
				changed = true;
			}
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("fiber_ior_tooltip"), "Fiber refractive index controlling wet index-matching transparency (1.53-1.54 = cotton/nylon/linen, 1.56 = silk, 1.62 = polyester)."));
			}
			changed |= DrawRevertButton("##revert_fiber_ior", a_params.FiberIOR, kDefaults.FiberIOR);

			if (ImGui::SliderFloat(T(TKEY("wetness_swelling"), "Wetness Swelling"), &a_params.WetnessSwelling, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp)) {
				changed = true;
			}
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("wetness_swelling_tooltip"), "Hydrophilic radial yarn swelling when wet (0.0 = nylon/polyester, 0.35-0.50 = cotton/linen)."));
			}
			changed |= DrawRevertButton("##revert_wetness_swelling", a_params.WetnessSwelling, kDefaults.WetnessSwelling);
		}
	}

	if (IsRefined2DMode(a_params.AlphaMode)) {
		bool useNormalMap = a_params.UseNormalMap != 0;
		if (ImGui::Checkbox(T(TKEY("use_normal_map"), "Use Normal Map"), &useNormalMap)) {
			a_params.UseNormalMap = useNormalMap ? 1u : 0u;
			changed = true;
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("use_normal_map_tooltip"), "Align the 2D fabric tangent basis to the normal-mapped surface normal so cloth folds and wrinkles increase local opacity."));
		}
		changed |= DrawRevertButton("##revert_normal_map", a_params.UseNormalMap, kDefaults.UseNormalMap);
	}

	if (UsesStaticStretchMode(a_params.AlphaMode) || UsesDynamicStretchMode(a_params.AlphaMode)) {
		if (ImGui::SliderFloat(T(TKEY("stretch_strength"), "Stretch Strength"), &a_params.StretchStrength, 0.0f, 2.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp)) {
			changed = true;
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("stretch_strength_tooltip"), "Controls how strongly fabric stretching opens thread gaps and increases sheerness (1.0 = geometric pitch opening, >1.0 = adds yarn thinning)."));
		}
		changed |= DrawRevertButton("##revert_stretch", a_params.StretchStrength, kDefaults.StretchStrength);
	}

	if (a_params.AlphaMode == MaterialModel::DielectricGlass) {
		if (ImGui::SliderFloat(T(TKEY("glass_ior"), "Glass IOR"), &a_params.GlassIOR, 1.1f, 2.4f, "%.2f", ImGuiSliderFlags_AlwaysClamp)) {
			changed = true;
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("glass_ior_tooltip"), "Refractive index for Dielectric Glass mode (1.33 = water, 1.49 = acrylic, 1.52 = crown glass, 1.8+ = crystal)."));
		}
		changed |= DrawRevertButton("##revert_glass_ior", a_params.GlassIOR, kDefaults.GlassIOR);
	}
	return changed;
}

void ExtendedTranslucency::DrawSettings()
{
	constexpr Settings kDefaults{};
	if (ImGui::CollapsingHeader(T(TKEY("default_material_header"), "Default Material"), ImGuiTreeNodeFlags_DefaultOpen)) {
		ImGui::PushID("ETDefaultMaterial");
		// The default material's controls are bound to `settings` directly so scenes can override them.
		DrawMaterialParamsEditor(settings, true);
		if (settings.AlphaMode != MaterialModel::Disabled) {
			if (ImGui::SliderFloat(T(TKEY("transparency_increase"), "Transparency Increase"), &settings.AlphaReduction, 0.0f, 1.0f, "%.3f", ImGuiSliderFlags_AlwaysClamp)) {
				// applied per draw
			}
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("transparency_increase_tooltip"), "Translucent material will make the material more opaque on average, which could be different from the intent. Reduce the alpha to counter this effect and increase the dynamic range of the output."));
			}
			DrawRevertButton("##revert_reduction", settings.AlphaReduction, kDefaults.AlphaReduction);

			if (ImGui::SliderFloat(T(TKEY("alpha_increase"), "Alpha Increase"), &settings.AlphaIncrease, 0.0f, 1.0f, "%.3f", ImGuiSliderFlags_AlwaysClamp)) {
				// applied per draw
			}
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("alpha_increase_tooltip"), "Additively increases the surface alpha before view-angle translucency is applied (clamped to [0, 1])."));
			}
			DrawRevertButton("##revert_alpha_increase", settings.AlphaIncrease, kDefaults.AlphaIncrease);

			if (ImGui::SliderFloat(T(TKEY("softness"), "Softness"), &settings.AlphaSoftness, 0.0f, 1.0f, "%.3f", ImGuiSliderFlags_AlwaysClamp)) {
				// applied per draw
			}
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("softness_tooltip"), "Control the softness of the alpha increase. In refined fabric modes, smoothly transitions from crisp single-ply opaque threads (0) to soft multi-ply / Beer-Lambert yarns (1)."));
			}
			DrawRevertButton("##revert_softness", settings.AlphaSoftness, kDefaults.AlphaSoftness);

			if (ImGui::SliderFloat(T(TKEY("blend_weight"), "Blend Weight"), &settings.AlphaStrength, 0.0f, 1.0f, "%.3f", ImGuiSliderFlags_AlwaysClamp)) {
				// applied per draw
			}
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("blend_weight_tooltip"), "Control the blend back toward the original flat alpha (0 = full effect, 1 = original flat alpha)."));
			}
			DrawRevertButton("##revert_strength", settings.AlphaStrength, kDefaults.AlphaStrength);

			if (IsRefinedFabricMode(settings.AlphaMode)) {
				if (ImGui::SliderFloat(T(TKEY("thread_thickness"), "Thread Thickness"), &settings.ThreadThickness, 0.1f, 1.5f, "%.2f", ImGuiSliderFlags_AlwaysClamp)) {
					// applied per draw
				}
				if (auto _tt = Util::HoverTooltipWrapper()) {
					ImGui::Text("%s", T(TKEY("thread_thickness_tooltip"), "Cross-sectional thickness-to-width ratio of woven threads (1.0 = circular yarn, <1.0 = flattened woven silk/nylon ribbons, >1.0 = thick knit)."));
				}
				DrawRevertButton("##revert_thickness", settings.ThreadThickness, kDefaults.ThreadThickness);

				if (ImGui::SliderFloat(T(TKEY("wetness_strength"), "Wetness Response"), &settings.WetnessStrength, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp)) {
					// applied per draw
				}
				if (auto _tt = Util::HoverTooltipWrapper()) {
					ImGui::Text("%s", T(TKEY("wetness_strength_tooltip"), "How strongly environmental wetness (Wetness Effects rain, splashes, and water) increases fabric translucency via refractive index matching (0 = waterproof, 1 = full physical response)."));
				}
				DrawRevertButton("##revert_wetness_strength", settings.WetnessStrength, kDefaults.WetnessStrength);

				if (settings.WetnessStrength > 0.0f) {
					if (ImGui::SliderFloat(T(TKEY("fiber_ior"), "Fiber IOR"), &settings.FiberIOR, 1.40f, 1.72f, "%.2f", ImGuiSliderFlags_AlwaysClamp)) {
						// applied per draw
					}
					if (auto _tt = Util::HoverTooltipWrapper()) {
						ImGui::Text("%s", T(TKEY("fiber_ior_tooltip"), "Fiber refractive index controlling wet index-matching transparency (1.53-1.54 = cotton/nylon/linen, 1.56 = silk, 1.62 = polyester)."));
					}
					DrawRevertButton("##revert_fiber_ior", settings.FiberIOR, kDefaults.FiberIOR);

					if (ImGui::SliderFloat(T(TKEY("wetness_swelling"), "Wetness Swelling"), &settings.WetnessSwelling, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp)) {
						// applied per draw
					}
					if (auto _tt = Util::HoverTooltipWrapper()) {
						ImGui::Text("%s", T(TKEY("wetness_swelling_tooltip"), "Hydrophilic radial yarn swelling when wet (0.0 = nylon/polyester, 0.35-0.50 = cotton/linen)."));
					}
					DrawRevertButton("##revert_wetness_swelling", settings.WetnessSwelling, kDefaults.WetnessSwelling);
				}
			}

			if (IsRefined2DMode(settings.AlphaMode)) {
				bool useNormalMap = settings.UseNormalMap != 0;
				if (ImGui::Checkbox(T(TKEY("use_normal_map"), "Use Normal Map"), &useNormalMap)) {
					settings.UseNormalMap = useNormalMap ? 1u : 0u;
				}
				if (auto _tt = Util::HoverTooltipWrapper()) {
					ImGui::Text("%s", T(TKEY("use_normal_map_tooltip"), "Align the 2D fabric tangent basis to the normal-mapped surface normal so cloth folds and wrinkles increase local opacity."));
				}
				DrawRevertButton("##revert_normal_map", settings.UseNormalMap, kDefaults.UseNormalMap);
			}

			if (UsesStaticStretchMode(settings.AlphaMode) || UsesDynamicStretchMode(settings.AlphaMode)) {
				if (ImGui::SliderFloat(T(TKEY("stretch_strength"), "Stretch Strength"), &settings.StretchStrength, 0.0f, 2.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp)) {
					// applied per draw
				}
				if (auto _tt = Util::HoverTooltipWrapper()) {
					ImGui::Text("%s", T(TKEY("stretch_strength_tooltip"), "Controls how strongly fabric stretching opens thread gaps and increases sheerness (1.0 = geometric pitch opening, >1.0 = adds yarn thinning)."));
				}
				DrawRevertButton("##revert_stretch", settings.StretchStrength, kDefaults.StretchStrength);
			}

			if (settings.AlphaMode == MaterialModel::DielectricGlass) {
				if (ImGui::SliderFloat(T(TKEY("glass_ior"), "Glass IOR"), &settings.GlassIOR, 1.1f, 2.4f, "%.2f", ImGuiSliderFlags_AlwaysClamp)) {
					// applied per draw
				}
				if (auto _tt = Util::HoverTooltipWrapper()) {
					ImGui::Text("%s", T(TKEY("glass_ior_tooltip"), "Refractive index for Dielectric Glass mode (1.33 = water, 1.49 = acrylic, 1.52 = crown glass, 1.8+ = crystal)."));
				}
				DrawRevertButton("##revert_glass_ior", settings.GlassIOR, kDefaults.GlassIOR);
			}
		}
		if (ImGui::Checkbox(T(TKEY("skinned_mesh_only"), "Skinned Mesh Only"), &settings.SkinnedOnly)) {
			// no additional work: the default is resolved per draw
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("skinned_mesh_only_tooltip"), "Only meshes without a per-mesh override or NIF setting that are skinned use the default material. Meshes forced to \"Use Default\" in the scene browser ignore this filter."));
		}
		DrawRevertButton("##revert_skinned_only", settings.SkinnedOnly, kDefaults.SkinnedOnly);
		ImGui::PopID();
	}
	ETMeshConfig::DrawUI();
}

void ExtendedTranslucency::LoadSettings(json& o_json)
{
	settings = o_json;
	SanitizeParams(settings, Settings{});
	ETMeshConfig::Load();
}

void ExtendedTranslucency::SaveSettings(json& o_json)
{
	o_json = settings;
}

void ExtendedTranslucency::RestoreDefaultSettings()
{
	settings = {};
}

#undef I18N_KEY_PREFIX