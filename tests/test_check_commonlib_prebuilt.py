import importlib.util
import json
import os
import subprocess
import tempfile
import unittest
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).parents[1]
SPEC = importlib.util.spec_from_file_location("check_commonlib_prebuilt", ROOT / "tools" / "check-commonlib-prebuilt.py")
check = importlib.util.module_from_spec(SPEC)
assert SPEC.loader
SPEC.loader.exec_module(check)


class SpdlogDependencyTests(unittest.TestCase):
    def test_reads_nested_feature_dependency(self):
        manifest = {"features": {"x": {"dependencies": ["fmt", {"name": "spdlog", "features": ["wchar"]}]}}}
        self.assertEqual(check.spdlog_dependency(manifest), (True, ["wchar"]))

    def test_reads_explicit_default_features(self):
        manifest = {"dependencies": [{"name": "spdlog", "default-features": False, "features": ["wchar"]}]}
        self.assertEqual(check.spdlog_dependency(manifest), (False, ["wchar"]))

    def test_plain_string_means_default_features(self):
        self.assertEqual(check.spdlog_dependency({"dependencies": ["spdlog"]}), (True, []))

    def test_declarations_merge_across_features(self):
        manifest = {
            "dependencies": [{"name": "spdlog", "default-features": False}],
            "features": {"x": {"dependencies": [{"name": "spdlog", "default-features": False, "features": ["wchar"]}]}},
        }
        self.assertEqual(check.spdlog_dependency(manifest), (False, ["wchar"]))

    def test_any_default_declaration_enables_defaults(self):
        manifest = {
            "dependencies": [{"name": "spdlog", "default-features": False}, "spdlog"],
        }
        self.assertEqual(check.spdlog_dependency(manifest), (True, []))

    def test_missing_spdlog_is_none(self):
        self.assertIsNone(check.spdlog_dependency({"dependencies": ["fmt"]}))

    def test_default_features_mismatch_is_reported(self):
        ours = check.spdlog_dependency({"dependencies": [{"name": "spdlog", "features": ["wchar"]}]})
        theirs = check.spdlog_dependency(
            {"dependencies": [{"name": "spdlog", "default-features": False, "features": ["wchar"]}]}
        )
        self.assertIn("differs", check.spdlog_mismatch(ours, theirs))

    def test_equal_dependencies_pass(self):
        manifest = {"dependencies": [{"name": "spdlog", "default-features": False, "features": ["wchar"]}]}
        dependency = check.spdlog_dependency(manifest)
        self.assertIsNone(check.spdlog_mismatch(dependency, dependency))

    def test_missing_own_declaration_is_reported(self):
        theirs = check.spdlog_dependency({"dependencies": [{"name": "spdlog", "default-features": False}]})
        self.assertIn("declares no spdlog", check.spdlog_mismatch(None, theirs))

    def test_missing_commonlib_declaration_passes(self):
        ours = check.spdlog_dependency({"dependencies": ["spdlog"]})
        self.assertIsNone(check.spdlog_mismatch(ours, None))

    def test_repository_spdlog_matches_submodule(self):
        submodule = ROOT / "extern" / "CommonLibSSE-NG" / "vcpkg.json"
        if not submodule.exists():
            self.skipTest("CommonLibSSE-NG submodule not checked out")
        ours = check.spdlog_dependency(json.loads((ROOT / "vcpkg.json").read_text(encoding="utf-8")))
        theirs = check.spdlog_dependency(json.loads(submodule.read_text(encoding="utf-8")))
        self.assertIsNone(check.spdlog_mismatch(ours, theirs))


