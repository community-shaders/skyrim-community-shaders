#include "GrassOptimizations.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/Holders.h"
#include "Snapshot/FrameCamera.h"

#include "GrassShared/GrassCapture.h"
#include "GrassShared/GrassFrame.h"

#include "Features/GrassCollision.h"
#include "Profiler.h"
#include "EnginePorts/Engine.h"
#include "EnginePorts/Tripwire/Tripwire.h"
#include "RenderGraph/Fatal.h"
#include "State.h"
#include "TruePBR.h"
#include "TruePBR/BSLightingShaderMaterialPBR.h"
#include "Utils/NativeHooks.h"
#include "Utils/VersionedRelocation.h"

#define I18N_KEY_PREFIX "feature.grass_optimizations."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	GrassOptimizations::Settings,
	FullDetailPixelSize,
	MinDensity,
	MeshCostBias,
	CostBiasStartDistance,
	InvisibleFadeCull,
	RenderDistanceOverride,
	EnableEdgeFade,
	EdgeFadeFraction,
	EnableOcclusionCulling,
	OcclusionDepthBias,
	OcclusionTightness,
	SimpleShadingPixelSize,
	CollisionDistance,
	EnableMeshLOD,
	EnableMidLOD,
	MidLODPixelSize,
	EnableFarLOD,
	FarLODPixelSize,
	MeshLODBandPixels)

void GrassOptimizations::LoadSettings(json& o_json)
{
	settings = o_json;
	PublishSettings();
}

void GrassOptimizations::SaveSettings(json& o_json)
{
	o_json = settings;
}

void GrassOptimizations::RestoreDefaultSettings()
{
	settings = {};
	PublishSettings();
}

void GrassOptimizations::PublishSettings()
{
	GrassShared::CullSettings published;
	published.FullDetailPixelSize = settings.FullDetailPixelSize;
	published.MinDensity = settings.MinDensity;
	published.MeshCostBias = settings.MeshCostBias;
	published.CostBiasStartDistance = settings.CostBiasStartDistance;
	published.InvisibleFadeCull = settings.InvisibleFadeCull;
	published.RenderDistanceOverride = settings.RenderDistanceOverride;
	published.EnableEdgeFade = settings.EnableEdgeFade;
	published.EdgeFadeFraction = settings.EdgeFadeFraction;
	published.EnableOcclusionCulling = settings.EnableOcclusionCulling;
	published.SimpleShadingPixelSize = settings.SimpleShadingPixelSize;
	published.OcclusionDepthBias = settings.OcclusionDepthBias;
	published.OcclusionTightness = settings.OcclusionTightness;
	published.CollisionDistance = settings.CollisionDistance;
	published.EnableMeshLOD = settings.EnableMeshLOD;
	published.EnableMidLOD = settings.EnableMidLOD;
	published.MidLODPixelSize = settings.MidLODPixelSize;
	published.EnableFarLOD = settings.EnableFarLOD;
	published.FarLODPixelSize = settings.FarLODPixelSize;
	published.MeshLODBandPixels = settings.MeshLODBandPixels;
	GrassShared::PublishSettings(published);
}

