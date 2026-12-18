import contextlib
import io
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))

import run_vmx_helper_tests as runner


class VmxHelperTestRunnerTests(unittest.TestCase):
    ALL_FEATURES = set().union(*runner.LEVEL_FEATURES.values())

    def run_main(self, features: set[str], run_side_effect):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary) / "simde-root"
            (root / "simde" / "x86").mkdir(parents=True)
            build = Path(temporary) / "build"
            output = io.StringIO()
            with mock.patch.object(runner, "detect_host_features", return_value=features), \
                    mock.patch.object(runner.subprocess, "run", side_effect=run_side_effect), \
                    contextlib.redirect_stdout(output):
                code = runner.main([
                    "--clang", "fake-clang++", "--simde-include", str(root),
                    "--build-dir", str(build),
                ])
            return code, output.getvalue()

    @staticmethod
    def completed(args, returncode):
        return subprocess.CompletedProcess(args, returncode, "", "")

    def test_levels_cover_the_five_supported_targets(self) -> None:
        self.assertEqual(
            [name for name, _ in runner.LEVELS],
            ["sse4.1", "avx2", "avx512f+vl", "avx512vbmi+vl", "znver5-novbmi"],
        )
        self.assertIn("-march=x86-64-v3", runner.LEVELS[1][1])
        self.assertIn("-march=x86-64-v4", runner.LEVELS[2][1])

    def test_simde_include_accepts_the_root_or_simde_folder(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary).resolve()
            (root / "simde" / "x86").mkdir(parents=True)
            self.assertEqual(runner.resolve_simde_includes([str(root)]), [root])
            self.assertEqual(runner.resolve_simde_includes([str(root / "simde")]), [root])

    def test_missing_features_names_the_required_level_features(self) -> None:
        self.assertEqual(runner.missing_features("sse4.1", {"sse4.1"}), [])
        missing = runner.missing_features("avx512f+vl", {"sse4.1", "avx2"})
        self.assertEqual(missing, list(runner.LEVEL_FEATURES["avx512f+vl"]))
        self.assertIn("avx512f", missing)
        self.assertNotIn("avx512vbmi", missing)
        self.assertIn("avx512vbmi", runner.missing_features("avx512vbmi+vl", set()))

    def test_failed_compile_returns_one(self) -> None:
        code, _ = self.run_main(
            self.ALL_FEATURES,
            lambda args, **kwargs: self.completed(args, 1),
        )
        self.assertEqual(code, 1)

    def test_failed_run_returns_one(self) -> None:
        def run(args, **kwargs):
            return self.completed(args, 0 if "-o" in args else 1)

        code, _ = self.run_main(self.ALL_FEATURES, run)
        self.assertEqual(code, 1)

    def test_skipped_levels_do_not_fail(self) -> None:
        features = {"sse4.1", *runner.LEVEL_FEATURES["avx2"]}
        calls = []

        def run(args, **kwargs):
            calls.append((args, kwargs))
            return self.completed(args, 0)

        code, output = self.run_main(features, run)
        self.assertEqual(code, 0)
        self.assertEqual(output.count("SKIP "), 6)
        self.assertIn("SKIP vmx_fast_path_test avx512f+vl: host CPU lacks avx512f", output)
        self.assertIn("PASS vmx helper tests: 2 programs x 5 levels, 6 skipped", output)
        self.assertEqual(len(calls), 8)
        for _, kwargs in calls:
            self.assertIn("timeout", kwargs)
            self.assertGreater(kwargs["timeout"], 0)

    def test_all_child_runs_have_a_timeout(self) -> None:
        calls = []

        def run(args, **kwargs):
            calls.append((args, kwargs))
            return self.completed(args, 0)

        code, _ = self.run_main(self.ALL_FEATURES, run)
        self.assertEqual(code, 0)
        self.assertEqual(len(calls), 20)
        for _, kwargs in calls:
            self.assertIsInstance(kwargs["timeout"], (int, float))
            self.assertGreater(kwargs["timeout"], 0)


if __name__ == "__main__":
    unittest.main()
