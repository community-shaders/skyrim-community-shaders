import importlib.util
import json
import unittest
from pathlib import Path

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

    def test_repository_spdlog_matches_submodule(self):
        submodule = ROOT / "extern" / "CommonLibSSE-NG" / "vcpkg.json"
        if not submodule.exists():
            self.skipTest("CommonLibSSE-NG submodule not checked out")
        ours = check.spdlog_dependency(json.loads((ROOT / "vcpkg.json").read_text(encoding="utf-8")))
        theirs = check.spdlog_dependency(json.loads(submodule.read_text(encoding="utf-8")))
        self.assertIsNone(check.spdlog_mismatch(ours, theirs))


if __name__ == "__main__":
    unittest.main()