void GrassOptimizations::DrawSettings()
{
	ImGui::SeparatorText(T(TKEY("distance"), "Distance & Fade"));

	ImGui::SliderFloat(T(TKEY("render_distance_override"), "Grass Render Distance"), &settings.RenderDistanceOverride, 0.0f, 100000.0f, "%.0f");
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("render_distance_override_tooltip"),
							  "Max grass render distance in units. 0 = use the game's INI cap (fGrassStartFadeDistance + fGrassFadeRange). Any grass beyond the vanilla range or this range will be removed."));
	}

	ImGui::Checkbox(T(TKEY("edge_fade"), "Soften Grass Edge"), &settings.EnableEdgeFade);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("edge_fade_tooltip"),
							  "Applies a vanilla-style grass fade near the Grass Optimizations render limit. Adjust its width in Advanced."));
	}

	ImGui::Spacing();
	ImGui::SeparatorText(T(TKEY("density"), "Density"));

	Util::PercentageSlider(T(TKEY("min_density"), "Minimum Density"), &settings.MinDensity);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("min_density_tooltip"),
							  "The lowest density targeted by thinning."));
	}

	ImGui::Spacing();
	ImGui::SeparatorText(T(TKEY("performance"), "Performance"));

	Util::PercentageSlider(T(TKEY("mesh_cost_bias"), "Mesh Cost Bias"), &settings.MeshCostBias);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("mesh_cost_bias_tooltip"),
							  "Higher values thin grass meshes with more triangles earlier and shorten their draw distance. At 0%, mesh cost has no effect."));
	}

	ImGui::Checkbox(T(TKEY("occlusion_culling"), "Occlusion Culling"), &settings.EnableOcclusionCulling);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("occlusion_culling_tooltip"),
							  "Skips grass hidden behind rocks, buildings and NPCs. Depending on how much grass is not visible, this may cost more than its benefits. If you see grass flickering when moving, try disabling this. Terrain such as hills is not treated as an occluder when Terrain Blending is enabled, which reduces the benefit."));
	}

	ImGui::Checkbox(T(TKEY("enable_mesh_lod"), "Enable Mesh LOD"), &settings.EnableMeshLOD);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("enable_mesh_lod_tooltip"),
							  "Improves performance by swapping distant grass instances for a simpler LOD mesh, in two bands. Requires an LOD .nif per grass type at meshes\\LOD\\Grass\\<source-mesh-name>_LOD0.nif, plus an optional _LOD1.nif for the far band. Grass with no LOD mesh keeps its full mesh."));
	}

	ImGui::Spacing();
	if (ImGui::CollapsingHeader(T("menu.features.advanced", "Advanced"))) {
		ImGui::Spacing();
		ImGui::SeparatorText(T(TKEY("mesh_cost"), "Mesh Cost"));

		ImGui::SliderFloat(T(TKEY("cost_bias_start_distance"), "Cost Bias Start Distance"), &settings.CostBiasStartDistance, 0.0f, 20000.0f, "%.0f");
		if (auto _tt = Util::HoverTooltipWrapper()) {
			std::vector<std::string> tooltipLines = {
				T(TKEY("cost_bias_start_distance_tooltip"),
					"The bias starts at this distance and reaches full strength at twice this distance. Set to 0 to apply it everywhere."),
				Util::Units::FormatDistance(settings.CostBiasStartDistance)
			};
			Util::DrawMultiLineTooltip(tooltipLines);
		}

		ImGui::Spacing();
		ImGui::SeparatorText(T(TKEY("culling"), "Culling"));

		ImGui::BeginDisabled(!settings.EnableEdgeFade);
		Util::PercentageSlider(T(TKEY("edge_fade_width"), "Edge Fade Width"), &settings.EdgeFadeFraction, 0.0f, 100.0f, "%.1f %%", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("edge_fade_width_tooltip"),
								  "Percentage of the effective grass render distance covered by the edge fade. At 25%, the fade starts three quarters of the way to the render limit. At 0%, the edge fade is disabled."));
		}
		ImGui::EndDisabled();

		ImGui::SliderFloat(T(TKEY("invisible_fade_cull"), "Invisible Fade Cull"), &settings.InvisibleFadeCull, 0.0f, 0.5f, "%.2f");
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("invisible_fade_cull_tooltip"),
								  "Skip drawing grass whose transparency is below this threshold. Grass with a fade value of zero is completely invisible and thus is removed early for performance reasons."));
		}

		Util::PercentageSlider(T(TKEY("occlusion_bias"), "Occlusion Bias"), &settings.OcclusionDepthBias, 0.0f, 20.0f);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("occlusion_bias_tooltip"),
								  "How far behind an occluder grass must sit before Occlusion Culling removes it, as a percentage of the occluder's distance from the camera, so it behaves the same near and far. Raise this if grass disappears around the edges of rocks and hills, lower it to reclaim more performance. Has no effect unless Occlusion Culling is enabled."));
		}

		ImGui::SliderFloat(T(TKEY("occlusion_tightness"), "Occlusion Tightness"), &settings.OcclusionTightness, 0.25f, 1.0f, "%.2f");
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("occlusion_tightness_tooltip"),
								  "How small each grass instance is treated as when testing whether it is hidden. At 1.0 grass is culled only once its nearest point is hidden. Lower values shrink both its footprint and that test depth, culling more grass behind occluders for extra performance at the cost of more popping along the edges of rocks and hills. Only affects per-instance culling, never whole patches, and has no effect unless Occlusion Culling is enabled."));
		}

		ImGui::Spacing();
		ImGui::SeparatorText(T(TKEY("mesh_lod"), "Detail & LOD"));

		ImGui::SliderFloat(T(TKEY("full_detail_pixel_size"), "Full-Detail Pixel Size"), &settings.FullDetailPixelSize, 4.0f, 128.0f, "%.1f px");
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("full_detail_pixel_size_tooltip"),
								  "Instances whose on-screen radius is at or above this render at full density. Below it, density decreases toward Minimum Density as instances get smaller on screen. Increasing this setting starts thinning closer grass."));
		}

		ImGui::SliderFloat(T(TKEY("simple_shading_px"), "Simple Shading Below"), &settings.SimpleShadingPixelSize, 0.0f, 32.0f, "%.1f px");
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("simple_shading_px_tooltip"),
								  "Grass instances smaller than this size on screen will skip barely visible detail including contact shadows, specular highlights, and other complex grass visual elements. Zero disables this feature."));
		}

		ImGui::BeginDisabled(!settings.EnableMeshLOD);

		ImGui::Checkbox(T(TKEY("enable_mid_lod"), "Enable Middle LOD"), &settings.EnableMidLOD);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("enable_mid_lod_tooltip"),
								  "Swaps mid-distance grass to the _LOD0.nif mesh. With this off, grass stays on its full mesh until the far band takes over."));
		}

		ImGui::SliderFloat(T(TKEY("mid_lod_pixel_size"), "Middle LOD Pixel Size"), &settings.MidLODPixelSize, 1.0f, 64.0f, "%.1f px");
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("mid_lod_pixel_size_tooltip"),
								  "Instances whose on-screen radius is below this but above the Far LOD Pixel Size swap to the _LOD0.nif mesh."));
		}

		ImGui::Checkbox(T(TKEY("enable_far_lod"), "Enable Far LOD"), &settings.EnableFarLOD);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("enable_far_lod_tooltip"),
								  "Swaps the most distant grass to the _LOD1.nif mesh. Grass types without that file reuse their _LOD0.nif, so the far band still gets its own brightness."));
		}

		ImGui::SliderFloat(T(TKEY("far_lod_pixel_size"), "Far LOD Pixel Size"), &settings.FarLODPixelSize, 1.0f, 64.0f, "%.1f px");
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("far_lod_pixel_size_tooltip"),
								  "Instances whose on-screen radius is below this swap to the _LOD1.nif mesh. Values above the Middle LOD Pixel Size are clamped to it, since the far band is always the more distant of the two."));
		}

		ImGui::SliderFloat(T(TKEY("mesh_lod_band"), "Mesh LOD Transition Band"), &settings.MeshLODBandPixels, 0.0f, 16.0f, "%.1f px");
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("mesh_lod_band_tooltip"),
								  "The range of on-screen sizes over which a random amount of meshes are swapped out before completely transitioning to the next LOD. Applies to both transitions. A wider range results in a smoother transition."));
		}

		ImGui::EndDisabled();

		ImGui::Spacing();
		ImGui::SeparatorText(T(TKEY("collision"), "Collision"));

		ImGui::SliderFloat(T(TKEY("collision_distance"), "Collision Distance"), &settings.CollisionDistance, 0.0f, 8192.0f, "%.0f");
		if (auto _tt = Util::HoverTooltipWrapper()) {
			std::vector<std::string> tooltipLines = {
				T(TKEY("collision_distance_tooltip"),
					"Grass beyond this distance skips any collision detection. Zero disables collision on all grass. Requires the Grass Collision feature."),
				Util::Units::FormatDistance(settings.CollisionDistance)
			};
			Util::DrawMultiLineTooltip(tooltipLines);
		}
	}

	// The sliders edit the settings in place, so republish after every draw of the panel.
	PublishSettings();
}

