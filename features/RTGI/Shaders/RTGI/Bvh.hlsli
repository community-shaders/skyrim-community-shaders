#ifndef __RTGI_BVH_HLSLI__
#define __RTGI_BVH_HLSLI__

#include "Common/SharedData.hlsli"
#include "RTGI/Common.hlsli"

static const uint BVH_STACK = 32;
static const uint MAX_STEPS = 4096;  // Never reached by a valid tree. Keeps a broken one from hanging the GPU

// One stack per thread of the group. Groupshared memory is much faster here than an indexable array per thread, but its
// size limits how many groups run at once
groupshared uint GroupStacks[64 * BVH_STACK];

namespace RTGI
{
	static uint GroupThread;  // SV_GroupIndex, below 64. The shader must set it

	// Eight children with bounds quantised to 8 bits, relative to the node's origin. Inner children are consecutive from
	// firstNode, and the contents of leaves from firstLeaf. Mirrors RTGIScene::BvhNode
	struct BvhNode
	{
		float3 origin;
		uint scale;  // Exponent of the quantisation step per axis, 8 bits each, then a mask of the inner children
		uint firstNode;
		uint firstLeaf;
		uint2 leaves;  // 8 bits per child: number of primitives, and from bit 3 their offset from firstLeaf
		uint3 low[2];  // 8 bits per child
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

	static const uint ROOM_SHIFT = 24;

	struct BvhInstance
	{
		float4 worldToObject[3];
		uint firstNode;  // And from ROOM_SHIFT the object's room, 0 without one
		uint firstTriangle;
		uint firstSample;
		uint flags;
	};

	// Mirrors InstanceFlags in SceneBvh.h
	static const uint INSTANCE_HOLLOW = 1;           // Alpha tested or two-sided: it has no inside, and its coverage is tested
	static const uint INSTANCE_SNOW = 2;             // Bits 6-14: smallest normal.z with snow. Bits 16-31: snow colour, unless it glows
	static const uint INSTANCE_SNOW_WHOLE = 0x8000;  // No vertex mask: snow on every upward face
	static const float DYNAMIC_REACH = 3500.0;       // Units around the camera within which the dynamic BVH has objects. Mirrors kReach in SceneTracker::Place
	static const uint INSTANCE_WATER = 4;            // Bits 16-31: depth in units at which it is opaque. Bits 6-10 and 11-15: range and power of the falloff
	static const uint INSTANCE_GLOWS = 8;            // Bits 16-31: index into GlowColors
	static const uint INSTANCE_EFFECT = 32;          // Adds its light but does not end a ray
	static const uint INSTANCE_ONE_SIDED = 64;       // Only in the dynamic BVH, whose instances have no snow
	static const uint INSTANCE_PANE = 128;           // Window that lets the sun in. Not on instances with snow
	static const uint INSTANCE_GLOW_ALONE = 16;      // Its glow is not multiplied by its albedo

	StructuredBuffer<BvhNode> TopNodes : register(t0);
	StructuredBuffer<BvhInstance> Instances : register(t1);
	StructuredBuffer<BvhNode> Nodes : register(t2);
	StructuredBuffer<BvhTriangle> Triangles : register(t3);
	// A material is baked to four samples per triangle: the three corners and the centre. Element 2 * i of an instance holds
	// the colours of triangle i as square roots, with the alpha test's coverage in the top byte. Element 2 * i + 1 holds
	// the sine of the normal's tilt along the triangle's first edge and across it, as signed bytes, then the mask of
	// projected snow. A glow map's colours follow, with one element per triangle. Water only has a deep and a shallow colour
	StructuredBuffer<uint4> Samples : register(t4);
#if defined(BOTH_SCENES)
	// Shaders that trace both scenes use the dynamic BVH while Dynamic is set
	StructuredBuffer<BvhNode> DynamicTopNodes : register(t33);
	StructuredBuffer<BvhInstance> DynamicInstances : register(t34);
	static bool Dynamic = false;
#endif
	StructuredBuffer<float4> GlowColors : register(t23);  // Current emissive colours. w: for effects their EffectKind, else the offset of the glow map's samples from the mesh's, 0 without one

