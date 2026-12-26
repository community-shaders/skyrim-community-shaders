#ifndef __RTGI_BVH_HLSLI__
#define __RTGI_BVH_HLSLI__

#include "RTGI/Common.hlsli"

static const uint BVH_STACK = 32;
static const uint MAX_STEPS = 4096;  // Never reached: no fault in the tree may hang the device

// Each thread its part. Reached far faster than arrays of a thread's own. The less it takes, the more groups run at once
groupshared uint GroupStacks[64 * BVH_STACK];

namespace RTGI
{
	static uint GroupThread;  // Which of at most 64 this one is: for the shader to set

	// The bounds of up to eight children, in steps of a power of two from the node's own corner. Those that are
	// nodes follow each other from firstNode, and what the others hold does from firstLeaf
	struct BvhNode
	{
		float3 origin;
		uint scale;  // The exponents of the steps, 8 bits each, and above them which children are nodes
		uint firstNode;
		uint firstLeaf;
		uint2 leaves;  // 8 bits a child: how many triangles or instances it holds, and from bit 3 on how far after firstLeaf
		uint3 low[2];  // 8 bits a child
		uint3 high[2];
	};

	struct BvhTriangle
	{
		float3 v0;
		float3 e1;
		float3 e2;
		uint vertices01;
		uint vertex2;
	};

	struct BvhInstance
	{
		float4 worldToObject[3];
		uint firstNode;
		uint firstTriangle;
		uint firstColor;
		uint flags;
	};

	static const uint INSTANCE_ALPHA_TESTED = 1;
	static const uint INSTANCE_SNOW = 2;             // From bit 6 on how far up a face must look for it, and from bit 16 on its color, unless it glows
	static const uint INSTANCE_SNOW_WHOLE = 0x8000;  // The mesh does not say where it lies
	static const uint INSTANCE_WATER = 4;            // From bit 16 on how many units of it hide what lies beneath, and from bits 6 and 11 on how it does so
	static const uint INSTANCE_GLOWS = 8;            // From bit 16 on its place in GlowColors
	static const uint INSTANCE_EFFECT = 32;          // It only adds light to what lies behind it, and does not end a ray
	static const uint INSTANCE_GLOW_ALONE = 16;      // Its glow does not take on its color

	StructuredBuffer<BvhNode> TopNodes : register(t0);
	StructuredBuffer<BvhInstance> Instances : register(t1);
	StructuredBuffer<BvhNode> Nodes : register(t2);
	StructuredBuffer<BvhTriangle> Triangles : register(t3);
	StructuredBuffer<uint> VertexColors : register(t4);
	StructuredBuffer<float4> GlowColors : register(t23);  // As the game has them now. w: how far after a mesh's colors those of its glow map lie, 0 without one

	struct Hit
	{
		float range;
		uint instance;
		uint primitive;  // Its triangle, counted over all meshes
		float2 barycentrics;
		bool frontFace;
		uint steps;
		float surface;  // Where the ray went into water, past range if it did not
		uint water;     // The instance it went into
		float effect;   // Where the ray went through an effect, past range if it did not. Of several it is the brightest
		uint effectInstance;
		float3 effectColor;
	};

	bool UnderWater(Hit hit)
	{
		return hit.surface <= hit.range;
	}

	// How far through the water the ray went, of the way at which nothing beneath is left to see (x), and how much of
	// that the water hides by there (y), as where the game draws it
	float2 WaterDepth(Hit hit)
	{
		if (!UnderWater(hit))
			return 0.0;
		if (hit.instance == hit.water)
			return 1.0;
		static const float RANGE_STEPS = 24.0, POWER_STEPS = 8.0;
		uint flags = Instances[hit.water].flags;
		float depth = saturate((hit.range - hit.surface) / max(float(flags >> 16), 1.0));
		float clear = saturate((1.0 - depth) * RANGE_STEPS / max(float(flags >> 6 & 0x1F), 1.0));
		return float2(depth, 1.0 - pow(clear, max(float(flags >> 11 & 0x1F), 1.0) / POWER_STEPS));
	}