bool GrassOptimizations::HasShaderDefine(RE::BSShader::Type shaderType)
{
	return shaderType == RE::BSShader::Type::Grass;
}

void GrassOptimizations::PostPostLoad()
{
	GrassShared::AddSink({ .model = &OnModel, .group = &OnGroup, .attached = &OnAttached, .removeGroup = &OnRemoveGroup, .remove = &OnRemove,
		// Optimized draws upload their own buffers.
		.ownsRecords = [] { return globals::features::grassOptimizations.OwnsGrass(); } });
	GrassShared::InstallCapture();
	Hooks::Install();
}

void GrassOptimizations::Reset()
{
	EndDrawPass();
	bucketStore.EndFrame();
	bucketStore.meshLibrary.CommitLoadedLODMeshes();
}

void GrassOptimizations::ClearShaderCache()
{
	cullCS = nullptr;
	cullCSFailed = false;
	bucketStore.meshLibrary.ClearShaderCache();
}

RE::NiDirectionalLight* GrassOptimizations::GetSunLight()
{
	auto* sceneNode = CS_ENGINE_READ(ShaderManagerState, RecordTime, globals::game::smState)->shadowSceneNode[0];
	auto* sun = sceneNode ? sceneNode->GetRuntimeData().sunLight : nullptr;
	return sun ? skyrim_cast<RE::NiDirectionalLight*>(sun->light.get()) : nullptr;
}