	BvhInstance LoadInstance(uint index)
	{
#if defined(BOTH_SCENES)
		BvhInstance instance;
		if (Dynamic)
			instance = DynamicInstances[index];
		else
			instance = Instances[index];
		return instance;
#else
		return Instances[index];
#endif
	}

	uint RoomOf(uint index)
	{
		return LoadInstance(index).firstNode >> ROOM_SHIFT;
	}

	BvhNode LoadTopNode(uint index)
	{
#if defined(BOTH_SCENES)
		BvhNode node;
		if (Dynamic)
			node = DynamicTopNodes[index];
		else
			node = TopNodes[index];
		return node;
#else
		return TopNodes[index];
#endif
	}

	struct Hit
	{
		float range;
		uint instance;
		uint primitive;  // Index into Triangles
		float2 barycentrics;
		bool frontFace;
		uint steps;
		float surface;  // Distance at which the ray entered water, beyond range if it did not
		uint water;     // Instance of that water
		uint waterTriangle;
		float effect;  // Distance of the brightest effect the ray passed through, beyond range without one
		uint effectInstance;
		float3 effectColor;
	};

	bool UnderWater(Hit hit)
	{
		return hit.surface <= hit.range;
	}

	// x: distance through the water relative to its opaque depth. y: opacity at that distance, by the game's falloff
	float2 WaterDepth(Hit hit)
	{
		if (!UnderWater(hit))
			return 0.0;
		if (hit.instance == hit.water)
			return 1.0;
		static const float RANGE_STEPS = 24.0, POWER_STEPS = 8.0;  // Mirrors kRangeSteps and kPowerSteps in SceneTracker.cpp
		uint flags = LoadInstance(hit.water).flags;
		float depth = saturate((hit.range - hit.surface) / float(flags >> 16));
		float clear = saturate((1.0 - depth) * RANGE_STEPS / float(flags >> 6 & 0x1F));
		return float2(depth, 1.0 - pow(clear, float(flags >> 11 & 0x1F) / POWER_STEPS));
	}

	float4 Bytes(uint v)
	{
		return (v >> uint4(0, 8, 16, 24)) & 0xFF;
	}

	// Mask of the children a ray enters before limit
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

	// Most trees assign the child slots by octant, see RTGIScene::BvhNode. Flipping the axes along which the ray's direction
	// is negative turns the slot order into front to back order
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
	uint PackColor(float3 color)
	{
		uint3 q = uint3(sqrt(saturate(color)) * 255.0 + 0.5);
		return q.x | q.y << 8 | q.z << 16;
	}

	float3 UnpackColor(uint packed)
	{
		float3 v = Bytes(packed).rgb / 255.0;
		return v * v;
	}

	// Weights of a triangle's four samples. Linear within each of the three parts between two corners and the centre
	float4 SampleWeights(float2 barycentrics)
	{
		float3 corners = float3(1.0 - barycentrics.x - barycentrics.y, barycentrics);
		float least = min(corners.x, min(corners.y, corners.z));
		return float4(corners - least, 3.0 * least);
	}

	// Byte of each of the four samples
	float4 SampleByte(uint4 samples, uint place)
	{
		return float4(samples >> (8 * place) & 0xFF) / 255.0;
	}

	float3 BlendColor(uint4 samples, float4 weights)
	{
		float4 red = SampleByte(samples, 0), green = SampleByte(samples, 1), blue = SampleByte(samples, 2);
		return float3(dot(red * red, weights), dot(green * green, weights), dot(blue * blue, weights));
	}

	uint4 HitSamples(Hit hit, uint surface)
	{
		BvhInstance instance = LoadInstance(hit.instance);
		return Samples[instance.firstSample + 2 * (hit.primitive - instance.firstTriangle) + surface];
	}

	float3 HitColor(Hit hit)
	{
		return BlendColor(HitSamples(hit, 0), SampleWeights(hit.barycentrics));
	}

	// Mask of projected snow
	float HitSnow(Hit hit)
	{
		return dot(SampleByte(HitSamples(hit, 1), 2), SampleWeights(hit.barycentrics));
	}

