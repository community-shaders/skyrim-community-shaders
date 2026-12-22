import contextlib
import io
import subprocess
import tempfile
import unittest
from pathlib import Path
from unittest import mock

from tools import validate_changed_shaders as selector


class ShaderSelectionTests(unittest.TestCase):
    def invoke(self, *args):
        with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
            return selector.main([*args, "--", "compiler", "--flag"])

    def test_maps_and_deduplicates_the_list_until_the_compiler_returns(self):
        def compile_list(command, dry_run):
            self.assertFalse(dry_run)
            self.assertEqual(command[:-1], ["compiler", "--flag", "--changed-files"])
            self.assertTrue(command[-1].startswith("@"))
            path = Path(command[-1][1:])
            self.assertEqual(path.read_text(encoding="utf-8").splitlines(), ["Common/A.hlsli", "Fog/\u00e9.hlsl"])
            return 7

        with tempfile.TemporaryDirectory() as folder:
            changed = Path(folder) / "changes.txt"
            changed.write_text(
                "features/Height Fog/Shaders/Fog/\u00e9.hlsl\n"
                "package\\Shaders\\Common\\A.hlsli\n"
                "./package/Shaders/Common/A.hlsli\n"
                "docs/notes.md\n",
                encoding="utf-8",
            )
            with mock.patch.object(selector, "_run", side_effect=compile_list) as run:
                self.assertEqual(self.invoke("--changed-list-file", str(changed)), 7)
                run.assert_called_once()
                self.assertFalse(Path(run.call_args.args[0][-1][1:]).exists())

    def test_missing_or_empty_ci_list_runs_everything(self):
        with tempfile.TemporaryDirectory() as folder:
            changed = Path(folder) / "changes.txt"
            for exists in (False, True):
                if exists:
                    changed.touch()
                with self.subTest(exists=exists), mock.patch.object(selector, "_run", return_value=0) as run:
                    self.assertEqual(self.invoke("--changed-list-file", str(changed)), 0)
                    run.assert_called_once_with(["compiler", "--flag"], False)

    def test_clean_or_documentation_only_diff_skips_the_compiler(self):
        for changed in ([], ["docs/notes.md"]):
            with (
                self.subTest(changed=changed),
                mock.patch.object(selector, "git_changed_files", return_value=changed),
                mock.patch.object(selector, "_run") as run,
            ):
                self.assertEqual(self.invoke(), 0)
                run.assert_not_called()

    def test_unavailable_diff_runs_everything(self):
        for error in (subprocess.CalledProcessError(1, "git"), UnicodeDecodeError("utf-8", b"\xff", 0, 1, "invalid")):
            with (
                self.subTest(error=error),
                mock.patch.object(selector, "git_changed_files", side_effect=error),
                mock.patch.object(selector, "_run", return_value=0) as run,
            ):
                self.assertEqual(self.invoke(), 0)
                run.assert_called_once_with(["compiler", "--flag"], False)

    def test_unknown_paths_and_build_changes_override_incremental_selection(self):
        for path in ("other/Test.hlsl", "CMakeLists.txt", "extern/lib", ".github/configs/shaders.yaml"):
            with self.subTest(path=path):
                chosen, _ = selector.classify_changes(["package/Shaders/Test.hlsl", path])
                self.assertIsNone(chosen)