void GrassOptimizations::UpdateGrass(const RE::NiCamera* cam, const CullView& view)
{
	auto* ctx = globals::d3d::context;

	if (!OwnsGrass())
		return;

	if (!GetCullCS()) {
		ownsGrass.store(false, std::memory_order_release);
		DisableOptimizedDraws();
		return;
	}

	if (auto* grassManager = CS_ENGINE_READ(Data, RecordTime, RE::BGSGrassManager::GetSingleton()))
		Hooks::NiNode_OnVisible::grassRoot.store(grassManager->grassNode.get(), std::memory_order_relaxed);

	timeAccum += CS_ENGINE_READ(ShaderManagerState, RecordTime, globals::game::smState)->timerValues[1];
	prevTimeBase = timeBase;
	timeBase = CS_ENGINE_READ(ShaderManagerState, RecordTime, globals::game::smState)->timerValues[4] * 0.0016666667f * 6.2831802f;
	// The storm time steps with vanilla's float grass timer, so it is only as precise as that timer; the double wrap only keeps the shader argument small.
	globals::features::grassCollision.AdvanceStormTime(timeBase - prevTimeBase);

	const auto iniFloat = [](const char* name, float fallback) {
		auto* setting = RE::GetINISetting(name);
		return setting ? setting->GetFloat() : fallback;
	};

	static auto* fadeInSetting = CS_ENGINE_READ(Ini, RecordTime, RE::GetINISetting("fGrassFadeInTime:Grass"));
	const float fadeInTime = fadeInSetting ? fadeInSetting->GetFloat() : 0.0f;
	fadeInTimeRcp = fadeInTime > 0.0f ? 1.0f / fadeInTime : 1e6f;

	if (vanillaMaxDistance == 0.0f) {
		grassStartFadeDistance = iniFloat("fGrassStartFadeDistance:Grass", 6000.0f);
		vanillaMaxDistance = grassStartFadeDistance + iniFloat("fGrassFadeRange:Grass", 2000.0f);
	}

	maxGrassDistance = settings.RenderDistanceOverride > 0.0f ? settings.RenderDistanceOverride : vanillaMaxDistance;
	maxDistSq = maxGrassDistance * maxGrassDistance;

	// Start fading one frame early to avoid gaps when grass is replaced.
	bucketStore.BeginFrame({ settings.EnableMeshLOD, settings.EnableMidLOD, settings.EnableFarLOD, timeAccum - CS_ENGINE_READ(ShaderManagerState, RecordTime, globals::game::smState)->timerValues[1] });

	globals::profiler->BeginPass("GrassOptimizations::UploadPending");
	bucketStore.UploadPending(ctx);
	globals::profiler->EndPass();

	if (!cam) {
		DisableOptimizedDraws();
		return;
	}

	CullGrass(cam, view);
}

GrassOptimizations::GrassPassSetup GrassOptimizations::SetupGrassPass(RE::BSShader* shader, RE::BSRenderPass* pass)
{
	const auto* snapshot = ActiveSnapshot();
	if (const auto* group = snapshot ? snapshot->FindGroup(pass->geometry) : nullptr) {
		// Set up the first drawable bucket here. DrawInstanceTriShape handles the rest.
		const auto first = std::ranges::find_if(group->buckets, [this](const GrassBucket* bucket) { return IsBucketDrawable(*bucket); });
		if (first == group->buckets.end())
			return GrassPassSetup::kCovered;

		SetupOptimizedPass(**first);

		return GrassPassSetup::kOptimized;
	}

	// Restore material setup for draws that bypass optimized buckets.
	const auto* shaderProperty = pass->shaderProperty;
	if (loaded && shaderProperty && shaderProperty->material)
		Hooks::BSGrassShader_SetupMaterial::func(shader, static_cast<const RE::BSLightingShaderMaterialBase*>(shaderProperty->material));

	return GrassPassSetup::kNative;
}

void GrassOptimizations::SetupOptimizedPass(const GrassBucket& b)
{
	ID3D11Buffer* bucketCB = cullBucketCB->CB();
	UINT windowFirst = (b.cullSlot * kSlotBytes + kSlotMaterialOffset) / 16;
	UINT geometryNum = 32;

	ctx1->VSSetConstantBuffers1(2, 1, &bucketCB, &windowFirst, &geometryNum);
	ctx1->PSSetConstantBuffers1(2, 1, &bucketCB, &windowFirst, &geometryNum);

	// SetupGeometry applies sampler modes after the hook chain returns.
	CS_ENGINE_READ(ShadowState, Other, globals::game::shadowState)->SetPSTexture(0, b.drawResources.diffuseTexture->rendererTexture);

	// Canopy heights use bucket constants, while shader flags stay shared.
	globals::state->SetGrassFlags(b.drawResources.key.draw.sphereNormal, b.drawResources.key.draw.pbrMaterial);

	if (b.drawResources.key.draw.pbrMaterial) {
		TruePBR::SetGrassPBRTextures(static_cast<const BSLightingShaderMaterialPBR*>(b.drawResources.material.get()));
		UINT materialNum = 16;
		ctx1->PSSetConstantBuffers1(1, 1, &bucketCB, &windowFirst, &materialNum);
	}
}

