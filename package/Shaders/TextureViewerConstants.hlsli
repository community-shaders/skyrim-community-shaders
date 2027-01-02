// Included by TextureViewer.cs.hlsl and Menu/TextureViewer.cpp.
struct ViewConstants
{
	uint4 Tile;    // the tile's left edge in the output, its width and height, 1 to filter a 2D texture
	uint4 Source;  // mip, slice (an array's, a volume's or a cube's face), channel (0 for RGB, then R, G, B, A), 1 to divide GBA by R
	float4 Range;  // the values shown black and white, and for a PQ picture its paper white in nits, else 0
};
