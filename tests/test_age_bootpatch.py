from __future__ import annotations

import subprocess
import tempfile
import unittest
from pathlib import Path


ROOT = Path(__file__).parents[1]


class ArroganceBootpatchTests(unittest.TestCase):
    def test_host_harness(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            executable = Path(temporary) / "age_bootpatch_harness"
            input_path = Path(temporary) / "boot.img"
            output_path = Path(temporary) / "age_boot.img"
            subprocess.run(
                [
                    "cc",
                    "-std=c11",
                    "-Wall",
                    "-Wextra",
                    "-Werror",
                    "-pedantic",
                    f"-I{ROOT / 'host' / 'age-bootpatch'}",
                    str(ROOT / "host" / "age-bootpatch" / "agebootpatch.c"),
                    str(ROOT / "tests" / "age_bootpatch_harness.c"),
                    "-o",
                    str(executable),
                ],
                check=True,
                cwd=ROOT,
            )
            completed = subprocess.run(
                [str(executable), str(input_path), str(output_path)],
                check=True,
                cwd=ROOT,
                capture_output=True,
                text=True,
            )
            self.assertEqual(completed.stdout.strip(),
                             "age bootpatch harness: OK")


if __name__ == "__main__":
    unittest.main()