void GrassOptimizations::DrawBucket(GrassBucket& b)
{
	// The draw takes its state from the engine's flush on DXVK's context. In graph mode that state stays in the engine's context handle.
	if (RenderGraph::Engine::GraphMode())
		RenderGraph::Fatal("Grass Optimizations", "an indirect grass draw ran in graph mode");
	auto* ctx = globals::d3d::context;
	const uint64_t vertexDesc = b.drawResources.key.vertexDesc;
	// The engine's buffers may be tripwire handles (CS_ORG_ENGINE_BUFFERS=1): DXVK's own context is given what they wrap.
	auto* meshVB = RenderGraph::Engine::Tripwire::Unwrap(b.drawResources.vertexBuffer.get());
	auto* indexB = RenderGraph::Engine::Tripwire::Unwrap(b.drawResources.indexBuffer.get());
	const UINT vertexStride = VertexStrideFromDesc(vertexDesc);
	if (!meshVB || !indexB || !vertexStride)
		return;

	// Profile the technique as one pass, closed by RestoreTechnique.
	if (!drawPassOpen && globals::profiler->IsActive()) {
		globals::profiler->BeginPass("GrassOptimizations::IndirectDraw");
		drawPassOpen = true;
	}

	auto& shadowState = CS_ENGINE_READ(ShadowState, RecordTime, globals::game::shadowState)->GetRuntimeData();
	static REL::Relocation<void (*)(uint32_t)> SetDirtyStates{ REL::RelocationID(75580, 77386) };
	if (shadowState.topology != REX::W32::D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST) {
		shadowState.topology = REX::W32::D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
		shadowState.stateUpdateFlags.set(RE::BSGraphics::ShaderFlags::DIRTY_PRIMITIVE_TOPO);
	}

	if (shadowState.vertexDesc != vertexDesc) {
		shadowState.vertexDesc = vertexDesc;
		shadowState.stateUpdateFlags.set(RE::BSGraphics::ShaderFlags::DIRTY_VERTEX_DESC);
	}

	// Only depth-writing draws contribute to the bucket's minimum alpha-test reference.
	if (shadowState.depthStencilDepthMode != RE::BSGraphics::DepthStencilDepthMode::kTestEqual) {
		const float alphaTestRef = shadowState.alphaTestEnabled ? std::max(0.0f, shadowState.alphaTestRef) : 0.0f;
		b.alphaTestRef = b.alphaTestRefKnown ? std::min(b.alphaTestRef, alphaTestRef) : alphaTestRef;
		b.alphaTestRefKnown = true;
	}

	// Bind material textures together instead of committing each slot separately.
	constexpr uint32_t kMaterialTextureBits = 0xFF;
	const uint32_t materialTextures = shadowState.PSResourceModifiedBits & kMaterialTextureBits;
	shadowState.PSResourceModifiedBits &= ~kMaterialTextureBits;

	if (leanCommitReady && shadowState.alphaTestRef == committedAlphaTestRef)
		shadowState.stateUpdateFlags.reset(RE::BSGraphics::ShaderFlags::DIRTY_ALPHA_TEST_REF);

	const bool leanCommit = leanCommitReady && shadowState.stateUpdateFlags.underlying() == 0 && !shadowState.PSResourceModifiedBits &&
	                        !shadowState.PSSamplerModifiedBits && globals::state->permutationData == globals::state->permutationDataPrevious;
	if (!leanCommit) {
		SetDirtyStates(0);
		committedAlphaTestRef = shadowState.alphaTestRef;
		leanCommitReady = true;
	}
	if (materialTextures) {
		const uint32_t firstTexture = std::countr_zero(materialTextures);
		const uint32_t textureCount = std::bit_width(materialTextures) - firstTexture;
		// The engine's slots can hold tripwire handles (its textures and targets): DXVK's own context is given what they wrap.
		std::array<ID3D11ShaderResourceView*, 7> views{};
		for (uint32_t i = 0; i < textureCount; ++i)
			views[i] = RenderGraph::Engine::Tripwire::Unwrap(reinterpret_cast<ID3D11ShaderResourceView*>(shadowState.PSTexture[firstTexture + i]));
		ctx->PSSetShaderResources(firstTexture, textureCount, views.data());
	}

	// Share complexity and canopy constants across LOD tiers.
	ID3D11Buffer* bucketCB = cullBucketCB->CB();
	UINT bucketFirst = b.cullSlot * (kSlotBytes / 16);
	UINT bucketNum = 16;
	ctx1->VSSetConstantBuffers1(13, 1, &bucketCB, &bucketFirst, &bucketNum);

	bool bindSharedViews = true;
	for (uint32_t tier = 0; tier < kTierCount; ++tier) {
		ID3D11Buffer* vertexBuffer = meshVB;
		ID3D11Buffer* indexBuffer = indexB;
		UINT stride = vertexStride;

		if (tier) {
			const auto* lod = b.lodMeshes[tier - 1];
			if (!lod)
				continue;

			vertexBuffer = lod->vertexBuffer;
			indexBuffer = lod->indexBuffer;
			stride = lod->vertexStride;

			if (shadowState.vertexDesc != lod->vertexDesc) {
				shadowState.vertexDesc = lod->vertexDesc;
				shadowState.stateUpdateFlags.set(RE::BSGraphics::ShaderFlags::DIRTY_VERTEX_DESC);
				SetDirtyStates(0);
			}
		}

		// A zero-stride instance stream satisfies the input layout while the shader reads cull records.
		ID3D11Buffer* vbs[2] = { vertexBuffer, vertexBuffer };
		const UINT strides[2] = { stride, 0 };
		const UINT offsets[2] = { 0, 0 };
		ctx->IASetIndexBuffer(indexBuffer, DXGI_FORMAT_R16_UINT, 0);
		ctx->IASetVertexBuffers(0, 2, vbs, strides, offsets);

		// The engine does not track VS resources, so only the record SRV changes between tiers.
		ID3D11ShaderResourceView* instanceViews[4] = { bucketStore.cullOutput.compactedSRVs[tier].get(), bucketStore.InstancePoolSRV(), bucketStore.GroupPoolSRV(), b.complexSRV };
		ctx->VSSetShaderResources(2, std::exchange(bindSharedViews, false) ? 4 : 1, instanceViews);

		ctx->DrawIndexedInstancedIndirect(bucketStore.arguments->resource.get(), (b.cullSlot * kTierCount + tier) * kArgsStride);
	}
}