	float4 Bytes(uint v)
	{
		return (v >> uint4(0, 8, 16, 24)) & 0xFF;
	}

	// Which of its children a ray enters before limit, a bit each
	uint EnterChildren(BvhNode node, float3 origin, float3 inverse, float limit)
	{
		float3 corner = (node.origin - origin) * inverse;
		float3 size = asfloat(((node.scale >> uint3(0, 8, 16)) & 0xFF) << 23) * inverse;
		bool3 backwards = inverse < 0.0;
		uint entered = 0;
		[unroll] for (uint four = 0; four < 2; four++)
		{
			uint3 near = backwards ? node.high[four] : node.low[four], far = backwards ? node.low[four] : node.high[four];
			float4 enter = max(max(corner.x + size.x * Bytes(near.x), corner.y + size.y * Bytes(near.y)), max(corner.z + size.z * Bytes(near.z), 0.0));
			float4 leave = min(min(corner.x + size.x * Bytes(far.x), corner.y + size.y * Bytes(far.y)), min(corner.z + size.z * Bytes(far.z), limit));
			// Rounding must not lose a flat box
			entered |= dot(enter <= leave * 1.000001 ? uint4(1, 2, 4, 8) : 0, 1) << (4 * four);
		}
		return entered;
	}

	// The children lie in a node by the corner they are towards. With the axes flipped along which a ray goes
	// backwards, it comes to them in the order of their bits
	uint Octant(float3 inverse)
	{
		return dot(inverse < 0.0 ? uint3(1, 2, 4) : 0, 1);
	}

	uint Flip(uint children, uint octant)
	{
		children = octant & 1 ? (children & 0x55) << 1 | (children >> 1 & 0x55) : children;
		children = octant & 2 ? (children & 0x33) << 2 | (children >> 2 & 0x33) : children;
		return octant & 4 ? (children & 0x0F) << 4 | children >> 4 : children;
	}

	uint LeafByte(uint2 leaves, uint child)
	{
		return leaves[child / 4] >> (8 * (child % 4)) & 0xFF;
	}

	float3 InverseDirection(float3 d)
	{
		return 1.0 / (abs(d) < 1e-12 ? (d >= 0.0 ? 1e-12 : -1e-12) : d);
	}

	// Stored as a square root
	float3 UnpackColor(uint packed)
	{
		float3 v = float3(packed & 0xFF, (packed >> 8) & 0xFF, (packed >> 16) & 0xFF) / 255.0;
		return v * v;
	}

	float3 VertexColor(uint first, uint primitive, float2 barycentrics)
	{
		uint vertices01 = Triangles[primitive].vertices01;
		uint3 c = uint3(VertexColors[first + (vertices01 & 0xFFFF)], VertexColors[first + (vertices01 >> 16)], VertexColors[first + Triangles[primitive].vertex2]);
		float3 w = float3(1.0 - barycentrics.x - barycentrics.y, barycentrics);
		float3 color = 0.0;
		[unroll] for (uint i = 0; i < 3; i++)
		{
			color += w[i] * UnpackColor(c[i]);
		}
		return color;
	}

	// How much of what the game projects on a mesh its vertices let through
	float VertexAlpha(uint first, uint primitive, float2 barycentrics)
	{
		uint vertices01 = Triangles[primitive].vertices01;
		uint3 c = uint3(VertexColors[first + (vertices01 & 0xFFFF)], VertexColors[first + (vertices01 >> 16)], VertexColors[first + Triangles[primitive].vertex2]);
		return dot(float3(c >> 24) / 255.0, float3(1.0 - barycentrics.x - barycentrics.y, barycentrics));
	}

