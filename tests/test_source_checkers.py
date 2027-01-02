import contextlib
import importlib.util
import io
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock


TOOLS = Path(__file__).parents[1] / "tools"
sys.path.insert(0, str(TOOLS))


def load(name):
    spec = importlib.util.spec_from_file_location(name.replace("-", "_"), TOOLS / f"{name}.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


ENGINE, HOOKS, LAYERS, SHADERS = map(load, ("check-engine-access", "check-native-hooks", "layer-check", "check-separate-shaders"))
from cpp_code import strip_code  # noqa: E402


class StripCodeTest(unittest.TestCase):
    def test_raw_strings_with_a_prefix(self):
        for prefix in ("", "u8", "u", "U", "L"):
            with self.subTest(prefix=prefix):
                self.assertEqual(strip_code(f'a = {prefix}R"x(" // {{)x"; b').split(), ["a", "=", *filter(None, [prefix]), ";", "b"])
        # The R ends a longer name, so this is a macro and a plain string.
        self.assertIn("; b", strip_code('a = FooR"(" ; b'))

    def test_a_continued_literal_keeps_its_lines(self):
        text = '"one \\\n two" x\ny'
        code = strip_code(text)
        self.assertEqual((len(code), code.split("\n")[1].strip()), (len(text), "x"))


class NativeHooksTest(unittest.TestCase):
    def test_the_forms_of_an_id(self):
        functions = {("se", 75570)}
        for call, expected in (
            ("(REL::RelocationID(75570, 1).address())", True),
            ("(REL::RelocationID{ 75'570, 1 }.address())", True),
            ("(RELOCATION_ID(75570, 1).address())", True),
            ("(REL::RelocationID(75571, 1).address())", False),
        ):
            with self.subTest(call=call):
                self.assertEqual(HOOKS.draws("detour_thunk", ["Hook"], call, functions), expected)


class EngineAccessTest(unittest.TestCase):
    def test_increments_of_the_calendar(self):
        for code, expected in (
            ("++calendar->gameHour->value;", True),
            ("--(calendar->timeScale->value);", True),
            ("++RE::Calendar::GetSingleton()->daysPassed->value;", True),
            ("calendar->gameHour->value++;", True),
            ("++counts.at(calendar->gameHour->value);", False),
        ):
            with self.subTest(code=code):
                self.assertEqual(bool(ENGINE.direct_writes(code)), expected)

    def test_a_checked_setter(self):
        write, check = "calendar->gameHour->value = a;", 'GameThread::ExpectWritable("time");'
        self.assertFalse(ENGINE.direct_writes(f"void Set(float a) {{ {check} if (a) {{ {write} }} }}"))
        self.assertTrue(ENGINE.direct_writes(f"void Set(float a) {{ {write} {check} }}"))


class LayerCheckTest(unittest.TestCase):
    def test_includes_of_both_forms_outside_comments_and_strings(self):
        text = '#include "A.h"  // "B.h"\n/*\n#include "C.h"\n*/\n# include <D.h>\nauto s = R"(\n#include "E.h"\n)";\n'
        self.assertEqual(list(LAYERS.includes(text)), [(1, "A.h", True), (5, "D.h", False)])


class SeparateShadersTest(unittest.TestCase):
    def check(self, files):
        """The check's exit code and output for a tree with the separate feature Grass and these shaders."""
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            for name, text in {"src/A.cpp": "", "features/Grass/Shaders/Grass/Grass.hlsli": "", **files}.items():
                (root / name).parent.mkdir(parents=True, exist_ok=True)
                (root / name).write_text(text, encoding="utf-8")
            output = io.StringIO()
            with mock.patch.object(SHADERS, "ROOT", root), contextlib.redirect_stdout(output):
                return SHADERS.main(), output.getvalue()

    def test_an_include_needs_a_condition(self):
        include = '#include "Grass/Grass.hlsli"\n'
        for text, expected in (
            (include, 1),
            (f"#ifdef GRASS\n{include}#endif\n", 0),
            (f"#ifdef GRASS\n#else\n{include}#endif\n", 1),
            (f"#ifndef GRASS\n#else\n{include}#endif\n", 0),
            (f"#ifndef GRASS\n{include}#endif\n", 1),
            (f"#ifdef OTHER\n#elif defined(GRASS)\n{include}#else\n#endif\n", 0),
            (f"#ifdef GRASS\n#endif\n{include}", 1),
            ('#include "Common/../Grass/Grass.hlsli"\n', 1),
            ('#include "../Grass/Grass.hlsli"\n', 1),
        ):
            with self.subTest(text=text):
                code, output = self.check({"package/Shaders/Sub/Test.hlsl": text})
                self.assertEqual(code, expected, output)

    def test_two_downloads_cannot_have_one_path(self):
        code, output = self.check({"package/Shaders/Common/A.hlsli": "", "features/Grass/Shaders/Common/A.hlsli": ""})
        self.assertEqual(code, 1)
        self.assertIn("another download", output)


if __name__ == "__main__":
    unittest.main()