void GrassOptimizations::EndDrawPass()
{
	leanCommitReady = false;
	if (std::exchange(drawPassOpen, false))
		globals::profiler->EndPass();
}

void GrassOptimizations::Hooks::BSGrassShader_RestoreTechnique::thunk(RE::BSShader* This, std::uint32_t technique)
{
	globals::features::grassOptimizations.EndDrawPass();
	func(This, technique);
}

void GrassOptimizations::OnModel(RE::BSMultiStreamInstanceTriShape* shape, const char* modelPath)
{
	if (auto& self = globals::features::grassOptimizations; self.OwnsGrass() && shape && modelPath)
		self.bucketStore.RegisterModel(shape, modelPath);
}

void GrassOptimizations::OnGroup(RE::BSMultiStreamInstanceTriShape* shape, uint32_t group)
{
	globals::features::grassOptimizations.bucketStore.CaptureEngineGroup(shape, group);
}

void GrassOptimizations::OnAttached()
{
	globals::features::grassOptimizations.bucketStore.CaptureQueuedGroups();
}

void GrassOptimizations::OnRemoveGroup(RE::BSMultiStreamInstanceTriShape* shape, uint32_t group, [[maybe_unused]] uint64_t seq)
{
	globals::features::grassOptimizations.bucketStore.RemoveEngineGroup(shape, group);
}

void GrassOptimizations::OnRemove(RE::BSMultiStreamInstanceTriShape* shape, [[maybe_unused]] uint64_t seq)
{
	globals::features::grassOptimizations.bucketStore.StageRemoval(shape);
}

void GrassOptimizations::Hooks::NiNode_OnVisible::thunk(RE::NiNode* This, RE::NiCullingProcess* process, std::int32_t alphaGroupIndex)
{
	auto& self = globals::features::grassOptimizations;
	// Drawcall Limit Fix culls and draws grass itself; the engine's shape list must stay whole for it to withhold.
	if (This != grassRoot.load(std::memory_order_relaxed) || !self.OwnsGrass() || GrassShared::DclfOwned())
		return func(This, process, alphaGroupIndex);

	// Preserve the engine's zero-radius visibility gate.
	if (std::bit_cast<std::uint32_t>(This->worldBound.radius) == 0 && !This->GetFlags().any(RE::NiAVObject::Flag::kAlwaysDraw))
		return;

	// Prefer the main view, with a fallback when it stops visiting the grass root.
	const auto frame = globals::state->frameCount;
	const bool mainView = process->camera && process->camera == CS_ENGINE_READ(Camera, CapturePoint, RE::Main::WorldRootCamera());
	if (mainView)
		mainViewVisitFrame.store(frame, std::memory_order_relaxed);

	const bool queueOptimized = mainView || frame - mainViewVisitFrame.load(std::memory_order_relaxed) > 2;

	// Draw bucket proxies instead of traversing native grass shapes.
	const auto* snapshot = self.bucketStore.GetCullSnapshot();
	if (queueOptimized && snapshot) {
		for (const auto& group : snapshot->proxyGroups)
			process->AppendVirtual(*group.proxy, alphaGroupIndex);
	}
}

