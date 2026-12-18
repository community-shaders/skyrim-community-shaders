// What View Modes binds for every screen pass and texture view, and helpers for writing one.
// A feature's screen pass includes this file, binds its own inputs from t1 and b1, and calls
// ViewModes::Write for every pixel it colours. Guide: docs/development/view-modes.md.

#ifndef __VIEW_MODES_SCREEN_PASS_HLSLI__
#define __VIEW_MODES_SCREEN_PASS_HLSLI__

namespace ViewModes
{
	Texture2D<float> DepthTexture : register(t0);
	RWTexture2D<float4> Output : register(u0);

	// Mirrors ViewModes::FrameCB in src/Features/ViewModes.h.
	cbuffer Frame : register(b0)
	{
		// The main camera's camera-relative inverse view-projection: positions it gives are world
		// positions minus the camera position, the space Light Limit Fix stores lights in.
		row_major float4x4 CameraViewProjInverse;
		float CameraNear;
		float CameraFar;
		float Opacity;
		float pad0;
		uint2 RenderSize;
		uint2 pad1;
	};

	// Colours every view uses for the same meanings; mirrored in ViewModes.cpp for the legends.
	static const float3 SkyColor = float3(0.0, 0.0, 0.0);
	static const float3 NoDataColor = float3(0.35, 0.35, 0.35);

	/** One visible surface: where it is on screen and in the world. */
	struct Pixel
	{
		uint2 coord;
		float2 uv;          // 0..1 across the rendered image
		float depth;        // hardware depth, 0 at the near plane
		float viewDepth;    // distance along the view direction, in game units
		float3 positionWS;  // camera-relative world position
	};

	// Mirrors Color::TurboColormap in Common/Color.hlsli; copied so screen passes need no shared data includes.
	float3 Turbo(float x)
	{
		const float4 kRedVec4 = float4(0.13572138, 4.61539260, -42.66032258, 132.13108234);
		const float4 kGreenVec4 = float4(0.09140261, 2.19418839, 4.84296658, -14.18503333);
		const float4 kBlueVec4 = float4(0.10667330, 12.64194608, -60.58204836, 110.36276771);
		const float2 kRedVec2 = float2(-152.94239396, 59.28637943);
		const float2 kGreenVec2 = float2(4.27729857, 2.82956604);
		const float2 kBlueVec2 = float2(-89.90310912, 27.34824973);

		x = saturate(x);
		float4 v4 = float4(1.0, x, x * x, x * x * x);
		float2 v2 = v4.zw * v4.z;
		return float3(
			dot(v4, kRedVec4) + dot(v2, kRedVec2),
			dot(v4, kGreenVec4) + dot(v2, kGreenVec2),
			dot(v4, kBlueVec4) + dot(v2, kBlueVec2));
	}

	void Write(uint2 coord, float3 color)
	{
		Output[coord] = float4(color, Opacity);
	}

	/**
	 * Reads the surface at a thread's pixel. Returns false, having written the pixel already,
	 * when the thread is outside the image or the pixel shows sky.
	 */
	bool GetPixel(uint2 coord, out Pixel pixel)
	{
		pixel = (Pixel)0;
		if (any(coord >= RenderSize))
			return false;

		pixel.coord = coord;
		pixel.uv = (coord + 0.5) / RenderSize;
		pixel.depth = DepthTexture[coord];
		if (pixel.depth >= 1.0) {
			Write(coord, SkyColor);
			return false;
		}

		// Same reconstruction as DeferredCompositeCS.
		float4 positionWS = mul(CameraViewProjInverse, float4(2.0 * float2(pixel.uv.x, 1.0 - pixel.uv.y) - 1.0, pixel.depth, 1.0));
		pixel.positionWS = positionWS.xyz / positionWS.w;
		pixel.viewDepth = max(CameraNear * CameraFar / (CameraFar - pixel.depth * (CameraFar - CameraNear)), CameraNear);
		return true;
	}
}

#endif  // __VIEW_MODES_SCREEN_PASS_HLSLI__