	// Normal of the triangle that a ray hit, on the side of the ray
	float3 HitPlane(Hit hit, float3 direction)
	{
		BvhInstance instance = LoadInstance(hit.instance);
		float3 n = cross(Triangles[hit.primitive].e1, Triangles[hit.primitive].e2);
		n = normalize(n.x * instance.worldToObject[0].xyz + n.y * instance.worldToObject[1].xyz + n.z * instance.worldToObject[2].xyz);
		return dot(n, direction) > 0.0 ? -n : n;
	}

	// Normal of the water that a ray entered, on the side that faces up in the mesh's own space
	float3 WaterNormal(Hit hit)
	{
		BvhInstance water = LoadInstance(hit.water);
		float3 n = cross(Triangles[hit.waterTriangle].e1, Triangles[hit.waterTriangle].e2);
		n *= n.z < 0.0 ? -1.0 : 1.0;
		return normalize(n.x * water.worldToObject[0].xyz + n.y * water.worldToObject[1].xyz + n.z * water.worldToObject[2].xyz);
	}

	// Baked normal of the front face in world space
	float3 HitNormal(Hit hit)
	{
		BvhInstance instance = LoadInstance(hit.instance);
		float3 normal;
		[branch] if (instance.flags & INSTANCE_WATER)
		{
			normal = WaterNormal(hit);
		}
		else
		{
			float3 face = normalize(cross(Triangles[hit.primitive].e1, Triangles[hit.primitive].e2)), along = normalize(Triangles[hit.primitive].e1);
			uint4 samples = HitSamples(hit, 1);
			float4 weights = SampleWeights(hit.barycentrics);
			float2 tilt = float2(dot(float4(int4(samples << 24) >> 24), weights), dot(float4(int4(samples << 16) >> 24), weights)) / 127.0;
			float3 n = along * tilt.x + cross(face, along) * tilt.y + face * sqrt(saturate(1.0 - dot(tilt, tilt)));
			normal = normalize(n.x * instance.worldToObject[0].xyz + n.y * instance.worldToObject[1].xyz + n.z * instance.worldToObject[2].xyz);
		}
		return normal;
	}

	// Emitted light
	float3 HitGlow(Hit hit, float3 albedo)
	{
		BvhInstance instance = LoadInstance(hit.instance);
		float4 glow = 0.0;
		[branch] if (instance.flags & INSTANCE_GLOWS)
		{
			glow = GlowColors[instance.flags >> 16];
			[branch] if (glow.w > 0.0)
				glow.rgb *= BlendColor(Samples[instance.firstSample + uint(glow.w) + hit.primitive - instance.firstTriangle], SampleWeights(hit.barycentrics)) * SharedData::linearLightingSettings.glowmapMult;
		}
		return instance.flags & INSTANCE_GLOW_ALONE ? glow.rgb : glow.rgb * albedo;
	}

	// Set for the dynamic BVH. Its rays pass through back faces that the game does not draw. The probes' rays hit
	// them, to detect probes inside geometry
	static bool CullBackFaces = false;

	// Everything but effects and water is ignored up to this distance, as the ray is known to hit nothing before
	static float EmptyUntil = 0.0;

	// Shadow rays pass front faces this close to their end, as a lamp's own mesh surrounds its light. A wall right behind a
	// lamp still blocks rays from the next room, which meet the back of the shell around the light
	static float LampClearance = 0.0;

