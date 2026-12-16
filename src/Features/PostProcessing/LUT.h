#pragma once

#include "PostProcessFeature.h"

#include "Buffer.h"
#include "Utils/SceneBlend.h"

struct LUT : PostProcessFeature
{
	virtual inline std::string GetType() const override { return "LUT"; }
	virtual inline std::string GetDisplayName() const override { return T("feature.post_processing.lut.name", "LUT"); }
	virtual inline std::string GetDesc() const override { return T("feature.post_processing.lut.description", "Look-up table application."); }
	virtual inline bool DrawAfterColorGrading() const override { return true; }

	int LutType = -1;  // -1 - null, 0 - 1d, 2 - 3d in 2d, 3 - 3d

	std::string errMsg = "";
	std::string tempPath = "";
	/// Typed path per page (baseline, or one scene context) and the stored path it was filled from. The main menu and
	/// the Scene Manager window can both draw this page in one frame, so each page keeps its own edit.
	struct PagePath
	{
		std::string stored;
		std::string typed;
	};
	std::unordered_map<std::string, PagePath> pagePaths;
	/// Source of the last disk read, so scene applies reload only when the path or the packs it resolves against change.
	std::string attemptedPath;
	std::string attemptedPackId;
	std::vector<std::string> attemptedScenePackIds;

	struct Settings
	{
		std::string LutPath = "";
		float3 InputMin{ 0.f };
		float3 InputMax{ 1.f };
		float Strength = 1.f;
		int Mapping = 0;  // 1D LUTs only: 0 - luma, 1 - per channel
		/// Weather and time-of-day scene LUTs: each state's value is { "Path": ... }. LutPath takes the weight they leave.
		SceneBlend LutBlend;
	} settings;

	static constexpr size_t kBlendSlots = 4;

	struct alignas(16) LUTCB
	{
		float3 InputMin;
		float Strength;
		float3 InputMax;
		int LutType;
		float4 SlotWeights;
		int SlotTypes[kBlendSlots];
		float BaseWeight;
		float3 pad;
	};
	static_assert(sizeof(LUTCB) == 80, "LUTCB must match lut.ps.hlsl");
	eastl::unique_ptr<ConstantBuffer> lutCB = nullptr;

	eastl::unique_ptr<Texture2D> texLUT2D = nullptr;
	eastl::unique_ptr<Texture3D> texLUT3D = nullptr;

	struct LoadedLut
	{
		int type = -1;
		eastl::unique_ptr<Texture2D> tex2D;
		eastl::unique_ptr<Texture3D> tex3D;
		std::string error;
	};
	std::unordered_map<std::string, LoadedLut> blendCache;
	std::string blendCachePackId;
	std::vector<std::string> blendCacheScenePackIds;

	struct BlendSlot
	{
		const LoadedLut* lut = nullptr;
		float weight = 0.f;
	};
	/** @brief The heaviest loaded scene LUTs, at most kBlendSlots, keeping the blend's total weight. */
	std::vector<BlendSlot> ResolveBlendSlots();
	/** @brief Loads one LUT file, resolved against the enabled packs. On failure only error is set. */
	static LoadedLut LoadLutFile(const std::string& requestedPath);

	winrt::com_ptr<ID3D11PixelShader> lutPS = nullptr;

	virtual void SetupResources() override;
	virtual void ClearShaderCache() override;
	void CompileRasterShaders();

	virtual void RestoreDefaultSettings() override;
	virtual void LoadSettings(json&) override;
	virtual void SaveSettings(json&) override;
	void UpdateTexture();

	virtual void DrawSettings() override;
	void inline Clear()
	{
		LutType = -1;
		settings.LutPath = "";
		errMsg = "";
		attemptedPath.clear();
		if (texLUT2D)
			texLUT2D.reset();
		if (texLUT3D)
			texLUT3D.reset();
	}
	/** @brief Loads a LUT from a game-relative, absolute or active-pack-relative path. A failed load keeps the path. */
	void ReadTexture(std::string requestedPath);
	/** @brief Error text for a LUT file that cannot be loaded, or empty when its extension and existence check out. */
	static std::string ValidateLutFile(const std::filesystem::path& resolvedPath);

	virtual void Draw(TextureInfo&) override;
};
