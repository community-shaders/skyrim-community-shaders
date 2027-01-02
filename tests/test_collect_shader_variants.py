import contextlib
import importlib.util
import io
import tempfile
import unittest
import zipfile
from pathlib import Path

_spec = importlib.util.spec_from_file_location("collect_shader_variants", Path(__file__).parents[1] / "tools" / "collect-shader-variants.py")
collect = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(collect)

LAYOUT = "# key layout 9C58C0CCE802F4F0"
OLD = "deferred-water\t26 26 1"
NEW = "shadow\t67190927 1 0 2 1"
MAP = "lighting\t262144 262144 256 262144 0 0 0 0"
PROGRAM = "menu-scenes-(Effect)\t67 1 0"
SHADER = "spirv\tLighting.hlsl\tmain\tps_6_6\tPSHADER VC FLAGS=0x10"


class CollectTests(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name)
        self.pack = self.root / "package" / "ShaderCacheORG" / "pack"
        self.pack.mkdir(parents=True)
        (self.pack / "dclf-pipelines-vulkan.txt").write_text(f"{LAYOUT}\n{OLD}\n", encoding="utf-8")
        (self.pack / "engine-draw-programs.txt").write_text("", encoding="utf-8")

    def capture(self, name, files, compression=zipfile.ZIP_STORED):
        path = self.root / name
        with zipfile.ZipFile(path, "w", compression) as archive:
            for file, lines in files.items():
                archive.writestr(file, "\n".join(lines) + "\n")
        return path

    def run_tool(self, *arguments):
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            collect.main([str(self.root / "package"), *map(str, arguments)])
        return out.getvalue()

    def test_adds_only_new_lines_and_only_when_asked(self):
        capture = self.capture("a.zip", {
            "CS-1/shader-variants/dclf-pipelines-vulkan.txt": [LAYOUT, OLD, NEW],
            "CS-1/shader-variants/engine-draw-programs.txt": [PROGRAM],
        })
        before = (self.pack / "dclf-pipelines-vulkan.txt").read_text(encoding="utf-8")
        self.assertIn("dclf-pipelines-vulkan.txt: 1 new", self.run_tool(capture))
        self.assertEqual((self.pack / "dclf-pipelines-vulkan.txt").read_text(encoding="utf-8"), before)
        self.run_tool(capture, "--write")
        self.run_tool(capture, "--write")
        self.assertEqual((self.pack / "dclf-pipelines-vulkan.txt").read_text(encoding="utf-8"), f"{LAYOUT}\n{OLD}\n{NEW}\n")
        self.assertEqual((self.pack / "engine-draw-programs.txt").read_text(encoding="utf-8"), f"{PROGRAM}\n")

    def test_leaves_out_another_key_layout_and_other_text(self):
        other = self.capture("a.zip", {"shader-variants/dclf-pipelines-vulkan.txt": ["# key layout 0", NEW]})
        broken = self.capture("b.zip", {"shader-variants/dclf-pipelines-vulkan.txt": [LAYOUT, "../../x\t1", "shadow\t$(1)"]})
        text = self.run_tool(other, broken, "--write")
        self.assertIn("0 new, 1 lists of another key layout", text)
        self.assertIn("2 lines of another form", text)

    def test_a_file_that_is_no_zip_does_not_stop_the_others(self):
        bad = self.root / "bad.zip"
        bad.write_bytes(b"no zip")
        good = self.capture("a.zip", {"shader-variants/dclf-pipelines-vulkan.txt": [LAYOUT, NEW]})
        self.assertIn("dclf-pipelines-vulkan.txt: 1 new", self.run_tool(bad, good))

    def test_a_damaged_zip_does_not_stop_the_others(self):
        lines = {"shader-variants/dclf-pipelines-vulkan.txt": [LAYOUT, NEW]}
        bad = self.capture("bad.zip", lines, zipfile.ZIP_DEFLATED)
        with zipfile.ZipFile(bad) as archive:
            name = archive.infolist()[0].filename
        data = bytearray(bad.read_bytes())
        # A block type that deflate does not have, in the first byte after the entry's header of 30 bytes and its name.
        data[30 + len(name)] = 0xFF
        bad.write_bytes(data)
        text = self.run_tool(bad, self.capture("a.zip", lines))
        self.assertIn("capture 1: left out, it cannot be read (error)", text)
        self.assertIn("dclf-pipelines-vulkan.txt: 1 new", text)

    def test_shared_pipelines_go_to_both_lists_and_the_world_map_needs_one_capture(self):
        names = ("dclf-pipelines-vulkan.txt", "dclf-pipelines-d3d12.txt")
        captures = [
            self.capture("a.zip", {f"shader-variants/{names[0]}": [LAYOUT, NEW, "shadow\t1"], f"shader-variants/{names[1]}": [LAYOUT, "shadow\t2"]}),
            self.capture("b.zip", {f"shader-variants/{names[1]}": [LAYOUT, NEW, "shadow\t2"]}),
            self.capture("c.zip", {f"shader-variants/{names[0]}": [LAYOUT, "shadow\t3"], f"shader-variants/{names[1]}": [LAYOUT, MAP]}),
            self.capture("d.zip", {f"shader-variants/{names[0]}": ["# key layout 0", "shadow\t1"]}),
        ]
        self.assertIn("2 pipelines that 2 captures share or that draw the world map, 1 lists of another", self.run_tool(*captures, "--shared", 2, "--write"))
        self.assertEqual((self.pack / names[0]).read_text(encoding="utf-8"), f"{LAYOUT}\n{OLD}\n{MAP}\n{NEW}\n")
        self.assertEqual((self.pack / names[1]).read_text(encoding="utf-8"), f"{LAYOUT}\n{MAP}\n{NEW}\n")

    def test_shared_pipelines_from_d3d12_lists_alone(self):
        name = "dclf-pipelines-d3d12.txt"
        (self.pack / "dclf-pipelines-vulkan.txt").unlink()
        captures = [self.capture(f"{i}.zip", {f"shader-variants/{name}": [LAYOUT, NEW]}) for i in range(2)]
        self.run_tool(*captures, "--shared", 2, "--write")
        self.assertEqual((self.pack / name).read_text(encoding="utf-8"), f"{LAYOUT}\n{NEW}\n")

    def test_a_word_can_end_at_the_bar(self):
        self.assertTrue(collect.draws_world_map("lighting\t1 1 1 262144|FF"))
        self.assertFalse(collect.draws_world_map("lighting\t1 1 1 1|FF"))

    def test_leaves_out_a_pipeline_list_without_a_layout(self):
        name = "dclf-pipelines-d3d12.txt"
        capture = self.capture("a.zip", {f"shader-variants/{name}": [NEW]})
        self.assertIn(f"{name}: 0 new, 1 lists of another key layout", self.run_tool(capture, "--write"))
        self.assertFalse((self.pack / name).exists())

    def test_reads_lists_of_a_layout_with_the_same_keys(self):
        name = "dclf-pipelines-vulkan.txt"
        older = "# key layout C2918622AD1A9FFF"
        (self.pack / name).write_text(f"{older}\n{OLD} | 9 FF\n", encoding="utf-8")
        capture = self.capture("a.zip", {f"shader-variants/{name}": [older, f"{OLD} |", f"{NEW} |"]})
        self.assertIn(f"{name}: 1 new\n", self.run_tool(capture, "--same-keys", "C2918622AD1A9FFF", "9C58C0CCE802F4F0", "--write"))
        self.assertEqual((self.pack / name).read_text(encoding="utf-8"), f"{LAYOUT}\n{OLD}\n{NEW}\n")

    def test_makes_a_list_that_the_package_lacks(self):
        name = "dclf-pipelines-d3d12.txt"
        other = self.capture("a.zip", {f"shader-variants/{name}": ["# no layout", OLD]})
        first = self.capture("b.zip", {f"shader-variants/{name}": [LAYOUT, NEW]})
        self.assertIn(f"{name}: 1 new, 1 lists of another key layout", self.run_tool(other, first, "--write"))
        self.assertEqual((self.pack / name).read_text(encoding="utf-8"), f"{LAYOUT}\n{NEW}\n")

    def test_keeps_a_shader_without_defines(self):
        plain = "dxil\tCopy.hlsl\tmain\tcs_6_6\t"
        capture = self.capture("a.zip", {"shader-variants/compiled-shaders.txt": ["# compiled shaders of 1.0 x", SHADER, plain]})
        out = self.root / "shaders.tsv"
        text = self.run_tool(capture, "--out", out)
        self.assertIn("compiled shaders: 2 different ones in 2 files", text)
        self.assertNotIn("another form", text)
        self.assertIn(f"\t{plain}\n", out.read_text(encoding="utf-8"))

    def test_counts_the_players_who_compiled_a_shader(self):
        captures = [self.capture(f"{i}.zip", {"shader-variants/compiled-shaders.txt": ["# compiled shaders of 1.0 x", SHADER]}) for i in range(2)]
        out = self.root / "shaders.tsv"
        self.assertIn("compiled shaders: 1 different ones in 1 files", self.run_tool(*captures, "--out", out))
        self.assertEqual(out.read_text(encoding="utf-8"), f"2\tcompiled shaders of 1.0 x\t{SHADER}\n")


if __name__ == "__main__":
    unittest.main()
