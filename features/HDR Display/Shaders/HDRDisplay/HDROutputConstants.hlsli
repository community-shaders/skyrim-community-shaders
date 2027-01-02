// The composite's constants. Included by HDROutputCS.hlsl and Features/HDRDisplay.h.
struct HDROutputConstants
{
	float paperWhite;           ///< Reference white brightness in nits
	float peakNits;             ///< Maximum display brightness in nits, capped to HDRDisplay::kAutoHDRMaxNits under AutoHDR
	float uiBrightness;         ///< UI brightness multiplier
	float isSceneLinear;        ///< 1.0 = Linear Lighting active, scene already linear
	float isMainOrLoadingMenu;  ///< 1.0 = main menu or loading screen active
	float omitUI;               ///< 1.0 = the scene alone, without UITex (HDRDisplayPasses::CleanComposite)
	float applyAutoHDR;         ///< 1.0 = expand SDR tonemap (Effects11 or PP SDR+AutoHDR) into HDR
	float omitScene;            ///< 1.0 = UITex over black (a Bink movie's frame)
};
