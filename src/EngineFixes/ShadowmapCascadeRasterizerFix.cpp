#include "ShadowmapCascadeRasterizerFix.h"

#include "ShadowCascadeCacheFix.h"
#include "Utils/NativeHooks.h"

void ShadowmapRasterizerFix::Install()
{
	// This function is called once per cascade to begin the updating and rendering process
	stl::write_thunk_call<BSShadowDirectionalLight_RenderShadowmaps_RenderCascade>(REL::RelocationID(101495, 108489).address() + REL::Relocate(0xC6, 0xC6));
	NativeHooks::ReplacedBy<BSShadowDirectionalLight_RenderShadowmaps_RenderCascade>("the sun cascades' pipelines, which hold their bias");

	gRasterStates = reinterpret_cast<RasterStateArray*>(REL::RelocationID(524748, 411363).address());
}

void ShadowmapRasterizerFix::BSShadowDirectionalLight_RenderShadowmaps_RenderCascade::thunk(RE::BSShadowDirectionalLight* light, void* a_descriptor, void* arg2, uint32_t flags)
{
	auto& descriptor = *static_cast<RE::BSShadowLight::ShadowmapDescriptor*>(a_descriptor);
	// A reused cascade keeps last frame's depth: nothing to draw or clear.
	if (ShadowCascadeCacheFix::TrySkipCascade(light, descriptor, *static_cast<uint32_t*>(arg2)))
		return;

	// The descriptor names the cascade being drawn, so a skipped cascade cannot shift the states of the rest
	const auto index = descriptor.shadowmapIndex;
	const uint cascade = std::min<uint>(index, maxCascades - 1);

	// Clone from the engine's own states, never from a table that already holds a cascade's bias
	static bool backedUp = false;
	if (!backedUp) {
		std::memcpy(backupGameRasterStates, *gRasterStates, sizeof(RasterStateArray));
		backedUp = true;
	}

	static bool cloned[maxCascades] = {};
	if (!cloned[cascade]) {
		CloneRasterStates(&backupGameRasterStates, cascade);
		cloned[cascade] = true;
	}

	// The engine rebinds the raster state only when it is marked dirty; without the flag the
	// previous cascade's (or the scene's) bias can stay bound
	std::memcpy(*gRasterStates, shadowmapRasterStates[cascade], sizeof(RasterStateArray));
	globals::game::stateUpdateFlags->set(RE::BSGraphics::DIRTY_RASTER_DEPTH_BIAS);

	func(light, a_descriptor, arg2, flags);
	ShadowCascadeCacheFix::CascadeDrawn(light, descriptor);

	std::memcpy(*gRasterStates, backupGameRasterStates, sizeof(RasterStateArray));
	globals::game::stateUpdateFlags->set(RE::BSGraphics::DIRTY_RASTER_DEPTH_BIAS);
}

void ShadowmapRasterizerFix::GetUpdatedRasterDesc(D3D11_RASTERIZER_DESC& outputDesc, ShadowMapRasterizerDescriptor shadowmapDesc)
{
	outputDesc.DepthBias = shadowmapDesc.rasterDepthBias;
	outputDesc.DepthBiasClamp = shadowmapDesc.rasterDepthBiasClamp;
	outputDesc.SlopeScaledDepthBias = shadowmapDesc.rasterSlopeScaleBias;
}

// Since state objects are shared globally across the pipeline we make duplicate arrays that cover the same range of states the game does
void ShadowmapRasterizerFix::CloneRasterStates(RasterStateArray* inputArray, int cascade)
{
	for (int fill = 0; fill < 2; fill++) {
		for (int cull = 0; cull < 3; cull++) {
			for (int depth = 0; depth < 12; depth++) {
				for (int scissor = 0; scissor < 2; scissor++) {
					if (auto* gRasterizer = (*inputArray)[fill][cull][depth][scissor]) {
						D3D11_RASTERIZER_DESC desc{};
						gRasterizer->GetDesc(&desc);

						GetUpdatedRasterDesc(desc, cascadeDescriptors[cascade]);

						DX::ThrowIfFailed(globals::d3d::device->CreateRasterizerState(&desc, &shadowmapRasterStates[cascade][fill][cull][depth][scissor]));
					}
				}
			}
		}
	}
}