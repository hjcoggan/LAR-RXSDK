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


if __name__ == "__main__":
    unittest.main()
