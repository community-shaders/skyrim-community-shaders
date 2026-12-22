#pragma once

struct ID3D11ShaderResourceView;

namespace RE
{
	class BSRenderPass;
}

namespace VanillaBinding
{
	/** Which of the shared constant buffers BindSharedConstantBuffers binds. */
	enum class SharedBuffers
	{
		All,       ///< PS b4-b6 (Permutation, SharedData, FeatureData) and CS b5-b6.
		DataOnly,  ///< PS and CS b5-b6 only, for passes that own PS b4 (Post Processing's Composite).
	};

	/** @brief Binds the shared constant buffers at the slots the shaders declare them on. */
	void BindSharedConstantBuffers(SharedBuffers a_buffers = SharedBuffers::All);
	void BindSceneDepth();

	/**
	 * @brief The scene depth view BindSceneDepth last bound at PS t17 (Util::GetCurrentSceneDepthSRV(true) then). Render thread.
	 * Graph passes that read what t17 holds take it from here, not from the D3D11 context.
	 */
	ID3D11ShaderResourceView* LastSceneDepth();
	void BindSkyResources(const RE::BSRenderPass* a_pass);
	void BindDrawResources();
}
