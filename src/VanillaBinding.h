#pragma once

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
	void BindSkyResources(const RE::BSRenderPass* a_pass);

	/** @brief Binds the shared constant buffers and lighting resources the grass vertex shader reads. */
	void BindGrassResources();

	/** @brief Binds the instance lighting samplers and SRVs to the grass vertex shader or the culling shader. */
	void BindGrassLighting(bool a_compute);

	void BindDrawResources();
}
