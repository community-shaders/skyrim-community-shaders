// The rewrites that turn the engine's shaders into the pulled builds' (PulledSource.cpp, and FrameSource.cpp on D3D12). A shader line they
// don't know has to be an error with that line, never a wrong read or a source that is cut short.
#include "Check.h"
#include "SceneRenderer/Gpu/Pipelines/FrameSource.h"
#include "SceneRenderer/Gpu/Pipelines/PulledSource.h"

#include <format>
#include <string>
#include <string_view>
#include <unordered_set>

namespace
{
	using namespace SceneRenderer;

	bool Has(const std::string& a_text, std::string_view a_part) { return a_text.find(a_part) != std::string::npos; }

	PulledSource::Result Pulled(std::string_view a_source, const std::unordered_set<std::string>& a_eager = {})
	{
		PulledSource::Options options;
		options.materialTexture[3] = true;
		options.eager = &a_eager;
		return PulledSource::Rewrite(a_source, options);
	}

	void PulledMembers()
	{
		constexpr std::string_view source = "cbuffer PerMaterial : register(b1)\n{\n\tfloat4 Tint : packoffset(c2);\n\tfloat2 Offset : packoffset(c3.z);\n};\n";
		const auto lazy = Pulled(source);
		Require(lazy.error.empty() && lazy.members == 2 && lazy.lazy == 2, "a block's members are read");
		Require(Has(lazy.source, "#define Tint (DCLFRowFloat4(DCLFMaterialRowAddress, kDCLFMaterialBlock + 32))"), "a member is loaded where it is used");
		Require(Has(lazy.source, "#define Offset (DCLFRowFloat2(DCLFMaterialRowAddress, kDCLFMaterialBlock + 56))"), "a member's component counts");
		const auto eager = Pulled(source, { "Tint" });
		Require(Has(eager.source, "static float4 Tint;") && Has(eager.source, "\tTint = DCLFRowFloat4("), "a name used elsewhere becomes a static");
	}

	void PulledResources()
	{
		const auto result = Pulled("Texture2D<float4> A : register(t3);\nTexture2D<float4> Mask : register(t14);\nTexture2D<float4> Kept : register(t20);\nSamplerState S : register(s3);\n");
		Require(result.error.empty() && result.textures == 2 && result.samplers == 1, "the row's textures and samplers are read");
		Require(Has(result.source, "DCLFMaterialTextureIndex(3)") && Has(result.source, "DCLFPipelineTextureIndex()"), "each by its own row");
		Require(Has(result.source, "Texture2D<float4> Kept : register(t20);"), "a frame texture keeps its register");
	}

	void PulledErrors()
	{
		Require(!Pulled("cbuffer PerMaterial : register(b1)\n{\n\tdouble Tint : packoffset(c2);\n};\n").error.empty(), "an unknown type is an error");
		Require(!Pulled("cbuffer PerMaterial : register(b1)\n{\n\tfloat4 Tint : packoffset(c2.\n};\n").error.empty(), "a cut annotation is an error");
		Require(!Pulled("cbuffer PerMaterial : register(b1)\n{\n\tfloat4 Tint : packoffset(c2);\n").error.empty(), "a block without an end is an error");
		// A declaration of the rows' registers in a form the rewrite doesn't know would read what nothing binds.
		for (const std::string_view line : { "Texture2D<float4> A : register(t3, space1);", "Texture2D<float4> A : register (t3);", "Texture2DMS<float4> A : register(t3);",
				 "Texture2D<float4> Mask[2] : register(t14);", "\t: register(t3);", "SamplerState S : register (s3);", "cbuffer PerDraw : register(b1)" }) {
			const auto result = Pulled(line);
			Require(result.source.empty() && Has(result.error, line), "an unknown declaration of a row's register is an error with its line");
		}
		Require(Pulled("Texture2D<float4> A : register(t20, space1);  // not register(t3)\ncbuffer Frame : register (b12)\n").error.empty(), "others stay");
	}

	void Frame()
	{
		const auto result = FrameSource::Rewrite("cbuffer A : register(b3)\n{\n\tfloat3 x : packoffset(c1.y);\n};\n", {});
		Require(result.error.empty() && Has(result.source, "static const float3 x = DCLFBlockView_A.r[1].yzw;"), "a frame block's member is read by its register");
		// Nothing follows the dot, so there is no component to read.
		const auto cut = FrameSource::Rewrite("cbuffer A : register(b3)\n{\n\tfloat4 x : packoffset(c1.;\n};\n", {});
		Require(cut.source.empty() && Has(cut.error, "packoffset not understood"), "an annotation that ends after its dot is an error");
		const auto bound = [](std::string_view a_bound) { return FrameSource::Rewrite(std::format("cbuffer A : register(b5)\n{{\n\tfloat4 x[{}];\n}};\n", a_bound), {}); };
		Require(bound("4").error.empty() && Has(bound(" 4 ").source, "x[4]"), "an array keeps its length");
		for (const std::string_view other : { "2+2", "0x4", "4u", "2][2", "" })
			Require(bound(other).source.empty() && !bound(other).error.empty(), "an array's length that is no plain number is an error");
	}
}

int main()
{
	PulledMembers();
	PulledResources();
	PulledErrors();
	Frame();
}
