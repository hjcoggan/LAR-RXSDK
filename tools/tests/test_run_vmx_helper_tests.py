import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

import run_vmx_helper_tests as runner


class VmxHelperTestRunnerTests(unittest.TestCase):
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


if __name__ == "__main__":
    unittest.main()
