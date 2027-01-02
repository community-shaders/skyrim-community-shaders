// Drawn by EnginePorts/ImageSpace, with the FrameBuffer the engine's draw had bound.
#define ORG_SHARED_CONSTANTS
#define ORG_SHARED_FRAMEBUFFER_AT PerGeometryAt
#include "Common/OrgEngineConstants.hlsli"
#include "Common/OrgResources.hlsli"
#if defined(ORG_LOADED_SOURCE)
// t0 is a loaded texture (the book's page), read by the heap index the pass's latch holds (SourcesAt).
#	define ISCOPY_ORG_RESOURCES(X) X(SHARED, ConstantBuffer, Shared, 0) X(SAMPLER, SamplerState, ImageSampler, 0) X(LATCH, OrgEngineConstantsAt, PerGeometryAt, 2) X(LATCH, OrgEngineSourcesAt, SourcesAt, 3)
#else
#	define ISCOPY_ORG_RESOURCES(X) X(SHARED, ConstantBuffer, Shared, 0) X(SRV, Texture2D<float4>, ImageTex, 0) X(SAMPLER, SamplerState, ImageSampler, 0) X(LATCH, OrgEngineConstantsAt, PerGeometryAt, 2)
#endif
ORG_PUSH_BLOCK(ISCOPY_ORG_RESOURCES(ORG_HANDLE))
ISCOPY_ORG_RESOURCES(ORG_RESOURCE)

#include "Common/DummyVSTexCoord.hlsl"
#include "Common/FrameBuffer.hlsli"

typedef VS_OUTPUT PS_INPUT;

struct PS_OUTPUT
{
	float4 Color: SV_Target0;
};

#if defined(PSHADER)
#	if defined(ORG_LOADED_SOURCE)
static Texture2D<float4> ImageTex = ResourceDescriptorHeap[OrgEngineSource(SourcesAt, 0)];
#	endif

PS_OUTPUT main(PS_INPUT input)
{
	PS_OUTPUT psout;

	float2 screenPosition = FrameBuffer::GetDynamicResolutionAdjustedScreenPosition(input.TexCoord);
	psout.Color = ImageTex.Sample(ImageSampler, screenPosition);
#	if defined(ORG_HDR_UI)
	// The HDR composite reads the alpha as how much of the scene the interface hides, and this copy covers the screen.
	psout.Color.w = 1.0;
#	endif

	return psout;
}
#endif