void GrassOptimizations::Hooks::BSGrassShader_SetupGeometry::thunk(RE::BSShader* This, RE::BSRenderPass* a2, std::uint32_t flags)
{
	// Drawcall Limit Fix owns grass this frame: no update and no sampler override; only the engine's own setup runs. Without this
	// frame's cull, a pass it does not withhold takes the engine's draw (HasCurrentCull).
	if (GrassShared::DclfOwned()) {
		func(This, a2, flags);
		return;
	}

	auto& self = globals::features::grassOptimizations;

	auto* graphicsState = CS_ENGINE_READ(GraphicsState, CapturePoint, globals::game::graphicsState);
	const auto frame = globals::state->frameCount;
	if (self.lastFrame != frame) {
		const auto* cam = CS_ENGINE_READ(Camera, CapturePoint, RE::Main::WorldRootCamera());

		constexpr uint32_t mainDepthRenderFlags = 0x21;
		const bool mainDepth = flags == mainDepthRenderFlags &&
		                       globals::game::shadowState->GetRuntimeData().depthStencil == RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN;

		const bool mainPass = mainDepth || globals::state->inWorld;
		if (mainPass) {
			// Use the camera selected for this draw with its matching PerFrame data.
			if (const auto* accumulator = *CS_ENGINE_READ(ShaderManagerState, CapturePoint, globals::game::currentAccumulator.get()); accumulator && accumulator->camera)
				cam = accumulator->camera;
		}

		RE::BSGraphics::CameraStateData* worldCamera = nullptr;
		if (!mainPass && cam) {
			worldCamera = graphicsState->FindCameraDataCache(cam, true);
			if (!worldCamera)
				worldCamera = graphicsState->FindCameraDataCache(cam, false);
		}

		const auto* worldEye = worldCamera ? worldCamera->GetPosAdjust() : nullptr;
		const bool usePerFrame = mainPass || !cam || IsMainCameraPerFrame(worldEye ? *worldEye : cam->world.translate);

		if (usePerFrame) {
			self.mainCameraFrame = frame;
			const auto& frameBuffer = Snapshot::FrameCamera::Main();
			const auto& posAdjust = frameBuffer.GetCameraPosAdjust();

			self.UpdateGrass(cam, { { posAdjust.x, posAdjust.y, posAdjust.z }, frameBuffer.GetCameraViewProj() });
			self.lastFrame = frame;
		} else if (worldEye && frame - self.mainCameraFrame > 2) {
			if (const auto* view = worldCamera->GetViewData()) {
				// PerFrame stores ViewData's view-projection matrix transposed.
				self.UpdateGrass(cam, { *worldEye, view->viewProjMat.Transpose() });
				self.lastFrame = frame;
			}
		}
	}

	func(This, a2, flags);

	auto* shadowState = CS_ENGINE_READ(ShadowState, CapturePoint, globals::game::shadowState);
	shadowState->SetPSTextureAddressMode(0, RE::BSGraphics::TextureAddressMode::kClampSClampT);
	shadowState->SetPSTextureFilterMode(0, RE::BSGraphics::TextureFilterMode::kAnisotropic);
}

void GrassOptimizations::Hooks::BSGrassShader_SetupMaterial::thunk(RE::BSShader* This, const RE::BSLightingShaderMaterialBase* material)
{
	if (!globals::features::grassOptimizations.loaded)
		func(This, material);
}

void GrassOptimizations::Hooks::DrawVanilla(RE::BSMultiStreamInstanceTriShape* geometry)
{
	auto& self = globals::features::grassOptimizations;
	// Native draws invalidate the cached bucket state.
	self.leanCommitReady = false;

	auto* ctx = globals::d3d::context;
	auto& groups = geometry->GetMultiStreamTrishapeRuntimeData().instanceGroups;

	if (auto& cb = self.vanillaDrawCB) {
		ID3D11Buffer* marker = cb->CB();
		ctx->VSSetConstantBuffers(13, 1, &marker);
	}

	for (auto* curInstanceGroup : groups) {
		if (!curInstanceGroup || !curInstanceGroup->isVisible || !curInstanceGroup->vertexBuffer)
			continue;

		auto* vertexBuffer = curInstanceGroup->vertexBuffer;
		// In the graph modes a draw that gets here is a gap: the engine's context reports it, and drops it.
		if (!vertexBuffer->buffer && !RenderGraph::Engine::GraphMode()) {
			if (!vertexBuffer->m_data)
				continue;

			// CPU-only captures need a native buffer after optimized drawing is disabled.
			D3D11_BUFFER_DESC desc{};
			desc.ByteWidth = static_cast<UINT>(vertexBuffer->byteWidth);
			desc.Usage = D3D11_USAGE_DEFAULT;
			desc.BindFlags = D3D11_BIND_VERTEX_BUFFER;
			const D3D11_SUBRESOURCE_DATA data{ vertexBuffer->m_data, 0, 0 };
			winrt::com_ptr<ID3D11Buffer> buffer;
			if (FAILED(globals::d3d::device->CreateBuffer(&desc, &data, buffer.put())))
				continue;

			Util::SetResourceName(buffer.get(), "GrassOptimizations::NativeInstances");
			vertexBuffer->buffer = reinterpret_cast<REX::W32::ID3D11Buffer*>(buffer.detach());
		}

		static REL::Relocation<void (*)(RE::BSGraphics::Renderer*, RE::BSGraphics::TriShape*, uint32_t, uint32_t, uint32_t, RE::BSGraphics::VertexDesc, RE::BSGraphics::VertexBuffer*)> DrawInstancedTriShape{ REL::RelocationID(75479, 77265) };
		DrawInstancedTriShape(CS_ENGINE_READ(Renderer, RecordTime, globals::game::renderer), geometry->GetGeometryRuntimeData().rendererData, 0, geometry->GetTrishapeRuntimeData().triangleCount, curInstanceGroup->instanceCount, geometry->GetGeometryRuntimeData().vertexDesc, curInstanceGroup->vertexBuffer);
	}
}

