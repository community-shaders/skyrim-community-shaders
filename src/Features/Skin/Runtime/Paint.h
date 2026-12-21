#pragma once
#include "../Paint/LayerID.h"
namespace SkinPaint
{
	/// Check the runtime and loaded plugins at PostPostLoad, before shader cache validation.
	bool IsSupported();
	/// Register the optional RaceMenu bridge and co-save handler once SKSE plugins are loaded.
	void Install();
	/// Discard texture references and any queued work from the previous world.
	void Reset();
	/// Requeue the compute shader when Skin resources change.
	void Reload();
	/// Collect accepted changes and composite player tint masks before geometry setup.
	void Prepass(bool a_enabled);
	/// Supply either per-slot values or the player head's composited mask.
	void Bind(RE::BSRenderPass* a_pass, const std::optional<LayerID>& a_overlay, float4& a_params, winrt::com_ptr<ID3D11ShaderResourceView>& a_mask);
}
