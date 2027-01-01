struct VS_OUTPUT
{
	float4 Position: SV_POSITION;
	float2 TexCoord: TEXCOORD;
};

#ifdef PSHADER
#	include "Common/OrgResources.hlsli"

// SAMPLED_COPY: a filtered copy into a target of another size.
#	if defined(SAMPLED_COPY)
#		define COPY_HUDLESS_RESOURCES(X)            \
			X(SRV, Texture2D<float4>, ColorInput, 0) \
			X(SAMPLER, SamplerState, LinearSampler, 0)
#	else
#		define COPY_HUDLESS_RESOURCES(X) \
			X(SRV, Texture2D<float4>, ColorInput, 0)
#	endif
ORG_PUSH_BLOCK(COPY_HUDLESS_RESOURCES(ORG_HANDLE))
COPY_HUDLESS_RESOURCES(ORG_RESOURCE)

float4 main(VS_OUTPUT input) : SV_Target
{
#	if defined(SAMPLED_COPY)
	return ColorInput.SampleLevel(LinearSampler, input.TexCoord, 0);
#	else
	return ColorInput.Load(int3(input.Position.xy, 0));
#	endif
}

#endif
