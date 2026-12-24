import os
import subprocess
import tempfile
import unittest
from pathlib import Path
from unittest import mock

from tools import feature_version_audit as audit


class FeatureVersionTests(unittest.TestCase):
    def test_compatibility_uses_selected_revision(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            ini = root / "Fog.ini"
            ini.write_text("[Info]\nVersion=1-0-0\n[Nexus]\nAutoUpload=false\n", encoding="utf-8")
            feature = {"name": "Fog", "mod_id": "123"}
            head = b"[Info]\nVersion=1-0-1\n[Nexus]\nAutoUpload=true\nNexusFilename=New Fog\n"
            with (
                mock.patch.object(audit, "PROJECT_ROOT", root),
                mock.patch.object(audit, "HEAD_REF", "refs/pr_head"),
                mock.patch.object(audit, "get_feature_ini", return_value=ini),
                mock.patch.object(audit.subprocess, "check_output", return_value=head) as read,
            ):
                self.assertEqual(audit._build_compat_bullets([feature], None), ["\u2022 New Fog 1.0.1"])
                self.assertEqual(read.call_args.args[0], ["git", "show", "refs/pr_head:Fog.ini"])
                read.return_value = head.replace(b"AutoUpload=true", b"AutoUpload=false")
                self.assertEqual(audit._build_compat_bullets([feature], None), [])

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


class PublishedVersionTests(unittest.TestCase):
    """A hotfix line ships Fog 1-0-1, which dev then reaches with different shaders."""

    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name).resolve()
        self.features = self.root / "features"
        self.addCleanup(os.chdir, os.getcwd())
        os.chdir(self.root)
        for name, value in (("PROJECT_ROOT", self.root), ("FEATURES_DIR", self.features)):
            patch = mock.patch.object(audit, name, value)
            patch.start()
            self.addCleanup(patch.stop)
        audit.get_stable_tags.cache_clear()
        self.addCleanup(audit.get_stable_tags.cache_clear)

        self.day = 0
        self.git("init", "-q", "-b", "dev")
        self.commit("feat: fog", "1-0-0", "base", "v1.0.0")
        self.git("checkout", "-q", "-b", "hotfix")
        self.commit("fix: hotfix", "1-0-1", "hotfix", "v1.0.1")
        self.git("checkout", "-q", "dev")

    def git(self, *args):
        self.day += 1
        date = f"2026-01-{self.day:02}T00:00:00Z"
        env = {**os.environ, "GIT_AUTHOR_DATE": date, "GIT_COMMITTER_DATE": date}
        config = ("-c", "user.name=t", "-c", "user.email=t@t", "-c", "commit.gpgsign=false", "-c", "core.autocrlf=false")
        subprocess.run(["git", *config, *args], check=True, env=env)

    def commit(self, message, version, shader, tag=None, auto_upload="true", flag=""):
        shaders = self.features / "Fog" / "Shaders"
        (shaders / "Features").mkdir(parents=True, exist_ok=True)
        (shaders / "Features" / "Fog.ini").write_text(
            f"[Info]\nVersion = {version}\n{flag}\n[Nexus]\nautoupload = {auto_upload}\n", encoding="utf-8")
        (shaders / "Fog.hlsl").write_text(shader, encoding="utf-8")
        self.git("add", ".")
        self.git("commit", "-q", "-m", message)
        if tag:
            self.git("tag", tag)

    def analyze(self):
        return audit.analyze_features(self.features, {}, "v1.0.0")[0][0]

    def test_bumps_past_a_hotfix_version_with_other_files(self):
        self.commit("fix: dev", "1-0-1", "dev")
        result = self.analyze()
        self.assertTrue(result["needs_bump"])
        self.assertEqual(result["proposed_ver_str"], "1-0-2")
        self.assertEqual(audit.find_stale_packages(self.features), [("Fog", "1-0-1", "v1.0.1")])

    def test_skips_a_hotfix_version_the_normal_bump_would_reuse(self):
        self.commit("fix: dev", "1-0-0", "dev")
        self.assertEqual(self.analyze()["proposed_ver_str"], "1-0-2")

    def test_accepts_the_hotfix_files_and_unpublished_versions(self):
        for version, shader in (("1-0-1", "hotfix"), ("1-0-2", "dev")):
            with self.subTest(version=version):
                self.commit("fix: dev", version, shader)
                self.assertFalse(self.analyze()["needs_bump"])
                self.assertEqual(audit.find_stale_packages(self.features), [])

    def test_flags_a_change_the_baseline_already_contains(self):
        self.commit("chore: missed bump", "1-0-0", "changed", "v1.1.0")
        audit.get_stable_tags.cache_clear()
        result = audit.analyze_features(self.features, {}, "v1.1.0")[0][0]
        self.assertTrue(result["needs_bump"])
        self.assertEqual(result["proposed_ver_str"], "1-0-2")

    def test_ignores_features_not_uploaded_to_nexus(self):
        self.commit("fix: dev", "1-0-1", "dev", auto_upload="false")
        self.assertFalse(self.analyze()["needs_bump"])
        self.assertEqual(audit.find_stale_packages(self.features), [])

    def test_unrebased_pr_is_not_blamed_for_the_version_on_dev(self):
        self.git("checkout", "-q", "-b", "pr")
        (self.features / "Fog" / "Shaders" / "Tests").mkdir()
        (self.features / "Fog" / "Shaders" / "Tests" / "Fog.hlsl").write_text("test", encoding="utf-8")
        self.git("add", ".")
        self.git("commit", "-q", "-m", "test: fog")
        self.git("checkout", "-q", "dev")
        self.commit("fix: hotfix", "1-0-1", "hotfix")
        self.git("checkout", "-q", "pr")

        def needs_bump():
            return audit.analyze_features(self.features, {}, "dev", only_changed=True, release_ref="v1.0.0")[0][0]["needs_bump"]

        self.assertFalse(needs_bump())
        self.commit("fix: pr", "1-0-0", "pr")
        self.assertTrue(needs_bump())

    def test_promotion_skips_a_release_baseline_shipped_before_the_beta(self):
        self.commit("feat: beta", "0-2-0", "beta", "v1.1.0", flag="Beta = true")
        audit.get_stable_tags.cache_clear()
        for version, needs_bump in (("1-0-0", True), ("1-0-2", False)):
            with self.subTest(version=version):
                self.commit("feat: promote", version, "promoted")
                result = audit.analyze_features(self.features, {}, "v1.1.0")[0][0]
                self.assertEqual(result["needs_bump"], needs_bump)
                self.assertEqual(result["proposed_ver_str"], "1-0-2")

    def test_breaking_promotion_names_the_free_version(self):
        self.commit("feat: beta", "0-2-0", "beta", "v1.1.0", flag="Beta = true")
        audit.get_stable_tags.cache_clear()
        self.commit("feat!: rework", "0-2-0", "rework", flag="Beta = true")
        actions = audit.analyze_features(self.features, {}, "v1.1.0")[5]["Fog"]["actions"]
        self.assertIn("Breaking change: promote to release (set 1-0-2, remove Alpha/Beta flag)", actions)
