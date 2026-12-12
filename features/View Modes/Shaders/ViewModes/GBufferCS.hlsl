// View Modes' Scene Buffers: decodes one deferred G-buffer target into something readable.
// The targets are the ones Lighting.hlsl writes (see its PS_OUTPUT) and DeferredCompositeCS reads;
// the decoding here mirrors theirs.

#include "Common/GBuffer.hlsli"
#include "ViewModes/ScreenPass.hlsli"

Texture2D<float4> Source : register(t1);

// Mirrors ViewModes::GBufferCB and ViewModes::GBufferView.
cbuffer GBufferParams : register(b1)
{
	row_major float4x4 CameraViewInverse;
	uint Mode;
	float MotionScaleMax;  // pixels of motion drawn as the top of the scale
	float2 pad0;
};

static const uint kAlbedo = 0;
static const uint kNormals = 1;
static const uint kRoughness = 2;
static const uint kMotion = 3;
static const uint kVertexAO = 4;
static const uint kSkinMask = 5;

[numthreads(8, 8, 1)] void main(uint3 dispatchID : SV_DispatchThreadID) {
	ViewModes::Pixel pixel;
	if (!ViewModes::GetPixel(dispatchID.xy, pixel))
		return;

	const float4 value = Source[pixel.coord];
	float3 color = ViewModes::NoDataColor;

	if (Mode == kAlbedo) {
		color = value.rgb;
	} else if (Mode == kNormals) {
		// Stored in view space; shown in world space so a direction keeps its colour as the camera turns.
		const float3 normalVS = GBuffer::DecodeNormal(value.xy);
		const float3 normalWS = normalize(mul(CameraViewInverse, float4(normalVS, 0.0)).xyz);
		color = normalWS * 0.5 + 0.5;
	} else if (Mode == kRoughness) {
		// NormalGlossiness.z holds glossiness, 1 - roughness.
		color = (1.0 - value.z).xxx;
	} else if (Mode == kMotion) {
		const float pixels = length(value.xy * ViewModes::RenderSize);
		color = pixels < 0.05 ? ViewModes::NoDataColor : ViewModes::Turbo(pixels / MotionScaleMax);
	} else if (Mode == kVertexAO) {
		// Masks2.x holds 1 - vertex AO.
		color = (1.0 - value.x).xxx;
	} else if (Mode == kSkinMask) {
		color = value.xxx;
	}

	ViewModes::Write(pixel.coord, color);
}
