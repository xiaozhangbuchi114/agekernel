from __future__ import annotations

import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).parents[1]


class ArroganceKernelAnchorTests(unittest.TestCase):
    def test_harness(self) -> None:
        sources = [
            ROOT / "tests" / "age_kernel_anchors_harness.c",
            ROOT / "core" / "age_kernel_anchors.c",
            ROOT / "core" / "age_kernel_task.c",
        ]
        with tempfile.TemporaryDirectory() as temporary:
            executable = Path(temporary) / "age_kernel_anchors_harness"
            subprocess.run(
                [
                    "cc",
                    "-std=c11",
                    "-Wall",
                    "-Wextra",
                    "-Werror",
                    "-pedantic",
                    f"-I{ROOT / 'include'}",
                    f"-I{ROOT}",
                    *(str(source) for source in sources),
                    "-o",
                    str(executable),
                ],
                check=True,
                cwd=ROOT,
            )
            completed = subprocess.run(
                [str(executable)],
                check=True,
                cwd=ROOT,
                capture_output=True,
                text=True,
            )
            self.assertEqual(
                completed.stdout.strip(),
                "age kernel anchors harness: OK",
            )


if __name__ == "__main__":
    unittest.main()
