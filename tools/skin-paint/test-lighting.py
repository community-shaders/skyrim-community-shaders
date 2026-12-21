"""Check constant-folded direct and indirect paint weights with the shipped shaders."""

import argparse
import re
import subprocess
import tempfile
from math import isclose
from pathlib import Path

PROBE = """#define PSHADER
#define SKINNED
#define FACEGEN
#define VC
#define SPECULAR
#define CS_SKIN
#define CS_SKIN_PAINT 1
#include "Lighting.hlsl"

float4 TestPaint() : SV_Target
{
\tMaterialProperties material = (MaterialProperties)0;
\tmaterial.AO = AO_INPUT;
\tmaterial.Roughness = material.RoughnessSecondary = 0.5;
\tmaterial.BaseColor = 0.5;
\tmaterial.F0 = 0.04;
\tmaterial.Paint = float3(0.5, METAL, COVERAGE);
\tmaterial.PaintF0 = lerp(0.04, 0.5, METAL);
\tmaterial.BaseSpecularScale = SCALE_INPUT;
\tIndirectContext context = (IndirectContext)0;
\tcontext.vertexNormal = context.viewDir = context.worldNormal = float3(0, 0, 1);
\tIndirectLobeWeights weights;
\tSkin::SkinIndirectLobeWeights(weights, material, context);
\tSkin::ApplyPaintIndirect(weights, context, material);
\tfloat scale = GetMaterialSpecularScale(material, SCALE_INPUT);
\tDirectContext light = (DirectContext)0;
\tlight.worldNormal = light.viewDir = light.lightDir = context.worldNormal;
\tlight.lightColor = 1.0;
\tlight.detailedShadow = 1.0;
\tDirectLightingOutput direct = (DirectLightingOutput)0;
\tdirect.specular = 0.5;
\tSkin::ApplyPaintDirect(direct, light, material);
\treturn float4(weights.diffuse.x, weights.specular.x * scale, direct.specular.x * scale, material.Roughness);
}
"""


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("shaders", type=Path, help="Merged AIO Shaders directory")
    parser.add_argument("--fxc", default="fxc.exe")
    args = parser.parse_args()

    with tempfile.TemporaryDirectory() as folder:
        src = Path(folder) / "TestPaint.hlsl"
        src.write_text(PROBE, encoding="utf-8")
        asm = src.with_suffix(".txt")

        def sample(metal, coverage, ao, scale):
            subprocess.run(
                [
                    args.fxc, "/nologo", "/I", str(args.shaders.resolve()),
                    "/T", "ps_5_0", "/E", "TestPaint", f"/DAO_INPUT={ao}",
                    f"/DSCALE_INPUT={scale}", f"/DCOVERAGE={coverage}", f"/DMETAL={metal}",
                    "/Fo", str(src.with_suffix(".cso")), "/Fc", str(asm), str(src),
                ],
                stdout=subprocess.DEVNULL,
                check=True,
            )
            match = re.search(r"mov o0\.xyzw, l\((.*?)\)", asm.read_text(encoding="utf-8"))
            if not match:
                raise RuntimeError("FXC did not fold the probe to constants")
            return tuple(map(float, match[1].split(",")))

        for metal in (0, 1):
            full = sample(metal, 1, 1, 0)
            assert full[1] > 0 and full[2] > 0, full
            assert (full[0] == 0) == bool(metal), full
            assert sample(metal, 1, 0, 0)[:2] == (0, 0)
            for scale in (0, 0.6):
                base = sample(metal, 0, 1, scale)
                assert isclose(base[2], 0.5 * scale, abs_tol=1e-6), base
                edge = sample(metal, 0.5, 1, scale)
                for a, b, c in zip(base, edge, full):
                    assert isclose(b, (a + c) / 2, abs_tol=2e-6), (base, edge, full)
    print("Paint lighting checks passed")


if __name__ == "__main__":
    main()