void GrassOptimizations::Hooks::DrawInstanceTriShape::thunk(RE::BSRenderPass*, RE::BSMultiStreamInstanceTriShape* geometry)
{
	auto& self = globals::features::grassOptimizations;
	const auto* snapshot = self.ActiveSnapshot();

	if (const auto* group = snapshot ? snapshot->FindGroup(geometry) : nullptr) {
		bool first = true;

		for (auto* bucket : group->buckets) {
			if (!self.IsBucketDrawable(*bucket))
				continue;

			if (!std::exchange(first, false))
				self.SetupOptimizedPass(*bucket);

			self.DrawBucket(*bucket);
		}

	} else {
		DrawVanilla(geometry);
	}
}

void GrassOptimizations::Hooks::Install()
{
	auto& trampoline = SKSE::GetTrampoline();

	// The instance capture hooks (shape dtor, AddGroup, RemoveGroup, the GID buffer and file thunks and LoadGrassType) are GrassShared's.
	stl::write_vfunc<0x34, NiNode_OnVisible>(RE::VTABLE_NiNode[0]);

	stl::write_vfunc<0x6, BSGrassShader_SetupGeometry>(RE::VTABLE_BSGrassShader[0]);
	stl::write_vfunc<0x4, BSGrassShader_SetupMaterial>(RE::VTABLE_BSGrassShader[0]);
	stl::write_vfunc<0x3, BSGrassShader_RestoreTechnique>(RE::VTABLE_BSGrassShader[0]);

	std::uint8_t patch[] = { 0x4C, 0x89, 0xF2 };  // mov rdx, r14
	REL::safe_write(REL::RelocationID(100847, 107637).address() + REL::Relocate(0x660, 0x648), patch, sizeof(patch));
	stl::write_thunk_call<DrawInstanceTriShape>(REL::RelocationID(100847, 107637).address() + REL::Relocate(0x663, 0x64B));
	NativeHooks::ReplacedBy<NiNode_OnVisible, BSGrassShader_SetupGeometry, BSGrassShader_SetupMaterial, BSGrassShader_RestoreTechnique, DrawInstanceTriShape>(
		"the grass draws (Features/Grass)");
	trampoline.write_branch<5>(REL::RelocationID(100847, 107637).address() + REL::Relocate(0x668, 0x650), REL::RelocationID(100847, 107637).address() + REL::Relocate(0x759, 0x73A));

	// Skip mapping the vanilla dynamic fade buffer.
	if (REL::Module::IsAE()) {
		trampoline.write_branch<5>(
			REL::RelocationID(99996, 106685).address() + Util::VersionedRelocation::Select(0x595, 0x595, 0x6A2),
			REL::RelocationID(99996, 106685).address() + Util::VersionedRelocation::Select(0x6C6, 0x6C6, 0x7D6));
	} else {
		REL::safe_write(REL::RelocationID(99996, 106685).address() + 0x54D, REL::NOP5);
	}

	logger::info("[GRASS OPTIMIZATIONS] Installed hooks");
}

bool GrassOptimizations::RegisterHolders()
{
	Snapshot::Holders::Register({ .name = "Grass.RetiredProxies", .bound = Snapshot::Holders::Bound::Frame, .side = Snapshot::Holders::Side::Render,
		.count = [] { return Snapshot::Holders::Count{ .items = globals::features::grassOptimizations.bucketStore.RetiredProxyCount() }; },
		.holds = "a grass bucket's proxy shape reference, retired this frame" });
	Snapshot::Holders::Register({ .name = "Grass.Shapes", .bound = Snapshot::Holders::Bound::Record, .side = Snapshot::Holders::Side::Any,
		.count = [] { return Snapshot::Holders::Count{ .items = globals::features::grassOptimizations.bucketStore.ShapeCount() }; },
		.holds = "a registered grass shape (keyed by its engine pointer)" });
	return true;
}

namespace
{
	[[maybe_unused]] const bool g_grassOptimizationsHolders = GrassOptimizations::RegisterHolders();
}
