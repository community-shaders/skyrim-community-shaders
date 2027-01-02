import contextlib
import importlib.util
import io
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock


ROOT = Path(__file__).parents[1]
sys.path.insert(0, str(ROOT / "tools"))
SPEC = importlib.util.spec_from_file_location("check_shader_constants", ROOT / "tools" / "check-shader-constants.py")
CHECK = importlib.util.module_from_spec(SPEC)
assert SPEC.loader
SPEC.loader.exec_module(CHECK)

LATCH = """
namespace Draws
{
	struct Latch
	{
		float4 eye;
		std::uint32_t count, flags;
	};
	static_assert(sizeof(Latch) == 32 && offsetof(Latch, flags) == 20);
	constexpr std::uint32_t kMaxFaces = 6, kCountTestedWord = 3;
	enum class Reason : std::uint32_t { kNone, kNear = 4, kFar };
}
"""


class ShaderConstantsTest(unittest.TestCase):
    def check(self, hlsl, cpp=LATCH, shared=""):
        """The check's exit code and output for a tree of one shader, one header and one file that either can include."""
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            (root / "src").mkdir()
            (root / "package/Shaders").mkdir(parents=True)
            (root / "src/Latch.h").write_text(cpp, encoding="utf-8")
            (root / "package/Shaders/Test.hlsl").write_text(hlsl, encoding="utf-8")
            (root / "package/Shaders/Shared.hlsli").write_text(shared, encoding="utf-8")
            output = io.StringIO()
            with mock.patch.multiple(CHECK, ROOT=root, LOCAL={}), mock.patch.object(sys, "argv", ["check"]), contextlib.redirect_stdout(output):
                return CHECK.main(), output.getvalue()

    def test_equal_values_pass(self):
        for hlsl in (
            "static const uint kMaxFaces = 6;  // Mirrors kMaxFaces",
            "static const uint kCountTested = 12;  // Mirrors kCountTestedWord * 4: a byte offset",
            "static const uint kFlags = 20;  // Mirrors offsetof(Latch, flags)",
            "// Mirrors offsetof(Latch, flags) / 4\nstatic const uint kFlagsWord = 5;",
            "static const uint kBytes = 2 * 16;  // Mirrors sizeof(Draws::Latch)",
            "static const uint FAR = 5;  // Mirrors Reason::kFar",
            "#define FACES 6  // Mirrors kMaxFaces",
        ):
            with self.subTest(hlsl=hlsl):
                code, output = self.check(hlsl)
                self.assertEqual(code, 0, output)
                self.assertIn("1 shader constants compared", output)

    def test_casts_and_integer_division_are_those_of_cpp(self):
        for expression, value in (
            ("float(1) / 2", "0.5"),
            ("(float)1 / 2", "0.5"),
            ("static_cast<float>(1) / 2", "0.5"),
            ("std::uint32_t{ 7 } / 2", "3"),
            ("uint(2.9)", "2"),
            ("static_cast<std::uint8_t>(0x1FF)", "255"),
            ("bool(4)", "1"),
            ("static_cast<Reason>(4)", "4"),
            ("-7 / 2", "-3"),
            ("-7 % 2", "-1"),
            ("7 / 2", "3"),
        ):
            with self.subTest(expression=expression):
                cpp = f"constexpr float kValue = {expression};"
                self.assertEqual(self.check(f"static const float V = {value};  // Mirrors kValue", cpp)[0], 0)
                self.assertEqual(self.check(f"static const float V = {value} + 1;  // Mirrors kValue", cpp)[0], 1)

    def test_a_different_value_fails(self):
        for hlsl in (
            "static const uint kMaxFaces = 5;  // Mirrors kMaxFaces",
            "static const uint kCountTested = 16;  // Mirrors kCountTestedWord * 4",
            "static const uint kFlags = 16;  // Mirrors offsetof(Latch, flags)",
            "static const uint FAR = 4;  // Mirrors Reason::kFar",
        ):
            with self.subTest(hlsl=hlsl):
                self.assertEqual(self.check(hlsl)[0], 1)

    def test_a_marker_without_a_c_side_fails(self):
        for hlsl in (
            "static const uint kFaces = 6;  // Mirrors kRemoved",
            "static const uint kCount = 16;  // Mirrors offsetof(Latch, count)",
        ):
            with self.subTest(hlsl=hlsl):
                self.assertEqual(self.check(hlsl)[0], 1)

    def test_a_rename_on_one_side_fails(self):
        shader = "static const uint kMaxFaces = 6;  // Mirrors kMaxFaces"
        self.assertEqual(self.check(shader)[0], 0)
        code, output = self.check(shader, LATCH.replace("kMaxFaces", "kFaceLimit"))
        self.assertEqual(code, 1)
        self.assertIn("which is no constant in src/", output)

    def test_a_shared_name_without_a_marker_fails(self):
        for hlsl in ("static const uint kMaxFaces = 6;", "static const uint kCountTested = 12;"):
            with self.subTest(hlsl=hlsl):
                code, output = self.check(hlsl)
                self.assertEqual(code, 1)
                self.assertIn("has the name of", output)

    def test_a_marker_that_compares_nothing_fails(self):
        for hlsl in (
            "static const uint2 kFaces = uint2(6, 6);  // Mirrors kMaxFaces",
            "static const uint kFaces[1] = { 6 };  // Mirrors kMaxFaces",
            "// Mirrors Draws::Latch\nstruct Latch\n{\n\tuint flags;\n};",
            "// Mirrors kMaxFaces\n\nstatic const uint kFaces = 6;",
            "// Mirrors kMaxFaces\nstatic const uint kFaces = 6;  // Mirrors kMaxFaces",
        ):
            with self.subTest(hlsl=hlsl):
                code, output = self.check(hlsl)
                self.assertEqual(code, 1)
                self.assertIn("nothing compares it", output)

    def test_a_file_that_both_sides_include_is_the_cpp_side(self):
        cpp = 'namespace Draws\n{\n#include "../package/Shaders/Shared.hlsli"\n\tconstexpr std::uint32_t kTwice = 2 * kShared;\n}\n'
        shared = "static const uint kShared = 4;"
        code, output = self.check("static const uint kLocal = 4;  // Mirrors Draws::kShared\nstatic const uint kTwice = 8;  // Mirrors kTwice", cpp, shared)
        self.assertEqual(code, 0, output)
        self.assertIn("2 shader constants compared", output)
        code, output = self.check("static const uint kShared = 5;", cpp, shared)
        self.assertEqual(code, 1, output)

    def test_other_constants_are_left_alone(self):
        code, output = self.check("static const uint kLocal = 9;\nstatic const uint THREADS = 8;")
        self.assertEqual(code, 0, output)
        self.assertIn("0 shader constants compared", output)


if __name__ == "__main__":
    unittest.main()