class ReleaseTagTests(unittest.TestCase):
    def test_unreadable_head_is_an_error(self):
        with mock.patch.object(check, "git", return_value=(1, "")):
            self.assertIs(check.release_tag_at_head(), check.NO_HEAD)

    def test_tag_check_status(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            (root / "vcpkg.json").write_text("{}", encoding="utf-8")
            for tag, status in ((check.UNKNOWN, 0), (check.NO_HEAD, 1), (None, 1), ("v1", 0)):
                with (
                    mock.patch.object(check, "SUBMODULE", root),
                    mock.patch.object(check, "ROOT", root),
                    mock.patch.object(check, "git", return_value=(0, "")),
                    mock.patch.object(check, "tree_is_dirty", return_value=False),
                    mock.patch.object(check, "release_tag_at_head", return_value=tag),
                    mock.patch("builtins.print") as output,
                ):
                    self.assertEqual(check.main(), status)
                    self.assertEqual("prerequisites hold" in str(output.call_args_list), tag == "v1")

    def test_missing_remote_tag_is_distinct_from_offline(self):
        for code, expected in ((0, None), (1, check.UNKNOWN)):
            with mock.patch.object(check, "git", side_effect=[(1, ""), (0, "abc"), (code, "")]):
                self.assertIs(check.release_tag_at_head(), expected)


class DirtyTreeTests(unittest.TestCase):
    def setUp(self):
        self.repo = Path(self.enterContext(tempfile.TemporaryDirectory()))
        for args in (["init", "-q"], ["config", "user.email", "t@example.invalid"], ["config", "user.name", "t"]):
            subprocess.run(["git", *args], cwd=self.repo, env=check.git_env(), check=True)
        (self.repo / "a.txt").write_text("a\n", encoding="utf-8")
        subprocess.run(["git", "add", "a.txt"], cwd=self.repo, env=check.git_env(), check=True)
        subprocess.run(
            ["git", "-c", "commit.gpgsign=false", "commit", "-q", "-m", "init"],
            cwd=self.repo,
            env=check.git_env(),
            check=True,
        )

    def test_subdirectory_does_not_use_parent_tag(self):
        sub = self.repo / "external"
        sub.mkdir()
        for folder in (self.repo, sub):
            (folder / "vcpkg.json").write_text("{}", encoding="utf-8")
        with (
            mock.patch.object(check, "ROOT", self.repo),
            mock.patch.object(check, "SUBMODULE", sub),
            mock.patch.object(check, "release_tag_at_head") as tag,
            mock.patch("builtins.print"),
        ):
            self.assertEqual(check.main(), 1)
            tag.assert_not_called()

    def test_clean_tree(self):
        self.assertFalse(check.tree_is_dirty(self.repo))

    def test_untracked_file_is_clean(self):
        (self.repo / "b.txt").write_text("b\n", encoding="utf-8")
        self.assertFalse(check.tree_is_dirty(self.repo))

    def test_modified_tracked_file_is_dirty(self):
        (self.repo / "a.txt").write_text("changed\n", encoding="utf-8")
        self.assertTrue(check.tree_is_dirty(self.repo))

    def test_staged_change_is_dirty(self):
        (self.repo / "a.txt").write_text("changed\n", encoding="utf-8")
        subprocess.run(["git", "add", "a.txt"], cwd=self.repo, env=check.git_env(), check=True)
        self.assertTrue(check.tree_is_dirty(self.repo))

    def test_inherited_git_variables_do_not_redirect_the_check(self):
        # A redirected index or work tree reports every tracked file as deleted, so the
        # clean case is what catches a variable that git_env() failed to drop.
        for dirty in (False, True):
            if dirty:
                (self.repo / "a.txt").write_text("changed\n", encoding="utf-8")
            for name in (
                "GIT_DIR", "GIT_COMMON_DIR", "GIT_WORK_TREE", "GIT_INDEX_FILE",
                "GIT_OBJECT_DIRECTORY", "GIT_ALTERNATE_OBJECT_DIRECTORIES",
            ):
                with (
                    self.subTest(name=name, dirty=dirty),
                    mock.patch.dict(os.environ, {name: str(self.repo / "elsewhere")}),
                ):
                    self.assertIs(check.tree_is_dirty(self.repo), dirty)

    def test_failed_status_is_unknown(self):
        (self.repo / ".git" / "index").write_bytes(b"not an index")
        self.assertIs(check.tree_is_dirty(self.repo), check.UNKNOWN)


if __name__ == "__main__":
    unittest.main()