	// Traverses both levels with one stack. Alpha tested triangles are hit with a probability of their coverage, derived
	// from seed
	bool Trace(float3 origin, float3 direction, float limit, bool anyHit, uint seed, out Hit hit)
	{
		hit = (Hit)0;
		hit.range = limit;
		hit.surface = hit.effect = 3e38;
		bool found = false;

		// Stack entry: bits 0-7 children still to visit in ray order, bits 8-15 all children of that kind, bits 16-31 the
		// index of the first. A bit in instances marks the entries that refer to instances instead of nodes
		uint base = GroupThread * BVH_STACK;
		uint depth = 0, instances = 0;
		uint node = 0;

		float3 o = origin, d = direction, inverse = InverseDirection(direction);
		uint octant = Octant(inverse);
		bool inside = false;  // Traversing an instance, whose stack entries start at bottom
		bool passes = false;  // The ray ignores this instance
		uint bottom = 0;
		uint instanceIndex = 0, firstNode = 0, firstTriangle = 0, firstSample = 0, flags = 0;

		[loop] while (hit.steps < MAX_STEPS)
		{
			hit.steps++;
			BvhNode n;
			if (inside)
				n = Nodes[firstNode + node];
			else
				n = LoadTopNode(node);
			uint inner = n.scale >> 24;
			uint entered = passes ? 0 : EnterChildren(n, o, inverse, hit.range);
			if ((entered & inner) && depth < BVH_STACK) {
				instances &= ~(1u << depth);
				GroupStacks[base + depth++] = n.firstNode << 16 | inner << 8 | Flip(entered & inner, octant);
			}
			uint leaves = entered & ~inner;
			if (!inside) {
				// Top level leaves hold one instance each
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
						if (anyHit && determinant > 0.0 && t > limit - LampClearance)
							continue;
						if (CullBackFaces && determinant < 0.0 && (flags & INSTANCE_ONE_SIDED))
							continue;
						if (t < EmptyUntil && !(flags & (INSTANCE_EFFECT | INSTANCE_WATER)))
							continue;
						// Hashes the vertices, not the index: spatial splits can duplicate a triangle
						if ((flags & INSTANCE_HOLLOW) && dot(SampleByte(Samples[firstSample + 2 * (primitive - firstTriangle)], 3), SampleWeights(float2(u, v))) <= HashFloat(seed ^ Hash(Triangles[primitive].vertices01 ^ Triangles[primitive].vertex2 << 16)))
							continue;
						// Only records the surface and continues to the ground. Water is only hit on the side that faces up
						if (flags & INSTANCE_WATER) {
							if (t < hit.surface && (e1.x * e2.y - e1.y * e2.x) * determinant > 0.0) {
								hit.surface = t;
								hit.water = instanceIndex;
								hit.waterTriangle = primitive;
							}
							continue;
						}
						if (flags & INSTANCE_EFFECT) {
							// Keeps the brightest in front of the nearest hit so far, so that smoke and faint glows do not replace a fire
							float3 color = GlowColors[flags >> 16].rgb * BlendColor(Samples[firstSample + 2 * (primitive - firstTriangle)], SampleWeights(float2(u, v)));
							if (any(color > 0.0) && (hit.effect >= hit.range || dot(color, 1.0) > dot(hit.effectColor, 1.0))) {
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
				BvhInstance instance = LoadInstance(instanceIndex);
				firstNode = instance.firstNode & ((1u << ROOM_SHIFT) - 1);
				firstTriangle = instance.firstTriangle;
				firstSample = instance.firstSample;
				flags = instance.flags;
				// Water, effects and window panes do not block shadow rays
				passes = anyHit && ((flags & (INSTANCE_WATER | INSTANCE_EFFECT)) || (flags & (INSTANCE_PANE | INSTANCE_SNOW)) == INSTANCE_PANE);
				passes = passes || (EmptyUntil >= limit && !(flags & (INSTANCE_EFFECT | INSTANCE_WATER)));
				o = float3(dot(instance.worldToObject[0], float4(origin, 1.0)), dot(instance.worldToObject[1], float4(origin, 1.0)), dot(instance.worldToObject[2], float4(origin, 1.0)));
				d = float3(dot(instance.worldToObject[0].xyz, direction), dot(instance.worldToObject[1].xyz, direction), dot(instance.worldToObject[2].xyz, direction));
				inverse = InverseDirection(d);
				octant = Octant(inverse);
				inside = true;
				bottom = depth;
				node = 0;
			}
		}
		// The water's surface becomes the hit if nothing is below it, or if the ground is beyond the water's opaque
		// depth. Back faces stay the hit, as they show that a probe is inside geometry
		if (UnderWater(hit)) {
			BvhInstance water = LoadInstance(hit.water);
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

	// Whether a ray started within an object. Leaves, tents and other sheets have no inside
	bool IsInside(Hit hit)
	{
		return !hit.frontFace && !(LoadInstance(hit.instance).flags & INSTANCE_HOLLOW);
	}
}

#endif  // __RTGI_BVH_HLSLI__