	float3 HitColor(uint instance, uint primitive, float2 barycentrics)
	{
		return VertexColor(Instances[instance].firstColor, primitive, barycentrics);
	}

	// The share an alpha test leaves of the part of a triangle around a point
	float Coverage(uint firstColor, uint index, float2 barycentrics)
	{
		uint part = barycentrics.x > 0.5 ? 1 : (barycentrics.y > 0.5 ? 2 : (barycentrics.x + barycentrics.y < 0.5 ? 0 : 3));
		return ((VertexColors[firstColor - 1 - index] >> (part * 8)) & 0xFF) / 255.0;
	}

	// The normal of the face, towards its front
	float3 HitNormal(Hit hit)
	{
		float3 n = cross(Triangles[hit.primitive].e1, Triangles[hit.primitive].e2);
		BvhInstance instance = Instances[hit.instance];
		if (instance.flags & INSTANCE_WATER)
			return float3(0.0, 0.0, 1.0);
		return normalize(n.x * instance.worldToObject[0].xyz + n.y * instance.worldToObject[1].xyz + n.z * instance.worldToObject[2].xyz);
	}

	// Walks both levels with one stack. seed keeps the holes in alpha tested surfaces the same for a ray.
	bool Trace(float3 origin, float3 direction, float limit, bool anyHit, uint seed, out Hit hit)
	{
		hit = (Hit)0;
		hit.range = limit;
		hit.surface = hit.effect = 3e38;
		hit.effectColor = 0.0;
		bool found = false;

		// What is left to visit of a node: in the low bits which of its children the ray has yet to go to, in its
		// order, above those which of them lie there, and from bit 16 on where. A bit in instances for each that holds such
		uint base = GroupThread * BVH_STACK;
		uint depth = 0, instances = 0;
		uint node = 0;

		float3 o = origin, d = direction, inverse = InverseDirection(direction);
		uint octant = Octant(inverse);
		bool inside = false;  // In an instance, whose nodes lie above bottom on the stack
		bool passes = false;  // Through all of it
		uint bottom = 0;
		uint instanceIndex = 0, firstNode = 0, firstTriangle = 0, firstColor = 0, flags = 0;

		[loop] while (hit.steps < MAX_STEPS)
		{
			hit.steps++;
			BvhNode n;
			if (inside)
				n = Nodes[firstNode + node];
			else
				n = TopNodes[node];
			uint inner = n.scale >> 24;
			uint entered = passes ? 0 : EnterChildren(n, o, inverse, hit.range);
			if ((entered & inner) && depth < BVH_STACK) {
				instances &= ~(1u << depth);
				GroupStacks[base + depth++] = n.firstNode << 16 | inner << 8 | Flip(entered & inner, octant);
			}
			uint leaves = entered & ~inner;
			if (!inside) {
				// A leaf holds one instance here
				uint4 held = n.leaves.xxyy >> uint4(0, 16, 0, 16);
				uint filled = dot((held & 0x7) != 0 ? uint4(1, 4, 16, 64) : 0, 1) | dot((held & 0x700) != 0 ? uint4(2, 8, 32, 128) : 0, 1);
				leaves &= filled;
				if (leaves && depth < BVH_STACK) {
					instances |= 1u << depth;
					GroupStacks[base + depth++] = n.firstLeaf << 16 | filled << 8 | Flip(leaves, octant);
				}
			} else {
				[loop] while (leaves)
				{
					uint child = firstbitlow(leaves);
					leaves &= leaves - 1;
					uint leaf = LeafByte(n.leaves, child);
					uint first = firstTriangle + n.firstLeaf + (leaf >> 3);
					uint count = leaf & 7;
					[loop] for (uint i = 0; i < count; i++)
					{
						hit.steps++;
						uint primitive = first + i;
						float3 v0 = Triangles[primitive].v0, e1 = Triangles[primitive].e1, e2 = Triangles[primitive].e2;
						float3 p = cross(d, e2);
						float determinant = dot(e1, p);
						float scale = 1.0 / determinant;
						float3 s = o - v0;
						float u = dot(s, p) * scale;
						float3 q = cross(s, e1);
						float v = dot(d, q) * scale;
						float t = dot(e2, q) * scale;
						if (determinant == 0.0 || !(u >= 0.0 && v >= 0.0 && u + v <= 1.0 && t >= 0.0 && t < hit.range))
							continue;
						// By its vertices, as several leaves may hold a triangle
						if ((flags & INSTANCE_ALPHA_TESTED) && Coverage(firstColor, primitive - firstTriangle, float2(u, v)) <= HashFloat(seed ^ Hash(Triangles[primitive].vertices01 ^ Triangles[primitive].vertex2 << 16)))
							continue;
						// What lies beneath shows through
						if (flags & INSTANCE_WATER) {
							if (t < hit.surface) {
								hit.surface = t;
								hit.water = instanceIndex;
							}
							continue;
						}
						if (flags & INSTANCE_EFFECT) {
							// Smoke and faint glows stand around a fire and must not hide it
							float3 color = GlowColors[flags >> 16].rgb * VertexColor(firstColor, primitive, float2(u, v));
							if (dot(color, 1.0) > dot(hit.effectColor, 1.0)) {
								hit.effect = t;
								hit.effectInstance = instanceIndex;
								hit.effectColor = color;
							}
							continue;
						}
						found = true;
						hit.range = t;
						hit.instance = instanceIndex;
						hit.primitive = primitive;
						hit.barycentrics = float2(u, v);
						hit.frontFace = determinant > 0.0;
					}
				}
				if (anyHit && found)
					break;
			}
			if (inside && depth == bottom) {
				inside = passes = false;
				o = origin;
				d = direction;
				inverse = InverseDirection(direction);
				octant = Octant(inverse);
			}
			if (depth == 0)
				break;
			uint top = depth - 1, group = GroupStacks[base + top];
			uint child = firstbitlow(group) ^ octant;
			uint before = countbits(group >> 8 & 0xFF & ((1u << child) - 1));
			if (group & 0xFF & (group - 1))
				GroupStacks[base + top] = group & (group - 1);
			else
				depth--;
			node = (group >> 16) + before;
			if (instances >> top & 1) {
				instanceIndex = node;
				BvhInstance instance = Instances[instanceIndex];
				firstNode = instance.firstNode;
				firstTriangle = instance.firstTriangle;
				firstColor = instance.firstColor;
				flags = instance.flags;
				// Water matters only to the rays that look down on it, and neither it nor an effect takes light away
				passes = ((flags & INSTANCE_WATER) && direction.z >= 0.0) || ((flags & (INSTANCE_WATER | INSTANCE_EFFECT)) && anyHit);
				o = float3(dot(instance.worldToObject[0], float4(origin, 1.0)), dot(instance.worldToObject[1], float4(origin, 1.0)), dot(instance.worldToObject[2], float4(origin, 1.0)));
				d = float3(dot(instance.worldToObject[0].xyz, direction), dot(instance.worldToObject[1].xyz, direction), dot(instance.worldToObject[2].xyz, direction));
				inverse = InverseDirection(d);
				octant = Octant(inverse);
				inside = true;
				bottom = depth;
				node = 0;
			}
		}
		// Deep water is all there is to see, except from inside of something solid
		if (UnderWater(hit)) {
			BvhInstance water = Instances[hit.water];
			if (!found || (hit.frontFace && hit.range - hit.surface >= float(water.flags >> 16))) {
				found = true;
				hit.range = hit.surface;
				hit.instance = hit.water;
				hit.primitive = water.firstTriangle;
				hit.barycentrics = 0.0;
				hit.frontFace = true;
			}
		}
		return found;
	}
}

#endif  // __RTGI_BVH_HLSLI__
