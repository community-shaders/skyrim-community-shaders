#ifndef __RTGI_BVH_HLSLI__
#define __RTGI_BVH_HLSLI__

#include "RTGI/Common.hlsli"

static const uint BVH_STACK = 32;
static const uint MAX_STEPS = 4096;  // Never reached: no fault in the tree may hang the device

// Each thread its part. Reached far faster than arrays of a thread's own
groupshared uint2 GroupStacks[64 * BVH_STACK];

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

	static const uint BVH_INSTANCES = 1u << 16;
	static const uint INSTANCE_ALPHA_TESTED = 1;
	static const uint INSTANCE_SNOW = 2;

	StructuredBuffer<BvhNode> TopNodes : register(t0);
	StructuredBuffer<BvhInstance> Instances : register(t1);
	StructuredBuffer<BvhNode> Nodes : register(t2);
	StructuredBuffer<BvhTriangle> Triangles : register(t3);
	StructuredBuffer<uint> VertexColors : register(t4);

	struct Hit
	{
		float range;
		uint instance;
		uint primitive;  // Its triangle, counted over all meshes
		float2 barycentrics;
		bool frontFace;
		uint steps;
	};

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
	float3 HitColor(uint instance, uint primitive, float2 barycentrics)
	{
		uint first = Instances[instance].firstColor;
		uint vertices01 = Triangles[primitive].vertices01;
		uint3 c = uint3(VertexColors[first + (vertices01 & 0xFFFF)], VertexColors[first + (vertices01 >> 16)], VertexColors[first + Triangles[primitive].vertex2]);
		float3 w = float3(1.0 - barycentrics.x - barycentrics.y, barycentrics);
		float3 color = 0.0;
		[unroll] for (uint i = 0; i < 3; i++)
		{
			float3 v = float3(c[i] & 0xFF, (c[i] >> 8) & 0xFF, (c[i] >> 16) & 0xFF) / 255.0;
			color += w[i] * v * v;
		}
		return color;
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
		return normalize(n.x * instance.worldToObject[0].xyz + n.y * instance.worldToObject[1].xyz + n.z * instance.worldToObject[2].xyz);
	}

	// Walks both levels with one stack, from a node of the top one. seed keeps the holes in alpha tested surfaces the
	// same for a ray.
	bool Trace(uint root, float3 origin, float3 direction, float limit, bool anyHit, uint seed, out Hit hit)
	{
		hit = (Hit)0;
		hit.range = limit;
		bool found = false;

		// What is left to visit of a node: where its children lie, and in the low bits which of them the ray has yet
		// to go to, in its order. Above those, for nodes, which of the children are such, or that they are instances
		uint base = GroupThread * BVH_STACK;
		uint depth = 0;
		uint node = root;

		float3 o = origin, d = direction, inverse = InverseDirection(direction);
		uint octant = Octant(inverse);
		bool inside = false;  // In an instance, whose nodes lie above bottom on the stack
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
			uint entered = EnterChildren(n, o, inverse, hit.range);
			if ((entered & inner) && depth < BVH_STACK)
				GroupStacks[base + depth++] = uint2(n.firstNode, inner << 8 | Flip(entered & inner, octant));
			uint leaves = entered & ~inner;
			if (!inside) {
				// A leaf holds one instance here
				uint4 held = n.leaves.xxyy >> uint4(0, 16, 0, 16);
				uint filled = dot((held & 0x7) != 0 ? uint4(1, 4, 16, 64) : 0, 1) | dot((held & 0x700) != 0 ? uint4(2, 8, 32, 128) : 0, 1);
				leaves &= filled;
				if (leaves && depth < BVH_STACK)
					GroupStacks[base + depth++] = uint2(n.firstLeaf, BVH_INSTANCES | filled << 8 | Flip(leaves, octant));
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
				inside = false;
				o = origin;
				d = direction;
				inverse = InverseDirection(direction);
				octant = Octant(inverse);
			}
			if (depth == 0)
				break;
			uint2 group = GroupStacks[base + depth - 1];
			uint child = firstbitlow(group.y) ^ octant;
			uint before = countbits(group.y >> 8 & 0xFF & ((1u << child) - 1));
			if (group.y & 0xFF & (group.y - 1))
				GroupStacks[base + depth - 1].y = group.y & (group.y - 1);
			else
				depth--;
			node = group.x + before;
			if (group.y & BVH_INSTANCES) {
				instanceIndex = node;
				BvhInstance instance = Instances[instanceIndex];
				firstNode = instance.firstNode;
				firstTriangle = instance.firstTriangle;
				firstColor = instance.firstColor;
				flags = instance.flags;
				o = float3(dot(instance.worldToObject[0], float4(origin, 1.0)), dot(instance.worldToObject[1], float4(origin, 1.0)), dot(instance.worldToObject[2], float4(origin, 1.0)));
				d = float3(dot(instance.worldToObject[0].xyz, direction), dot(instance.worldToObject[1].xyz, direction), dot(instance.worldToObject[2].xyz, direction));
				inverse = InverseDirection(d);
				octant = Octant(inverse);
				inside = true;
				bottom = depth;
				node = 0;
			}
		}
		return found;
	}
}

#endif  // __RTGI_BVH_HLSLI__
