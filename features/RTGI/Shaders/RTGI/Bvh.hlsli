#ifndef __RTGI_BVH_HLSLI__
#define __RTGI_BVH_HLSLI__

#include "RTGI/Common.hlsli"

namespace RTGI
{
	struct BvhNode
	{
		float3 min0;
		uint child0;
		float3 max0;
		uint child1;
		float3 min1;
		uint pad0;
		float3 max1;
		uint pad1;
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

	static const uint BVH_LEAF = 0x80000000;
	static const uint BVH_FIRST_MASK = 0x0FFFFFFF;
	static const uint BVH_STACK = 64;
	static const uint INSTANCE_ALPHA_TESTED = 1;
	static const uint INSTANCE_DISTANT_TERRAIN = 2;
	static const uint INSTANCE_SNOW = 4;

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

	bool RayBox(float3 origin, float3 inverseDirection, float3 boxMin, float3 boxMax, float limit, out float enter)
	{
		float3 t0 = (boxMin - origin) * inverseDirection;
		float3 t1 = (boxMax - origin) * inverseDirection;
		float3 near = min(t0, t1), far = max(t0, t1);
		enter = max(max(near.x, near.y), max(near.z, 0.0));
		// Rounding must not lose a flat box
		return enter <= min(min(far.x, far.y), min(far.z, limit)) * 1.0000005;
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

	// Walks both levels with one stack. seed keeps the holes in alpha tested surfaces the same for a ray
	bool Trace(float3 origin, float3 direction, float limit, bool anyHit, uint seed, out Hit hit)
	{
		hit = (Hit)0;
		hit.range = limit;
		bool found = false;

		uint stack[BVH_STACK];
		uint depth = 0;
		uint node = 0;

		float3 o = origin, d = direction, inverse = InverseDirection(direction);
		bool inside = false;  // In an instance, whose nodes lie above bottom on the stack
		uint bottom = 0;
		uint instanceIndex = 0, firstNode = 0, firstTriangle = 0, firstColor = 0, flags = 0;

		[loop] while (true)
		{
			bool descend = false;
			if (!(node & BVH_LEAF)) {
				hit.steps++;
				BvhNode n;
				if (inside)
					n = Nodes[firstNode + node];
				else
					n = TopNodes[node];
				float t0, t1;
				bool hit0 = RayBox(o, inverse, n.min0, n.max0, hit.range, t0);
				bool hit1 = RayBox(o, inverse, n.min1, n.max1, hit.range, t1);
				if (hit0 || hit1) {
					bool second = hit1 && (!hit0 || t1 < t0);
					if (hit0 && hit1 && depth < BVH_STACK)
						stack[depth++] = second ? n.child0 : n.child1;
					node = second ? n.child1 : n.child0;
					descend = true;
				}
			} else if (!inside) {
				instanceIndex = node & BVH_FIRST_MASK;
				BvhInstance instance = Instances[instanceIndex];
				firstNode = instance.firstNode;
				firstTriangle = instance.firstTriangle;
				firstColor = instance.firstColor;
				flags = instance.flags;
				o = float3(dot(instance.worldToObject[0], float4(origin, 1.0)), dot(instance.worldToObject[1], float4(origin, 1.0)), dot(instance.worldToObject[2], float4(origin, 1.0)));
				d = float3(dot(instance.worldToObject[0].xyz, direction), dot(instance.worldToObject[1].xyz, direction), dot(instance.worldToObject[2].xyz, direction));
				inverse = InverseDirection(d);
				inside = true;
				bottom = depth;
				node = 0;
				descend = true;
			} else {
				uint first = firstTriangle + (node & BVH_FIRST_MASK);
				uint count = ((node >> 28) & 7) + 1;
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
					if (flags & INSTANCE_DISTANT_TERRAIN) {
						float2 ground = origin.xy + direction.xy * t;
						if (all(ground >= LoadedArea.xy && ground < LoadedArea.zw))
							continue;
					}
					if ((flags & INSTANCE_ALPHA_TESTED) && Coverage(firstColor, primitive - firstTriangle, float2(u, v)) <= HashFloat(seed ^ primitive * 0x9E3779B9))
						continue;
					found = true;
					hit.range = t;
					hit.instance = instanceIndex;
					hit.primitive = primitive;
					hit.barycentrics = float2(u, v);
					hit.frontFace = determinant > 0.0;
				}
				if (anyHit && found)
					break;
			}
			if (descend)
				continue;
			if (inside && depth == bottom) {
				inside = false;
				o = origin;
				d = direction;
				inverse = InverseDirection(direction);
			}
			if (depth == 0)
				break;
			node = stack[--depth];
		}
		return found;
	}
}

#endif  // __RTGI_BVH_HLSLI__
