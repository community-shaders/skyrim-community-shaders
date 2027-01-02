import contextlib
import importlib.util
import io
import tempfile
import unittest
import zipfile
from pathlib import Path

_spec = importlib.util.spec_from_file_location("generate_shader_configs", Path(__file__).parents[1] / "tools" / "generate-shader-configs.py")
generate = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(generate)

CONFIG = """shaders:
    - file: Lighting.hlsl
      configs:
          PSHADER:
              common_defines:
                  - PSHADER
                  - VC
                  - SSS
                  - OLD_FEATURE
              entries:
                  - entry: Lighting:Pixel:1
                    defines: []
                  - entry: Lighting:Pixel:2
                    defines:
                        - SKINNED
"""
FEATURES = """
std::string_view GetShaderDefineName() override { return "SSS"; }
std::string_view GetShaderDefineName() override { return loaded ? "SKY" : ""; }
"""
OPTIONS = """
std::vector<std::pair<std::string_view, std::string_view>> Linear::GetShaderDefineOptions()
{
	if (on) {
		options.emplace_back("CS_GAME_GAMMA", gamma);
	}
	return options;
}
"""
ADDED = " DCLF_PULLED=1 DCLF_RUNTIME_PS_DESCRIPTOR=0x00000200u DEVICE_REF_ASSUME_UNIFORM=1"


def row(defines, source="Lighting.hlsl", target="ps_6_6"):
    return f'00AB,10,spirv,"Data/Shaders/{source}","{target}","{" ".join("-D " + define for define in defines.split())}"'


class GenerateTests(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name)
        self.config = self.root / "config.yaml"
        self.config.write_text(CONFIG, encoding="utf-8", newline="\n")
        (self.root / "src").mkdir()
        (self.root / "src/A.h").write_text(FEATURES, encoding="utf-8")
        (self.root / "src/B.cpp").write_text(OPTIONS, encoding="utf-8")

    def csv(self, *rows):
        return "\n".join(["module,bytes,format,source,target,defines", *rows]) + "\n"

    def run_tool(self, *rows, arguments=()):
        path = self.root / "stages.csv"
        path.write_text(self.csv(*rows), encoding="utf-8")
        return self.run_on(path, *arguments)

    def run_on(self, *arguments):
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            generate.main([*map(str, arguments), "--config", str(self.config), "--features", str(self.root / "src")])
        return out.getvalue()

    def stage(self):
        return generate.parse(self.config.read_text(encoding="utf-8"))["Lighting.hlsl"]["PSHADER"]

    def test_known_variants_change_nothing(self):
        text = self.run_tool(row("PSHADER VC SSS" + ADDED), row("PSHADER VC SKINNED SSS"), row("PSHADER VC SKINNED SSS CS_GAME_GAMMA=1.600000024"))
        self.assertIn("The config has every variant", text)
        self.assertEqual(self.config.read_text(encoding="utf-8"), CONFIG)

    def test_adds_a_variant_once_without_the_renderers_defines(self):
        rows = [row("PSHADER VC SKINNED HAIR SSS"), row("PSHADER VC SKINNED HAIR SSS" + ADDED)]
        self.assertIn("+ Lighting:Pixel:VC+SKINNED+HAIR", self.run_tool(*rows))
        self.assertEqual(self.stage().entries[2:], [("Lighting:Pixel:VC+SKINNED+HAIR", ["SKINNED", "HAIR"])])
        self.assertIn("The config has every variant", self.run_tool(*rows))

    def test_a_dry_run_writes_nothing(self):
        self.assertIn("1 new", self.run_tool(row("PSHADER VC HAIR SSS"), arguments=["--dry-run"]))
        self.assertEqual(self.config.read_text(encoding="utf-8"), CONFIG)

    def test_a_new_feature_becomes_common_but_not_linear_lighting(self):
        self.assertIn("features now on: SKY", self.run_tool(row("PSHADER VC SSS SKY CS_GAME_GAMMA=1.6")))
        self.assertEqual(self.stage().common, ["PSHADER", "VC", "SSS", "OLD_FEATURE", "SKY"])
        self.assertEqual(len(self.stage().entries), 2)

    def test_a_common_define_that_a_new_variant_lacks_moves_to_the_others(self):
        self.run_tool(row("PSHADER VC SSS"), row("PSHADER SKINNED SSS"), row("PSHADER SSS"))
        stage = self.stage()
        self.assertEqual(stage.common, ["PSHADER", "SSS", "OLD_FEATURE"])
        self.assertEqual(stage.entries, [
            ("Lighting:Pixel:1", ["VC"]),
            ("Lighting:Pixel:2", ["VC", "SKINNED"]),
            ("Lighting:Pixel:NONE", []),
            ("Lighting:Pixel:SKINNED", ["SKINNED"]),
        ])

    def test_reads_a_zip_and_leaves_out_other_text(self):
        path = self.root / "a.zip"
        with zipfile.ZipFile(path, "w") as archive:
            archive.writestr("CS-Capture-1/stages.csv", self.csv(
                row("PSHADER VC HAIR SSS"), row("PSHADER VC $(calc)"), row("PSHADER VC X", source="../../x.hlsl"), row("PSHADER VC FOLIAGE", target="cs_6_6")))
        self.assertIn("1 variants, 1 rows of another form left out", self.run_on(path))
        self.assertEqual([name for name, _ in self.stage().entries[2:]], ["Lighting:Pixel:VC+HAIR"])

    def test_a_flag_without_a_define_is_a_row_of_another_form(self):
        bare = row("PSHADER VC SSS").replace("-D PSHADER -D VC -D SSS", "-D")
        self.assertIn("1 variants, 1 rows of another form left out", self.run_tool(row("PSHADER VC SSS"), bare))

    def test_names_a_shader_the_config_lacks(self):
        self.assertIn("New.hlsl PSHADER: not in the config", self.run_tool(row("PSHADER VC", source="New.hlsl")))

    def test_does_not_lose_a_comment(self):
        self.config.write_text(CONFIG + "# a comment\n", encoding="utf-8", newline="\n")
        with self.assertRaises(SystemExit):
            self.run_tool(row("PSHADER VC HAIR SSS"))

    def test_the_repository_config_and_features_are_read(self):
        text = generate.CONFIG.read_text(encoding="utf-8")
        self.assertEqual(generate.render(generate.parse(text)), text)
        self.assertLessEqual({"SSS", "TERRAIN_SHADOWS", "INTERIOR_SUN_WINDOWS", "EM_TERRAIN_VT", "CS_GAME_GAMMA"}, generate.feature_defines(generate.ROOT / "src/Features"))


if __name__ == "__main__":
    unittest.main()
