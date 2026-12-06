// The DXC rewrites (src/Features/Effects11/ORG/FxRewrite.cpp): FXC compiles this text as it is, DXC only after the rewrites.
// The test expects exactly 3: the two captures in Tint and the Atlas initializer (NAT 3.1.1C's enbeffect.fx has the same
// shapes). Plain and the struct without a texture need no rewrite and must be left alone.

Texture2D TextureColor;
Texture2D TextureLut;
SamplerState Point { Filter = MIN_MAG_MIP_POINT; };
float4 Params;

struct VS_OUTPUT
{
	float4 pos : SV_POSITION;
	float2 uv : TEXCOORD0;
};

// A struct that holds a texture, made by a brace initializer: DXC does not implement that initializer.
class Atlas
{
	Texture2D tex;
	int slice;

	float4 Load(int2 pos) { return tex.Load(int3(pos.x, pos.y + slice, 0)); }

	static Atlas ctor(Texture2D t, int k)
	{
		Atlas r = { t, k };
		return r;
	}
};

// A struct without a texture: DXC takes its brace initializer, so it is left alone.
struct Pair
{
	float a;
	float b;
};

float3 Tint(float3 color, int slice)
{
	float scale = Params.x;
	// The methods read the function's values: DXC rejects that, so they become parameters.
	class lookup_t
	{
		static float3 run(Texture2D t)
		{
			return Atlas::ctor(t, slice).Load(int2(color.xy * 4.0)).rgb;
		}
		static float3 scaled() { return color * scale; }
		// Reads nothing of the function: left alone.
		static float3 plain(float3 c) { return c * 0.5; }
	};
	Pair p = { 1.0, 2.0 };
	return lookup_t::run(TextureLut) + lookup_t::scaled() + lookup_t::plain(color) * (p.a + p.b);
}

VS_OUTPUT VS(float3 pos : POSITION, float2 uv : TEXCOORD0)
{
	VS_OUTPUT o;
	o.pos = float4(pos, 1.0);
	o.uv = uv;
	return o;
}

float4 PS(VS_OUTPUT i) : SV_Target
{
	float4 c = TextureColor.Sample(Point, i.uv);
	return float4(Tint(c.rgb, int(Params.y)), c.a);
}

technique11 Rewrites
{
	pass p0
	{
		SetVertexShader(CompileShader(vs_5_0, VS()));
		SetPixelShader(CompileShader(ps_5_0, PS()));
	}
}
