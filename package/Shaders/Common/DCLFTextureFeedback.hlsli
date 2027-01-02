#ifndef __DCLF_TEXTURE_FEEDBACK_DEPENDENCY_HLSL__
#define __DCLF_TEXTURE_FEEDBACK_DEPENDENCY_HLSL__

// Texture streaming's feedback (EnginePorts/Textures/TextureFeedback.h), for pixel stages that test depth before shading. The footprint is
// log2 of the UV one pixel covers, which the worker turns into each texture's mip. One pixel in 64 writes, on a pattern that moves each
// frame. A word keeps the finest value of its epoch (the pattern's 64 frames), with the epoch in its high 16 bits. A write lost to a
// race comes back on a later frame.

#include "Common/DeviceRef.hlsli"
#include "Common/SharedData.hlsli"

// Take the UV's derivatives before branching on it.
bool DCLFTextureFeedbackPixel(uint2 a_pixel)
{
	// FrameCount stays 0 without temporal AA, and the epochs must move.
	const uint frame = SharedData::FrameCountAlwaysActive;
	const bool chosen = ((a_pixel.x + frame) & 7u) == 0u && ((a_pixel.y + (frame >> 3)) & 7u) == 0u;
#if defined(DCLF_FOLIAGE_LIGHT)
	return chosen;  // a compute stage has no helper lanes
#else
	return chosen && !IsHelperLane();
#endif
}

// a_tenancy moves the epochs of the slot's present user past those of the users before it (TextureFeedback::TenancyOf), so the worker and
// this stage both take a past user's word for an old one.
void DCLFReportTexture(DeviceRef a_buffer, uint a_slot, uint a_tenancy, float2 a_dx, float2 a_dy)
{
	if (DeviceRefIsNull(a_buffer))
		return;
	const float major = max(dot(a_dx, a_dx), dot(a_dy, a_dy)), minor = min(dot(a_dx, a_dx), dot(a_dy, a_dy));
	// Anisotropic filtering reads the mip of the minor axis, within its ratio (16).
	const float covered = max(minor, major / 256.0);
	// A UV that stays the same across the surface says nothing of the resolution, and would ask for all of it.
	if (covered <= 1e-16)
		return;
	const float footprint = 0.5 * log2(covered) + SharedData::MipBias;
	const uint value = min(uint(max(footprint + 32.0, 0.0) * 256.0), 0xFFFFu);
	const uint epoch = ((SharedData::FrameCountAlwaysActive >> 6) + a_tenancy) % 0xFFFFu + 1u;  // TextureFeedback::EpochOf: 1 to 0xFFFF, so a zero word is empty
	const uint packed = (epoch << 16) | value;
	const DeviceRef word = DeviceRefAdd(a_buffer, 4 * a_slot);
	const uint held = DeviceLoad(uint, word, 4);
	// Every lane's ref names the frame's one buffer. A store through a per-lane descriptor never ends on AMD's GCN Vulkan driver for a helper
	// lane its IsHelperLane misses (DeviceRefUniformRWBuffer).
	if ((held >> 16) != epoch || packed < held)
		DeviceStoreUniform(uint, word, packed);
}

#endif  // __DCLF_TEXTURE_FEEDBACK_DEPENDENCY_HLSL__
