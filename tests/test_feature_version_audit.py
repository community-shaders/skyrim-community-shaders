import tempfile
import unittest
from pathlib import Path
from unittest import mock

from tools import feature_version_audit as audit


class FeatureVersionTests(unittest.TestCase):
    def test_version_in_later_info_section(self):
        content = "[Info]\nAlpha=true\n[Other]\nVersion=9-9-9\n[Info]\nVersion=1-2-3\n"
        match = audit.find_version(content)
        self.assertEqual(match.groups(), ("1", "2", "3"))
        self.assertEqual(content[match.start(1):match.end(3)], "1-2-3")

    def test_reads_features_and_opt_out_from_the_requested_ref(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            features = root / "features"
            features.mkdir()
            paths = (
                b"features/Fog/Shaders/Features/Fog.ini\0"
                b"features/New Light/Shaders/Features/Light.ini\0"
                b"features/Snow/Shaders/Snow.hlsl\0"
                b"features/Mist/Shaders/Mist.hlsl\0"
            )
            changes = b"features/Fog/Shader.hlsl\0features/New Light/Shader.hlsl\0features/Snow/Shader.hlsl\0"

            changes += b"features/Mist/Shaders/Features/Mist.ini\0features/Removed/Shaders/Features/Removed.ini\0"

            def changed(folder, ref):
                if folder.name == "Mist":
                    return [("D", "features/Mist/Shaders/Features/Mist.ini")]
                return [("A", "new.hlsl")]

            def read(command, **kwargs):
                if command[1] == "diff":
                    return changes
                if command[1] == "ls-tree":
                    self.assertIn("refs/pr_head", command)
                    return paths
                self.assertEqual(command[1:3], ["cat-file", "blob"])
                self.assertTrue(command[3].startswith("refs/pr_head:features/"))
                if command[3].endswith("Fog.ini"):
                    return b"[Info]\nAuditVersion = false\n"
                return b"[Info]\nVersion = 1-2-3\n"

            with (
                mock.patch.object(audit, "PROJECT_ROOT", root),
                mock.patch.object(audit, "HEAD_REF", "refs/pr_head"),
                mock.patch.object(audit.subprocess, "check_output", side_effect=read),
                mock.patch.object(audit, "get_prior_version", return_value=None),
                mock.patch.object(audit, "get_prior_stage", return_value=audit.STAGE_RELEASE),
                mock.patch.object(audit, "get_changed_files", side_effect=changed),
                mock.patch.object(audit, "get_commits_for_file", return_value=[]),
                mock.patch.object(audit, "get_bump_commit", return_value=None),
                mock.patch.object(audit, "get_latest_commit", return_value=None),
            ):
                result = audit.analyze_features(features, {}, "dev", only_changed=True)

            self.assertIn("Mist", result[5])
            self.assertNotIn("Removed", result[5])
            self.assertEqual([(name, version) for name, version, _ in result[2]],
                             [("New Light", "1-2-3"), ("Snow", "-")])
