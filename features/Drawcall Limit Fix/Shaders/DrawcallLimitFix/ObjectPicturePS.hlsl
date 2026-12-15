// Drawcall Limit Fix. The capture's object picture: the draw, the triangle and the depth of each pixel. It runs with the Z-prepass's
// vertex stages over the finished depth, testing EQUAL.

// The plain draws' push data (DCLFPushData in Common/DCLFObjects.hlsli). The vertex stages leave this word alone.
cbuffer DCLFPushData : register(b190)
{
	uint DrawIndex : packoffset(c4.y);  // ObjectPicture.cpp, kPicturePushDraw
};

[earlydepthstencil] uint4 main(float4 position : SV_POSITION, uint primitive : SV_PrimitiveID) : SV_Target0
{
	return uint4(DrawIndex + 1, primitive, asuint(position.z), 0);
}
